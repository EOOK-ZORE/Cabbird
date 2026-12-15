#include "cabbird/launcher/manual_map.hpp"

#include "cabbird/core_api.h"

#include <TlHelp32.h>
#include <Psapi.h>
#include <objbase.h>
#include <taskschd.h>
#include <winternl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" void CabbirdRemoteBootstrapBegin();
extern "C" void CabbirdRemoteBootstrapEnd();

namespace cabbird::launcher {
namespace {

constexpr DWORD kAttachProcessAccess =
    PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_READ |
    PROCESS_VM_WRITE | PROCESS_CREATE_THREAD;
std::mutex g_debug_privilege_mutex;

class Handle final {
public:
    Handle() = default;
    explicit Handle(HANDLE value) noexcept : value_(value) {}
    ~Handle() { Reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            Reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept {
        return value_ != nullptr && value_ != INVALID_HANDLE_VALUE;
    }
    void Reset(HANDLE value = nullptr) noexcept {
        if (*this) CloseHandle(value_);
        value_ = value;
    }
private:
    HANDLE value_{};
};

class ScopedPrivilege final {
public:
    ScopedPrivilege() = default;
    ~ScopedPrivilege() {
        if (enabled_) {
            AdjustTokenPrivileges(
                token_.Get(), FALSE, &previous_, 0, nullptr, nullptr);
        }
    }
    ScopedPrivilege(const ScopedPrivilege&) = delete;
    ScopedPrivilege& operator=(const ScopedPrivilege&) = delete;

    [[nodiscard]] bool Enable(const wchar_t* name, DWORD& error) noexcept {
        HANDLE token{};
        if (OpenProcessToken(
                GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) == FALSE) {
            error = GetLastError();
            return false;
        }
        token_.Reset(token);

        LUID identifier{};
        if (LookupPrivilegeValueW(nullptr, name, &identifier) == FALSE) {
            error = GetLastError();
            return false;
        }
        TOKEN_PRIVILEGES requested{};
        requested.PrivilegeCount = 1;
        requested.Privileges[0].Luid = identifier;
        requested.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        DWORD previous_size = sizeof(previous_);
        SetLastError(ERROR_SUCCESS);
        if (AdjustTokenPrivileges(
                token_.Get(), FALSE, &requested, sizeof(previous_),
                &previous_, &previous_size) == FALSE) {
            error = GetLastError();
            return false;
        }
        error = GetLastError();
        if (error != ERROR_SUCCESS) return false;
        enabled_ = true;
        return true;
    }

private:
    Handle token_;
    TOKEN_PRIVILEGES previous_{};
    bool enabled_{};
};

Handle OpenProcessWithAccess(
    DWORD process_id, DWORD access, DWORD& error) noexcept {
    Handle process(OpenProcess(access, FALSE, process_id));
    if (process) {
        error = ERROR_SUCCESS;
        return process;
    }
    const DWORD initial_error = GetLastError();
    if (initial_error != ERROR_ACCESS_DENIED) {
        error = initial_error;
        return {};
    }

    std::scoped_lock privilege_lock(g_debug_privilege_mutex);
    ScopedPrivilege debug_privilege;
    DWORD privilege_error{};
    if (!debug_privilege.Enable(SE_DEBUG_NAME, privilege_error)) {
        error = initial_error;
        return {};
    }
    process.Reset(OpenProcess(access, FALSE, process_id));
    error = process ? ERROR_SUCCESS : GetLastError();
    return process;
}

Handle OpenProcessForAttach(DWORD process_id, DWORD& error) noexcept {
    return OpenProcessWithAccess(process_id, kAttachProcessAccess, error);
}

std::set<DWORD> SnapshotProcessIds(
    std::wstring_view executable_name, DWORD& error) noexcept {
    std::set<DWORD> result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) {
        error = GetLastError();
        return result;
    }
    PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
    if (Process32FirstW(snapshot.Get(), &entry) == FALSE) {
        error = GetLastError();
        if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
        return result;
    }
    const std::wstring requested(executable_name);
    do {
        if (_wcsicmp(entry.szExeFile, requested.c_str()) == 0) {
            result.insert(entry.th32ProcessID);
        }
        entry.dwSize = sizeof(entry);
    } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
    return result;
}

class LocalModule final {
public:
    explicit LocalModule(HMODULE value = nullptr) noexcept : value_(value) {}
    ~LocalModule() { if (value_ != nullptr) FreeLibrary(value_); }
    LocalModule(const LocalModule&) = delete;
    LocalModule& operator=(const LocalModule&) = delete;
    LocalModule(LocalModule&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    LocalModule& operator=(LocalModule&& other) noexcept {
        if (this != &other) {
            if (value_ != nullptr) FreeLibrary(value_);
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HMODULE Get() const noexcept { return value_; }
private:
    HMODULE value_{};
};

struct RemoteAllocation final {
    HANDLE process{};
    void* address{};
    std::size_t size{};
    bool retained{};

    RemoteAllocation() = default;
    RemoteAllocation(HANDLE owner, void* value, std::size_t bytes) noexcept
        : process(owner), address(value), size(bytes) {}
    ~RemoteAllocation() {
        if (!retained && process != nullptr && address != nullptr) {
            VirtualFreeEx(process, address, 0, MEM_RELEASE);
        }
    }
    RemoteAllocation(const RemoteAllocation&) = delete;
    RemoteAllocation& operator=(const RemoteAllocation&) = delete;
    RemoteAllocation(RemoteAllocation&& other) noexcept
        : process(std::exchange(other.process, nullptr)),
          address(std::exchange(other.address, nullptr)),
          size(std::exchange(other.size, 0)), retained(std::exchange(other.retained, false)) {}
    RemoteAllocation& operator=(RemoteAllocation&& other) noexcept {
        if (this != &other) {
            if (!retained && process != nullptr && address != nullptr) {
                VirtualFreeEx(process, address, 0, MEM_RELEASE);
            }
            process = std::exchange(other.process, nullptr);
            address = std::exchange(other.address, nullptr);
            size = std::exchange(other.size, 0);
            retained = std::exchange(other.retained, false);
        }
        return *this;
    }
};

struct RemoteModule final {
    std::uintptr_t base{};
    std::filesystem::path path;
};

using RemoteModuleMap = std::multimap<std::wstring, RemoteModule, std::less<>>;

struct RemoteBootstrapContext final {
    std::uint64_t image_base{};
    std::uint64_t exception_table{};
    std::uint32_t exception_count{};
    std::uint32_t reserved{};
    std::uint64_t rtl_add_function_table{};
    std::uint64_t rtl_delete_function_table{};
    std::uint64_t tls_callbacks{};
    std::uint64_t entry_point{};
    std::uint64_t cabbird_start{};
    std::uint64_t start_info{};
    std::uint32_t bootstrap_error{};
    std::uint32_t runtime_start_error{};
    std::uint32_t unwind_registered{};
    std::uint32_t reserved2{};
};

static_assert(offsetof(RemoteBootstrapContext, image_base) == 0);
static_assert(offsetof(RemoteBootstrapContext, exception_table) == 8);
static_assert(offsetof(RemoteBootstrapContext, exception_count) == 16);
static_assert(offsetof(RemoteBootstrapContext, rtl_add_function_table) == 24);
static_assert(offsetof(RemoteBootstrapContext, rtl_delete_function_table) == 32);
static_assert(offsetof(RemoteBootstrapContext, tls_callbacks) == 40);
static_assert(offsetof(RemoteBootstrapContext, entry_point) == 48);
static_assert(offsetof(RemoteBootstrapContext, cabbird_start) == 56);
static_assert(offsetof(RemoteBootstrapContext, start_info) == 64);
static_assert(offsetof(RemoteBootstrapContext, bootstrap_error) == 72);
static_assert(offsetof(RemoteBootstrapContext, runtime_start_error) == 76);
static_assert(offsetof(RemoteBootstrapContext, unwind_registered) == 80);

struct DelayImportDescriptor final {
    DWORD attributes{};
    DWORD name{};
    DWORD module_handle{};
    DWORD import_address_table{};
    DWORD import_name_table{};
    DWORD bound_import_address_table{};
    DWORD unload_import_address_table{};
    DWORD timestamp{};
};

struct ImportOverride final {
    std::string_view name;
    std::uint64_t address{};
    bool applied{};
};

struct ParsedImage final {
    std::vector<std::byte> mapped;
    std::filesystem::path source_path;
};

ManualMapResult Failure(
    ManualMapError error, DWORD win32_error, std::string message,
    DWORD runtime_error = ERROR_SUCCESS, std::uintptr_t remote_image = 0) {
    return {error, win32_error, runtime_error, remote_image, std::move(message)};
}

std::wstring Fold(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

// Dependency file names reach the diagnostics as UTF-8; widening to the ANSI code page would
// mangle any name the installation path spells outside it.
std::string WideUtf8(const std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), size, nullptr, nullptr) != size)
        return {};
    return result;
}

bool SameUser(HANDLE process, DWORD& error) noexcept {
    Handle current_token;
    Handle target_token;
    HANDLE token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
        error = GetLastError();
        return false;
    }
    current_token.Reset(token);
    token = nullptr;
    if (OpenProcessToken(process, TOKEN_QUERY, &token) == FALSE) {
        error = GetLastError();
        return false;
    }
    target_token.Reset(token);

    auto token_user = [](HANDLE value, DWORD& failure) -> std::vector<std::byte> {
        DWORD size{};
        GetTokenInformation(value, TokenUser, nullptr, 0, &size);
        if (size == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            failure = GetLastError();
            return {};
        }
        std::vector<std::byte> buffer(size);
        if (GetTokenInformation(value, TokenUser, buffer.data(), size, &size) == FALSE) {
            failure = GetLastError();
            return {};
        }
        return buffer;
    };
    auto current = token_user(current_token.Get(), error);
    if (current.empty()) return false;
    auto target = token_user(target_token.Get(), error);
    if (target.empty()) return false;
    error = ERROR_SUCCESS;
    return EqualSid(
        reinterpret_cast<TOKEN_USER*>(current.data())->User.Sid,
        reinterpret_cast<TOKEN_USER*>(target.data())->User.Sid) != FALSE;
}

bool IsX64Process(HANDLE process, DWORD& error) noexcept {
    using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    const auto function = reinterpret_cast<IsWow64Process2Fn>(GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
    if (function != nullptr) {
        USHORT process_machine{};
        USHORT native_machine{};
        if (function(process, &process_machine, &native_machine) == FALSE) {
            error = GetLastError();
            return false;
        }
        error = ERROR_SUCCESS;
        return process_machine == IMAGE_FILE_MACHINE_UNKNOWN &&
            native_machine == IMAGE_FILE_MACHINE_AMD64;
    }
    BOOL wow64{};
    if (IsWow64Process(process, &wow64) == FALSE) {
        error = GetLastError();
        return false;
    }
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    error = ERROR_SUCCESS;
    return wow64 == FALSE && system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;
}

std::filesystem::path ProcessPath(HANDLE process, DWORD& error) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (QueryFullProcessImageNameW(process, 0, path.data(), &size) == FALSE) {
        error = GetLastError();
        return {};
    }
    path.resize(size);
    error = ERROR_SUCCESS;
    return path;
}

bool PathsEqual(const std::filesystem::path& left, const std::filesystem::path& right) noexcept {
    try {
        return Fold(std::filesystem::absolute(left).lexically_normal().wstring()) ==
            Fold(std::filesystem::absolute(right).lexically_normal().wstring());
    } catch (...) {
        return false;
    }
}

bool PathIsWithin(
    const std::filesystem::path& candidate, const std::filesystem::path& root) noexcept {
    try {
        std::wstring candidate_value = Fold(
            std::filesystem::absolute(candidate).lexically_normal().wstring());
        std::wstring root_value = Fold(
            std::filesystem::absolute(root).lexically_normal().wstring());
        if (candidate_value.empty() || root_value.empty()) return false;
        if (candidate_value == root_value) return true;
        if (root_value.back() != L'\\') root_value.push_back(L'\\');
        return candidate_value.starts_with(root_value);
    } catch (...) {
        return false;
    }
}

std::set<DWORD> SnapshotLauncherProcessIds(
    const std::filesystem::path& launcher_directory, DWORD& error) noexcept {
    // The launcher process names, ADAPTED to this title.
    //
    // Upstream lists twelve names here -- NTELauncher/NTEGame/NTEBrowser/NTEWebBooster/NTEUpdate/
    // NTEErrRep plus the same six with a "Global" infix.  Copied across unchanged, none of them can
    // ever match a process on this title, so the snapshot below came back empty every time and
    // TerminateExistingLauncherProcesses (called at the mapping path, see below) silently did nothing
    // while still reporting success.  A dead branch that reports success is the worst shape a bug can
    // take, and nothing caught it: it compiles, it links, and it is only observable on a running game,
    // which this repository's rules forbid the agent from starting.
    //
    // What the replacement values are and where they came from: `config/AzurPromilia`'s launcher
    // executable is `launcher.exe`, which is not a guess -- it is the value the port already wrote into
    // src/launcher/configuration.cpp (kLauncherExecutableName and kLauncherExecutableNameGlobal, both
    // L"launcher.exe"), where the ("NTELauncher.exe", "launcher.exe") rules are recorded.  Those
    // rules were derived from configuration.cpp alone, which is precisely how this file came to be
    // missed.
    //
    // The two client variants coincide on this title, so upstream's twelve entries collapse to one.
    // Do NOT pad this list back out with invented names: which of the launcher suite's other processes
    // exist here (the equivalents of Game/Browser/WebBooster/Update/ErrRep) has NOT been measured, and
    // a guessed name would either do nothing -- the same silent bug again -- or terminate a process
    // nobody meant to touch.  Add an entry only with evidence from the game directory.
    //
    // The path check in the loop keeps this narrow: a candidate is terminated only if its executable
    // lives under `launcher_directory`, so a `launcher.exe` belonging to some unrelated product is not
    // affected.
    constexpr std::array<std::wstring_view, 1> launcher_names{L"launcher.exe"};
    std::set<DWORD> result;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) {
        error = GetLastError();
        return result;
    }
    PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
    if (Process32FirstW(snapshot.Get(), &entry) == FALSE) {
        error = GetLastError();
        if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
        return result;
    }
    do {
        bool known_launcher{};
        for (const auto name : launcher_names) {
            if (_wcsicmp(entry.szExeFile, std::wstring(name).c_str()) == 0) {
                known_launcher = true;
                break;
            }
        }
        if (known_launcher && entry.th32ProcessID != GetCurrentProcessId()) {
            DWORD open_error{};
            Handle process = OpenProcessWithAccess(
                entry.th32ProcessID, PROCESS_QUERY_LIMITED_INFORMATION, open_error);
            if (process) {
                DWORD path_error{};
                const auto path = ProcessPath(process.Get(), path_error);
                if (path_error == ERROR_SUCCESS &&
                    PathIsWithin(path.parent_path(), launcher_directory)) {
                    result.insert(entry.th32ProcessID);
                }
            }
        }
        entry.dwSize = sizeof(entry);
    } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) error = ERROR_SUCCESS;
    return result;
}

