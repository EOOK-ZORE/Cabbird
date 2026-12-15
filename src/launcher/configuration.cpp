#include "cabbird/launcher/configuration.hpp"
#include "cabbird/obfuscated_literal.hpp"
#include "cabbird/launcher/release_update.hpp"
#include "cabbird/cabbird_ui_theme.hpp"
#include "cabbird/i18n.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cwctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace cabbird::launcher {
namespace {

constexpr std::uint64_t kMaximumConfigurationBytes = 64U * 1024U;
constexpr int kConfigurationSchemaVersion = 3;
// The Yostar launcher installs beside its game directory in a fixed sibling name.
constexpr std::wstring_view kJapaneseLauncherDirectoryName = L"AZUPRO_JP_Gamelauncher";

std::string ValidLauncherTheme(const std::string_view name) {
    const auto palette = ParseCabbirdUiPalette(name);
    return ToString(palette) == name
        ? std::string(name) : std::string("naiwa");
}

std::string HexColorText(const CabbirdUiColor color) {
    const auto channel = [](const float value) {
        return static_cast<unsigned>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    char text[8]{};
    std::snprintf(text, sizeof(text), "#%02x%02x%02x",
        channel(color.red), channel(color.green), channel(color.blue));
    return text;
}

CabbirdUiColor ReadHexColor(const nlohmann::json& object, const char* key,
    const CabbirdUiColor fallback) {
    const auto item = object.find(key);
    if (item == object.end() || !item->is_string()) return fallback;
    std::string_view value = item->get_ref<const std::string&>();
    if (value.size() == 7 && value.front() == '#') value.remove_prefix(1);
    if (value.size() != 6) return fallback;
    unsigned rgb{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), rgb, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) return fallback;
    return {static_cast<float>((rgb >> 16) & 255U) / 255.0f,
        static_cast<float>((rgb >> 8) & 255U) / 255.0f,
        static_cast<float>(rgb & 255U) / 255.0f, 1.0f};
}

std::wstring_view GameDirectoryName(const AzurPromiliaClient client) noexcept {
    switch (client) {
    case AzurPromiliaClient::Global: return L"AzurPromilia_TC_game";
    case AzurPromiliaClient::Japan: return L"AZUPRO_JP";
    default: return L"AzurPromilia_Game";
    }
}

// The persisted client key matches the packaged profile directory name.
std::string_view ClientKey(const AzurPromiliaClient client) noexcept {
    switch (client) {
    case AzurPromiliaClient::Global: return "global";
    case AzurPromiliaClient::Japan: return "jp";
    default: return "mainlandChina";
    }
}

class RegistryKey final {
public:
    RegistryKey() = default;
    ~RegistryKey() {
        if (value_ != nullptr) RegCloseKey(value_);
    }

    RegistryKey(const RegistryKey&) = delete;
    RegistryKey& operator=(const RegistryKey&) = delete;

    [[nodiscard]] HKEY* Put() noexcept { return &value_; }
    [[nodiscard]] HKEY Get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept { return value_ != nullptr; }

private:
    HKEY value_{};
};

struct SystemLocations final {
    std::vector<std::filesystem::path> roots;
    std::vector<std::filesystem::path> launcher_executables;
};

std::wstring Fold(std::wstring value) {
    std::ranges::transform(value, value.begin(), [](const wchar_t character) {
        return static_cast<wchar_t>(std::towlower(character));
    });
    return value;
}

bool NameEquals(const std::filesystem::path& path, const std::wstring_view expected) {
    return Fold(path.filename().wstring()) == Fold(std::wstring(expected));
}

bool IsRegularFile(const std::filesystem::path& path) noexcept {
    if (path.empty()) return false;
    std::error_code error;
    const bool regular = std::filesystem::is_regular_file(path, error);
    return regular && !error;
}

// The launchers and game executables identify their client; sibling directories
// distinguish the CN/Global builds that share executable names. Custom layouts
// remain usable through explicitly selected paths.
bool MatchesClientInstallation(std::filesystem::path directory, const AzurPromiliaClient client) {
    for (unsigned depth = 0; depth < 3 && !directory.empty(); ++depth) {
        for (const auto candidate : {AzurPromiliaClient::MainlandChina, AzurPromiliaClient::Global,
                 AzurPromiliaClient::Japan}) {
            if (NameEquals(directory, GameDirectoryName(candidate)) ||
                IsRegularFile(directory / GameDirectoryName(candidate) /
                    GameExecutableName(candidate)))
                return client == candidate;
        }
        directory = directory.parent_path();
    }
    return true;
}

std::string WideUtf8(const std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0) throw std::system_error(GetLastError(), std::system_category());
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), size, nullptr, nullptr) != size) {
        throw std::system_error(GetLastError(), std::system_category());
    }
    return result;
}

