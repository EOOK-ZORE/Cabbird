#pragma once
#include "cabbird/hook_manager.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"
#include <filesystem>
#include <memory>
#include <string>

namespace cabbird {
struct UnityMethodHookPlan {
    void* identity{};
    void* original{};
    std::uint32_t flags{};
    std::shared_ptr<HookOperations> operations;
};
// Lifecycle prepares immutable compatibility evidence; Game does no Profile I/O.
void LoadUnityMethodHookProfile(const std::filesystem::path& source) noexcept;
CabbirdStatusV1 PrepareUnityMethodHook(const CabbirdUnityMethodHookRequestV1& request,
                                    UnityMethodHookPlan& plan, std::string& error) noexcept;
CabbirdStatusV1 RefreshUnityMethodHookDomain() noexcept;
// Host only: ScopedPlatformServices validates a live generation callback lease first.
CabbirdStatusV1 InvokeUnityMethodHookRuntime(CabbirdIl2CppCallbackV2 callback, void* user) noexcept;
}