// Copied from Anomaly: an existing launcher may refuse termination or exit
// during enumeration. Neither prevents a new launch and target capture.
void StopLauncherProcess(const DWORD process_id) noexcept {
    DWORD open_error{};
    Handle process = OpenProcessWithAccess(
        process_id, PROCESS_TERMINATE | SYNCHRONIZE, open_error);
    if (!process) return;
    if (TerminateProcess(process.Get(), ERROR_PROCESS_ABORTED) == FALSE &&
        WaitForSingleObject(process.Get(), 0) != WAIT_OBJECT_0) {
        return;
    }
    // A process that was terminated is signalled; the wait only gives it time to leave before the
    // launcher starts a new one. A helper that outlasts the budget keeps its pid, which nothing here reads.
    static_cast<void>(WaitForSingleObject(process.Get(), 5000));
}

bool TerminateExistingLauncherProcesses(
    const std::filesystem::path& launcher_directory, DWORD& error) noexcept {
    DWORD snapshot_error{};
    const auto process_ids = SnapshotLauncherProcessIds(launcher_directory, snapshot_error);
    if (snapshot_error != ERROR_SUCCESS) {
        error = snapshot_error;
        return false;
    }
    // Best effort, deliberately: what survives the sweep is what the client protects, and the launch
    // below does not depend on it. A surviving launcher window is handed the session by the single
    // instance logic of the launcher that starts next, and the capture records the target processes that
    // exist after this call, so a stale helper can never be mistaken for the game.
    for (const DWORD process_id : process_ids) StopLauncherProcess(process_id);
    error = ERROR_SUCCESS;
    return true;
}

DWORD NtStatusToWin32(NTSTATUS status) noexcept {
    using RtlNtStatusToDosErrorFn = ULONG(WINAPI*)(NTSTATUS);
    const auto convert = reinterpret_cast<RtlNtStatusToDosErrorFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    return convert != nullptr ? convert(status) : ERROR_GEN_FAILURE;
}

using NtCreateSectionFn = NTSTATUS(NTAPI*)(
    PHANDLE, ACCESS_MASK, PVOID, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
using NtMapViewOfSectionFn = NTSTATUS(NTAPI*)(
    HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, ULONG, ULONG, ULONG);
using NtUnmapViewOfSectionFn = NTSTATUS(NTAPI*)(HANDLE, VOID*);
using NtCreateThreadExFn = NTSTATUS(NTAPI*)(
    PHANDLE, ACCESS_MASK, PVOID, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T, SIZE_T, PVOID);

template <typename T>
T NtProcedure(const char* name) noexcept {
    const auto module = GetModuleHandleW(L"ntdll.dll");
    return module != nullptr ? reinterpret_cast<T>(GetProcAddress(module, name)) : T{};
}

constexpr ULONG kSectionCommit = 0x08000000UL;
constexpr ULONG kViewUnmap = 2;
constexpr ACCESS_MASK kSectionAllAccess = 0x000F001FUL;
constexpr ULONG kThreadHideFromDebugger = 0x00000004UL;

std::size_t PageSize() noexcept {
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    return system.dwPageSize == 0 ? 0x1000 : static_cast<std::size_t>(system.dwPageSize);
}

std::size_t AlignUp(std::size_t value, std::size_t alignment) noexcept {
    return alignment == 0 ? value : (value + alignment - 1) / alignment * alignment;
}

HANDLE CreateRemoteThreadHidden(
    HANDLE process, void* start, void* argument) noexcept {
    const auto create = NtProcedure<NtCreateThreadExFn>("NtCreateThreadEx");
    if (create != nullptr) {
        HANDLE thread{};
        const NTSTATUS status = create(
            &thread, THREAD_ALL_ACCESS, nullptr, process, start, argument,
            kThreadHideFromDebugger, 0, 0, 0, nullptr);
        if (status >= 0 && thread != nullptr) return thread;
        if (thread != nullptr) CloseHandle(thread);
    }
    return CreateRemoteThread(
        process, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(start),
        argument, 0, nullptr);
}

template <typename T>
T ApiProcedure(const wchar_t* module_name, const char* name) noexcept {
    const HMODULE module = LoadLibraryW(module_name);
    return module != nullptr ? reinterpret_cast<T>(GetProcAddress(module, name)) : T{};
}

std::uint64_t SeedEntropy() noexcept {
    std::uint64_t seed{};
    using RtlGenRandomFn = BOOLEAN(NTAPI*)(PVOID, ULONG);
    const auto generator = ApiProcedure<RtlGenRandomFn>(L"advapi32.dll", "SystemFunction036");
    if (generator == nullptr ||
        generator(&seed, static_cast<ULONG>(sizeof(seed))) == FALSE) {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        seed = static_cast<std::uint64_t>(counter.QuadPart) ^
            (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    }
    return seed == 0 ? 0x9e3779b97f4a7c15ULL : seed;
}

std::uint64_t RandomValue() noexcept {
    static std::atomic<std::uint64_t> state{SeedEntropy()};
    std::uint64_t current = state.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t next =
            current * 6364136223846793005ULL + 1442695040888963407ULL;
        if (state.compare_exchange_weak(
                current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next + (next >> 31);
        }
    }
}

std::size_t RandomPages(std::size_t minimum, std::size_t maximum) noexcept {
    if (maximum <= minimum) return minimum;
    const auto span = static_cast<std::uint64_t>(maximum - minimum + 1);
    return minimum + static_cast<std::size_t>(RandomValue() % span);
}

class RemoteChunk final {
public:
    RemoteChunk() = default;
    ~RemoteChunk() { Reset(); }
    RemoteChunk(const RemoteChunk&) = delete;
    RemoteChunk& operator=(const RemoteChunk&) = delete;

    [[nodiscard]] HANDLE Process() const noexcept { return process_; }
    [[nodiscard]] void* Local() const noexcept { return local_; }
    [[nodiscard]] void* Remote() const noexcept { return remote_; }
    [[nodiscard]] std::size_t Size() const noexcept { return size_; }
    [[nodiscard]] bool Valid() const noexcept {
        return local_ != nullptr && remote_ != nullptr;
    }

    [[nodiscard]] bool Create(HANDLE process, std::size_t size, DWORD& error) noexcept {
        Reset();
        if (process == nullptr || size == 0) {
            error = ERROR_INVALID_PARAMETER;
            return false;
        }
        const auto create_section = NtProcedure<NtCreateSectionFn>("NtCreateSection");
        const auto map_view = NtProcedure<NtMapViewOfSectionFn>("NtMapViewOfSection");
        if (create_section == nullptr || map_view == nullptr) {
            error = ERROR_PROC_NOT_FOUND;
            return false;
        }
        process_ = process;
        size_ = size;
        LARGE_INTEGER maximum{};
        maximum.QuadPart = static_cast<LONGLONG>(size);
        HANDLE section{};
        NTSTATUS status = create_section(
            &section, kSectionAllAccess, nullptr, &maximum,
            PAGE_EXECUTE_READWRITE, kSectionCommit, nullptr);
        if (status < 0 || section == nullptr) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_NOT_ENOUGH_MEMORY;
            return false;
        }
        section_ = section;

        void* remote{};
        SIZE_T mapped{};
        status = map_view(
            section_, process_, &remote, 0, 0, nullptr, &mapped,
            kViewUnmap, 0, PAGE_EXECUTE_READWRITE);
        if (status >= 0 && remote != nullptr) remote_ = remote;
        if (status < 0 || remote == nullptr || mapped < size) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_INVALID_ADDRESS;
            Reset();
            return false;
        }
        DWORD previous{};
        if (VirtualProtectEx(process_, remote_, size_, PAGE_NOACCESS, &previous) == FALSE) {
            error = GetLastError();
            Reset();
            return false;
        }

        void* local{};
        mapped = 0;
        status = map_view(
            section_, GetCurrentProcess(), &local, 0, 0, nullptr, &mapped,
            kViewUnmap, 0, PAGE_READWRITE);
        if (status >= 0 && local != nullptr) local_ = local;
        if (status < 0 || local == nullptr || mapped < size) {
            error = status < 0 ? NtStatusToWin32(status) : ERROR_INVALID_ADDRESS;
            Reset();
            return false;
        }
        error = ERROR_SUCCESS;
        return true;
    }

    [[nodiscard]] bool Protect(
        std::size_t offset, std::size_t length, DWORD protection) noexcept {
        if (remote_ == nullptr || offset >= size_ || length == 0 ||
            length > size_ - offset) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        DWORD previous{};
        return VirtualProtectEx(
            process_, static_cast<std::byte*>(remote_) + offset, length,
            protection, &previous) != FALSE;
    }

    void KeepRemote() noexcept {
        retained_ = true;
        ReleaseLocal();
    }

    void ReleaseLocal() noexcept {
        if (local_ == nullptr) return;
        const auto unmap = NtProcedure<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection");
        if (unmap != nullptr) {
            static_cast<void>(unmap(GetCurrentProcess(), local_));
        } else {
            static_cast<void>(UnmapViewOfFile(local_));
        }
        local_ = nullptr;
    }

    void Reset() noexcept {
        ReleaseLocal();
        if (remote_ != nullptr && !retained_) {
            const auto unmap = NtProcedure<NtUnmapViewOfSectionFn>("NtUnmapViewOfSection");
            if (unmap != nullptr) static_cast<void>(unmap(process_, remote_));
        }
        remote_ = nullptr;
        if (section_ != nullptr) {
            CloseHandle(section_);
            section_ = nullptr;
        }
        process_ = nullptr;
        size_ = 0;
        retained_ = false;
    }

private:
    HANDLE process_{};
    HANDLE section_{};
    void* local_{};
    void* remote_{};
    std::size_t size_{};
    bool retained_{};
};

class AddressPerturbation final {
public:
    AddressPerturbation() = default;
    ~AddressPerturbation() { Release(); }
    AddressPerturbation(const AddressPerturbation&) = delete;
    AddressPerturbation& operator=(const AddressPerturbation&) = delete;

    void Bind(HANDLE process) noexcept { process_ = process; }

    void ReserveBeforeMapping() noexcept {
        if (process_ == nullptr || count_ >= blocks_.size()) return;
        const std::size_t pages = RandomPages(2, 96);
        if (void* block = VirtualAllocEx(
                process_, nullptr, pages * PageSize(),
                MEM_RESERVE, PAGE_NOACCESS);
            block != nullptr) {
            blocks_[count_++] = block;
        }
    }

    void Release() noexcept {
        for (std::size_t index = 0; index < count_; ++index) {
            if (blocks_[index] != nullptr) {
                static_cast<void>(VirtualFreeEx(process_, blocks_[index], 0, MEM_RELEASE));
                blocks_[index] = nullptr;
            }
        }
        count_ = 0;
    }

private:
    HANDLE process_{};
    std::array<void*, 8> blocks_{};
    std::size_t count_{};
};

constexpr std::uint32_t kAttachRecordVersion = 0x43424131u;

struct AttachRecord final {
    std::uint32_t version;
    std::uint32_t process_id;
    std::uint64_t creation_time;
    std::uint64_t image_base;
};

static_assert(sizeof(AttachRecord) == 24);

std::filesystem::path AttachRecordPath(const std::filesystem::path& runtime_root) {
    return runtime_root / L"state" / L"cabbird-attach.state";
}

bool QueryCreationTime(HANDLE process, std::uint64_t& value) noexcept {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user) == FALSE) return false;
    value = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return true;
}

bool ReadAttachRecord(
    const std::filesystem::path& path, AttachRecord& record) noexcept {
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) return false;
        AttachRecord loaded{};
        input.read(reinterpret_cast<char*>(&loaded), sizeof(loaded));
        if (!input) return false;
        record = loaded;
        return true;
    } catch (...) {
        return false;
    }
}

