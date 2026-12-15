// Plugin origin: Uiharu.
// Source: https://github.com/CarolBcsi/Cabbird/tree/205ff48
// Unlocks the Unity frame rate by setting Application.targetFrameRate and
// disabling QualitySettings.vSyncCount while enabled. No compatibility profile
// is needed: the methods are resolved by name from the live IL2CPP metadata.
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/config_save_queue.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string_view>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Runtime = cabbird::sdk::il2cpp::Context;

constexpr float kMinimumFps = 0.0f, kMaximumFps = 1000.0f, kDefaultFps = 240.0f;

struct Settings {
    int enabled{0};
    float fps{kDefaultFps};
    float limitedFps{kDefaultFps};
    bool operator==(const Settings&) const = default;
};
void to_json(Json& json, const Settings& settings) {
    json = {{"enabled", settings.enabled}, {"fps", settings.fps}, {"limitedFps", settings.limitedFps}};
}
void from_json(const Json& json, Settings& settings) {
    settings.enabled = json.at("enabled").get<int>();
    settings.fps = json.at("fps").get<float>();
    settings.limitedFps = json.value("limitedFps", settings.fps >= 1.f ? settings.fps : kDefaultFps);
}

Json Schema() {
    Json fps = {{"type", "number"}, {"minimum", kMinimumFps}, {"maximum", kMaximumFps}};
    auto schema = ObjectSchema({{"enabled", ToggleSchema()}, {"fps", fps}, {"limitedFps", NumberSchema(1, kMaximumFps)}});
    schema["required"] = {"enabled", "fps"}; // Keep existing schema-2 documents readable.
    return schema;
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && std::isfinite(s.fps) && s.fps >= kMinimumFps && s.fps <= kMaximumFps &&
        Range(s.limitedFps, 1, kMaximumFps);
}

// Resolved once per generation: the metadata walk costs more than the two writes it feeds.
struct Methods {
    const Method* set_target{};
    const Method* set_vsync{};
    const Method* get_target{};
    const Method* get_vsync{};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    std::mutex settings_mutex;
    const CabbirdUiServiceV1* ui{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    Settings settings;
    Methods methods;
    std::atomic_bool enabled{false}; // Effective, never serialized.
    bool previous_enabled{}; // Game domain only.
    float previous_fps{kDefaultFps};
    std::atomic<float> fps{kDefaultFps};
    std::atomic<std::int32_t> original_target{-1};
    std::atomic<std::int32_t> original_vsync{1};
    // Originals are usable only after BOTH reads succeeded; a failed capture retries on the next
    // apply instead of latching a guess that the restore would then write back.
    std::atomic_bool originals_known{false};
    std::atomic_bool applied{false};
    std::atomic_bool refresh{false};
    std::chrono::steady_clock::time_point nextApply{};
    std::atomic_bool apply_failure_logged{}, save_failure_logged{}, draw_failure_logged{}, restore_failure_logged{},
        cleanup_failure_logged{};
};

void LogOnce(Context& c, std::atomic_bool& reported, std::string_view key, std::string_view english) noexcept {
    if (!c.core || !c.core->log || reported.exchange(true)) return;
    try { c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(c.text.Text(key, english))); }
    catch (...) {}
}

bool Resolve(Runtime& runtime, Methods& methods) noexcept {
    if (methods.set_target && methods.set_vsync) return true;
    using Il2CppClass = cabbird::sdk::il2cpp::Il2CppClass;
    const auto* app = runtime.FindClassAnyImage("UnityEngine", "Application");
    const auto* quality = runtime.FindClassAnyImage("UnityEngine", "QualitySettings");
    if (!app || !quality) return false;
    const auto* set_target = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(app), "set_targetFrameRate", {"System.Int32"});
    const auto* set_vsync = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(quality), "set_vSyncCount", {"System.Int32"});
    const auto* get_target = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(app), "get_targetFrameRate", {});
    const auto* get_vsync = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(quality), "get_vSyncCount", {});
    if (!set_target || !set_vsync || !get_target || !get_vsync) return false;
    methods = {set_target, set_vsync, get_target, get_vsync};
    return true;
}

bool ReadProperty(Runtime& runtime, const CabbirdIl2CppApiV1* api, const Method* method,
                  std::int32_t& value) noexcept {
    if (!method) return false;
    Object* boxed{};
    if (!runtime.Invoke(method, nullptr, nullptr, &boxed) || !boxed) return false;
    const auto* unboxed = static_cast<const std::int32_t*>(api->il2cpp_object_unbox(boxed));
    if (!unboxed) return false;
    value = *unboxed;
    return true;
}

