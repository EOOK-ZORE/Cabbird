// Plugin origin: Uiharu.
// Source: https://github.com/CarolBcsi/Cabbird/tree/205ff48
// Scales global game speed by setting UnityEngine.Time.timeScale while enabled.
// The factor and enabled state persist across restarts. No compatibility profile
// is needed: the method is resolved by name from the live IL2CPP metadata.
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
#include <memory>
#include <optional>
#include <string_view>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Runtime = cabbird::sdk::il2cpp::Context;

constexpr float kMinimumFactor = 0.1f, kMaximumFactor = 20.0f, kDefaultFactor = 2.0f;

struct Settings {
    int enabled{0};
    float factor{kDefaultFactor};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Settings, enabled, factor)

Json Schema() {
    Json f = {{"type", "number"}, {"minimum", kMinimumFactor}, {"maximum", kMaximumFactor}};
    return ObjectSchema({{"enabled", ToggleSchema()}, {"factor", f}});
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && std::isfinite(s.factor) && s.factor >= kMinimumFactor && s.factor <= kMaximumFactor;
}

struct ScaleOverride {
    float original;
    float applied;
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
    const Method* set_scale{};
    const Method* get_scale{};
    std::atomic_bool enabled{false}; // Effective, never serialized.
    bool previous_enabled{}; // Game domain only.
    std::atomic<float> factor{kDefaultFactor};
    std::atomic_bool refresh{false};
    // Game domain only, including the stop cleanup callback.
    std::optional<ScaleOverride> scale_override;
    bool apply_requested{true};
    std::chrono::steady_clock::time_point nextApply{};
    std::atomic_bool apply_failure_logged{}, save_failure_logged{}, draw_failure_logged{}, restore_failure_logged{},
        cleanup_failure_logged{};
};

void LogOnce(Context& c, std::atomic_bool& reported, std::string_view key, std::string_view english) noexcept {
    if (!c.core || !c.core->log || reported.exchange(true)) return;
    try { c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(c.text.Text(key, english))); }
    catch (...) {}
}

bool Resolve(Runtime& runtime, Context& c) noexcept {
    if (c.set_scale) return true;
    using Il2CppClass = cabbird::sdk::il2cpp::Il2CppClass;
    const auto* time = runtime.FindClassAnyImage("UnityEngine", "Time");
    if (!time) return false;
    const auto* set_scale = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(time), "set_timeScale", {"System.Single"});
    const auto* get_scale = runtime.FindMethodBySignature(const_cast<Il2CppClass*>(time), "get_timeScale", {});
    if (!set_scale || !get_scale) return false;
    c.set_scale = set_scale;
    c.get_scale = get_scale;
    return true;
}

bool ReadScale(Runtime& runtime, const CabbirdIl2CppApiV1* api, const Method* method, float& value) noexcept {
    if (!method) return false;
    Object* boxed{};
    if (!runtime.Invoke(method, nullptr, nullptr, &boxed) || !boxed) return false;
    const auto* unboxed = static_cast<const float*>(api->il2cpp_object_unbox(boxed));
    if (!unboxed) return false;
    value = *unboxed;
    return true;
}

bool WriteScale(Runtime& runtime, const Method* method, const float value) noexcept {
    float argument = value;
    void* arguments[]{&argument};
    Object* ignored{};
    return runtime.Invoke(method, nullptr, arguments, &ignored);
}