std::wstring Utf8Wide(const std::string_view value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        nullptr, 0);
    if (size <= 0) throw std::system_error(GetLastError(), std::system_category());
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), size) != size) {
        throw std::system_error(GetLastError(), std::system_category());
    }
    return result;
}

std::string ReadText(const std::filesystem::path& path, DWORD& win32_error) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        win32_error = GetLastError();
        if (win32_error == ERROR_SUCCESS) win32_error = ERROR_OPEN_FAILED;
        return {};
    }
    const auto end = input.tellg();
    if (end < 0 || static_cast<std::uint64_t>(end) > kMaximumConfigurationBytes) {
        win32_error = ERROR_FILE_TOO_LARGE;
        return {};
    }
    std::string result(static_cast<std::size_t>(end), '\0');
    input.seekg(0, std::ios::beg);
    input.read(result.data(), static_cast<std::streamsize>(result.size()));
    if (!input && !input.eof()) {
        win32_error = ERROR_READ_FAULT;
        return {};
    }
    win32_error = ERROR_SUCCESS;
    return result;
}

std::optional<std::wstring> ReadRegistryString(
    const HKEY key, const wchar_t* value_name) {
    DWORD size{};
    if (RegGetValueW(
            key, nullptr, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            nullptr, nullptr, &size) != ERROR_SUCCESS || size < sizeof(wchar_t)) {
        return std::nullopt;
    }
    std::wstring value(size / sizeof(wchar_t), L'\0');
    DWORD type{};
    if (RegGetValueW(
            key, nullptr, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
            &type, value.data(), &size) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    value.resize(size / sizeof(wchar_t));
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    if (type == REG_EXPAND_SZ && !value.empty()) {
        const DWORD expanded_size = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
        if (expanded_size != 0) {
            std::wstring expanded(expanded_size, L'\0');
            if (ExpandEnvironmentStringsW(
                    value.c_str(), expanded.data(), expanded_size) == expanded_size) {
                while (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
                value = std::move(expanded);
            }
        }
    }
    return value.empty() ? std::nullopt : std::optional<std::wstring>(std::move(value));
}

std::filesystem::path ExecutableFromCommand(std::wstring value) {
    if (value.empty()) return {};
    if (value.front() == L'"') {
        const std::size_t closing = value.find(L'"', 1);
        return closing == std::wstring::npos
            ? std::filesystem::path{} : std::filesystem::path(value.substr(1, closing - 1));
    }
    const std::size_t comma = value.find(L',');
    if (comma != std::wstring::npos) value.resize(comma);
    const std::size_t executable = Fold(value).find(L".exe");
    if (executable != std::wstring::npos) value.resize(executable + 4);
    return std::filesystem::path(value);
}

bool LooksLikeAzurPromilia(const std::wstring_view value) {
    // The uninstall entry this title ships is DisplayName 蓝色星原：旅谣
    // (UCN below, see the file header for why) with DisplayIcon
    // D:\AzurPromilia\0.6.2.2\launcher.exe, and InstallLocation D:\AzurPromilia.
    const std::wstring folded = Fold(std::wstring(value));
    return folded.find(L"\u84dd\u8272\u661f\u539f") != std::wstring::npos ||
        folded.find(L"azurpromilia") != std::wstring::npos ||
        folded.find(L"launcher.exe") != std::wstring::npos;
}

void CollectAppPath(
    SystemLocations& result, const HKEY hive, const REGSAM registry_view,
    const AzurPromiliaClient client) {
    RegistryKey key;
    const std::wstring subkey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" +
        std::wstring(LauncherExecutableName(client));
    if (RegOpenKeyExW(
            hive, subkey.c_str(), 0, KEY_READ | registry_view, key.Put()) != ERROR_SUCCESS) {
        return;
    }
    if (const auto executable = ReadRegistryString(key.Get(), nullptr)) {
        result.launcher_executables.emplace_back(*executable);
    }
    if (const auto path = ReadRegistryString(key.Get(), L"Path")) {
        result.roots.emplace_back(*path);
    }
}

void CollectUninstallLocations(
    SystemLocations& result, const HKEY hive, const REGSAM registry_view,
    const AzurPromiliaClient client) {
    RegistryKey uninstall;
    if (RegOpenKeyExW(
            hive, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0,
            KEY_READ | registry_view, uninstall.Put()) != ERROR_SUCCESS) {
        return;
    }
    std::array<wchar_t, 512> name{};
    for (DWORD index = 0;; ++index) {
        DWORD length = static_cast<DWORD>(name.size());
        const LSTATUS enumerated = RegEnumKeyExW(
            uninstall.Get(), index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (enumerated == ERROR_NO_MORE_ITEMS) break;
        if (enumerated != ERROR_SUCCESS) continue;
        RegistryKey entry;
        if (RegOpenKeyExW(
                uninstall.Get(), std::wstring(name.data(), length).c_str(), 0,
                KEY_READ | registry_view, entry.Put()) != ERROR_SUCCESS) {
            continue;
        }
        const auto display_name = ReadRegistryString(entry.Get(), L"DisplayName");
        const auto display_icon = ReadRegistryString(entry.Get(), L"DisplayIcon");
        if (client == AzurPromiliaClient::Japan) {
            // The Yostar installer registers the launcher under its own name, so the
            // executable in DisplayIcon is the only evidence of the client here.
            if (display_icon) {
                const auto executable = ExecutableFromCommand(*display_icon);
                if (NameEquals(executable, LauncherExecutableName(client))) {
                    result.launcher_executables.push_back(executable);
                }
            }
            continue;
        }
        if ((!display_name || !LooksLikeAzurPromilia(*display_name)) &&
            (!display_icon || !LooksLikeAzurPromilia(*display_icon))) {
            continue;
        }
        if (const auto location = ReadRegistryString(entry.Get(), L"InstallLocation")) {
            result.roots.emplace_back(*location);
        }
        if (display_icon) {
            const auto executable = ExecutableFromCommand(*display_icon);
            if (NameEquals(executable, LauncherExecutableName(client))) {
                result.launcher_executables.push_back(executable);
            } else if (!executable.empty()) {
                result.roots.push_back(executable.parent_path());
            }
        }
        if (const auto uninstall_command = ReadRegistryString(entry.Get(), L"UninstallString")) {
            const auto executable = ExecutableFromCommand(*uninstall_command);
            if (!executable.empty()) result.roots.push_back(executable.parent_path());
        }
    }
}

std::optional<std::filesystem::path> EnvironmentPath(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return std::nullopt;
    std::wstring value(size, L'\0');
    if (GetEnvironmentVariableW(name, value.data(), size) != size - 1) {
        return std::nullopt;
    }
    value.resize(size - 1);
    return std::filesystem::path(std::move(value));
}

void AddNamedRoots(
    std::vector<std::filesystem::path>& roots, const std::filesystem::path& parent,
    const AzurPromiliaClient client) {
    if (parent.empty()) return;
    // AzurPromilia install layout.  The game
    // lives in `<install>\AzurPromilia_Game\` and the Electron launcher lives in a *version*
    // directory beside it (`<install>\0.6.2.2\launcher.exe`), not at the install root.  NTE's
    // UE-shaped `HTGame\Binaries\Win64` candidates had no counterpart here at all.
    const auto install = client == AzurPromiliaClient::Global ? L"AzurPromilia_TC" : L"AzurPromilia";
    // Installation names are external data, not UI text.
    const std::array<std::filesystem::path, 5> names{
        install, client == AzurPromiliaClient::Global
            ? L"\u85cd\u8272\u661f\u539f\uff1a\u65c5\u8b20" : L"\u84dd\u8272\u661f\u539f\uff1a\u65c5\u8c23",
        std::filesystem::path(L"Games") / install, std::filesystem::path(L"Hotta") / install,
        std::filesystem::path(L"Program Files") / install,
    };
    for (const auto name : names) roots.push_back(parent / name);
}

SystemLocations CollectRegisteredLocations(const AzurPromiliaClient client) {
    SystemLocations result;
    for (const HKEY hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        // Only machine registrations can approve a Japanese launcher.
        if (client == AzurPromiliaClient::Japan && hive == HKEY_CURRENT_USER) continue;
        CollectAppPath(result, hive, KEY_WOW64_64KEY, client);
        CollectAppPath(result, hive, KEY_WOW64_32KEY, client);
        CollectUninstallLocations(result, hive, KEY_WOW64_64KEY, client);
        CollectUninstallLocations(result, hive, KEY_WOW64_32KEY, client);
    }
    return result;
}

SystemLocations CollectSystemLocations(const AzurPromiliaClient client) {
    auto result = CollectRegisteredLocations(client);
    for (const wchar_t* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA"}) {
        if (const auto parent = EnvironmentPath(variable)) AddNamedRoots(result.roots, *parent, client);
    }
    const DWORD drives = GetLogicalDrives();
    for (unsigned index = 0; index < 26; ++index) {
        if ((drives & (1UL << index)) == 0) continue;
        const std::filesystem::path root(
            std::wstring{static_cast<wchar_t>(L'A' + index), L':', L'\\'});
        if (GetDriveTypeW(root.c_str()) == DRIVE_FIXED) AddNamedRoots(result.roots, root, client);
    }
    return result;
}

std::wstring PathKey(const std::filesystem::path& path) {
    return Fold(path.lexically_normal().wstring());
}

void AddUnique(
    std::vector<std::filesystem::path>& paths, std::filesystem::path path) {
    if (path.empty()) return;
    path = path.lexically_normal();
    const std::wstring key = PathKey(path);
    if (std::ranges::none_of(paths, [&](const auto& existing) {
            return PathKey(existing) == key;
        })) {
        paths.push_back(std::move(path));
    }
}

void ApplyRegisteredLauncher(LauncherClientConfiguration& result) {
    std::vector<std::filesystem::path> candidates;
    for (const auto& executable : CollectRegisteredLocations(AzurPromiliaClient::Japan).launcher_executables) {
        if (executable.is_absolute() &&
            IsAzurPromiliaLauncherExecutable(executable, AzurPromiliaClient::Japan)) {
            AddUnique(candidates, executable);
        }
    }
    if (candidates.size() == 1) {
        if (result.launcher_executable.empty()) {
            result.launcher_executable = candidates.front();
        }
        result.launcher_executable_approved =
            PathKey(result.launcher_executable) == PathKey(candidates.front());
    }
}

void AddAncestors(
    std::vector<std::filesystem::path>& roots, std::filesystem::path path) {
    if (path.has_filename() && IsRegularFile(path)) path = path.parent_path();
    for (unsigned depth = 0; depth < 8 && !path.empty(); ++depth) {
        AddUnique(roots, path);
        const auto parent = path.parent_path();
        if (parent == path) break;
        path = parent;
    }
}

std::optional<std::filesystem::path> FindGameDirectory(
    const std::vector<std::filesystem::path>& roots, const AzurPromiliaClient client) {
    // AzurPromilia install layout.  The game
    // lives in `<install>\AzurPromilia_Game\` and the Electron launcher lives in a *version*
    // directory beside it (`<install>\0.6.2.2\launcher.exe`), not at the install root.  NTE's
    // UE-shaped `HTGame\Binaries\Win64` candidates had no counterpart here at all.
    const auto install = client == AzurPromiliaClient::Global ? L"AzurPromilia_TC" : L"AzurPromilia";
    const auto game = GameDirectoryName(client);
    const std::array<std::filesystem::path, 5> candidates{
        L"", game, std::filesystem::path(L"Games") / install / game,
        std::filesystem::path(L"Program Files") / install / game,
        std::filesystem::path(install) / game,
    };
    for (const auto& root : roots) {
        for (const auto relative : candidates) {
            const auto directory = relative.empty() ? root : root / relative;
            if (IsAzurPromiliaGameDirectory(directory, client) && MatchesClientInstallation(directory, client))
                return directory.lexically_normal();
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> FindLauncherExecutable(
    const std::vector<std::filesystem::path>& roots, const AzurPromiliaClient client) {
    // AzurPromilia install layout.  The game
    // lives in `<install>\AzurPromilia_Game\` and the Electron launcher lives in a *version*
    // directory beside it (`<install>\0.6.2.2\launcher.exe`), not at the install root.  NTE's
    // UE-shaped `HTGame\Binaries\Win64` candidates had no counterpart here at all.
    const auto install = client == AzurPromiliaClient::Global ? L"AzurPromilia_TC" : L"AzurPromilia";
    const std::array<std::filesystem::path, 6> parents{
        L"", L"Launcher", install, std::filesystem::path(L"Games") / install,
        std::filesystem::path(L"Program Files") / install, GameDirectoryName(client),
    };
    for (const auto& root : roots) {
        for (const auto parent : parents) {
            const auto executable = parent.empty()
                ? root / LauncherExecutableName(client)
                : root / parent / LauncherExecutableName(client);
            if (IsAzurPromiliaLauncherExecutable(executable, client)) {
                return executable.lexically_normal();
            }
            // The official Electron launcher sits in a version directory beside
            // the game. Discover installed versions instead of pinning a beta.
            const auto directory = parent.empty() ? root : root / parent;
            std::error_code error;
            for (std::filesystem::directory_iterator entry(directory, error), end;
                 !error && entry != end; entry.increment(error)) {
                const auto version = entry->path().filename().wstring();
                if (version.empty() || !std::iswdigit(version.front())) continue;
                const auto candidate = entry->path() / LauncherExecutableName(client);
                if (IsAzurPromiliaLauncherExecutable(candidate, client)) return candidate.lexically_normal();
            }
        }
    }
    return std::nullopt;
}

// The Japanese client ships its own launcher that lives beside the game directory
// instead of inside the install root, and its game directory only exists after the
// launcher has downloaded the client. Resolve it from the paths the user already
// has, then from the machine registration; never from a broad filesystem sweep,
// because the launcher's install root also contains other Yostar titles.
LauncherClientConfiguration DiscoverJapaneseInstallation(
    const LauncherClientConfiguration& preferred, const LauncherDiscoveryOptions& options) {
    const auto client = AzurPromiliaClient::Japan;
    const auto valid_game = [client](const std::filesystem::path& path) {
        return IsAzurPromiliaGameDirectory(path, client);
    };
    const auto valid_launcher = [client](const std::filesystem::path& path) {
        return IsAzurPromiliaLauncherExecutable(path, client);
    };
    const auto sibling_game = [client](const std::filesystem::path& launcher) {
        return launcher.parent_path().parent_path() / GameDirectoryName(client);
    };
    LauncherClientConfiguration result;
    if (valid_game(preferred.game_directory)) {
        result.game_directory = preferred.game_directory.lexically_normal();
    }
    if (result.game_directory.empty()) {
        for (const auto& executable : options.running_game_executables) {
            if (!NameEquals(executable, GameExecutableName(client)) ||
                !valid_game(executable.parent_path())) continue;
            result.game_directory = executable.parent_path().lexically_normal();
            break;
        }
    }
    if (valid_launcher(preferred.launcher_executable)) {
        result.launcher_executable = preferred.launcher_executable.lexically_normal();
        result.launcher_executable_approved = preferred.launcher_executable_approved;
    }
    if (options.include_system_locations && !result.launcher_executable_approved) {
        ApplyRegisteredLauncher(result);
    }
    if (result.launcher_executable.empty()) {
        for (const auto& executable : options.running_launcher_executables) {
            if (!valid_launcher(executable)) continue;
            result.launcher_executable = executable.lexically_normal();
            break;
        }
    }
    if (result.launcher_executable.empty() && !result.game_directory.empty()) {
        const auto sibling = result.game_directory.parent_path() /
            kJapaneseLauncherDirectoryName / LauncherExecutableName(client);
        if (valid_launcher(sibling)) result.launcher_executable = sibling.lexically_normal();
    }
    if (result.game_directory.empty() && !result.launcher_executable.empty()) {
        const auto sibling = sibling_game(result.launcher_executable);
        if (valid_game(sibling)) result.game_directory = sibling.lexically_normal();
    }
    return result;
}

}  // namespace

std::wstring_view GameExecutableName(const AzurPromiliaClient client) noexcept {
    return client == AzurPromiliaClient::Japan ? L"AzurPromiliaJP.exe" : L"AzurPromilia.exe";
}

std::wstring_view LauncherExecutableName(const AzurPromiliaClient client) noexcept {
    return client == AzurPromiliaClient::Japan ? L"AZUPRO_JP_Gamelauncher.exe" : L"launcher.exe";
}

std::filesystem::path LauncherConfigurationPath(
    const std::filesystem::path& payload_root) noexcept {
    try {
        return payload_root.empty()
            ? std::filesystem::path{}
            : payload_root.lexically_normal() / CABBIRD_TEXT(L"CabbirdLauncher.json");
    } catch (...) {
        return {};
    }
}

LauncherConfigurationLoadResult LoadLauncherConfiguration(
    const std::filesystem::path& path) noexcept {
    LauncherConfigurationLoadResult result;
    try {
        if (path.empty()) {
            result.win32_error = ERROR_PATH_NOT_FOUND;
            result.message = "launcher configuration path is unavailable";
            return result;
        }
        DWORD read_error{};
        const std::string text = ReadText(path, read_error);
        if (read_error != ERROR_SUCCESS) {
            result.win32_error = read_error;
            result.message = read_error == ERROR_FILE_NOT_FOUND || read_error == ERROR_PATH_NOT_FOUND
                ? "launcher configuration does not exist" : "launcher configuration could not be read";
            return result;
        }
        const auto document = nlohmann::json::parse(text);
        if (!document.is_object()) {
            throw std::invalid_argument("unsupported launcher configuration shape");
        }
        const int schema_version = document.value("schemaVersion", 0);
        // Older schemas get the new default once. Startup's normal save records
        // schema 3, so subsequent user choices survive the next launch.
        if (schema_version == kConfigurationSchemaVersion) {
            if (const auto theme = document.find("theme"); theme != document.end() && theme->is_string())
                result.configuration.theme = ValidLauncherTheme(theme->get_ref<const std::string&>());
        }
        if (schema_version == 1 && document.contains("proxy") &&
            document.at("proxy").is_object() && document.contains("attach") &&
            document.at("attach").is_object()) {
            result.configuration.mainland_china.game_directory = Utf8Wide(
                document.at("proxy").value("gameDirectory", std::string{}));
            result.configuration.mainland_china.launcher_executable = Utf8Wide(
                document.at("attach").value("launcherExecutable", std::string{}));
        } else if ((schema_version == 2 || schema_version == kConfigurationSchemaVersion) && document.contains("clients") &&
                   document.at("clients").is_object()) {
            const auto& clients = document.at("clients");
            const auto read_client = [&](const std::string_view key, LauncherClientConfiguration& client) {
                if (!clients.contains(key) || !clients.at(key).is_object()) return;
                const auto& value = clients.at(key);
                client.game_directory = Utf8Wide(
                    value.value("gameDirectory", std::string{}));
                client.launcher_executable = Utf8Wide(
                    value.value("launcherExecutable", std::string{}));
            };
            read_client("mainlandChina", result.configuration.mainland_china);
            read_client("global", result.configuration.global);
            read_client(ClientKey(AzurPromiliaClient::Japan), result.configuration.japan);
            const auto selected = document.value("selectedClient", std::string{});
            for (const auto client : {AzurPromiliaClient::Global, AzurPromiliaClient::Japan}) {
                if (selected == ClientKey(client)) result.configuration.selected_client = client;
            }
        } else {
            throw std::invalid_argument("unsupported launcher configuration shape");
        }
        result.configuration.skip_official_launcher = document.value("skipOfficialLauncher", true);
        result.configuration.close_after_attach = document.value("closeAfterAttach", true);
        result.configuration.compatibility_mode = document.value("compatibilityMode", false);
        if (const auto language = document.find("language");
            language != document.end() && language->is_string()) {
            const auto& value = language->get_ref<const std::string&>();
            result.configuration.language = value.empty() ? std::string{} : std::string(
                LanguagePreferenceName(ParseLanguagePreference(value).preference));
        }
        if (const auto artwork = document.find("artwork");
            artwork != document.end() && artwork->is_object()) {
            auto& target = result.configuration.artwork;
            target.background = artwork->value("background", std::string{});
            target.background_mode = std::clamp(artwork->value("backgroundMode", -1), -1, 3);
            target.surface_opacity = std::clamp(artwork->value("surfaceOpacity", -1.0f), -1.0f, 1.0f);
            // The old empty artwork default stored zero and would hide Naiwa's veil.
            if (schema_version < kConfigurationSchemaVersion && target.background.empty() &&
                target.surface_opacity == 0.0f) target.surface_opacity = -1.0f;
        }
        if (const auto colors = document.find("customColors");
            colors != document.end() && colors->is_object()) {
            auto& target = result.configuration.custom_colors;
            target.accent = ReadHexColor(*colors, "accent", target.accent);
            target.text = ReadHexColor(*colors, "text", target.text);
            target.window_background = ReadHexColor(*colors, "windowBackground", target.window_background);
            target.child_background = ReadHexColor(*colors, "childBackground", target.child_background);
            target.border = ReadHexColor(*colors, "border", target.border);
        }
        if (const auto view = document.find("view"); view != document.end() && view->is_object()) {
            if (const auto limit = view->find("frameRateLimit");
                limit != view->end() && limit->is_number_integer())
                result.configuration.frame_rate_limit = LauncherFrameRatePreset(limit->get<double>());
        }
        if (document.contains("update") && document.at("update").is_object()) {
            const auto& update = document.at("update");
            result.configuration.update.auto_check =
                update.value("autoCheck", result.configuration.update.auto_check);
            result.configuration.update.endpoint =
                update.value("endpoint", std::string{});
            result.configuration.update.skipped_version =
                update.value("skippedVersion", std::string{});
        }
        if (!result.configuration.update.endpoint.empty() &&
            std::ranges::find(kGithubProxyPrefixes, result.configuration.update.endpoint) == kGithubProxyPrefixes.end())
            result.configuration.update.endpoint.clear();
        result.loaded = true;
        result.message = "launcher configuration loaded";
    } catch (const std::exception& error) {
        result.configuration = {};
        result.win32_error = ERROR_INVALID_DATA;
        result.message = error.what();
    } catch (...) {
        result.configuration = {};
        result.win32_error = ERROR_INVALID_DATA;
        result.message = "launcher configuration is invalid";
    }
    return result;
}

LauncherConfigurationSaveResult SaveLauncherConfiguration(
    const std::filesystem::path& path,
    const LauncherConfiguration& configuration) noexcept {
    LauncherConfigurationSaveResult result;
    std::filesystem::path temporary;
    try {
        if (path.empty()) {
            result.win32_error = ERROR_PATH_NOT_FOUND;
            result.message = "launcher configuration path is unavailable";
            return result;
        }
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        if (error) {
            result.win32_error = static_cast<DWORD>(error.value());
            result.message = "launcher configuration directory could not be created";
            return result;
        }
        const auto client_document = [](const LauncherClientConfiguration& client) {
            return nlohmann::json{
                {"gameDirectory", WideUtf8(client.game_directory.wstring())},
                {"launcherExecutable", WideUtf8(client.launcher_executable.wstring())},
            };
        };
        const nlohmann::json document{
            {"schemaVersion", kConfigurationSchemaVersion},
            {"skipOfficialLauncher", configuration.skip_official_launcher},
            {"closeAfterAttach", configuration.close_after_attach},
            {"compatibilityMode", configuration.compatibility_mode},
            {"theme", ValidLauncherTheme(configuration.theme)},
            {"language", configuration.language.empty() ? std::string{} : std::string(
                LanguagePreferenceName(ParseLanguagePreference(configuration.language).preference))},
            {"artwork", {
                {"background", configuration.artwork.background},
                {"backgroundMode", std::clamp(configuration.artwork.background_mode, -1, 3)},
                {"surfaceOpacity", std::clamp(configuration.artwork.surface_opacity, -1.0f, 1.0f)},
            }},
            {"customColors", {
                {"accent", HexColorText(configuration.custom_colors.accent)},
                {"text", HexColorText(configuration.custom_colors.text)},
                {"windowBackground", HexColorText(configuration.custom_colors.window_background)},
                {"childBackground", HexColorText(configuration.custom_colors.child_background)},
                {"border", HexColorText(configuration.custom_colors.border)},
            }},
            {"update", {
                {"autoCheck", configuration.update.auto_check},
                {"endpoint", configuration.update.endpoint},
                {"skippedVersion", configuration.update.skipped_version},
            }},
            {"view", {{"frameRateLimit", LauncherFrameRatePreset(configuration.frame_rate_limit)}}},
            {"selectedClient", std::string(ClientKey(configuration.selected_client))},
            {"clients", {
                {"mainlandChina", client_document(configuration.mainland_china)},
                {"global", client_document(configuration.global)},
                {"jp", client_document(configuration.japan)},
            }},
        };
        const std::string text = document.dump(2) + '\n';
        temporary = path.wstring() + L".tmp-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetCurrentThreadId());
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            result.win32_error = GetLastError();
            if (result.win32_error == ERROR_SUCCESS) result.win32_error = ERROR_OPEN_FAILED;
            result.message = "launcher configuration temporary file could not be opened";
            return result;
        }
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        output.close();
        if (!output) {
            result.win32_error = ERROR_WRITE_FAULT;
            result.message = "launcher configuration could not be written";
            std::filesystem::remove(temporary, error);
            return result;
        }
        if (MoveFileExW(
                temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
            result.win32_error = GetLastError();
            result.message = "launcher configuration could not be replaced atomically";
            std::filesystem::remove(temporary, error);
            return result;
        }
        result.message = "launcher configuration saved";
    } catch (const std::exception& error) {
        result.win32_error = ERROR_WRITE_FAULT;
        result.message = error.what();
        std::error_code ignored;
        if (!temporary.empty()) std::filesystem::remove(temporary, ignored);
    } catch (...) {
        result.win32_error = ERROR_WRITE_FAULT;
        result.message = "launcher configuration could not be saved";
        std::error_code ignored;
        if (!temporary.empty()) std::filesystem::remove(temporary, ignored);
    }
    return result;
}

bool IsAzurPromiliaGameDirectory(
    const std::filesystem::path& directory, const AzurPromiliaClient client) noexcept {
    try {
        return !directory.empty() && IsRegularFile(directory / GameExecutableName(client));
    } catch (...) {
        return false;
    }
}

bool IsAzurPromiliaLauncherExecutable(
    const std::filesystem::path& executable, const AzurPromiliaClient client) noexcept {
    try {
        return NameEquals(executable, LauncherExecutableName(client)) &&
            IsRegularFile(executable) && (client == AzurPromiliaClient::Japan ||
                MatchesClientInstallation(executable.parent_path(), client));
    } catch (...) {
        return false;
    }
}

LauncherClientConfiguration DiscoverLauncherConfiguration(
    const LauncherClientConfiguration& preferred,
    const LauncherDiscoveryOptions& options) {
    if (options.client == AzurPromiliaClient::Japan) {
        return DiscoverJapaneseInstallation(preferred, options);
    }
    LauncherClientConfiguration result;
    if (IsAzurPromiliaGameDirectory(preferred.game_directory, options.client) &&
        MatchesClientInstallation(preferred.game_directory, options.client)) {
        result.game_directory = preferred.game_directory.lexically_normal();
    }
    if (IsAzurPromiliaLauncherExecutable(preferred.launcher_executable, options.client)) {
        result.launcher_executable = preferred.launcher_executable.lexically_normal();
    }

    std::vector<std::filesystem::path> roots;
    std::vector<std::filesystem::path> game_executables = options.running_game_executables;
    std::vector<std::filesystem::path> launcher_executables =
        options.running_launcher_executables;
    for (const auto& root : options.search_roots) AddUnique(roots, root);
    AddAncestors(roots, options.payload_root);

    if (options.include_system_locations) {
        SystemLocations system = CollectSystemLocations(options.client);
        for (auto& root : system.roots) AddUnique(roots, std::move(root));
        for (auto& executable : system.launcher_executables) {
            launcher_executables.push_back(std::move(executable));
        }
    }

    for (const auto& executable : game_executables) {
        if (NameEquals(executable, GameExecutableName(options.client)) && IsRegularFile(executable) &&
            MatchesClientInstallation(executable.parent_path(), options.client)) {
            if (result.game_directory.empty()) {
                result.game_directory = executable.parent_path().lexically_normal();
            }
            AddAncestors(roots, executable.parent_path());
        }
    }
    for (const auto& executable : launcher_executables) {
        if (IsAzurPromiliaLauncherExecutable(executable, options.client)) {
            if (result.launcher_executable.empty()) {
                result.launcher_executable = executable.lexically_normal();
            }
            AddAncestors(roots, executable.parent_path());
        }
    }
    AddAncestors(roots, result.game_directory);
    AddAncestors(roots, result.launcher_executable.parent_path());

    if (result.game_directory.empty()) {
        std::vector<std::filesystem::path> launcher_roots;
        AddAncestors(launcher_roots, result.launcher_executable.parent_path());
        if (const auto discovered = FindGameDirectory(launcher_roots, options.client)) {
            result.game_directory = *discovered;
            AddAncestors(roots, result.game_directory);
        } else if (options.allow_unpaired_game_discovery) {
            if (const auto searched = FindGameDirectory(roots, options.client)) {
                result.game_directory = *searched;
                AddAncestors(roots, result.game_directory);
            }
        }
    }
    if (result.launcher_executable.empty()) {
        if (const auto discovered = FindLauncherExecutable(roots, options.client)) {
            result.launcher_executable = *discovered;
        }
    }
    return result;
}

}  // namespace cabbird::launcher