bool WriteAttachRecord(
    const std::filesystem::path& path, const AttachRecord& record) noexcept {
    try {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) return false;
        const auto temporary = path.parent_path() / L"cabbird-attach.pending";
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output.write(
                reinterpret_cast<const char*>(&record), static_cast<std::streamsize>(sizeof(record)));
            output.flush();
            if (!output) return false;
        }
        if (MoveFileExW(
                temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
            std::filesystem::remove(temporary, error);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

struct RemoteMappingLayout final {
    std::size_t page_size{};
    std::size_t image_size{};
    std::size_t header_span{};
};

std::optional<RemoteMappingLayout> BuildMappingLayout(
    const IMAGE_NT_HEADERS64& headers) noexcept {
    const std::size_t page = PageSize();
    const std::size_t image_size = AlignUp(headers.OptionalHeader.SizeOfImage, page);
    if (page == 0 || image_size < headers.OptionalHeader.SizeOfImage || image_size == 0) {
        return std::nullopt;
    }
    std::size_t header_span = headers.OptionalHeader.SizeOfHeaders;
    const auto* sections = IMAGE_FIRST_SECTION(&headers);
    for (WORD index = 0; index < headers.FileHeader.NumberOfSections; ++index) {
        if (header_span > sections[index].VirtualAddress) {
            header_span = sections[index].VirtualAddress;
        }
    }
    if (header_span > image_size) header_span = image_size;
    return RemoteMappingLayout{page, image_size, header_span};
}

class ScopedCaptureThreadPriority final {
public:
    ScopedCaptureThreadPriority() noexcept
        : previous_(GetThreadPriority(GetCurrentThread())),
          applied_(SetThreadPriority(
              GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != FALSE) {}

    ~ScopedCaptureThreadPriority() {
        if (applied_ && previous_ != THREAD_PRIORITY_ERROR_RETURN) {
            static_cast<void>(SetThreadPriority(GetCurrentThread(), previous_));
        }
    }

private:
    int previous_{THREAD_PRIORITY_ERROR_RETURN};
    bool applied_{};
};

struct FastTargetCaptureResult final {
    Handle process;
    std::filesystem::path path;
    DWORD process_id{};
    DWORD error{ERROR_NOT_READY};
};

bool QueryMatchingProcessIds(
    std::wstring_view requested_name,
    std::vector<std::byte>& buffer,
    std::vector<DWORD>& process_ids,
    DWORD& error) {
    using NtQuerySystemInformationFn = NTSTATUS(NTAPI*)(
        SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<NtQuerySystemInformationFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return false;
    }

    constexpr NTSTATUS kStatusInfoLengthMismatch =
        static_cast<NTSTATUS>(0xC0000004UL);
    ULONG returned{};
    NTSTATUS status{};
    for (;;) {
        status = query(
            SystemProcessInformation, buffer.data(),
            static_cast<ULONG>(buffer.size()), &returned);
        if (status != kStatusInfoLengthMismatch) break;
        const std::size_t next_size = returned > buffer.size()
            ? static_cast<std::size_t>(returned) + 64 * 1024
            : buffer.size() * 2;
        if (next_size > 32 * 1024 * 1024) {
            error = ERROR_NOT_ENOUGH_MEMORY;
            return false;
        }
        buffer.resize(next_size);
    }
    if (status < 0) {
        error = NtStatusToWin32(status);
        return false;
    }

    process_ids.clear();
    const std::size_t available = returned == 0
        ? buffer.size() : static_cast<std::size_t>(returned);
    std::size_t offset{};
    while (offset + sizeof(SYSTEM_PROCESS_INFORMATION) <= available) {
        const auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(
            buffer.data() + offset);
        const std::size_t name_length =
            static_cast<std::size_t>(process->ImageName.Length) / sizeof(wchar_t);
        if (process->ImageName.Buffer != nullptr &&
            name_length == requested_name.size() &&
            _wcsnicmp(
                process->ImageName.Buffer, requested_name.data(), name_length) == 0) {
            const auto process_id = static_cast<DWORD>(
                reinterpret_cast<std::uintptr_t>(process->UniqueProcessId));
            if (process_id != 0) process_ids.push_back(process_id);
        }
        if (process->NextEntryOffset == 0) break;
        if (process->NextEntryOffset < sizeof(*process) ||
            process->NextEntryOffset > available - offset) {
            error = ERROR_BAD_LENGTH;
            return false;
        }
        offset += process->NextEntryOffset;
    }
    error = ERROR_SUCCESS;
    return true;
}

bool QueryGrantedAccess(HANDLE handle, ACCESS_MASK& access, DWORD& error) noexcept {
    using NtQueryObjectFn = NTSTATUS(NTAPI*)(
        HANDLE, OBJECT_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<NtQueryObjectFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return false;
    }

    PUBLIC_OBJECT_BASIC_INFORMATION basic{};
    const NTSTATUS status = query(
        handle, ObjectBasicInformation, &basic, sizeof(basic), nullptr);
    if (status < 0) {
        error = NtStatusToWin32(status);
        return false;
    }
    access = basic.GrantedAccess;
    error = ERROR_SUCCESS;
    return true;
}

FastTargetCaptureResult CaptureTargetByFastPolling(
    std::wstring_view requested_target,
    const std::set<DWORD>& existing_targets,
    std::chrono::steady_clock::time_point deadline,
    std::stop_token stop) {
    FastTargetCaptureResult result;
    result.error = ERROR_TIMEOUT;
    ScopedCaptureThreadPriority priority;
    std::vector<std::byte> buffer(1024 * 1024);
    std::vector<DWORD> process_ids;
    process_ids.reserve(4);
    std::set<DWORD> rejected;

    while (!stop.stop_requested() &&
        std::chrono::steady_clock::now() < deadline) {
        DWORD query_error{};
        if (!QueryMatchingProcessIds(
                requested_target, buffer, process_ids, query_error)) {
            result.error = query_error;
            return result;
        }

        for (const DWORD process_id : process_ids) {
            if (existing_targets.contains(process_id) || rejected.contains(process_id)) {
                continue;
            }

            DWORD open_error{};
            Handle candidate = OpenProcessWithAccess(
                process_id, kAttachProcessAccess, open_error);
            if (!candidate) {
                result.process_id = process_id;
                result.error = open_error;
                return result;
            }

            ACCESS_MASK granted_access{};
            DWORD access_error{};
            if (!QueryGrantedAccess(candidate.Get(), granted_access, access_error) ||
                (granted_access & kAttachProcessAccess) != kAttachProcessAccess) {
                result.process_id = process_id;
                result.error = access_error == ERROR_SUCCESS
                    ? ERROR_ACCESS_DENIED : access_error;
                return result;
            }

            DWORD inspection_error{};
            const auto path = ProcessPath(candidate.Get(), inspection_error);
            if (inspection_error != ERROR_SUCCESS ||
                Fold(path.filename().wstring()) != requested_target) {
                rejected.insert(process_id);
                continue;
            }

            result.process = std::move(candidate);
            result.path = path;
            result.process_id = process_id;
            result.error = ERROR_SUCCESS;
            return result;
        }
        static_cast<void>(SwitchToThread());
    }
    if (stop.stop_requested()) result.error = ERROR_CANCELLED;
    return result;
}

RemoteModuleMap SnapshotModules(HANDLE process, DWORD& error) {
    RemoteModuleMap result;
    using NtQueryInformationProcessFn = NTSTATUS(NTAPI*)(
        HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (query == nullptr) {
        error = ERROR_PROC_NOT_FOUND;
        return result;
    }

    PROCESS_BASIC_INFORMATION basic{};
    const NTSTATUS query_status = query(
        process, ProcessBasicInformation, &basic, sizeof(basic), nullptr);
    if (query_status < 0) {
        using RtlNtStatusToDosErrorFn = ULONG(WINAPI*)(NTSTATUS);
        const auto convert = reinterpret_cast<RtlNtStatusToDosErrorFn>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
        error = convert != nullptr ? convert(query_status) : ERROR_GEN_FAILURE;
        return result;
    }

    auto read = [process](const void* remote, void* local, std::size_t size) {
        SIZE_T bytes_read{};
        return remote != nullptr &&
            ReadProcessMemory(process, remote, local, size, &bytes_read) != FALSE &&
            bytes_read == size;
    };
    PEB peb{};
    if (!read(basic.PebBaseAddress, &peb, sizeof(peb))) {
        error = GetLastError();
        return result;
    }
    if (peb.Ldr == nullptr) {
        error = ERROR_NOT_READY;
        return result;
    }

    PEB_LDR_DATA loader{};
    if (!read(peb.Ldr, &loader, sizeof(loader))) {
        error = GetLastError();
        return result;
    }
    const auto list_head = reinterpret_cast<std::uintptr_t>(peb.Ldr) +
        offsetof(PEB_LDR_DATA, InMemoryOrderModuleList);
    auto link = reinterpret_cast<std::uintptr_t>(
        loader.InMemoryOrderModuleList.Flink);
    std::set<std::uintptr_t> visited;
    constexpr std::size_t kMaximumLoaderModules = 1024;
    while (link != list_head) {
        if (link == 0 || visited.size() >= kMaximumLoaderModules ||
            !visited.insert(link).second ||
            link < offsetof(LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks)) {
            error = ERROR_BAD_LENGTH;
            return {};
        }

        LDR_DATA_TABLE_ENTRY entry{};
        const auto entry_address = link -
            offsetof(LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        if (!read(
                reinterpret_cast<const void*>(entry_address),
                &entry, sizeof(entry))) {
            error = GetLastError();
            return {};
        }
        if (entry.DllBase != nullptr && entry.FullDllName.Buffer != nullptr &&
            entry.FullDllName.Length != 0 &&
            entry.FullDllName.Length % sizeof(wchar_t) == 0 &&
            entry.FullDllName.Length <= 32766 * sizeof(wchar_t)) {
            std::wstring path(
                entry.FullDllName.Length / sizeof(wchar_t), L'\0');
            if (!read(
                    entry.FullDllName.Buffer, path.data(),
                    entry.FullDllName.Length)) {
                error = GetLastError();
                return {};
            }
            const std::filesystem::path module_path(path);
            result.emplace(
                Fold(module_path.filename().wstring()),
                RemoteModule{
                    reinterpret_cast<std::uintptr_t>(entry.DllBase),
                    module_path});
        }
        link = reinterpret_cast<std::uintptr_t>(entry.InMemoryOrderLinks.Flink);
    }
    if (result.empty()) {
        error = ERROR_NOT_READY;
        return result;
    }
    error = ERROR_SUCCESS;
    return result;
}

template <typename T>
T* Rva(std::vector<std::byte>& image, std::uint32_t rva, std::size_t count = 1) noexcept {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) return nullptr;
    const std::size_t bytes = count * sizeof(T);
    if (rva > image.size() || bytes > image.size() - rva) return nullptr;
    return reinterpret_cast<T*>(image.data() + rva);
}

template <typename T>
const T* Rva(const std::vector<std::byte>& image, std::uint32_t rva, std::size_t count = 1) noexcept {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) return nullptr;
    const std::size_t bytes = count * sizeof(T);
    if (rva > image.size() || bytes > image.size() - rva) return nullptr;
    return reinterpret_cast<const T*>(image.data() + rva);
}

IMAGE_NT_HEADERS64* Headers(std::vector<std::byte>& image) noexcept {
    if (image.size() < sizeof(IMAGE_DOS_HEADER)) return nullptr;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        static_cast<std::size_t>(dos->e_lfanew) > image.size() - sizeof(IMAGE_NT_HEADERS64)) {
        return nullptr;
    }
    auto* headers = reinterpret_cast<IMAGE_NT_HEADERS64*>(image.data() + dos->e_lfanew);
    return headers->Signature == IMAGE_NT_SIGNATURE ? headers : nullptr;
}

const IMAGE_NT_HEADERS64* Headers(const std::vector<std::byte>& image) noexcept {
    return Headers(const_cast<std::vector<std::byte>&>(image));
}

std::optional<ParsedImage> ParseImage(
    const std::filesystem::path& path, std::string& failure) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size < sizeof(IMAGE_DOS_HEADER) || size > 1024ULL * 1024ULL * 1024ULL) {
        failure = "core image is unavailable or has an invalid size";
        return std::nullopt;
    }
    std::vector<std::byte> file(static_cast<std::size_t>(size));
    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char*>(file.data()), static_cast<std::streamsize>(file.size()));
    if (!input) {
        failure = "core image could not be read";
        return std::nullopt;
    }
    auto* source_headers = Headers(file);
    if (source_headers == nullptr ||
        source_headers->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (source_headers->FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        source_headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        source_headers->FileHeader.NumberOfSections == 0 ||
        source_headers->FileHeader.NumberOfSections > 96 ||
        source_headers->OptionalHeader.SizeOfImage < source_headers->OptionalHeader.SizeOfHeaders ||
        source_headers->OptionalHeader.SizeOfImage > 1024ULL * 1024ULL * 1024ULL ||
        source_headers->OptionalHeader.SizeOfHeaders > file.size()) {
        failure = "core image is not a supported x64 DLL";
        return std::nullopt;
    }
    const auto* sections = IMAGE_FIRST_SECTION(source_headers);
    const auto section_table_end = reinterpret_cast<const std::byte*>(
        sections + source_headers->FileHeader.NumberOfSections);
    if (section_table_end > file.data() + file.size()) {
        failure = "core image section table is truncated";
        return std::nullopt;
    }

    ParsedImage result;
    result.source_path = std::filesystem::absolute(path);
    result.mapped.resize(source_headers->OptionalHeader.SizeOfImage);
    std::memcpy(
        result.mapped.data(), file.data(), source_headers->OptionalHeader.SizeOfHeaders);
    for (WORD index = 0; index < source_headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const std::size_t virtual_size = (std::max)(
            static_cast<std::size_t>(section.Misc.VirtualSize),
            static_cast<std::size_t>(section.SizeOfRawData));
        if (section.VirtualAddress > result.mapped.size() ||
            virtual_size > result.mapped.size() - section.VirtualAddress ||
            section.PointerToRawData > file.size() ||
            section.SizeOfRawData > file.size() - section.PointerToRawData) {
            failure = "core image section is outside the file or virtual image";
            return std::nullopt;
        }
        if (section.SizeOfRawData != 0) {
            std::memcpy(
                result.mapped.data() + section.VirtualAddress,
                file.data() + section.PointerToRawData,
                section.SizeOfRawData);
        }
    }
    return result;
}

bool RelocateImage(
    std::vector<std::byte>& image, std::uintptr_t remote_base, std::string& failure) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    const std::int64_t delta = static_cast<std::int64_t>(
        remote_base - static_cast<std::uintptr_t>(headers->OptionalHeader.ImageBase));
    if (delta == 0) return true;
    const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (directory.VirtualAddress == 0 || directory.Size < sizeof(IMAGE_BASE_RELOCATION)) {
        failure = "core image cannot be relocated";
        return false;
    }
    std::size_t consumed{};
    while (consumed < directory.Size) {
        auto* block = Rva<IMAGE_BASE_RELOCATION>(
            image, directory.VirtualAddress + static_cast<std::uint32_t>(consumed));
        if (block == nullptr || block->SizeOfBlock < sizeof(*block) ||
            block->SizeOfBlock > directory.Size - consumed) {
            failure = "core relocation directory is invalid";
            return false;
        }
        const std::size_t count =
            (block->SizeOfBlock - sizeof(*block)) / sizeof(WORD);
        auto* entries = reinterpret_cast<WORD*>(block + 1);
        for (std::size_t index = 0; index < count; ++index) {
            const WORD type = entries[index] >> 12;
            const WORD offset = entries[index] & 0x0fff;
            if (type == IMAGE_REL_BASED_ABSOLUTE) continue;
            if (type != IMAGE_REL_BASED_DIR64) {
                failure = "core image uses an unsupported relocation";
                return false;
            }
            auto* address = Rva<std::uint64_t>(image, block->VirtualAddress + offset);
            if (address == nullptr) {
                failure = "core relocation target is outside the image";
                return false;
            }
            *address = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(*address) + delta);
        }
        consumed += block->SizeOfBlock;
    }
    headers->OptionalHeader.ImageBase = remote_base;
    return true;
}

bool IsApiSetModuleName(std::wstring_view name) {
    const std::wstring folded = Fold(std::wstring(name));
    return folded.starts_with(L"api-ms-") || folded.starts_with(L"ext-ms-");
}