bool WriteProperty(Runtime& runtime, const Method* method, const std::int32_t value) noexcept {
    std::int32_t argument = value;
    void* arguments[]{&argument};
    Object* ignored{};
    return runtime.Invoke(method, nullptr, arguments, &ignored);
}

CabbirdStatusV1 CABBIRD_CALL Apply(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(*api);
        if (!Resolve(runtime, c.methods)) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        if (!c.originals_known.load(std::memory_order_acquire)) {
            std::int32_t target{}, vsync{};
            if (!ReadProperty(runtime, api, c.methods.get_target, target) ||
                !ReadProperty(runtime, api, c.methods.get_vsync, vsync))
                return Status(CABBIRD_STATUS_V1_FAILED);
            c.original_target.store(target);
            c.original_vsync.store(vsync);
        }
        // Unity treats 0 as "use the platform default" and -1 as unlimited; anything below one
        // frame must not round down to 0 and silently re-enable the cap.
        const auto requested = c.fps.load();
        const std::int32_t target = requested < 1.0f ? -1 : static_cast<std::int32_t>(std::lround(requested));
        if (!WriteProperty(runtime, c.methods.set_target, target)) return Status(CABBIRD_STATUS_V1_FAILED);
        c.originals_known.store(true, std::memory_order_release);
        c.applied.store(true, std::memory_order_release);
        if (!WriteProperty(runtime, c.methods.set_vsync, 0)) return Status(CABBIRD_STATUS_V1_FAILED);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!c.originals_known.load(std::memory_order_acquire)) {
            // Nothing was ever changed, so there is no original to write back.
            c.applied.store(false, std::memory_order_release);
            return Ok();
        }
        Runtime runtime(*api);
        if (!Resolve(runtime, c.methods)) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        if (!WriteProperty(runtime, c.methods.set_target, c.original_target.load())) return Status(CABBIRD_STATUS_V1_FAILED);
        if (!WriteProperty(runtime, c.methods.set_vsync, c.original_vsync.load())) return Status(CABBIRD_STATUS_V1_FAILED);
        c.originals_known.store(false, std::memory_order_release);
        c.applied.store(false, std::memory_order_release);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 BindFeatureHotkeys(Context& c, const CabbirdHostApiV1* host) {
    return c.hotkeys.Bind(host, c.text, {{
        "enabled", "settings.enabled", "Unlock frame rate",
        [&c] { std::scoped_lock lock(c.settings_mutex); return c.settings.enabled != 0; },
        [&c](bool value, bool transient) {
            if (transient) { c.enabled.store(value); return; }
            std::scoped_lock lock(c.settings_mutex);
            c.settings.enabled = value;
            c.enabled.store(value);
            c.refresh.store(true);
            if (!c.config.Queue(Json(c.settings)))
                LogOnce(c, c.save_failure_logged, "log.save_failed", "FPS unlock settings could not be queued for saving.");
        }, {}, {}
    }, {
        "unlimited", "settings.unlimited", "Unlimited FPS",
        [&c] { std::scoped_lock lock(c.settings_mutex); return c.settings.fps < 1.f; },
        [&c](bool value, bool transient) {
            std::scoped_lock lock(c.settings_mutex);
            if (!transient) {
                if (c.settings.fps >= 1.f) c.settings.limitedFps = c.settings.fps;
                c.settings.fps = value ? 0.f : c.settings.limitedFps;
                c.refresh.store(true);
                if (!c.config.Queue(Json(c.settings)))
                    LogOnce(c, c.save_failure_logged, "log.save_failed", "FPS unlock settings could not be queued for saving.");
            }
            c.fps.store(value ? 0.f : c.settings.limitedFps);
        }, {}, {}
    }});
}

