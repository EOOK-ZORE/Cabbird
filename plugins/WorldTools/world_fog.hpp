#pragma once
#include "world_runtime.hpp"
#include <algorithm>

namespace cabbird::plugins::world {
struct Fog;
inline std::atomic<Fog*> active_fog{};
inline void CABBIRD_CALL FogGenerate(Object*, Object*, bool, const CabbirdMethodInfoV1*) noexcept;
inline void CABBIRD_CALL FogSetShow(Object*, bool, const CabbirdMethodInfoV1*) noexcept;
inline void CABBIRD_CALL FogSetEffectStatus(Object*, bool, const CabbirdMethodInfoV1*) noexcept;

// Native map masks query SceneStore directly; MapStore.unlockAllArea is no
// longer consumed here. Keep the game's node lifecycle and hide only its fog
// objects, without changing real area unlocks or server exploration progress.
struct Fog final {
    struct Entry {
        CabbirdUnityMethodHookInfoV1 info{sizeof(info)};
        const CabbirdMethodInfoV1* method{};
        std::uintptr_t original{};
    };
    const CabbirdUnityMethodHookServiceV1* hooks{};
    native::Cache* cache{};
    std::array<Entry, 3> entries;
    std::atomic_bool enabled{};

    static constexpr std::string_view Mask = "Lens.Gameplay.UI.MapAreaMaskNode";

    static void RefreshOpenMap(Runtime& r) {
        auto* name = r.String("pageBigMap"); // Game page identifier, not UI copy.
        if (!r.Value<bool>(r.Invoke(r.Method(UiManager, "IsPageShowed", "System.Boolean", {"System.String"}, true), nullptr, {name}))) return;
        auto* page = r.Invoke(r.Method(UiManager, "GetPage", "Azur.Gameplay.UI.Page", {"System.String"}, true), nullptr, {name});
        Require(page && r.Is(page, r.Class("Lens.Gameplay.UI.PageBigMap")), "The visible world map is unavailable");
        auto area = r.Read<std::int32_t>(page, "areaId", "System.Int32");
        r.Invoke(r.Method("Lens.Gameplay.UI.PageBigMap", "RebuildMapForArea", "System.Void", {"System.Int32"}), page, {&area});
    }
    void Prepare(Runtime& r, std::size_t index, std::string_view name,
                 std::initializer_list<std::string_view> parameters, void* detour) {
        auto& entry = entries[index];
        if (entry.info.handle.id) return;
        entry.method = r.Method(Mask, name, "System.Void", parameters);
        std::vector<CabbirdStringViewV1> views;
        for (const auto parameter : parameters) views.push_back(sdk::StringView(parameter));
        const auto label = "world-tools-fog-" + std::string(name);
        CabbirdUnityMethodHookRequestV1 request{};
        request.struct_size = sizeof(request);
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            sdk::StringView("GameAssembly.dll"), sdk::StringView(Mask), sdk::StringView(name),
            sdk::StringView("System.Void"), views.data(), views.size()};
        request.detour = detour; request.passthrough = &entry.original; request.label = sdk::StringView(label);
        active_fog.store(this);
        Require(sdk::Succeeded(hooks->create(hooks->user, &request, &entry.info)), "Map fog hook coverage is unavailable");
    }
    bool RefreshHooks() {
        for (auto& entry : entries) if (entry.info.handle.id &&
            !sdk::Succeeded(hooks->refresh(hooks->user, entry.info.handle))) {
            enabled.store(false);
            return false;
        }
        return true;
    }
    void Reveal(Runtime& r) {
        r.Field("Lens.Gameplay.UI.MapNodeBase", "go", "UnityEngine.GameObject");
        r.Method("UnityEngine.GameObject", "SetActive", "System.Void", {"System.Boolean"});
        r.Method("UnityEngine.Object", "op_Inequality", "System.Boolean", {"UnityEngine.Object", "UnityEngine.Object"}, true);
        Prepare(r, 0, "Generate", {"UnityEngine.Transform", "System.Boolean"}, reinterpret_cast<void*>(&FogGenerate));
        Prepare(r, 1, "SetShow", {"System.Boolean"}, reinterpret_cast<void*>(&FogSetShow));
        Prepare(r, 2, "SetEffectStatus", {"System.Boolean"}, reinterpret_cast<void*>(&FogSetEffectStatus));
        Require(RefreshHooks(), "Map fog hook dispatch coverage was lost");
        enabled.store(true);
        RefreshOpenMap(r);
    }
    bool ReleaseHooks() noexcept {
        enabled.store(false);
        bool success = true;
        for (auto& entry : entries) if (entry.info.handle.id) {
            const auto status = hooks->release(hooks->user, entry.info.handle);
            if (!sdk::Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) { success = false; continue; }
            entry.info = {sizeof(entry.info)};
        }
        if (success && active_fog.load() == this) active_fog.store(nullptr);
        return success;
    }
    bool Restore(Runtime& r, std::string& redraw_error) {
        redraw_error.clear();
        const bool visible = enabled.load() || std::any_of(entries.begin(), entries.end(), [](const Entry& entry) { return entry.info.handle.id != 0; });
        if (!ReleaseHooks()) return false;
        if (visible) {
            // Hook leases are drained and no unlock data was modified. A map
            // closing during teardown can redraw normally on its next opening.
            try { RefreshOpenMap(r); }
            catch (const std::exception& error) { redraw_error = std::string("Map fog redraw after hook removal: ") + error.what(); }
            catch (...) { redraw_error = "Map fog redraw after hook removal failed"; }
        }
        return true;
    }
    struct Invocation { Fog* fog; Object* node; };
    static CabbirdStatusV1 CABBIRD_CALL Hide(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
        try {
            if (!api) return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};
            auto& call = *static_cast<Invocation*>(raw);
            Runtime r(*api, call.fog->cache);
            auto* object = r.Ref(call.node, "go", "UnityEngine.GameObject");
            if (object && r.Value<bool>(r.Invoke(r.Method("UnityEngine.Object", "op_Inequality", "System.Boolean",
                {"UnityEngine.Object", "UnityEngine.Object"}, true), nullptr, {object, nullptr}))) {
                bool shown{};
                r.Invoke(r.Method("UnityEngine.GameObject", "SetActive", "System.Void", {"System.Boolean"}), object, {&shown});
            }
            return sdk::Ok();
        } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
    }
    void HideAfter(std::size_t index, Object* node, const CabbirdMethodInfoV1* method, CabbirdGenerationHandleV1 lease) {
        const auto& entry = entries[index];
        if (!enabled.load() || ((entry.info.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) && method != entry.method)) return;
        Invocation call{this, node};
        hooks->with_runtime(hooks->user, lease, Hide, &call);
    }
};