LocalModule LoadLocalDependency(
    const std::filesystem::path& image_directory, std::wstring_view name) {
    // ApiSet virtual DLLs (api-ms-*, ext-ms-*) must be loaded by bare name so
    // the Windows loader redirects them via ApiSetSchema to the real host DLL.
    // Passing a full path bypasses ApiSet redirection and can load physical
    // downlevel stub DLLs in System32 that forward back to the caller DLL.
    if (IsApiSetModuleName(name)) {
        return LocalModule(LoadLibraryExW(
            std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    }
    const auto adjacent = image_directory / std::filesystem::path(name);
    std::error_code error;
    HMODULE module{};
    if (std::filesystem::is_regular_file(adjacent, error) && !error) {
        module = LoadLibraryExW(
            adjacent.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    } else {
        std::wstring system_directory(32768, L'\0');
        const UINT length = GetSystemDirectoryW(
            system_directory.data(), static_cast<UINT>(system_directory.size()));
        if (length != 0 && length < system_directory.size()) {
            system_directory.resize(length);
            const auto system_path =
                std::filesystem::path(system_directory) / std::filesystem::path(name);
            if (std::filesystem::is_regular_file(system_path, error) && !error) {
                module = LoadLibraryExW(
                    system_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
        }
        if (module == nullptr) {
            module = LoadLibraryExW(
                std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (module == nullptr) {
            module = LoadLibraryExW(
                std::wstring(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        }
    }
    return LocalModule(module);
}

std::filesystem::path LocalModulePath(HMODULE module) {
    if (module == nullptr) return {};
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        module, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return path;
}

std::wstring PathKey(const std::filesystem::path& path) {
    std::wstring value = path.lexically_normal().wstring();
    constexpr std::wstring_view extended_prefix{L"\\\\?\\"};
    constexpr std::wstring_view extended_unc_prefix{L"\\\\?\\UNC\\"};
    if (value.starts_with(extended_unc_prefix)) {
        value = L"\\\\" + value.substr(extended_unc_prefix.size());
    } else if (value.starts_with(extended_prefix)) {
        value.erase(0, extended_prefix.size());
    }
    return Fold(std::move(value));
}

RemoteModuleMap::const_iterator FindRemoteModule(
    const RemoteModuleMap& modules, const std::filesystem::path& requested) {
    const auto range = modules.equal_range(Fold(requested.filename().wstring()));
    if (range.first == range.second) return modules.end();
    if (!requested.has_parent_path()) return range.first;
    const std::wstring requested_key = PathKey(requested);
    const auto found = std::find_if(range.first, range.second, [&requested_key](const auto& entry) {
        return PathKey(entry.second.path) == requested_key;
    });
    return found == range.second ? modules.end() : found;
}

std::optional<std::pair<HMODULE, std::filesystem::path>> OwningModule(FARPROC procedure) {
    HMODULE owner{};
    if (procedure == nullptr || GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(procedure), &owner) == FALSE) {
        return std::nullopt;
    }
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(owner, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return std::nullopt;
    path.resize(length);
    return std::pair(owner, std::filesystem::path(path));
}

std::optional<std::uintptr_t> RemoteAddressForLocalProcedure(
    FARPROC procedure, const RemoteModuleMap& modules) {
    const auto owner = OwningModule(procedure);
    if (!owner) return std::nullopt;
    const auto found = FindRemoteModule(modules, owner->second);
    if (found == modules.end()) return std::nullopt;
    return found->second.base +
        (reinterpret_cast<std::uintptr_t>(procedure) -
         reinterpret_cast<std::uintptr_t>(owner->first));
}

template <typename T>
const T* LoadedImageRva(
    const std::byte* base, std::size_t image_size, DWORD rva, std::size_t count = 1) noexcept {
    if (base == nullptr || rva == 0 || count == 0 ||
        count > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) {
        return nullptr;
    }
    const std::size_t bytes = count * sizeof(T);
    if (static_cast<std::size_t>(rva) > image_size ||
        bytes > image_size - static_cast<std::size_t>(rva)) {
        return nullptr;
    }
    return reinterpret_cast<const T*>(base + rva);
}

// Reads the DLL's own PE export table rather than calling GetProcAddress so that
// Windows AppCompat shims attached to the launcher process (e.g. apphelp.dll
// InsHook_*/MbHook_* wrappers) are never copied into the target process where
// the shim engine is uninitialized.
FARPROC ResolveLocalExportDirect(
    HMODULE module, const char* symbol_name, std::optional<WORD> symbol_ordinal,
    const std::filesystem::path& image_directory,
    std::vector<LocalModule>& retained_modules, std::size_t depth = 0) {
    constexpr std::size_t kMaxForwardDepth = 16;
    if (module == nullptr || depth >= kMaxForwardDepth) return nullptr;

    const auto* base = reinterpret_cast<const std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < sizeof(IMAGE_DOS_HEADER) ||
        dos->e_lfanew > 0x100000) {
        return nullptr;
    }
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    const std::size_t image_size = headers->OptionalHeader.SizeOfImage;
    const auto& data = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (data.VirtualAddress == 0 || data.Size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
        static_cast<std::size_t>(data.VirtualAddress) > image_size ||
        data.Size > image_size - data.VirtualAddress) {
        return nullptr;
    }
    const auto* exports = LoadedImageRva<IMAGE_EXPORT_DIRECTORY>(
        base, image_size, data.VirtualAddress);
    if (exports == nullptr || exports->NumberOfFunctions == 0) return nullptr;
    const auto* functions = LoadedImageRva<DWORD>(
        base, image_size, exports->AddressOfFunctions, exports->NumberOfFunctions);
    if (functions == nullptr) return nullptr;

    DWORD rva{};
    if (symbol_ordinal.has_value()) {
        if (*symbol_ordinal < exports->Base) return nullptr;
        const DWORD index = *symbol_ordinal - exports->Base;
        if (index >= exports->NumberOfFunctions) return nullptr;
        rva = functions[index];
    } else {
        if (symbol_name == nullptr || *symbol_name == '\0' || exports->NumberOfNames == 0) {
            return nullptr;
        }
        const auto* names = LoadedImageRva<DWORD>(
            base, image_size, exports->AddressOfNames, exports->NumberOfNames);
        const auto* ordinals = LoadedImageRva<WORD>(
            base, image_size, exports->AddressOfNameOrdinals, exports->NumberOfNames);
        if (names == nullptr || ordinals == nullptr) return nullptr;
        bool found{};
        for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
            const char* candidate = LoadedImageRva<char>(base, image_size, names[index]);
            if (candidate == nullptr ||
                std::memchr(candidate, '\0', image_size - names[index]) == nullptr) {
                return nullptr;
            }
            if (std::strcmp(candidate, symbol_name) == 0) {
                const WORD ordinal_index = ordinals[index];
                if (ordinal_index >= exports->NumberOfFunctions) return nullptr;
                rva = functions[ordinal_index];
                found = true;
                break;
            }
        }
        if (!found) return nullptr;
    }
    if (rva == 0 || static_cast<std::size_t>(rva) >= image_size) return nullptr;

    const bool forwarded =
        rva >= data.VirtualAddress && rva < data.VirtualAddress + data.Size;
    if (!forwarded) {
        return reinterpret_cast<FARPROC>(const_cast<std::byte*>(base + rva));
    }

    const char* forwarder_ptr = LoadedImageRva<char>(base, image_size, rva);
    const std::size_t forwarder_limit = data.VirtualAddress + data.Size - rva;
    if (forwarder_ptr == nullptr ||
        std::memchr(forwarder_ptr, '\0', forwarder_limit) == nullptr) {
        return nullptr;
    }
    const std::string_view forwarder(forwarder_ptr);
    const std::size_t dot = forwarder.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= forwarder.size()) {
        return nullptr;
    }
    std::string dll_name(forwarder.substr(0, dot));
    if (dll_name.find('.') == std::string::npos) dll_name += ".dll";
    const std::wstring wide_dll(dll_name.begin(), dll_name.end());
    LocalModule target = LoadLocalDependency(image_directory, wide_dll);
    if (target.Get() == nullptr || target.Get() == module) return nullptr;
    HMODULE target_handle = target.Get();
    retained_modules.push_back(std::move(target));

    const std::string_view target_symbol = forwarder.substr(dot + 1);
    if (!target_symbol.empty() && target_symbol.front() == '#') {
        if (target_symbol.size() == 1) return nullptr;
        std::uint32_t parsed{};
        for (std::size_t i = 1; i < target_symbol.size(); ++i) {
            if (target_symbol[i] < '0' || target_symbol[i] > '9') return nullptr;
            parsed = parsed * 10U + static_cast<std::uint32_t>(target_symbol[i] - '0');
            if (parsed > 0xffffU) return nullptr;
        }
        return ResolveLocalExportDirect(
            target_handle, nullptr, static_cast<WORD>(parsed),
            image_directory, retained_modules, depth + 1);
    }
    const std::string target_name(target_symbol);
    return ResolveLocalExportDirect(
        target_handle, target_name.c_str(), std::nullopt,
        image_directory, retained_modules, depth + 1);
}

bool RemoteLoadLibrary(
    HANDLE process, const std::filesystem::path& path,
    RemoteModuleMap& modules, std::string& failure, DWORD& loader_result,
    DWORD& win32_error, bool compatibility_mode) {
    std::vector<LocalModule> retained;
    const FARPROC local_load_library = ResolveLocalExportDirect(
        GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW", std::nullopt, {}, retained);
    const auto remote_load_library =
        RemoteAddressForLocalProcedure(local_load_library, modules);
    if (!remote_load_library) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "remote LoadLibraryW address could not be resolved";
        return false;
    }
    const std::wstring value = path.wstring();
    const std::size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    RemoteAllocation argument(
        process, VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
        bytes);
    if (argument.address == nullptr || WriteProcessMemory(
            process, argument.address, value.c_str(), bytes, nullptr) == FALSE) {
        win32_error = GetLastError();
        failure = "remote dependency path could not be written";
        return false;
    }
    Handle thread;
    if (compatibility_mode) {
        thread.Reset(CreateRemoteThread(
            process, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(*remote_load_library),
            argument.address, 0, nullptr));
    } else {
        thread.Reset(CreateRemoteThreadHidden(
            process, reinterpret_cast<void*>(*remote_load_library), argument.address));
    }
    if (!thread) {
        win32_error = GetLastError();
        failure = "remote dependency loader thread could not be created";
        return false;
    }
    const DWORD wait = WaitForSingleObject(thread.Get(), 15000);
    if (wait != WAIT_OBJECT_0) {
        argument.retained = true;
        win32_error = wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
        failure = "remote dependency loader did not complete";
        return false;
    }
    // The thread's exit code is LoadLibraryW's result in the target: zero means the target's
    // loader refused the module, which is a different fault from "loaded but not enumerable".
    // GetExitCodeThread only carries a DWORD, so a non-zero value identifies "accepted" without
    // reproducing the 64-bit HMODULE; the module snapshot below stays authoritative.
    static_cast<void>(GetExitCodeThread(thread.Get(), &loader_result));
    DWORD snapshot_error{};
    modules = SnapshotModules(process, snapshot_error);
    if (snapshot_error != ERROR_SUCCESS) {
        win32_error = snapshot_error;
        failure = "remote modules could not be refreshed";
        return false;
    }
    return true;
}

bool EnsureRemoteModule(
    HANDLE process, const std::filesystem::path& requested,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    bool compatibility_mode) {
    const std::wstring name = Fold(requested.filename().wstring());
    if (FindRemoteModule(modules, requested) != modules.end()) return true;
    DWORD loader_result{};
    if (!RemoteLoadLibrary(
            process, requested, modules, failure, loader_result, win32_error,
            compatibility_mode)) {
        return false;
    }
    if (FindRemoteModule(modules, requested) != modules.end()) return true;
    const bool api_set = name.starts_with(L"api-ms-") || name.starts_with(L"ext-ms-");
    if (api_set) return true;
    char result_text[32]{};
    std::snprintf(result_text, sizeof(result_text), "0x%lx",
        static_cast<unsigned long>(loader_result));
    win32_error = ERROR_MOD_NOT_FOUND;
    failure = "remote dependency was not visible after loading: " +
        WideUtf8(name) + " (remote loader thread exit code " + result_text + ")";
    return false;
}

bool ResolveOneImport(
    HANDLE process, HMODULE local_module, std::string_view module_name,
    const std::filesystem::path& image_directory,
    const IMAGE_THUNK_DATA64& source, IMAGE_THUNK_DATA64& destination,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    const std::vector<std::byte>& image, ImportOverride* import_override,
    bool compatibility_mode) {
    std::vector<LocalModule> retained_forwarders;
    std::string symbol_label;
    FARPROC procedure{};
    if (IMAGE_SNAP_BY_ORDINAL64(source.u1.Ordinal)) {
        const auto ordinal = static_cast<WORD>(IMAGE_ORDINAL64(source.u1.Ordinal));
        symbol_label = "#" + std::to_string(ordinal);
        procedure = ResolveLocalExportDirect(
            local_module, nullptr, ordinal,
            image_directory, retained_forwarders);
    } else {
        const auto* import = Rva<IMAGE_IMPORT_BY_NAME>(
            image, static_cast<std::uint32_t>(source.u1.AddressOfData));
        if (import == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import name is outside the core image";
            return false;
        }
        const std::size_t name_offset = static_cast<std::size_t>(
            reinterpret_cast<const std::byte*>(import->Name) - image.data());
        if (name_offset >= image.size() ||
            std::memchr(import->Name, '\0', image.size() - name_offset) == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import name is not terminated";
            return false;
        }
        if (import_override != nullptr && import_override->name == import->Name) {
            destination.u1.Function = import_override->address;
            import_override->applied = true;
            return true;
        }
        symbol_label = reinterpret_cast<const char*>(import->Name);
        procedure = ResolveLocalExportDirect(
            local_module, reinterpret_cast<const char*>(import->Name), std::nullopt,
            image_directory, retained_forwarders);
    }
    const auto owner = OwningModule(procedure);
    if (!owner) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "imported procedure could not be resolved: " +
            std::string(module_name) + "!" + symbol_label;
        return false;
    }
    if (!EnsureRemoteModule(
            process, owner->second, modules, failure, win32_error, compatibility_mode)) {
        return false;
    }
    const auto remote = RemoteAddressForLocalProcedure(procedure, modules);
    if (!remote) {
        win32_error = ERROR_PROC_NOT_FOUND;
        failure = "remote imported procedure address could not be resolved: " +
            std::string(module_name) + "!" + symbol_label;
        return false;
    }
    destination.u1.Function = *remote;
    return true;
}

bool ResolveThunkTable(
    HANDLE process, std::vector<std::byte>& image, HMODULE local_module,
    std::string_view module_name, const std::filesystem::path& image_directory,
    DWORD source_rva, DWORD destination_rva,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    ImportOverride* import_override, bool compatibility_mode) {
    const std::size_t maximum = image.size() / sizeof(IMAGE_THUNK_DATA64);
    for (std::size_t index = 0; index < maximum; ++index) {
        auto* source = Rva<IMAGE_THUNK_DATA64>(
            image, source_rva + static_cast<DWORD>(index * sizeof(IMAGE_THUNK_DATA64)));
        auto* destination = Rva<IMAGE_THUNK_DATA64>(
            image, destination_rva + static_cast<DWORD>(index * sizeof(IMAGE_THUNK_DATA64)));
        if (source == nullptr || destination == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import thunk table is outside the core image";
            return false;
        }
        if (source->u1.AddressOfData == 0) return true;
        const IMAGE_THUNK_DATA64 source_value = *source;
        if (!ResolveOneImport(
                process, local_module, module_name, image_directory, source_value, *destination,
                modules, failure, win32_error, image, import_override, compatibility_mode)) {
            return false;
        }
    }
    win32_error = ERROR_BAD_EXE_FORMAT;
    failure = "import thunk table is not terminated";
    return false;
}

void PreloadTargetAdjacentModule(
    HANDLE process,
    const std::filesystem::path& target_directory,
    const std::filesystem::path& image_directory,
    const std::wstring& wide_name,
    RemoteModuleMap& modules,
    bool compatibility_mode) noexcept {
    if (target_directory.empty() || IsApiSetModuleName(wide_name)) return;
    std::error_code error;
    const auto image_adjacent = image_directory / wide_name;
    if (std::filesystem::is_regular_file(image_adjacent, error) && !error) return;
    error.clear();
    const auto target_adjacent = target_directory / wide_name;
    if (!std::filesystem::is_regular_file(target_adjacent, error) || error) return;
    if (modules.find(Fold(wide_name)) != modules.end()) return;
    // Load the game-adjacent proxy/override DLL (e.g. winhttp.dll, dxgi.dll) into
    // the target process before resolving the same bare module name from System32.
    // Otherwise RemoteLoadLibrary(System32\...) registers System32\<dll> under
    // that bare name first in the PEB and stops the game from loading its proxy.
    DWORD loader_result{};
    DWORD win32_error{};
    std::string failure;
    static_cast<void>(RemoteLoadLibrary(
        process, std::filesystem::absolute(target_adjacent), modules,
        failure, loader_result, win32_error, compatibility_mode));
}

bool ResolveImports(
    HANDLE process, ParsedImage& parsed,
    RemoteModuleMap& modules, std::string& failure, DWORD& win32_error,
    ImportOverride* import_override = nullptr, bool compatibility_mode = false,
    const std::filesystem::path& target_directory = {}) {
    win32_error = ERROR_SUCCESS;
    auto* headers = Headers(parsed.mapped);
    if (headers == nullptr) {
        win32_error = ERROR_BAD_EXE_FORMAT;
        return false;
    }
    const auto image_directory = parsed.source_path.parent_path();
    const auto& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress != 0) {
        const std::size_t maximum = directory.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
        bool terminated{};
        for (std::size_t index = 0; index < maximum; ++index) {
            auto* descriptor = Rva<IMAGE_IMPORT_DESCRIPTOR>(
                parsed.mapped,
                directory.VirtualAddress + static_cast<DWORD>(
                    index * sizeof(IMAGE_IMPORT_DESCRIPTOR)));
            if (descriptor == nullptr) {
                win32_error = ERROR_BAD_EXE_FORMAT;
                failure = "import directory is outside the core image";
                return false;
            }
            if (descriptor->Name == 0) {
                terminated = true;
                break;
            }
            const char* name = Rva<char>(parsed.mapped, descriptor->Name);
            if (name == nullptr || std::memchr(
                    name, '\0', parsed.mapped.size() - descriptor->Name) == nullptr) {
                win32_error = ERROR_BAD_EXE_FORMAT;
                failure = "import module name is invalid";
                return false;
            }
            const std::wstring wide_name(name, name + std::strlen(name));
            const auto adjacent = image_directory / wide_name;
            std::error_code error;
            LocalModule local = LoadLocalDependency(image_directory, wide_name);
            if (local.Get() == nullptr) {
                const DWORD load_error = GetLastError();
                win32_error = load_error != ERROR_SUCCESS ? load_error : ERROR_MOD_NOT_FOUND;
                failure = "local dependency could not be loaded for import resolution: " +
                    std::string(name);
                return false;
            }
            const auto remote_request =
                !IsApiSetModuleName(wide_name) &&
                std::filesystem::is_regular_file(adjacent, error) && !error
                ? std::filesystem::absolute(adjacent) : LocalModulePath(local.Get());
            if (remote_request.empty()) {
                win32_error = ERROR_MOD_NOT_FOUND;
                failure = "local dependency path could not be resolved: " + std::string(name);
                return false;
            }
            PreloadTargetAdjacentModule(
                process, target_directory, image_directory, wide_name, modules, compatibility_mode);
            if (!EnsureRemoteModule(
                    process, remote_request, modules, failure, win32_error, compatibility_mode)) {
                return false;
            }
            const DWORD source = descriptor->OriginalFirstThunk != 0
                ? descriptor->OriginalFirstThunk : descriptor->FirstThunk;
            if (!ResolveThunkTable(
                    process, parsed.mapped, local.Get(), name, image_directory,
                    source, descriptor->FirstThunk, modules, failure, win32_error,
                    import_override, compatibility_mode)) {
                return false;
            }
        }
        if (!terminated) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "import directory is not terminated";
            return false;
        }
    }

    const auto& delay =
        headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delay.VirtualAddress == 0) return true;
    const std::size_t maximum = delay.Size / sizeof(DelayImportDescriptor);
    bool terminated{};
    for (std::size_t index = 0; index < maximum; ++index) {
        auto* descriptor = Rva<DelayImportDescriptor>(
            parsed.mapped,
            delay.VirtualAddress + static_cast<DWORD>(
                index * sizeof(DelayImportDescriptor)));
        if (descriptor == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "delay import directory is outside the core image";
            return false;
        }
        if (descriptor->name == 0) {
            terminated = true;
            break;
        }
        if ((descriptor->attributes & 1U) == 0) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "VA-based delay imports are not supported for x64 images";
            return false;
        }
        const char* name = Rva<char>(parsed.mapped, descriptor->name);
        if (name == nullptr || std::memchr(
                name, '\0', parsed.mapped.size() - descriptor->name) == nullptr) {
            win32_error = ERROR_BAD_EXE_FORMAT;
            failure = "delay import module name is invalid";
            return false;
        }
        const std::wstring wide_name(name, name + std::strlen(name));
        const auto adjacent = image_directory / wide_name;
        std::error_code error;
        LocalModule local = LoadLocalDependency(image_directory, wide_name);
        if (local.Get() == nullptr) {
            const DWORD load_error = GetLastError();
            win32_error = load_error != ERROR_SUCCESS ? load_error : ERROR_MOD_NOT_FOUND;
            failure = "delay import dependency could not be loaded: " + std::string(name);
            return false;
        }
        const auto remote_request =
            !IsApiSetModuleName(wide_name) &&
            std::filesystem::is_regular_file(adjacent, error) && !error
            ? std::filesystem::absolute(adjacent) : LocalModulePath(local.Get());
        if (remote_request.empty()) {
            win32_error = ERROR_MOD_NOT_FOUND;
            failure = "delay import dependency path could not be resolved: " + std::string(name);
            return false;
        }
        PreloadTargetAdjacentModule(
            process, target_directory, image_directory, wide_name, modules, compatibility_mode);
        if (!EnsureRemoteModule(
                process, remote_request, modules, failure, win32_error, compatibility_mode) ||
            !ResolveThunkTable(
                process, parsed.mapped, local.Get(), name, image_directory,
                descriptor->import_name_table, descriptor->import_address_table,
                modules, failure, win32_error, import_override, compatibility_mode)) {
            if (win32_error == ERROR_SUCCESS) win32_error = ERROR_MOD_NOT_FOUND;
            if (failure.empty()) failure = "delay import dependency could not be resolved";
            return false;
        }
    }
    if (!terminated) {
        win32_error = ERROR_BAD_EXE_FORMAT;
        failure = "delay import directory is not terminated";
        return false;
    }
    return true;
}

std::optional<DWORD> ExportRva(
    const std::vector<std::byte>& image, std::string_view requested) {
    const auto* headers = Headers(image);
    if (headers == nullptr) return std::nullopt;
    const auto& data = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto* exports = Rva<IMAGE_EXPORT_DIRECTORY>(image, data.VirtualAddress);
    if (data.VirtualAddress == 0 || exports == nullptr) return std::nullopt;
    const auto* names = Rva<DWORD>(image, exports->AddressOfNames, exports->NumberOfNames);
    const auto* ordinals = Rva<WORD>(image, exports->AddressOfNameOrdinals, exports->NumberOfNames);
    const auto* functions = Rva<DWORD>(image, exports->AddressOfFunctions, exports->NumberOfFunctions);
    if (names == nullptr || ordinals == nullptr || functions == nullptr) return std::nullopt;
    for (DWORD index = 0; index < exports->NumberOfNames; ++index) {
        const char* name = Rva<char>(image, names[index]);
        if (name == nullptr || std::memchr(name, '\0', image.size() - names[index]) == nullptr) {
            return std::nullopt;
        }
        if (requested == name) {
            const WORD ordinal = ordinals[index];
            if (ordinal >= exports->NumberOfFunctions) return std::nullopt;
            const DWORD result = functions[ordinal];
            if (result >= data.VirtualAddress && result < data.VirtualAddress + data.Size) {
                return std::nullopt;
            }
            return result;
        }
    }
    return std::nullopt;
}

DWORD SectionProtection(DWORD characteristics) noexcept {
    const bool execute = (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool read = (characteristics & IMAGE_SCN_MEM_READ) != 0;
    const bool write = (characteristics & IMAGE_SCN_MEM_WRITE) != 0;
    if (execute) {
        if (write) return PAGE_EXECUTE_READWRITE;
        return read ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (write) return PAGE_READWRITE;
    return read ? PAGE_READONLY : PAGE_NOACCESS;
}


bool ProtectImage(HANDLE process, void* remote, std::vector<std::byte>& image) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    DWORD previous{};
    if (VirtualProtectEx(
            process, remote, image.size(), PAGE_NOACCESS, &previous) == FALSE) {
        return false;
    }
    if (VirtualProtectEx(
            process, remote, headers->OptionalHeader.SizeOfHeaders,
            PAGE_READONLY, &previous) == FALSE) {
        return false;
    }
    const auto* sections = IMAGE_FIRST_SECTION(headers);
    for (WORD index = 0; index < headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const SIZE_T size = (std::max)(section.Misc.VirtualSize, section.SizeOfRawData);
        if (size == 0) continue;
        if (VirtualProtectEx(
                process,
                static_cast<std::byte*>(remote) + section.VirtualAddress,
                size, SectionProtection(section.Characteristics), &previous) == FALSE) {
            return false;
        }
    }
    return FlushInstructionCache(process, remote, image.size()) != FALSE;
}

[[maybe_unused]] RemoteAllocation WriteRemoteWideString(HANDLE process, const std::filesystem::path& path) {
    const std::wstring value = path.wstring();
    const std::size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    RemoteAllocation result(
        process, VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE),
        bytes);
    if (result.address == nullptr || WriteProcessMemory(
            process, result.address, value.c_str(), bytes, nullptr) == FALSE) {
        result = {};
    }
    return result;
}

bool ProtectMappedImage(
    RemoteChunk& chunk, const RemoteMappingLayout& layout,
    std::vector<std::byte>& image) {
    auto* headers = Headers(image);
    if (headers == nullptr) return false;
    const std::size_t header_pages = (std::min)(
        AlignUp(layout.header_span, layout.page_size), layout.image_size);
    if (header_pages != 0 && !chunk.Protect(0, header_pages, PAGE_READONLY)) return false;
    const auto* sections = IMAGE_FIRST_SECTION(headers);
    for (WORD index = 0; index < headers->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        const std::size_t size = (std::max)(
            static_cast<std::size_t>(section.Misc.VirtualSize),
            static_cast<std::size_t>(section.SizeOfRawData));
        if (size == 0) continue;
        if (!chunk.Protect(
                section.VirtualAddress, size, SectionProtection(section.Characteristics))) {
            return false;
        }
    }
    return FlushInstructionCache(chunk.Process(), chunk.Remote(), layout.image_size) != FALSE;
}

bool ScrubMappedImage(
    const RemoteChunk& chunk, const RemoteMappingLayout& layout,
    const std::vector<std::byte>& image) {
    auto* const local = static_cast<std::byte*>(chunk.Local());
    if (local == nullptr) return false;
    const auto* headers = Headers(image);
    if (headers == nullptr) return false;

    const auto& exports = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    std::uint32_t export_rva{};
    std::uint32_t export_size{};
    if (exports.VirtualAddress != 0 && exports.Size != 0 &&
        exports.VirtualAddress < layout.image_size) {
        export_rva = exports.VirtualAddress;
        export_size = static_cast<std::uint32_t>(
            (std::min)(static_cast<std::size_t>(exports.Size),
                       layout.image_size - exports.VirtualAddress));
    }

    const std::size_t header_bytes = (std::min)(layout.header_span, layout.image_size);
    if (header_bytes != 0) std::memset(local, 0, header_bytes);
    if (export_size != 0) std::memset(local + export_rva, 0, export_size);
    return true;
}


bool ReadRemote(HANDLE process, std::uintptr_t address, void* output, std::size_t size) {
    SIZE_T read{};
    return ReadProcessMemory(
        process, reinterpret_cast<const void*>(address), output, size, &read) != FALSE &&
        read == size;
}

bool RemoteImageExportsCabbirdStart(
    HANDLE process, std::uintptr_t base, std::size_t region_size) {
    IMAGE_DOS_HEADER dos{};
    if (region_size < sizeof(IMAGE_DOS_HEADER) ||
        !ReadRemote(process, base, &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
        region_size < sizeof(IMAGE_NT_HEADERS64) ||
        static_cast<std::size_t>(dos.e_lfanew) > region_size - sizeof(IMAGE_NT_HEADERS64)) {
        return false;
    }
    IMAGE_NT_HEADERS64 headers{};
    if (!ReadRemote(process, base + dos.e_lfanew, &headers, sizeof(headers)) ||
        headers.Signature != IMAGE_NT_SIGNATURE ||
        headers.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        (headers.FileHeader.Characteristics & IMAGE_FILE_DLL) == 0 ||
        headers.OptionalHeader.SizeOfImage < headers.OptionalHeader.SizeOfHeaders) {
        return false;
    }
    const auto& data = headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (data.VirtualAddress == 0 || data.Size < sizeof(IMAGE_EXPORT_DIRECTORY) ||
        data.VirtualAddress > headers.OptionalHeader.SizeOfImage - sizeof(IMAGE_EXPORT_DIRECTORY)) {
        return false;
    }
    IMAGE_EXPORT_DIRECTORY exports{};
    if (!ReadRemote(process, base + data.VirtualAddress, &exports, sizeof(exports)) ||
        exports.NumberOfNames == 0 || exports.NumberOfNames > 65536) {
        return false;
    }
    std::vector<DWORD> names(exports.NumberOfNames);
    if (!ReadRemote(
            process, base + exports.AddressOfNames, names.data(),
            names.size() * sizeof(DWORD))) {
        return false;
    }
    for (DWORD rva : names) {
        std::array<char, 64> name{};
        SIZE_T read{};
        if (ReadProcessMemory(
                process, reinterpret_cast<const void*>(base + rva), name.data(),
                name.size() - 1, &read) != FALSE && read != 0 &&
            std::string_view(name.data()) == CABBIRD_CORE_START_ENTRY) {
            return true;
        }
    }
    return false;
}

bool HasMappedCore(
    HANDLE process, const std::filesystem::path& state_path) {
    AttachRecord record{};
    std::uint64_t creation_time{};
    if (ReadAttachRecord(state_path, record) &&
        record.version == kAttachRecordVersion &&
        QueryCreationTime(process, creation_time) &&
        record.creation_time == creation_time &&
        record.process_id == GetProcessId(process)) {
        return true;
    }
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    std::uintptr_t address = reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress);
    const auto maximum = reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress);
    std::uintptr_t inspected_allocation{};
    while (address < maximum) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQueryEx(
                process, reinterpret_cast<const void*>(address), &region, sizeof(region)) == 0) {
            break;
        }
        const auto base = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
        const bool fresh_allocation = base != 0 && base != inspected_allocation;
        if (region.State == MEM_COMMIT && fresh_allocation &&
            region.Protect != PAGE_NOACCESS &&
            RemoteImageExportsCabbirdStart(process, base, region.RegionSize)) {
            return true;
        }
        inspected_allocation = base;
        const auto next = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return false;
}