CabbirdStatusV1 CABBIRD_CALL Apply(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(*api);
        if (!Resolve(runtime, c)) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        float scale{};
        if (!ReadScale(runtime, api, c.get_scale, scale)) return Status(CABBIRD_STATUS_V1_FAILED);
        // The game owns any value other than the one we last wrote, including a pause.
        if (c.scale_override && scale != c.scale_override->applied) c.scale_override.reset();
        if (!c.apply_requested || !std::isfinite(scale) || scale <= 0.0f) return Ok();

        const float requested = c.factor.load();
        if (scale != requested) {
            const float original = c.scale_override ? c.scale_override->original : scale;
            if (!WriteScale(runtime, c.set_scale, requested)) return Status(CABBIRD_STATUS_V1_FAILED);
            c.scale_override = ScaleOverride{original, requested};
        }
        c.apply_requested = false;
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!c.scale_override) return Ok();
        Runtime runtime(*api);
        float scale{};
        if (!ReadScale(runtime, api, c.get_scale, scale)) return Status(CABBIRD_STATUS_V1_FAILED);
        if (scale == c.scale_override->applied && !WriteScale(runtime, c.set_scale, c.scale_override->original))
            return Status(CABBIRD_STATUS_V1_FAILED);
        c.scale_override.reset();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 BindFeatureHotkeys(Context& c, const CabbirdHostApiV1* host) {
    return c.hotkeys.Bind(host, c.text, {{
        "enabled", "settings.enabled", "Scale global speed",
        [&c] { std::scoped_lock lock(c.settings_mutex); return c.settings.enabled != 0; },
        [&c](bool value, bool transient) {
            if (transient) { c.enabled.store(value); return; }
            std::scoped_lock lock(c.settings_mutex);
            c.settings.enabled = value;
            c.enabled.store(value);
            c.refresh.store(true);
            if (!c.config.Queue(Json(c.settings)))
                LogOnce(c, c.save_failure_logged, "log.save_failed", "Global speed settings could not be queued for saving.");
        }, {}, {}
    }});
}

// The host runs this cleanup on the Game domain before Lifecycle Stop().
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
    c.enabled.store(false);
    if (!c.scale_override) return Ok();
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
    if (!Succeeded(status)) LogOnce(c, c.cleanup_failure_logged, "log.restore_failed",
        "Global speed could not restore the normal time scale.");
    return status;
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        { std::scoped_lock lock(c.settings_mutex); c.enabled.store(c.settings.enabled != 0); }
        static_cast<void>(c.hotkeys.Update());
        const bool effective = c.enabled.load();
        if (effective != c.previous_enabled) { c.previous_enabled = effective; c.refresh.store(true); }
        if (c.refresh.exchange(false)) {
            c.apply_requested = true;
            c.nextApply = {};
        }
        if (!c.enabled.load()) {
            if (!c.scale_override) return;
            // Retried every tick until it succeeds; clearing the flag first would strand the
            // scaled time scale for the rest of the session.
            const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
            if (!Succeeded(status))
                LogOnce(c, c.restore_failure_logged, "log.restore_failed", "Global speed could not restore the normal time scale.");
            return;
        }
        if (!c.apply_requested && !c.scale_override) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < c.nextApply) return;
        c.nextApply = now + std::chrono::milliseconds(500);
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Apply, &c);
        if (!Succeeded(status))
            LogOnce(c, c.apply_failure_logged, "log.apply_failed", "Global speed could not set time scale.");
    } catch (...) { auto& c = *static_cast<Context*>(raw); LogOnce(c, c.apply_failure_logged, "log.apply_failed", "Global speed could not set time scale."); }
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Scale global speed")), &s.enabled);
    ui->slider_float(ui->user, StringView(c.text.Text("settings.factor", "Speed factor")), &s.factor, kMinimumFactor, kMaximumFactor);
    if (ui->button(ui->user, StringView(c.text.Text("settings.reset", "Reset to normal")), 0.0f, 0.0f)) {
        s.enabled = 0;
        s.factor = kDefaultFactor;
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
            c.factor.store(c.settings.factor);
            c.refresh.store(true);
            if (!c.config.Queue(Json(c.settings)))
                LogOnce(c, c.save_failure_logged, "log.save_failed", "Global speed settings could not be queued for saving.");
        }
    } catch (...) { auto& c = *static_cast<Context*>(raw); c.hotkeys.CancelCapture(); LogOnce(c, c.draw_failure_logged, "log.draw_failed", "Global speed window update failed."); }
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
        const auto status = c->config.Bind(host, "global-speed-settings", Schema());
        if (!Succeeded(status)) return status;
        try { if (const auto json = c->config.Read()) { const auto loaded = json->get<Settings>(); if (Valid(loaded)) c->settings = loaded; } }
        catch (...) {}
        c->enabled.store(c->settings.enabled);
        c->factor.store(c->settings.factor);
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
        const auto title = c.text.Text("window.title", "Global Speed");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("global-speed");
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
          StringView("uiharu.global-speed"), StringView("Global Speed"), StringView("Uiharu"), StringView("1.0.0"),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
