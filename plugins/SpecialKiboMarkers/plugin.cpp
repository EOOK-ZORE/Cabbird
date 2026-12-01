#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>

namespace {
using namespace cabbird::sdk;
using Runtime = il2cpp::Context;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
constexpr auto kManager = "Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager";
constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
// Metadata identities: no game addresses or field offsets are embedded here.
constexpr std::array kFields{"m_MainScreenOuterDistanceSqr", "m_MainScreenHudDistanceSqr"};
// Native ScreenUI is selected between the inner and outer squared thresholds.
// A negative inner threshold keeps even nearby targets in the screen-guide list.
// The outer threshold is squared world units (metres). Unbounded was the whole
// map: the native update then walks every target and every per-ID icon on every
// frame, which is what dropped the frame rate. 1000 m keeps the guide useful
// while bounding that walk.
constexpr float kOuterDistanceMeters = 1000.0f;
constexpr std::array kDistances{kOuterDistanceMeters * kOuterDistanceMeters, -1.0f};

CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }
template<class T> const T* Query(const CabbirdHostApiV1* host, std::string_view id) {
    const auto result = Host(host).Query<T>(id);
    return result && result->struct_size >= sizeof(T) ? result.get() : nullptr;
}
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    std::atomic_bool running{};
    std::uint32_t reported{}; // Game only, including the stop cleanup.
    const Method *getManager{}, *refresh{};
    CabbirdIl2CppClassV1* managerClass{};
    std::array<std::uint32_t, kFields.size()> offsets{};
    bool bound{};
    CabbirdIl2CppGCHandleV1 owner{};
    bool applied{};
    std::array<float, kFields.size()> original{};
    std::chrono::steady_clock::time_point nextUpdate{};
};