bool IsCurrentProcessElevated() noexcept {
    HANDLE raw_token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token) == FALSE) {
        return false;
    }
    Handle token(raw_token);
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    return GetTokenInformation(
               token.Get(), TokenElevation, &elevation, sizeof(elevation), &size) != FALSE &&
        elevation.TokenIsElevated != 0;
}

class TaskLaunchSession final {
public:
    TaskLaunchSession() = default;
    ~TaskLaunchSession() { Cleanup(); }
    TaskLaunchSession(const TaskLaunchSession&) = delete;
    TaskLaunchSession& operator=(const TaskLaunchSession&) = delete;

    [[nodiscard]] bool Launch(
        const wchar_t* application_name,
        const wchar_t* arguments,
        const wchar_t* working_directory) noexcept {
        Cleanup();
        const DWORD attributes = GetFileAttributesW(application_name);
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return false;
        }

        const HRESULT com_hr = CoInitializeEx(
            nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(com_hr)) {
            com_initialized_ = true;
        } else if (com_hr != RPC_E_CHANGED_MODE) {
            return false;
        }

        if (!LaunchWithCom(application_name, arguments, working_directory)) {
            Cleanup();
            return false;
        }
        return true;
    }

    void Cleanup() noexcept {
        if (root_folder_ && task_name_ != nullptr) {
            static_cast<void>(root_folder_->DeleteTask(task_name_, 0));
        }
        if (task_name_ != nullptr) {
            SysFreeString(task_name_);
            task_name_ = nullptr;
        }
        root_folder_.Reset();
        if (com_initialized_) {
            CoUninitialize();
            com_initialized_ = false;
        }
    }

