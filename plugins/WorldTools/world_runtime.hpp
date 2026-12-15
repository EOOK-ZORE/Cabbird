#pragma once

// Feature behavior ported from CabbirdAP/Kibo and CarolBcsi/Kibo (AGPL-3.0-only).
// Algorithms and ownership live in C++; xlua::Values only calls existing game
// business functions and accesses their values. No plugin source is evaluated.
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <utility>

namespace cabbird::plugins::world {
using native::Object;
using native::Runtime;
using native::Require;
using Clock = std::chrono::steady_clock;
using Handle = CabbirdIl2CppGCHandleV1;

inline Object* Target(Runtime& r, Handle handle) {
    return handle ? r.Api().v1.il2cpp_gchandle_get_target(handle) : nullptr;
}
inline void Retain(Runtime& r, Handle& handle, Object* object = nullptr) {
    const auto next = object ? r.Api().v1.il2cpp_gchandle_new(object, false) : nullptr;
    Require(!object || next, "World object GC handle unavailable");
    if (handle) r.Api().v1.il2cpp_gchandle_free(handle);
    handle = next;
}
inline Object* First(const std::vector<Object*>& values) { return values.empty() ? nullptr : values.front(); }
inline Object* RawGet(xlua::Values& v, Object* table, std::string_view key) {
    return First(v.Call(v.GetGlobal("rawget"), {table, v.String(key)}));
}
inline void RawSet(xlua::Values& v, Object* table, std::string_view key, Object* value) {
    v.Call(v.GetGlobal("rawset"), {table, v.String(key), value});
}
inline bool Same(Runtime& r, Object* a, Object* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (r.TypeName(a) == "XLua.LuaTable" || r.TypeName(a) == "XLua.LuaFunction")
        return r.Value<bool>(r.Invoke(r.Method("XLua.LuaBase", "Equals", "System.Boolean", {"System.Object"}), a, {b}));
    return r.Value<bool>(r.Invoke(r.Method("System.Object", "ReferenceEquals", "System.Boolean",
        {"System.Object", "System.Object"}, true), nullptr, {a, b}));
}

inline constexpr std::string_view GameTime = "Lens.Gameplay.Modules.Azur.GameTime";
inline constexpr std::string_view CameraManager = "Lens.Framework.Managers.CameraManager";
inline constexpr std::string_view DamageUi = "Lens.Gameplay.Modules.BigWorld.UI.UIManager";
inline constexpr std::string_view AzurWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
inline constexpr std::string_view HudManager = "Lens.Gameplay.Modules.Azur.WorldHud.WorldHudManager";
inline constexpr std::string_view UiManager = "Azur.Gameplay.UI.UIManager";

inline void SetCameraFlag(Runtime& r, std::string_view name, bool value) {
    r.StaticSet(r.Field(CameraManager, name, "System.Boolean", true), value);
}

inline constexpr std::array CameraFlags{
    "lookAtCameraIgnore", "huizhengIgnore", "timelineIgnore", "herotimelineIgnore",
    "pettimelineIgnore", "petTogetherSkillIgnore", "switchFovTimelineIgnore",
    "petZhihuiIgnore", "breakIgnore", "resetIgnore", "bossParametersIgnore"};

struct Environment {
    std::optional<float> time;
    std::array<std::optional<bool>, CameraFlags.size()> camera;
    std::optional<bool> damage;
    Handle ui_camera{}, hud{};
    std::int32_t ui_mask{};
    bool mask_written{}, hud_hidden{};