void LogBinding(Context& c) {
    if (c.reported & 1U) return;
    c.reported |= 1U;
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(c.text.Text(
        "log.binding", "Special Kibo Markers: the game's marker metadata is unavailable or incompatible.")));
}
void LogApply(Context& c) {
    if (c.reported & 2U) return;
    c.reported |= 2U;
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(c.text.Text(
        "log.apply", "Special Kibo Markers: the native marker range could not be updated.")));
}
const Method* ResolveMethod(Context& c, const Runtime& runtime, const char* type,
                            const char* ns, const char* cls, const char* name,
                            const char* result, bool isStatic) {
    CabbirdUnityMethodRequestV1 request{sizeof(request)};
    request.method_kind = isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE;
    request.module_name = StringView("GameAssembly.dll");
    request.type_name = StringView(type);
    request.method_name = StringView(name);
    request.return_type = StringView(result);
    CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
    if (!Succeeded(c.metadata->resolve_method(c.metadata->user, &request, &resolved))) return nullptr;
    // The service admits a unique complete shape before the opaque runtime lookup.
    return runtime.FindMethodBySignature(runtime.FindClassAnyImage(ns, cls), name, {});
}
bool Bind(Context& c, const Runtime& runtime) {
    if (c.bound) return true;
    for (std::size_t i{}; i < kFields.size(); ++i) {
        const CabbirdUnityFieldRequestV1 request{sizeof(request), sizeof(float),
            StringView(kManager), StringView(kFields[i]), StringView("System.Single")};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        if (!Succeeded(c.metadata->resolve_instance_field(c.metadata->user, &request, &result))) return false;
        c.offsets[i] = result.offset;
    }
    c.getManager = ResolveMethod(c, runtime, kWorld, "Lens.Gameplay.Modules.Azur", "AzurWorld",
        "get_SpecialMonsterHudManager", kManager, true);
    c.refresh = ResolveMethod(c, runtime, kManager, "Lens.Gameplay.Modules.Azur.WorldHud", "SpecialMonsterHudManager",
        "UpdateMainScreenTips", "System.Void", false);
    c.managerClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur.WorldHud", "SpecialMonsterHudManager");
    c.bound = c.getManager && c.refresh && c.managerClass;
    return c.bound;
}
bool Read(Context& c, Object* object, std::uint32_t offset, float& value) {
    return Succeeded(c.core->read_memory(c.core->user, reinterpret_cast<std::uintptr_t>(object) + offset,
        {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)}));
}
bool Write(Context& c, Object* object, std::uint32_t offset, const float& value) {
    return Succeeded(c.core->write_memory(c.core->user, reinterpret_cast<std::uintptr_t>(object) + offset,
        {reinterpret_cast<const std::uint8_t*>(&value), sizeof(value)}));
}
bool Refresh(Context& c, const Runtime& runtime, Object* manager) {
    Object* ignored{};
    // The native update walks every target, dispatching per-world-map enter/exit
    // events. ModuleScreenGuide owns one native icon per ID, not one selected icon.
    return runtime.Invoke(c.refresh, manager, nullptr, &ignored);
}
bool Restore(Context& c, const Runtime& runtime, Object* current) {
    if (!c.owner) return true;
    c.applied = false;
    const auto& api = runtime.Functions();
    auto* owner = api.il2cpp_gchandle_get_target(c.owner);
    if (owner) {
        bool restored = true;
        for (std::size_t i{}; i < kFields.size(); ++i)
            restored = Write(c, owner, c.offsets[i], c.original[i]) && restored;
        if (!restored) return false;
        // A replaced/disposed world's manager must not dispatch into its old UI.
        if (owner == current && !Refresh(c, runtime, owner)) return false;
    }
    api.il2cpp_gchandle_free(c.owner);
    c.owner = {};
    return true;
}
bool Apply(Context& c, const Runtime& runtime, Object* manager) {
    const auto& api = runtime.Functions();
    if (c.applied && c.owner && api.il2cpp_gchandle_get_target(c.owner) == manager) return true;
    if (!Restore(c, runtime, manager)) return false;
    if (!manager) return true; // The world is entering or leaving.
    if (!api.il2cpp_class_is_assignable_from(c.managerClass, api.il2cpp_object_get_class(manager))) return false;
    for (std::size_t i{}; i < kFields.size(); ++i)
        if (!Read(c, manager, c.offsets[i], c.original[i])) return false;
    c.owner = api.il2cpp_gchandle_new(manager, false);
    if (!c.owner) return false;
    // Capture ownership before the first write so a partial failure is restorable.
    for (std::size_t i{}; i < kFields.size(); ++i) {
        if (!Write(c, manager, c.offsets[i], kDistances[i])) {
            static_cast<void>(Restore(c, runtime, manager));
            return false;
        }
    }
    if (Refresh(c, runtime, manager)) { c.applied = true; return true; }
    static_cast<void>(Restore(c, runtime, manager));
    return false;
}
CabbirdStatusV1 CABBIRD_CALL GameWork(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const Runtime runtime(*api);
        if (!Bind(c, runtime)) { LogBinding(c); return Status(CABBIRD_STATUS_V1_UNAVAILABLE); }
        Object* manager{};
        if (!runtime.Invoke(c.getManager, nullptr, nullptr, &manager)) return Status(CABBIRD_STATUS_V1_FAILED);
        const bool ok = c.running.load() ? Apply(c, runtime, manager) : Restore(c, runtime, manager);
        if (!ok) LogApply(c);
        return ok ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* user) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        c.running.store(false);
        if (!c.owner) return Ok();
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, GameWork, &c);
        if (!Succeeded(status)) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(c.text.Text(
            "log.restore", "Special Kibo Markers: the original native marker range could not be restored.")));
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Update(void* user, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        const auto now = std::chrono::steady_clock::now();
        if (!c.running.load() || now < c.nextUpdate) return;
        c.nextUpdate = now + std::chrono::milliseconds(250);
        static_cast<void>(c.il2cpp->with_runtime(c.il2cpp->user, GameWork, &c));
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->read_memory || !c->core->write_memory ||
            !c->il2cpp || !c->il2cpp->with_runtime ||
            !c->metadata || !c->metadata->resolve_method || !c->metadata->resolve_instance_field ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* user) noexcept {
    try { static_cast<Context*>(user)->running.store(true); return Ok(); }
    catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* user, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        c.running.store(false);
        // The host invokes Cleanup in Game before this Lifecycle callback.
        if (c.owner) return Status(CABBIRD_STATUS_V1_FAILED);
        const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
        c.cleanup = {};
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* user) noexcept { try { delete static_cast<Context*>(user); } catch (...) {} }
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) || descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    descriptor->id = StringView("cabbird.special-kibo-markers");
    descriptor->name = StringView("Special Kibo Markers");
    descriptor->author = StringView("Cabbird"); descriptor->version = StringView("1.0.0");
    descriptor->on_load = Load; descriptor->on_start = Start; descriptor->on_stop = Stop;
    descriptor->on_unload = Unload; descriptor->on_update = Update; descriptor->on_draw = nullptr;
    return Ok();
}