private:
    [[nodiscard]] bool LaunchWithCom(
        const wchar_t* application_name,
        const wchar_t* arguments,
        const wchar_t* working_directory) noexcept {
        struct ScopedBstr final {
            BSTR value{};
            explicit ScopedBstr(const wchar_t* text) noexcept
                : value(text != nullptr ? SysAllocString(text) : nullptr) {}
            ~ScopedBstr() { if (value != nullptr) SysFreeString(value); }
            ScopedBstr(const ScopedBstr&) = delete;
            ScopedBstr& operator=(const ScopedBstr&) = delete;
        };

        using Microsoft::WRL::ComPtr;
        ComPtr<ITaskService> service;
        if (FAILED(CoCreateInstance(
                CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service))) ||
            !service) {
            return false;
        }

        VARIANT empty{};
        VariantInit(&empty);
        if (FAILED(service->Connect(empty, empty, empty, empty))) return false;

        ComPtr<ITaskFolder> root_folder;
        ScopedBstr root_path(L"\\");
        if (root_path.value == nullptr ||
            FAILED(service->GetFolder(root_path.value, &root_folder)) || !root_folder) {
            return false;
        }

        ComPtr<ITaskDefinition> definition;
        if (FAILED(service->NewTask(0, &definition)) || !definition) return false;

        ComPtr<IPrincipal> principal;
        if (FAILED(definition->get_Principal(&principal)) || !principal ||
            FAILED(principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN)) ||
            FAILED(principal->put_RunLevel(
                IsCurrentProcessElevated() ? TASK_RUNLEVEL_HIGHEST : TASK_RUNLEVEL_LUA))) {
            return false;
        }

        ComPtr<ITaskSettings> settings;
        if (FAILED(definition->get_Settings(&settings)) || !settings) return false;
        static_cast<void>(settings->put_Enabled(VARIANT_TRUE));
        static_cast<void>(settings->put_AllowDemandStart(VARIANT_TRUE));
        static_cast<void>(settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_StopIfGoingOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfIdle(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfNetworkAvailable(VARIANT_FALSE));
        static_cast<void>(settings->put_StartWhenAvailable(VARIANT_FALSE));
        static_cast<void>(settings->put_MultipleInstances(TASK_INSTANCES_PARALLEL));
        static_cast<void>(settings->put_Priority(4));
        ScopedBstr no_limit(L"PT0S");
        if (no_limit.value != nullptr) {
            static_cast<void>(settings->put_ExecutionTimeLimit(no_limit.value));
        }

        ComPtr<IActionCollection> actions;
        ComPtr<IAction> action;
        ComPtr<IExecAction> exec_action;
        if (FAILED(definition->get_Actions(&actions)) || !actions ||
            FAILED(actions->Create(TASK_ACTION_EXEC, &action)) || !action ||
            FAILED(action.As(&exec_action)) || !exec_action) {
            return false;
        }

        ScopedBstr path_bstr(application_name);
        if (path_bstr.value == nullptr || FAILED(exec_action->put_Path(path_bstr.value))) {
            return false;
        }
        if (arguments != nullptr && *arguments != L'\0') {
            ScopedBstr args_bstr(arguments);
            if (args_bstr.value == nullptr ||
                FAILED(exec_action->put_Arguments(args_bstr.value))) {
                return false;
            }
        }
        if (working_directory != nullptr && *working_directory != L'\0') {
            ScopedBstr dir_bstr(working_directory);
            if (dir_bstr.value == nullptr ||
                FAILED(exec_action->put_WorkingDirectory(dir_bstr.value))) {
                return false;
            }
        }

        std::wstring name_storage;
        try {
            name_storage = L"Launch-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64());
        } catch (...) {
            return false;
        }
        BSTR task_name = SysAllocString(name_storage.c_str());
        if (task_name == nullptr) return false;

        ComPtr<IRegisteredTask> registered;
        if (FAILED(root_folder->RegisterTaskDefinition(
                task_name, definition.Get(), TASK_CREATE_OR_UPDATE,
                empty, empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered)) ||
            !registered) {
            SysFreeString(task_name);
            return false;
        }

        root_folder_ = std::move(root_folder);
        task_name_ = task_name;

        ComPtr<IRunningTask> running;
        return SUCCEEDED(registered->Run(empty, &running));
    }

    Microsoft::WRL::ComPtr<ITaskFolder> root_folder_;
    BSTR task_name_{};
    bool com_initialized_{};
};

bool LaunchProcessForCapture(
    const wchar_t* application_name,
    const std::wstring& arguments,
    const std::wstring& command_line,
    DWORD creation_flags,
    const wchar_t* working_directory,
    PROCESS_INFORMATION& created,
    TaskLaunchSession& task_session) noexcept {
    if (creation_flags == 0 &&
        task_session.Launch(application_name, arguments.c_str(), working_directory)) {
        return true;
    }
    try {
        std::wstring mutable_command = command_line;
        STARTUPINFOW startup{.cb = sizeof(startup)};
        return CreateProcessW(
            application_name, mutable_command.data(), nullptr, nullptr, FALSE,
            creation_flags, nullptr, working_directory, &startup, &created) != FALSE;
    } catch (...) {
        SetLastError(ERROR_OUTOFMEMORY);
        return false;
    }
}

}  // namespace

std::filesystem::path ResolveOverlayIniPath(const std::filesystem::path& explicit_path,
                                            const std::filesystem::path& log_directory) {
    if (!explicit_path.empty()) {
        return explicit_path;
    }

    std::error_code ini_ec;

    // The injector's own directory.  This is the anchor because the injector is
    // what the operator launches and what the build copies the ini next to -- not
    // because the mapping layer has any opinion about where config should live.
    //
    // GetModuleFileNameW(nullptr) resolves to the calling process' executable,
    // which for every front end of this library is the injector itself.
    std::wstring self(32768, L'\0');
    const DWORD self_length =
        ::GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (self_length != 0) {
        self.resize(self_length);
        std::filesystem::path beside_exe =
            std::filesystem::path(self).parent_path() / L"cabbird_overlay.ini";
        if (std::filesystem::exists(beside_exe, ini_ec)) {
            return beside_exe;
        }
    }

    // The image's own fallback location.  Checked so that a caller who deliberately
    // keeps the ini with the logs still gets it read, rather than being silently
    // ignored now that this helper exists.
    std::filesystem::path beside_logs = log_directory / L"cabbird_overlay.ini";
    if (!log_directory.empty() && std::filesystem::exists(beside_logs, ini_ec)) {
        return beside_logs;
    }

    // Nothing found: an empty path means the image uses its compiled-in defaults,
    // and it logs `present=0` when it does.  Returned rather than guessed at.
    return {};
}

AttachableProcess InspectAttachableProcess(DWORD process_id) noexcept {
    AttachableProcess result;
    result.process_id = process_id;
    if (process_id == 0 || process_id == GetCurrentProcessId()) {
        result.inspection_error = ERROR_INVALID_PARAMETER;
        return result;
    }
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id));
    if (!process) {
        result.inspection_error = GetLastError();
        return result;
    }
    DWORD error{};
    result.owned_by_current_user = SameUser(process.Get(), error);
    if (error != ERROR_SUCCESS || !result.owned_by_current_user) {
        result.inspection_error = error;
        return result;
    }
    result.executable_path = ProcessPath(process.Get(), error);
    if (error != ERROR_SUCCESS) {
        result.inspection_error = error;
        return result;
    }
    result.executable_name = result.executable_path.filename().wstring();
    result.x64 = IsX64Process(process.Get(), error);
    if (error != ERROR_SUCCESS || !result.x64) {
        result.inspection_error = error;
        return result;
    }
    Handle attach_process = OpenProcessForAttach(process_id, error);
    result.inspection_error = attach_process ? ERROR_SUCCESS : error;
    return result;
}

std::vector<AttachableProcess> EnumerateAttachableProcesses(
    std::wstring_view executable_name) noexcept {
    std::vector<AttachableProcess> result;
    try {
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
        if (!snapshot) return result;
        PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
        if (Process32FirstW(snapshot.Get(), &entry) == FALSE) return result;
        const std::wstring folded_requested = Fold(std::wstring(executable_name));
        do {
            if (folded_requested.empty() || Fold(entry.szExeFile) == folded_requested) {
                auto process = InspectAttachableProcess(entry.th32ProcessID);
                result.push_back(std::move(process));
            }
            entry.dwSize = sizeof(entry);
        } while (Process32NextW(snapshot.Get(), &entry) != FALSE);
    } catch (...) {
        result.clear();
    }
    std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
        return left.process_id < right.process_id;
    });
    return result;
}

static ManualMapResult ManualMapRuntimeCoreLegacy(
    const ManualMapOptions& options, const AttachableProcess& inspected,
    const Handle& process, ParsedImage& parsed_image,
    DWORD start_rva, DWORD cxx_throw_rva,
    const std::filesystem::path& runtime_root,
    const std::filesystem::path& log_directory,
    const std::filesystem::path& attach_state) {
    ParsedImage* parsed = &parsed_image;
    auto* headers = Headers(parsed->mapped);
    std::string image_failure;
        void* remote_base = VirtualAllocEx(
            process.Get(), reinterpret_cast<void*>(headers->OptionalHeader.ImageBase),
            parsed->mapped.size(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (remote_base == nullptr) {
            remote_base = VirtualAllocEx(
                process.Get(), nullptr, parsed->mapped.size(),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        }
        RemoteAllocation remote_image(process.Get(), remote_base, parsed->mapped.size());
        if (remote_image.address == nullptr) {
            return Failure(
                ManualMapError::AllocationFailure, GetLastError(),
                "remote core image could not be allocated");
        }
        const auto remote_image_address =
            reinterpret_cast<std::uintptr_t>(remote_image.address);
        if (!RelocateImage(parsed->mapped, remote_image_address, image_failure)) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }

        DWORD module_error{};
        auto modules = SnapshotModules(process.Get(), module_error);
        if (module_error != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::DependencyFailure, module_error,
                "target modules could not be enumerated");
        }
        ImportOverride cxx_throw_override{
            .name = "_CxxThrowException",
            .address = remote_image_address + cxx_throw_rva,
        };
        DWORD import_error{};
        if (!ResolveImports(
                process.Get(), *parsed, modules, image_failure, import_error,
                &cxx_throw_override, true, inspected.executable_path.parent_path())) {
            return Failure(
                ManualMapError::DependencyFailure,
                import_error != ERROR_SUCCESS ? import_error : ERROR_MOD_NOT_FOUND,
                std::move(image_failure));
        }
        if (!cxx_throw_override.applied) {
            /* REFUSED, exactly as upstream does.  Do not soften this back into a
             * "skip the bridge" warning.
             *
             * A /MT (static CRT) image resolves _CxxThrowException at link time, so
             * there is no import entry to redirect and the bridge cannot be
             * installed.  This project used to accept such an image with a
             * "C++ exception bridge skipped" note, justified by the untested claim
             * that a static-CRT image has "no cross-module unwinding problem
             * either".  That claim is false: inside a manually mapped /MT image
             * NO C++ exception is caught at all -- a bare
             * `try { throw 42; } catch (...) {}` reached
             * std::terminate -> abort -> __fastfail(FAST_FAIL_FATAL_APP_EXIT) and
             * took the whole host process down with 0xC0000409.  That is the
             * reported symptom: the game exits silently a few seconds after
             * injection, because the first throw anywhere in the runtime kills it.
             *
             * Upstream makes this configuration impossible.  Accepting it is what
             * turned a manifest-data diagnostic into a dead host process, so the
             * refusal is restored. */
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not import _CxxThrowException");
        }
        headers = Headers(parsed->mapped);
        if (headers == nullptr || WriteProcessMemory(
                process.Get(), remote_image.address, parsed->mapped.data(),
                parsed->mapped.size(), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote core image could not be written");
        }
        if (!ProtectImage(process.Get(), remote_image.address, parsed->mapped)) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote core section protections could not be applied");
        }

        std::vector<LocalModule> retained_ntdll;
        const auto remote_rtl_add = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlAddFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        const auto remote_rtl_delete = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlDeleteFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        if (!remote_rtl_add || !remote_rtl_delete) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_PROC_NOT_FOUND,
                "remote unwind registration functions could not be resolved");
        }

        /* Both wide strings are allocated INSIDE the target process, because CabbirdStartInfo
         * stores pointers and the runtime dereferences them.  They must outlive the start
         * call, which is why they are RemoteAllocation locals here rather than being freed
         * after the struct is written.  This is upstream's arrangement verbatim; an earlier
         * version of this file inlined the paths into fixed-size arrays instead and asserted
         * in a comment that pointers could not be used. */
        RemoteAllocation remote_root = WriteRemoteWideString(process.Get(), runtime_root);
        RemoteAllocation remote_log = WriteRemoteWideString(process.Get(), log_directory);
        if (remote_root.address == nullptr || remote_log.address == nullptr) {
            return Failure(
                ManualMapError::AllocationFailure, GetLastError(),
                "remote runtime paths could not be allocated");
        }
        DWORD snapshot_error{};
        modules = SnapshotModules(process.Get(), snapshot_error);
        const auto main_module = modules.find(Fold(inspected.executable_name));
        if (snapshot_error != ERROR_SUCCESS || main_module == modules.end()) {
            return Failure(
                ManualMapError::BootstrapFailure,
                snapshot_error == ERROR_SUCCESS ? ERROR_MOD_NOT_FOUND : snapshot_error,
                "target main module could not be resolved");
        }

        const CabbirdStartInfo start_info{
            .struct_size = CABBIRD_START_INFO_V1_SIZE,
            .bootstrap_abi_version = CABBIRD_BOOTSTRAP_ABI_VERSION,
            .bootstrap_type = CABBIRD_BOOTSTRAP_TYPE_EXTERNAL,
            .flags = CABBIRD_START_FLAG_COMPATIBILITY_MODE,
            .bootstrap_module = nullptr,
            .game_module = reinterpret_cast<HMODULE>(main_module->second.base),
            .runtime_root = reinterpret_cast<const WCHAR*>(remote_root.address),
            .log_directory = reinterpret_cast<const WCHAR*>(remote_log.address),
            .external_stop_event = nullptr,
        };
        RemoteAllocation remote_start_info(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, sizeof(start_info),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), sizeof(start_info));
        if (remote_start_info.address == nullptr || WriteProcessMemory(
                process.Get(), remote_start_info.address, &start_info,
                sizeof(start_info), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote CabbirdStartInfo could not be written");
        }

        const auto& exception =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        const auto& tls = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (headers->OptionalHeader.AddressOfEntryPoint >= parsed->mapped.size() ||
            (exception.VirtualAddress != 0 &&
                (exception.Size == 0 ||
                 exception.Size % sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) != 0 ||
                 Rva<std::byte>(
                     parsed->mapped, exception.VirtualAddress, exception.Size) == nullptr))) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core entry point or exception directory is invalid");
        }
        std::uint64_t tls_callbacks{};
        if (tls.VirtualAddress != 0) {
            const auto* tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, tls.VirtualAddress);
            if (tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) || tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            tls_callbacks = tls_directory->AddressOfCallBacks;
            if (tls_callbacks != 0) {
                if (tls_callbacks < remote_image_address ||
                    tls_callbacks >= remote_image_address + parsed->mapped.size()) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is outside the image");
                }
                const auto callback_rva = static_cast<DWORD>(
                    tls_callbacks - remote_image_address);
                const std::size_t maximum_callbacks = (std::min)(
                    (parsed->mapped.size() - callback_rva) / sizeof(std::uint64_t),
                    static_cast<std::size_t>(4096));
                bool terminated{};
                for (std::size_t index = 0; index < maximum_callbacks; ++index) {
                    const auto* callback = Rva<std::uint64_t>(
                        parsed->mapped,
                        callback_rva + static_cast<DWORD>(index * sizeof(std::uint64_t)));
                    if (callback == nullptr) break;
                    if (*callback == 0) {
                        terminated = true;
                        break;
                    }
                    if (*callback < remote_image_address ||
                        *callback >= remote_image_address + parsed->mapped.size()) {
                        return Failure(
                            ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                            "core TLS callback target is outside the image");
                    }
                }
                if (!terminated) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is not terminated");
                }
            }
        }
        RemoteBootstrapContext context{
            .image_base = remote_image_address,
            .exception_table = exception.VirtualAddress == 0
                ? 0 : remote_image_address + exception.VirtualAddress,
            .exception_count = exception.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY),
            .rtl_add_function_table = *remote_rtl_add,
            .rtl_delete_function_table = *remote_rtl_delete,
            .tls_callbacks = tls_callbacks,
            .entry_point = headers->OptionalHeader.AddressOfEntryPoint == 0
                ? 0 : remote_image_address + headers->OptionalHeader.AddressOfEntryPoint,
            .cabbird_start = remote_image_address + start_rva,
            .start_info = reinterpret_cast<std::uintptr_t>(remote_start_info.address),
        };
        RemoteAllocation remote_context(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, sizeof(context),
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), sizeof(context));
        if (remote_context.address == nullptr || WriteProcessMemory(
                process.Get(), remote_context.address, &context, sizeof(context), nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote bootstrap context could not be written");
        }

        const auto* bootstrap_begin = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&CabbirdRemoteBootstrapBegin));
        const auto* bootstrap_end = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&CabbirdRemoteBootstrapEnd));
        if (bootstrap_end <= bootstrap_begin ||
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin) > 4096) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_INVALID_ADDRESS,
                "remote bootstrap code range is invalid");
        }
        const std::size_t bootstrap_size =
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin);
        RemoteAllocation remote_bootstrap(
            process.Get(), VirtualAllocEx(
                process.Get(), nullptr, bootstrap_size,
                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), bootstrap_size);
        if (remote_bootstrap.address == nullptr || WriteProcessMemory(
                process.Get(), remote_bootstrap.address, bootstrap_begin,
                bootstrap_size, nullptr) == FALSE) {
            return Failure(
                ManualMapError::WriteFailure, GetLastError(),
                "remote bootstrap code could not be written");
        }
        DWORD previous{};
        if (VirtualProtectEx(
                process.Get(), remote_bootstrap.address, bootstrap_size,
                PAGE_EXECUTE_READ, &previous) == FALSE ||
            FlushInstructionCache(
                process.Get(), remote_bootstrap.address, bootstrap_size) == FALSE) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote bootstrap code could not be made executable");
        }

        Handle thread(CreateRemoteThread(
            process.Get(), nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_bootstrap.address),
            remote_context.address, 0, nullptr));
        if (!thread) {
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap thread could not be created");
        }
        const auto bounded_timeout = std::clamp<std::int64_t>(
            options.timeout.count(), 1, static_cast<std::int64_t>(INFINITE - 1));
        const DWORD wait = WaitForSingleObject(
            thread.Get(), static_cast<DWORD>(bounded_timeout));
        if (wait != WAIT_OBJECT_0) {
            remote_image.retained = true;
        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
            remote_context.retained = true;
            remote_bootstrap.retained = true;
            remote_start_info.retained = true;
            remote_root.retained = true;
            remote_log.retained = true;
            return Failure(
                ManualMapError::Timeout,
                wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT,
                "remote bootstrap did not complete before the timeout",
                ERROR_TIMEOUT, remote_image_address);
        }
        DWORD thread_exit_code{STILL_ACTIVE};
        const bool thread_exit_available =
            GetExitCodeThread(thread.Get(), &thread_exit_code) != FALSE;
        const DWORD thread_exit_error =
            thread_exit_available ? ERROR_SUCCESS : GetLastError();
        if (ReadProcessMemory(
            process.Get(), remote_context.address, &context, sizeof(context), nullptr) == FALSE) {
            if (thread_exit_available && thread_exit_code != ERROR_SUCCESS) {
                return Failure(
                    ManualMapError::BootstrapFailure, thread_exit_code,
                    "remote bootstrap thread terminated unexpectedly (exit=" +
                        std::to_string(thread_exit_code) + ")",
                    thread_exit_code, remote_image_address);
            }
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap result could not be read");
        }
        if (context.bootstrap_error != ERROR_SUCCESS ||
            context.runtime_start_error != ERROR_SUCCESS) {
            const DWORD error = context.bootstrap_error != ERROR_SUCCESS
                ? context.bootstrap_error : context.runtime_start_error;
            return Failure(
                ManualMapError::BootstrapFailure, error,
                "Cabbird overlay initialization failed in the target process",
                context.runtime_start_error, remote_image_address);
        }
        if (!thread_exit_available || thread_exit_code != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::BootstrapFailure,
                thread_exit_available ? thread_exit_code : thread_exit_error,
                "remote bootstrap thread terminated unexpectedly (exit=" +
                    std::to_string(thread_exit_code) + ")",
                thread_exit_available ? thread_exit_code : ERROR_UNHANDLED_EXCEPTION,
                remote_image_address);
        }
        remote_image.retained = true;
        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
        return {ManualMapError::None, ERROR_SUCCESS, ERROR_SUCCESS,
                remote_image_address, "Cabbird overlay attached"};
}