    void Time(Runtime& r, bool enabled, std::uint32_t minutes) {
        if (!enabled && !time) return;
        const auto* get = r.Method(GameTime, "GetTimeOfDayTickFactor", "System.Single", {}, true);
        const auto* set = r.Method(GameTime, "SetTimeOfDayTickFactor", "System.Void", {"System.Single"}, true);
        const auto current = r.Value<float>(r.Invoke(get));
        if (enabled) {
            if (!time || current != 0.0f) time = current;
            float factor{}, minute = static_cast<float>(std::min(minutes, 1439u));
            r.Invoke(set, nullptr, {&factor});
            r.Invoke(r.Method(GameTime, "SetVirTimeWithMinute", "System.Void", {"System.Single"}, true), nullptr, {&minute});
        } else {
            if (current == 0.0f) { auto saved = *time; r.Invoke(set, nullptr, {&saved}); }
            time.reset();
        }
    }
    void Camera(Runtime& r, bool enabled) {
        if (!enabled && std::none_of(camera.begin(), camera.end(), [](auto& x) { return x.has_value(); })) return;
        auto* cls = r.Class(CameraManager);
        std::size_t available{};
        for (std::size_t i{}; i < CameraFlags.size(); ++i) {
            if (!enabled && !camera[i]) continue;
            auto* field = r.TryField(cls, CameraFlags[i], "System.Boolean", true);
            if (!field) { Require(!camera[i], "An owned camera flag changed its metadata shape"); continue; }
            ++available;
            const auto current = r.Static<bool>(field);
            if (enabled) {
                if (!camera[i] || !current) camera[i] = current;
                SetCameraFlag(r, CameraFlags[i], true);
            } else {
                if (current) SetCameraFlag(r, CameraFlags[i], *camera[i]);
                camera[i].reset();
            }
        }
        Require(!enabled || available != 0, "Camera controls unavailable");
    }
    void Damage(Runtime& r, bool enabled) {
        if (!enabled && !damage) return;
        const auto current = r.Value<bool>(r.Invoke(r.Method(DamageUi, "get_s_damage_text_show", "System.Boolean", {}, true)));
        const auto* set = r.Method(DamageUi, "SetDamageTextState", "System.Void", {"System.Boolean"}, true);
        if (enabled) {
            if (!damage || current) damage = current;
            bool value{}; r.Invoke(set, nullptr, {&value});
        } else {
            if (!current) { auto saved = *damage; r.Invoke(set, nullptr, {&saved}); }
            damage.reset();
        }
    }
    void RestoreUi(Runtime& r) {
        if (mask_written) {
            auto* camera_object = Target(r, ui_camera);
            Require(camera_object != nullptr, "Owned UI camera is unavailable");
            const auto mask = r.Value<std::int32_t>(r.Invoke(r.Method("UnityEngine.Camera", "get_cullingMask", "System.Int32"), camera_object));
            if (mask == 0) r.Invoke(r.Method("UnityEngine.Camera", "set_cullingMask", "System.Void", {"System.Int32"}), camera_object, {&ui_mask});
            mask_written = false;
        }
        if (hud_hidden) {
            auto* hud_object = Target(r, hud);
            Require(hud_object != nullptr, "Owned HUD manager is unavailable");
            bool visible = true;
            r.Invoke(r.Method(HudManager, "SetAllVisible", "System.Void", {"System.Boolean", "System.String"}), hud_object,
                {&visible, r.String("CabbirdWorldTools")});
            hud_hidden = false;
        }
        Retain(r, ui_camera); Retain(r, hud);
    }
    void Ui(Runtime& r, bool enabled) {
        if (!enabled) { RestoreUi(r); return; }
        auto* camera_object = r.Invoke(r.Method(CameraManager, "get_uiCamera", "UnityEngine.Camera", {}, true));
        auto* hud_object = r.Invoke(r.Method(AzurWorld, "get_HUDMgr", "Lens.Gameplay.Modules.Azur.WorldHud.WorldHudManager", {}, true));
        Require(camera_object && hud_object, "Game interface is unavailable");
        if (Target(r, ui_camera) != camera_object || Target(r, hud) != hud_object) {
            RestoreUi(r);
            Retain(r, ui_camera, camera_object); Retain(r, hud, hud_object);
        }
        const auto current = r.Value<std::int32_t>(r.Invoke(r.Method("UnityEngine.Camera", "get_cullingMask", "System.Int32"), camera_object));
        if (!mask_written || current != 0) ui_mask = current;
        std::int32_t hidden{};
        r.Invoke(r.Method("UnityEngine.Camera", "set_cullingMask", "System.Void", {"System.Int32"}), camera_object, {&hidden});
        mask_written = true;
        if (!hud_hidden) {
            bool visible{};
            r.Invoke(r.Method(HudManager, "SetAllVisible", "System.Void", {"System.Boolean", "System.String"}), hud_object,
                {&visible, r.String("CabbirdWorldTools")});
            hud_hidden = true;
        }
    }
    std::string Apply(Runtime& r, bool lock_time, std::uint32_t minutes, bool no_camera, bool hide_damage, bool hide_ui) {
        std::string error;
        const auto apply = [&](std::string_view operation, auto&& work) {
            try { work(); } catch (const std::exception& e) {
                if (!error.empty()) error += "; "; error += operation; error += ": "; error += e.what();
            }
        };
        apply("time", [&] { Time(r, lock_time, minutes); });
        apply("camera", [&] { Camera(r, no_camera); });
        apply("damage", [&] { Damage(r, hide_damage); });
        apply("interface", [&] { Ui(r, hide_ui); });
        return error;
    }
};

// Standard managed delegates enqueue values into a managed synchronized Queue.
// They never contain plugin code pointers. A late server callback after Stop can
// only enqueue into its old, managed-owned queue; native state no longer reads it.
struct Inbox {
    Handle queue{}, callback{};
    void Create(Runtime& r) {
        if (queue) return;
        auto* storage = r.New("System.Collections.Queue");
        auto* synchronized = r.Invoke(r.Method("System.Collections.Queue", "Synchronized", "System.Collections.Queue",
            {"System.Collections.Queue"}, true), nullptr, {storage});
        auto* delegate_type = r.GenericType("System.Action`1", {"System.Object"});
        Require(delegate_type != nullptr, "Managed Action<Object> is unavailable");
        auto* value = r.Invoke(r.Method("System.Delegate", "CreateDelegate", "System.Delegate",
            {"System.Type", "System.Object", "System.String"}, true), nullptr,
            {delegate_type, synchronized, r.String("Enqueue")});
        Require(value != nullptr, "Managed world callback is unavailable");
        // This closed delegate shape, not an assumed Delegate memory layout,
        // determines how the engine translates the game's callback argument.
        r.Method(r.Api().v1.il2cpp_object_get_class(value), "Invoke", "System.Void", {"System.Object"});
        Retain(r, queue, synchronized); Retain(r, callback, value);
    }
    Object* Pop(Runtime& r) {
        auto* storage = Target(r, queue);
        if (!storage) return nullptr;
        const auto count = r.Value<std::int32_t>(r.Invoke(r.Method("System.Collections.Queue", "get_Count", "System.Int32"), storage));
        Require(count >= 0 && count <= 4096, "World callback queue exceeds its limit");
        return count ? r.Invoke(r.Method("System.Collections.Queue", "Dequeue", "System.Object"), storage) : nullptr;
    }
    void Reset(Runtime& r) { Retain(r, callback); Retain(r, queue); }
};
} // namespace cabbird::plugins::world