// Runs on Game under a lifecycle lease after ordinary callbacks were frozen, which is the only
// place a restore may call into IL2CPP once Stop() has started on the lifecycle domain.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
    c.enabled.store(false);
    if (!c.applied.load(std::memory_order_acquire) || !c.il2cpp) return Ok();
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
    if (!Succeeded(status)) LogOnce(c, c.cleanup_failure_logged, "log.restore_failed",
        "FPS unlock could not restore the normal frame rate.");
    return status;
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        { std::scoped_lock lock(c.settings_mutex); c.enabled.store(c.settings.enabled != 0); c.fps.store(c.settings.fps); }
        static_cast<void>(c.hotkeys.Update());
        const bool effective = c.enabled.load();
        if (effective != c.previous_enabled) { c.previous_enabled = effective; c.refresh.store(true); }
        const float effective_fps = c.fps.load();
        if (effective_fps != c.previous_fps) { c.previous_fps = effective_fps; c.refresh.store(true); }
        if (c.refresh.exchange(false)) c.nextApply = {};
        if (!c.enabled.load()) {
            if (!c.applied.load(std::memory_order_acquire)) return;
            // A failed restore is retried on the next tick: the setting is still "off", so
            // giving up here would leave the frame rate unlocked for the whole session.
            const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
            if (!Succeeded(status))
                LogOnce(c, c.restore_failure_logged, "log.restore_failed", "FPS unlock could not restore the normal frame rate.");
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < c.nextApply) return;
        c.nextApply = now + std::chrono::milliseconds(500);
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Apply, &c);
        if (!Succeeded(status))
            LogOnce(c, c.apply_failure_logged, "log.apply_failed", "FPS unlock could not set the target frame rate.");
    } catch (...) { auto& c = *static_cast<Context*>(raw); LogOnce(c, c.apply_failure_logged, "log.apply_failed", "FPS unlock could not set the target frame rate."); }
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Unlock frame rate")), &s.enabled);
    int unlimited = s.fps < 1.f;
    if (ui->checkbox(ui->user, StringView(c.text.Text("settings.unlimited", "Unlimited FPS")), &unlimited)) {
        if (s.fps >= 1.f) s.limitedFps = s.fps;
        s.fps = unlimited ? 0.f : s.limitedFps;
    }
    if (ui->slider_float(ui->user, StringView(c.text.Text("settings.fps", "Target FPS (0 = unlimited)")), &s.fps, kMinimumFps, kMaximumFps) && s.fps >= 1.f)
        s.limitedFps = s.fps;
    if (ui->button(ui->user, StringView(c.text.Text("settings.reset", "Reset to normal")), 0.0f, 0.0f)) {
        s.enabled = 0;
        s.fps = kDefaultFps;
        s.limitedFps = kDefaultFps;
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) { c.hotkeys.CancelCapture(); return; }
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) { c.hotkeys.CancelCapture(); return; }
        struct EndWindow { Context& c; ~EndWindow() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) { c.hotkeys.CancelCapture(); return; }
        std::scoped_lock lock(c.settings_mutex);
        const auto before = c.settings;
        DrawContent(c);
        c.hotkeys.Draw(c.ui);
        if (c.settings != before && Valid(c.settings)) {
            c.refresh.store(true);
            if (!c.config.Queue(Json(c.settings)))
                LogOnce(c, c.save_failure_logged, "log.save_failed", "FPS unlock settings could not be queued for saving.");
        }
    } catch (...) { auto& c = *static_cast<Context*>(raw); c.hotkeys.CancelCapture(); LogOnce(c, c.draw_failure_logged, "log.draw_failed", "FPS unlock window update failed."); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->ui || !c->ui->text || !c->ui->checkbox || !c->ui->slider_float || !c->ui->button || !c->il2cpp ||
            !c->il2cpp->with_runtime || !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->state || !c->windows->begin || !c->windows->end ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, "fps-unlock-settings", Schema());
        if (!Succeeded(status)) return status;
        try { if (const auto json = c->config.Read()) { const auto loaded = json->get<Settings>(); if (Valid(loaded)) c->settings = loaded; } }
        catch (...) {}
        c->enabled.store(c->settings.enabled);
        c->fps.store(c->settings.fps);
        const auto hotkeys = BindFeatureHotkeys(*c, host);
        if (!Succeeded(hotkeys)) return hotkeys;
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "FPS Unlock");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("fps-unlock");
        spec.title = StringView(title);
        spec.initial_width = 360; spec.initial_height = 180;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192;
        spec.default_open = 1;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.enabled.store(false);
        const bool hotkeys_saved = c.hotkeys.Stop();
        const bool settings_saved = c.config.Stop();
        auto result = hotkeys_saved && settings_saved ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else if (Succeeded(result)) result = status;
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
            else if (Succeeded(result)) result = status;
        }
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
          StringView("uiharu.fps-unlock"), StringView("FPS Unlock"), StringView("Uiharu"), StringView("1.0.0"),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