static ManualMapResult ManualMapRuntimeCoreWithHandle(
    const ManualMapOptions& options, const AttachableProcess& inspected,
    const Handle& process) noexcept {
    try {
        const auto runtime_root = options.runtime_root.empty()
            ? std::filesystem::absolute(options.core_path).parent_path()
            : std::filesystem::absolute(options.runtime_root);
        const auto log_directory = options.log_directory.empty()
            ? runtime_root / L"logs" : std::filesystem::absolute(options.log_directory);
        const auto attach_state = AttachRecordPath(runtime_root);

        if (HasMappedCore(process.Get(), attach_state)) {
            return Failure(
                ManualMapError::AlreadyAttached, ERROR_ALREADY_EXISTS,
                "an externally mapped Cabbird overlay is already present");
        }

        std::string image_failure;
        auto parsed = ParseImage(options.core_path, image_failure);
        if (!parsed) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }
        auto* headers = Headers(parsed->mapped);
        const auto start_rva = ExportRva(parsed->mapped, CABBIRD_CORE_START_ENTRY);
        if (headers == nullptr || !start_rva) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not export CabbirdStart");
        }

        const auto& source_tls =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (source_tls.VirtualAddress != 0) {
            const auto* source_tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, source_tls.VirtualAddress);
            if (source_tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) ||
                source_tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            if (source_tls_directory->StartAddressOfRawData !=
                    source_tls_directory->EndAddressOfRawData ||
                source_tls_directory->SizeOfZeroFill != 0) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_NOT_SUPPORTED,
                    "core image requires loader-managed static TLS");
            }
        }

        const auto cxx_throw_rva = ExportRva(
            parsed->mapped, CABBIRD_CORE_MANUAL_MAP_CXX_THROW_ENTRY);
        if (!cxx_throw_rva) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not export the manual-map C++ exception bridge");
        }

        if (options.compatibility_mode) {
            return ManualMapRuntimeCoreLegacy(
                options, inspected, process, *parsed, *start_rva, *cxx_throw_rva,
                runtime_root, log_directory, attach_state);
        }

        const auto layout = BuildMappingLayout(*headers);
        if (!layout) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core image size cannot be expressed as a remote mapping");
        }
        const std::size_t page = layout->page_size;
        const auto page_count = [page](std::size_t bytes) {
            return bytes == 0 ? std::size_t{0} : (bytes + page - 1) / page;
        };

        const std::wstring root_text = runtime_root.wstring();
        const std::wstring log_text = log_directory.wstring();
        const std::size_t root_bytes = (root_text.size() + 1) * sizeof(wchar_t);
        const std::size_t log_bytes = (log_text.size() + 1) * sizeof(wchar_t);
        const std::size_t string_pages = page_count(root_bytes + log_bytes);
        if (string_pages == 0 || string_pages > 8) {
            return Failure(
                ManualMapError::AllocationFailure, ERROR_INSUFFICIENT_BUFFER,
                "runtime paths do not fit the mapped view");
        }

        AddressPerturbation perturbation;
        perturbation.Bind(process.Get());

        DWORD chunk_error{};
        perturbation.ReserveBeforeMapping();
        RemoteChunk image_chunk;
        const std::size_t image_padding = RandomPages(0, 4);
        if (!image_chunk.Create(
                process.Get(), layout->image_size + image_padding * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote core mapping could not be created");
        }
        const auto remote_image_address =
            reinterpret_cast<std::uintptr_t>(image_chunk.Remote());
        if (!RelocateImage(parsed->mapped, remote_image_address, image_failure)) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                std::move(image_failure));
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk strings_chunk;
        const std::size_t strings_offset = RandomPages(0, 2) * page;
        if (!strings_chunk.Create(
                process.Get(),
                strings_offset + string_pages * page + RandomPages(0, 2) * page,
                chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote runtime path strings could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk start_info_chunk;
        const std::size_t start_info_offset = RandomPages(0, 1) * page;
        if (!start_info_chunk.Create(
                process.Get(),
                start_info_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote CabbirdStartInfo could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk stub_chunk;
        const std::size_t stub_offset = RandomPages(0, 1) * page;
        if (!stub_chunk.Create(
                process.Get(),
                stub_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote bootstrap code could not be mapped");
        }

        perturbation.ReserveBeforeMapping();
        RemoteChunk context_chunk;
        const std::size_t context_offset = RandomPages(0, 1) * page;
        if (!context_chunk.Create(
                process.Get(),
                context_offset + page + RandomPages(0, 1) * page, chunk_error)) {
            return Failure(
                ManualMapError::AllocationFailure, chunk_error,
                "remote bootstrap context could not be mapped");
        }
        perturbation.Release();

        const auto offset_address = [](const RemoteChunk& chunk, std::size_t offset) {
            return reinterpret_cast<std::uintptr_t>(chunk.Remote()) + offset;
        };
        const auto offset_bytes = [](const RemoteChunk& chunk, std::size_t offset) {
            return static_cast<std::byte*>(chunk.Local()) + offset;
        };

        DWORD module_error{};
        auto modules = SnapshotModules(process.Get(), module_error);
        if (module_error != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::DependencyFailure, module_error,
                "target modules could not be enumerated");
        }
        ImportOverride cxx_throw_override{
            .name = "_CxxThrowException",
            .address = remote_image_address + *cxx_throw_rva,
        };
        DWORD import_error{};
        if (!ResolveImports(
                process.Get(), *parsed, modules, image_failure, import_error,
                &cxx_throw_override, false, inspected.executable_path.parent_path())) {
            return Failure(
                ManualMapError::DependencyFailure,
                import_error != ERROR_SUCCESS ? import_error : ERROR_MOD_NOT_FOUND,
                std::move(image_failure));
        }
        if (!cxx_throw_override.applied) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_PROC_NOT_FOUND,
                "core image does not import _CxxThrowException");
        }
        headers = Headers(parsed->mapped);
        if (headers == nullptr) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core image headers became invalid during relocation");
        }
        std::memcpy(image_chunk.Local(), parsed->mapped.data(), parsed->mapped.size());

        std::memcpy(offset_bytes(strings_chunk, strings_offset), root_text.c_str(), root_bytes);
        std::memcpy(
            offset_bytes(strings_chunk, strings_offset) + root_bytes,
            log_text.c_str(), log_bytes);

        std::vector<LocalModule> retained_ntdll;
        const auto remote_rtl_add = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlAddFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        const auto remote_rtl_delete = RemoteAddressForLocalProcedure(
            ResolveLocalExportDirect(
                GetModuleHandleW(L"ntdll.dll"), "RtlDeleteFunctionTable",
                std::nullopt, {}, retained_ntdll),
            modules);
        if (!remote_rtl_add || !remote_rtl_delete) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_PROC_NOT_FOUND,
                "remote unwind registration functions could not be resolved");
        }

        DWORD snapshot_error{};
        modules = SnapshotModules(process.Get(), snapshot_error);
        const auto main_module = modules.find(Fold(inspected.executable_name));
        if (snapshot_error != ERROR_SUCCESS || main_module == modules.end()) {
            return Failure(
                ManualMapError::BootstrapFailure,
                snapshot_error == ERROR_SUCCESS ? ERROR_MOD_NOT_FOUND : snapshot_error,
                "target main module could not be resolved");
        }

        const CabbirdStartInfo start_info{
            .struct_size = CABBIRD_START_INFO_V1_SIZE,
            .bootstrap_abi_version = CABBIRD_BOOTSTRAP_ABI_VERSION,
            .bootstrap_type = CABBIRD_BOOTSTRAP_TYPE_EXTERNAL,
            .flags = 0,
            .bootstrap_module = nullptr,
            .game_module = reinterpret_cast<HMODULE>(main_module->second.base),
            .runtime_root = reinterpret_cast<const WCHAR*>(
                offset_address(strings_chunk, strings_offset)),
            .log_directory = reinterpret_cast<const WCHAR*>(
                offset_address(strings_chunk, strings_offset) + root_bytes),
            .external_stop_event = nullptr,
        };
        std::memcpy(offset_bytes(start_info_chunk, start_info_offset),
                    &start_info, sizeof(start_info));

        const auto& exception =
            headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        const auto& tls = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (headers->OptionalHeader.AddressOfEntryPoint >= parsed->mapped.size() ||
            (exception.VirtualAddress != 0 &&
                (exception.Size == 0 ||
                 exception.Size % sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) != 0 ||
                 Rva<std::byte>(
                     parsed->mapped, exception.VirtualAddress, exception.Size) == nullptr))) {
            return Failure(
                ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                "core entry point or exception directory is invalid");
        }
        std::uint64_t tls_callbacks{};
        if (tls.VirtualAddress != 0) {
            const auto* tls_directory = Rva<IMAGE_TLS_DIRECTORY64>(
                parsed->mapped, tls.VirtualAddress);
            if (tls.Size < sizeof(IMAGE_TLS_DIRECTORY64) || tls_directory == nullptr) {
                return Failure(
                    ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                    "core TLS directory is outside the image");
            }
            tls_callbacks = tls_directory->AddressOfCallBacks;
            if (tls_callbacks != 0) {
                if (tls_callbacks < remote_image_address ||
                    tls_callbacks >= remote_image_address + parsed->mapped.size()) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is outside the image");
                }
                const auto callback_rva = static_cast<DWORD>(
                    tls_callbacks - remote_image_address);
                const std::size_t maximum_callbacks = (std::min)(
                    (parsed->mapped.size() - callback_rva) / sizeof(std::uint64_t),
                    static_cast<std::size_t>(4096));
                bool terminated{};
                for (std::size_t index = 0; index < maximum_callbacks; ++index) {
                    const auto* callback = Rva<std::uint64_t>(
                        parsed->mapped,
                        callback_rva + static_cast<DWORD>(index * sizeof(std::uint64_t)));
                    if (callback == nullptr) break;
                    if (*callback == 0) {
                        terminated = true;
                        break;
                    }
                    if (*callback < remote_image_address ||
                        *callback >= remote_image_address + parsed->mapped.size()) {
                        return Failure(
                            ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                            "core TLS callback target is outside the image");
                    }
                }
                if (!terminated) {
                    return Failure(
                        ManualMapError::ImageInvalid, ERROR_BAD_EXE_FORMAT,
                        "core TLS callback table is not terminated");
                }
            }
        }
        RemoteBootstrapContext context{
            .image_base = remote_image_address,
            .exception_table = exception.VirtualAddress == 0
                ? 0 : remote_image_address + exception.VirtualAddress,
            .exception_count = exception.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY),
            .rtl_add_function_table = *remote_rtl_add,
            .rtl_delete_function_table = *remote_rtl_delete,
            .tls_callbacks = tls_callbacks,
            .entry_point = headers->OptionalHeader.AddressOfEntryPoint == 0
                ? 0 : remote_image_address + headers->OptionalHeader.AddressOfEntryPoint,
            .cabbird_start = remote_image_address + *start_rva,
            .start_info = offset_address(start_info_chunk, start_info_offset),
        };
        std::memcpy(offset_bytes(context_chunk, context_offset), &context, sizeof(context));

        const auto* bootstrap_begin = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&CabbirdRemoteBootstrapBegin));
        const auto* bootstrap_end = reinterpret_cast<const std::byte*>(
            reinterpret_cast<const void*>(&CabbirdRemoteBootstrapEnd));
        if (bootstrap_end <= bootstrap_begin ||
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin) > page) {
            return Failure(
                ManualMapError::BootstrapFailure, ERROR_INVALID_ADDRESS,
                "remote bootstrap code range is invalid");
        }
        std::memcpy(
            offset_bytes(stub_chunk, stub_offset), bootstrap_begin,
            static_cast<std::size_t>(bootstrap_end - bootstrap_begin));

        if (!ProtectMappedImage(image_chunk, *layout, parsed->mapped) ||
            !strings_chunk.Protect(strings_offset, string_pages * page, PAGE_READONLY) ||
            !start_info_chunk.Protect(start_info_offset, page, PAGE_READONLY) ||
            !stub_chunk.Protect(stub_offset, page, PAGE_EXECUTE_READ) ||
            !context_chunk.Protect(context_offset, page, PAGE_READWRITE) ||
            FlushInstructionCache(
                process.Get(),
                reinterpret_cast<const void*>(offset_address(stub_chunk, stub_offset)),
                page) == FALSE) {
            return Failure(
                ManualMapError::ProtectionFailure, GetLastError(),
                "remote core section protections could not be applied");
        }

        const auto remote_context_address = offset_address(context_chunk, context_offset);
        Handle thread(CreateRemoteThreadHidden(
            process.Get(), reinterpret_cast<void*>(offset_address(stub_chunk, stub_offset)),
            reinterpret_cast<void*>(remote_context_address)));
        if (!thread) {
            return Failure(
                ManualMapError::BootstrapFailure, GetLastError(),
                "remote bootstrap thread could not be created");
        }
        const auto bounded_timeout = std::clamp<std::int64_t>(
            options.timeout.count(), 1, static_cast<std::int64_t>(INFINITE - 1));
        const DWORD wait = WaitForSingleObject(
            thread.Get(), static_cast<DWORD>(bounded_timeout));
        if (wait != WAIT_OBJECT_0) {
            image_chunk.KeepRemote();
            strings_chunk.KeepRemote();
            start_info_chunk.KeepRemote();
            stub_chunk.KeepRemote();
            context_chunk.KeepRemote();
            return Failure(
                ManualMapError::Timeout,
                wait == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT,
                "remote bootstrap did not complete before the timeout",
                ERROR_TIMEOUT, remote_image_address);
        }
        DWORD thread_exit_code{STILL_ACTIVE};
        const bool thread_exit_available =
            GetExitCodeThread(thread.Get(), &thread_exit_code) != FALSE;
        const DWORD thread_exit_error =
            thread_exit_available ? ERROR_SUCCESS : GetLastError();
        std::memcpy(
            &context, offset_bytes(context_chunk, context_offset), sizeof(context));
        if (context.bootstrap_error != ERROR_SUCCESS ||
            context.runtime_start_error != ERROR_SUCCESS) {
            const DWORD error = context.bootstrap_error != ERROR_SUCCESS
                ? context.bootstrap_error : context.runtime_start_error;
            return Failure(
                ManualMapError::BootstrapFailure, error,
                "Cabbird overlay initialization failed in the target process",
                context.runtime_start_error, remote_image_address);
        }
        if (!thread_exit_available || thread_exit_code != ERROR_SUCCESS) {
            return Failure(
                ManualMapError::BootstrapFailure,
                thread_exit_available ? thread_exit_code : thread_exit_error,
                "remote bootstrap thread terminated unexpectedly (exit=" +
                    std::to_string(thread_exit_code) + ")",
                thread_exit_available ? thread_exit_code : ERROR_UNHANDLED_EXCEPTION,
                remote_image_address);
        }
        const bool scrubbed = ScrubMappedImage(image_chunk, *layout, parsed->mapped);
        strings_chunk.Reset();
        start_info_chunk.Reset();
        stub_chunk.Reset();
        context_chunk.Reset();
        image_chunk.KeepRemote();
        if (!scrubbed) {
            return Failure(
                ManualMapError::WriteFailure, ERROR_INVALID_DATA,
                "mapped overlay could not be scrubbed after start",
                ERROR_SUCCESS, remote_image_address);
        }

        std::uint64_t creation_time{};
        if (QueryCreationTime(process.Get(), creation_time)) {
            static_cast<void>(WriteAttachRecord(
                attach_state,
                AttachRecord{
                    kAttachRecordVersion,
                    GetProcessId(process.Get()),
                    creation_time,
                    remote_image_address}));
        }
        return {ManualMapError::None, ERROR_SUCCESS, ERROR_SUCCESS,
                remote_image_address, "Cabbird overlay attached"};
    } catch (...) {
        return Failure(
            ManualMapError::ImageInvalid, ERROR_UNHANDLED_EXCEPTION,
            "manual-map attach raised an unexpected exception");
    }
}

