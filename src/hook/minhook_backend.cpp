#include "cabbird/hook_manager.hpp"

#include <MinHook.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

namespace cabbird {
namespace {

constexpr std::size_t kTrampolineBlockSize = 0x1000;
constexpr std::uintptr_t kAllocationGranularity = 0x10000;
constexpr std::size_t kPlaceholderSlots = 48;

// MinHook keeps a single process-wide trampoline block list (g_pMemoryBlocks),
// while Cabbird constructs multiple HookManager/MinHookBackend instances
// (renderer, player motion, dispatch tick, plugin hooks). Block tracking and
// RWX<->RX transitions must therefore be process-global and synchronized under
// one lock, using plain zero-initialized POD globals (TLS-free for manual map).
struct TrackedBlock final {
    void* base{};
    std::size_t ref_count{};
};

struct TargetBlockEntry final {
    void* target{};
    void* block_base{};
};

SRWLOCK g_minhook_lock = SRWLOCK_INIT;
std::size_t g_init_refcount = 0;
bool g_owns_minhook_init = false;

TrackedBlock* g_blocks = nullptr;
std::size_t g_block_count = 0;
std::size_t g_block_capacity = 0;

TargetBlockEntry* g_targets = nullptr;
std::size_t g_target_count = 0;
std::size_t g_target_capacity = 0;

std::atomic<std::uint64_t> g_placement_entropy{0};

std::uint64_t NextEntropy() noexcept {
    std::uint64_t current = g_placement_entropy.load(std::memory_order_relaxed);
    for (;;) {
        std::uint64_t base = current;
        if (base == 0) {
            LARGE_INTEGER counter{};
            QueryPerformanceCounter(&counter);
            base =
                static_cast<std::uint64_t>(counter.QuadPart) ^
                (static_cast<std::uint64_t>(GetTickCount64()) << 17) ^
                (static_cast<std::uint64_t>(GetCurrentThreadId()) << 41) ^
                reinterpret_cast<std::uintptr_t>(&counter);
            if (base == 0) base = 0x9e3779b97f4a7c15ULL;
        }
        const std::uint64_t next =
            base * 6364136223846793005ULL + 1442695040888963407ULL;
        if (g_placement_entropy.compare_exchange_weak(
                current, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return next + (next >> 31);
        }
    }
}

struct PlaceholderBuffer final {
    std::array<void*, kPlaceholderSlots> blocks{};
    std::size_t count{};

    ~PlaceholderBuffer() { Release(); }

    void Reserve(void* target) noexcept {
        if (target == nullptr) return;
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(target, &info, sizeof(info)) == 0) return;
        const auto slot = reinterpret_cast<std::uintptr_t>(info.AllocationBase);
        const std::size_t requested =
            1 + static_cast<std::size_t>(NextEntropy() % kPlaceholderSlots);
        for (std::size_t index = 1; index <= requested && count < blocks.size(); ++index) {
            if (slot < kAllocationGranularity * (index + 1)) break;
            const auto address = slot - kAllocationGranularity * index;
            if (void* block = VirtualAlloc(
                    reinterpret_cast<void*>(address), kTrampolineBlockSize,
                    MEM_RESERVE, PAGE_NOACCESS);
                block != nullptr) {
                blocks[count++] = block;
            }
        }
    }

    void Release() noexcept {
        for (std::size_t index = 0; index < count; ++index) {
            if (blocks[index] != nullptr) {
                static_cast<void>(VirtualFree(blocks[index], 0, MEM_RELEASE));
                blocks[index] = nullptr;
            }
        }
        count = 0;
    }
};

template <typename T>
bool EnsureCapacityLocked(T*& buffer, std::size_t& capacity, std::size_t required) noexcept {
    if (required <= capacity) return true;
    const std::size_t next_capacity = capacity == 0 ? 16U : capacity * 2U;
    const std::size_t grown_capacity = next_capacity < required ? required : next_capacity;
    if (grown_capacity > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) return false;
    HANDLE heap = GetProcessHeap();
    if (heap == nullptr) return false;
    void* grown = buffer == nullptr
        ? HeapAlloc(heap, 0, grown_capacity * sizeof(T))
        : HeapReAlloc(heap, 0, buffer, grown_capacity * sizeof(T));
    if (grown == nullptr) return false;
    buffer = static_cast<T*>(grown);
    capacity = grown_capacity;
    return true;
}

void SoftenAllBlocksLocked() noexcept {
    for (std::size_t index = 0; index < g_block_count; ++index) {
        DWORD previous{};
        static_cast<void>(VirtualProtect(
            g_blocks[index].base, kTrampolineBlockSize, PAGE_EXECUTE_READWRITE, &previous));
    }
}

void HardenAllBlocksLocked() noexcept {
    HANDLE process = GetCurrentProcess();
    for (std::size_t index = 0; index < g_block_count; ++index) {
        DWORD previous{};
        static_cast<void>(VirtualProtect(
            g_blocks[index].base, kTrampolineBlockSize, PAGE_EXECUTE_READ, &previous));
        static_cast<void>(FlushInstructionCache(
            process, g_blocks[index].base, kTrampolineBlockSize));
    }
}

void TrackGlobalHookLocked(void* target, void* trampoline) noexcept {
    if (target == nullptr || trampoline == nullptr) return;
    for (std::size_t index = 0; index < g_target_count; ++index) {
        if (g_targets[index].target == target) return;
    }
    const auto base = reinterpret_cast<void*>(
        reinterpret_cast<std::uintptr_t>(trampoline) &
        ~(static_cast<std::uintptr_t>(kTrampolineBlockSize) - 1));
    if (!EnsureCapacityLocked(g_targets, g_target_capacity, g_target_count + 1)) return;
    std::size_t block_index = g_block_count;
    for (std::size_t index = 0; index < g_block_count; ++index) {
        if (g_blocks[index].base == base) {
            block_index = index;
            break;
        }
    }
    if (block_index == g_block_count) {
        if (!EnsureCapacityLocked(g_blocks, g_block_capacity, g_block_count + 1)) return;
        g_blocks[g_block_count++] = TrackedBlock{base, 1};
    } else {
        ++g_blocks[block_index].ref_count;
    }
    g_targets[g_target_count++] = TargetBlockEntry{target, base};
}

void UntrackGlobalHookLocked(void* target) noexcept {
    if (target == nullptr) return;
    void* base = nullptr;
    for (std::size_t index = 0; index < g_target_count; ++index) {
        if (g_targets[index].target == target) {
            base = g_targets[index].block_base;
            g_targets[index] = g_targets[--g_target_count];
            break;
        }
    }
    if (base == nullptr) return;
    for (std::size_t index = 0; index < g_block_count; ++index) {
        if (g_blocks[index].base != base) continue;
        if (g_blocks[index].ref_count > 1) {
            --g_blocks[index].ref_count;
        } else {
            // MinHook releases a trampoline block via VirtualFree when its last
            // slot is removed; drop it before re-applying protection.
            g_blocks[index] = g_blocks[--g_block_count];
        }
        return;
    }
}

class MinHookBackend final : public HookBackend {
public:
    bool Initialize() noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return true;
        }
        if (g_init_refcount == 0) {
            const MH_STATUS status = MH_Initialize();
            if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
                ReleaseSRWLockExclusive(&g_minhook_lock);
                return false;
            }
            g_owns_minhook_init = (status == MH_OK);
        }
        ++g_init_refcount;
        initialized_ = true;
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return true;
    }

    void Uninitialize() noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (!initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return;
        }
        initialized_ = false;
        if (g_init_refcount > 0) --g_init_refcount;
        if (g_init_refcount == 0) {
            SoftenAllBlocksLocked();
            g_block_count = 0;
            g_target_count = 0;
            if (g_owns_minhook_init) static_cast<void>(MH_Uninitialize());
            g_owns_minhook_init = false;
        }
        ReleaseSRWLockExclusive(&g_minhook_lock);
    }

    bool Create(void* target, void* detour, void** original) noexcept override {
        if (target == nullptr || detour == nullptr || original == nullptr) {
            return false;
        }
        AcquireSRWLockExclusive(&g_minhook_lock);
        if (!initialized_) {
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return false;
        }
        SoftenAllBlocksLocked();
        PlaceholderBuffer placeholders;
        placeholders.Reserve(target);
        const MH_STATUS status = MH_CreateHook(target, detour, original);
        placeholders.Release();
        if (status != MH_OK) {
            HardenAllBlocksLocked();
            ReleaseSRWLockExclusive(&g_minhook_lock);
            return false;
        }
        TrackGlobalHookLocked(target, *original);
        HardenAllBlocksLocked();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return true;
    }

    bool Enable(void* target) noexcept override { return MH_EnableHook(target) == MH_OK; }

    bool Disable(void* target) noexcept override {
        const MH_STATUS status = MH_DisableHook(target);
        return status == MH_OK || status == MH_ERROR_DISABLED;
    }

    bool Remove(void* target) noexcept override {
        AcquireSRWLockExclusive(&g_minhook_lock);
        SoftenAllBlocksLocked();
        const bool removed = MH_RemoveHook(target) == MH_OK;
        if (removed) UntrackGlobalHookLocked(target);
        HardenAllBlocksLocked();
        ReleaseSRWLockExclusive(&g_minhook_lock);
        return removed;
    }

    bool QueueEnable(void* target) noexcept override {
        const MH_STATUS status = MH_QueueEnableHook(target);
        return status == MH_OK || status == MH_ERROR_ENABLED;
    }

    bool QueueDisable(void* target) noexcept override {
        const MH_STATUS status = MH_QueueDisableHook(target);
        return status == MH_OK || status == MH_ERROR_DISABLED;
    }

    bool ApplyQueued() noexcept override { return MH_ApplyQueued() == MH_OK; }

private:
    bool initialized_{};
};

}  // namespace

std::unique_ptr<HookBackend> CreateMinHookBackend() {
    return std::make_unique<MinHookBackend>();
}

}  // namespace cabbird