inline void CABBIRD_CALL FogGenerate(Object* self, Object* parent, bool mini, const CabbirdMethodInfoV1* method) noexcept {
    auto* fog = active_fog.load(); if (!fog) return;
    const auto original = reinterpret_cast<void(CABBIRD_CALL*)(Object*, Object*, bool, const CabbirdMethodInfoV1*)>(fog->entries[0].original);
    CabbirdGenerationHandleV1 lease{};
    if (!sdk::Succeeded(fog->hooks->begin_callback(fog->hooks->user, fog->entries[0].info.handle, &lease))) {
        try { if (original) original(self, parent, mini, method); } catch (...) {} return;
    }
    struct End { Fog* fog; CabbirdGenerationHandleV1 lease; ~End() { fog->hooks->end_callback(fog->hooks->user, lease); } } end{fog, lease};
    try { if (original) original(self, parent, mini, method); fog->HideAfter(0, self, method, lease); } catch (...) {}
}
inline void CABBIRD_CALL FogSetShow(Object* self, bool shown, const CabbirdMethodInfoV1* method) noexcept {
    auto* fog = active_fog.load(); if (!fog) return;
    const auto original = reinterpret_cast<void(CABBIRD_CALL*)(Object*, bool, const CabbirdMethodInfoV1*)>(fog->entries[1].original);
    CabbirdGenerationHandleV1 lease{};
    if (!sdk::Succeeded(fog->hooks->begin_callback(fog->hooks->user, fog->entries[1].info.handle, &lease))) {
        try { if (original) original(self, shown, method); } catch (...) {} return;
    }
    struct End { Fog* fog; CabbirdGenerationHandleV1 lease; ~End() { fog->hooks->end_callback(fog->hooks->user, lease); } } end{fog, lease};
    try { if (original) original(self, shown, method); fog->HideAfter(1, self, method, lease); } catch (...) {}
}
inline void CABBIRD_CALL FogSetEffectStatus(Object* self, bool shown, const CabbirdMethodInfoV1* method) noexcept {
    auto* fog = active_fog.load(); if (!fog) return;
    const auto original = reinterpret_cast<void(CABBIRD_CALL*)(Object*, bool, const CabbirdMethodInfoV1*)>(fog->entries[2].original);
    CabbirdGenerationHandleV1 lease{};
    if (!sdk::Succeeded(fog->hooks->begin_callback(fog->hooks->user, fog->entries[2].info.handle, &lease))) {
        try { if (original) original(self, shown, method); } catch (...) {} return;
    }
    struct End { Fog* fog; CabbirdGenerationHandleV1 lease; ~End() { fog->hooks->end_callback(fog->hooks->user, lease); } } end{fog, lease};
    try { if (original) original(self, shown, method); fog->HideAfter(2, self, method, lease); } catch (...) {}
}
} // namespace cabbird::plugins::world