ManualMapResult ManualMapRuntimeCore(const ManualMapOptions& options) noexcept {
    try {
        if (options.process_id == 0 || options.core_path.empty()) {
            return Failure(
                ManualMapError::ProcessUnavailable, ERROR_INVALID_PARAMETER,
                "manual-map options are incomplete");
        }
        const AttachableProcess inspected = InspectAttachableProcess(options.process_id);
        if (inspected.inspection_error != ERROR_SUCCESS) {
            return Failure(
                inspected.inspection_error == ERROR_ACCESS_DENIED
                    ? ManualMapError::AccessDenied : ManualMapError::ProcessUnavailable,
                inspected.inspection_error,
                inspected.inspection_error == ERROR_ACCESS_DENIED
                    ? "target process denied the access required for attach"
                    : "target process could not be inspected");
        }
        if (!inspected.owned_by_current_user) {
            return Failure(
                ManualMapError::DifferentUser, ERROR_ACCESS_DENIED,
                "target process is owned by a different user");
        }
        if (!inspected.x64) {
            return Failure(
                ManualMapError::IncompatibleArchitecture, ERROR_BAD_EXE_FORMAT,
                "target process is not x64");
        }

        DWORD open_error{};
        Handle process = OpenProcessForAttach(options.process_id, open_error);
        if (!process) {
            return Failure(
                open_error == ERROR_ACCESS_DENIED ? ManualMapError::AccessDenied
                                                  : ManualMapError::ProcessUnavailable,
                open_error, "target process could not be opened for attach");
        }
        return ManualMapRuntimeCoreWithHandle(options, inspected, process);
    } catch (...) {
        return Failure(
            ManualMapError::ProcessUnavailable, ERROR_UNHANDLED_EXCEPTION,
            "manual-map target inspection raised an unexpected exception");
    }
}

ManualMapLaunchResult LaunchAndManualMapRuntimeCore(
    const ManualMapLaunchOptions& options, std::stop_token stop) noexcept {
    ManualMapLaunchResult result;
    try {
        const auto cancelled = [&] {
            result.mapping = Failure(ManualMapError::ProcessControlFailure, ERROR_CANCELLED,
                "launch attachment was cancelled before mapping");
            return result;
        };
        if (stop.stop_requested()) return cancelled();
        if (options.launcher_path.empty() || options.target_executable_name.empty() ||
            options.manual_map.core_path.empty()) {
            result.mapping = Failure(
                ManualMapError::ProcessLaunchFailure, ERROR_INVALID_PARAMETER,
                "launcher capture options are incomplete");
            return result;
        }

        const std::filesystem::path launcher =
            std::filesystem::absolute(options.launcher_path);
        const std::filesystem::path working_directory = options.working_directory.empty()
            ? launcher.parent_path() : std::filesystem::absolute(options.working_directory);
        std::wstring command_line = L"\"" + launcher.wstring() + L"\"";
        if (!options.launcher_arguments.empty()) {
            command_line.push_back(L' ');
            command_line.append(options.launcher_arguments);
        }

        if (stop.stop_requested()) return cancelled();
        const std::wstring requested_target = Fold(options.target_executable_name);
        DWORD launcher_cleanup_error{};
        if (Fold(launcher.filename().wstring()) != requested_target &&
            !TerminateExistingLauncherProcesses(
                launcher.parent_path(), launcher_cleanup_error)) {
            result.mapping = Failure(
                ManualMapError::ProcessControlFailure, launcher_cleanup_error,
                "existing official launcher processes could not be enumerated before launch");
            return result;
        }

        // Debugger and Job membership both alter launcher-visible process state.
        DWORD snapshot_error{};
        const auto existing_targets = SnapshotProcessIds(
            options.target_executable_name, snapshot_error);
        if (snapshot_error != ERROR_SUCCESS) {
            result.mapping = Failure(
                ManualMapError::ProcessControlFailure, snapshot_error,
                "existing target processes could not be inspected before launch");
            return result;
        }

        const auto discovery_timeout = std::clamp<std::int64_t>(
            options.target_timeout.count(), 1, std::chrono::minutes(10).count() * 60'000LL);
        PROCESS_INFORMATION created{};
        TaskLaunchSession task_session;
        constexpr DWORD incompatible_flags =
            DEBUG_PROCESS | DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED;
        if (stop.stop_requested()) return cancelled();
        bool launched{};
        if (options.manual_map.compatibility_mode) {
            STARTUPINFOW startup{.cb = sizeof(startup)};
            launched = CreateProcessW(
                launcher.c_str(), command_line.data(), nullptr, nullptr, FALSE,
                options.creation_flags & ~incompatible_flags,
                nullptr, working_directory.c_str(), &startup, &created) != FALSE;
        } else {
            launched = LaunchProcessForCapture(
                launcher.c_str(), options.launcher_arguments, command_line,
                options.creation_flags & ~incompatible_flags,
                working_directory.c_str(), created, task_session);
        }
        if (!launched) {
            const DWORD launch_error = GetLastError();
            result.mapping = Failure(
                ManualMapError::ProcessLaunchFailure, launch_error,
                "launch executable could not be started for target capture");
            return result;
        }

        Handle launcher_process(created.hProcess);
        Handle launcher_thread(created.hThread);

        // Capture belongs to the controller Worker, so its shutdown token reaches
        // the wait directly instead of being hidden behind another thread's join.
        const auto discovery_deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(discovery_timeout);
        auto captured = CaptureTargetByFastPolling(
            requested_target, existing_targets, discovery_deadline, stop);
        if (stop.stop_requested()) return cancelled();
        Handle target_process = std::move(captured.process);
        Handle target_cleanup;
        AttachableProcess target;
        result.process_id = captured.process_id;

        if (!target_process) {
            result.mapping = Failure(
                captured.error == ERROR_ACCESS_DENIED
                    ? ManualMapError::AccessDenied
                    : captured.error == ERROR_TIMEOUT
                        ? ManualMapError::ProcessLaunchFailure
                        : ManualMapError::ProcessControlFailure,
                captured.error,
                captured.error == ERROR_ACCESS_DENIED
                    ? "new target process was detected after mapping access was filtered"
                    : captured.error == ERROR_TIMEOUT
                        ? "new target process did not become available before the timeout"
                        : "low-latency target capture failed");
            return result;
        }

        DWORD cleanup_error{};
        target_cleanup = OpenProcessWithAccess(
            captured.process_id, PROCESS_TERMINATE | SYNCHRONIZE, cleanup_error);
        target.process_id = captured.process_id;
        target.executable_path = captured.path;
        target.executable_name = captured.path.filename().wstring();
        DWORD inspection_error{};
        target.owned_by_current_user = SameUser(target_process.Get(), inspection_error);
        target.x64 = inspection_error == ERROR_SUCCESS &&
            IsX64Process(target_process.Get(), inspection_error);
        target.inspection_error = inspection_error;
        if (inspection_error != ERROR_SUCCESS ||
            !target.owned_by_current_user || !target.x64) {
            result.mapping = Failure(
                !target.owned_by_current_user
                    ? ManualMapError::DifferentUser
                    : ManualMapError::IncompatibleArchitecture,
                inspection_error != ERROR_SUCCESS ? inspection_error
                    : !target.owned_by_current_user ? ERROR_ACCESS_DENIED
                                                    : ERROR_BAD_EXE_FORMAT,
                "captured target process is not a compatible x64 process");
        }

        bool mapping_started{};
        if (result.mapping.error == ManualMapError::None) {
            const auto loader_timeout = std::clamp<std::int64_t>(
                options.loader_timeout.count(), 1,
                std::chrono::minutes(10).count() * 60'000LL);
            const auto loader_deadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(loader_timeout);
            DWORD module_error = ERROR_NOT_READY;
            bool loader_ready{};
            do {
                if (stop.stop_requested()) return cancelled();
                auto modules = SnapshotModules(target_process.Get(), module_error);
                loader_ready = module_error == ERROR_SUCCESS &&
                    modules.contains(Fold(target.executable_name)) &&
                    modules.contains(L"ntdll.dll") &&
                    modules.contains(L"kernel32.dll");
                if (module_error != ERROR_SUCCESS &&
                    module_error != ERROR_NOT_READY &&
                    module_error != ERROR_PARTIAL_COPY &&
                    module_error != ERROR_BAD_LENGTH) {
                    break;
                }
                if (!loader_ready) Sleep(1);
            } while (!loader_ready &&
                std::chrono::steady_clock::now() < loader_deadline);
            if (stop.stop_requested()) return cancelled();
            if (!loader_ready) {
                result.mapping = Failure(
                    ManualMapError::DependencyFailure,
                    module_error == ERROR_SUCCESS ? ERROR_TIMEOUT : module_error,
                    "target process loader did not initialize before the timeout; the target "
                    "was left running because mapping had not started");
            } else {
                ManualMapOptions mapping_options = options.manual_map;
                mapping_options.process_id = target.process_id;
                mapping_started = true;
                result.mapping = ManualMapRuntimeCoreWithHandle(
                    mapping_options, target, target_process);
            }
        }

        if (!result.mapping.Ok() && mapping_started) {
            if (target_cleanup) {
                static_cast<void>(TerminateProcess(
                    target_cleanup.Get(), ERROR_PROCESS_ABORTED));
                static_cast<void>(WaitForSingleObject(target_cleanup.Get(), 5000));
            }
        }
        return result;
    } catch (...) {
        result.mapping = Failure(
            ManualMapError::ProcessLaunchFailure, ERROR_UNHANDLED_EXCEPTION,
            "official launcher target capture raised an unexpected exception");
        return result;
    }
}

}  // namespace cabbird::launcher
