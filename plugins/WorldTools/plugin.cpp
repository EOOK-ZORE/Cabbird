// World utilities and automatic fishing migrated from CabbirdAP/Kibo and
// CarolBcsi/Kibo (AGPL-3.0-only). Only the public Cabbird SDK crosses the host
// boundary. All feature behavior and reversible state are owned by C++ on Game.
#include "world_fishing.hpp"
#include "world_actions.hpp"
#include "world_fog.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;

struct Settings final {
    int auto_fish{}, lock_time{}, no_camera{}, hide_damage{}, hide_ui{};
    std::uint32_t time_minutes{720};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Settings, auto_fish, lock_time, no_camera, hide_damage, hide_ui, time_minutes)

Json Schema() {
    return ObjectSchema({{"auto_fish", ToggleSchema()}, {"lock_time", ToggleSchema()},
        {"no_camera", ToggleSchema()}, {"hide_damage", ToggleSchema()}, {"hide_ui", ToggleSchema()},
        {"time_minutes", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1439}}}});
}
bool Valid(const Settings& s) {
    return Toggle(s.auto_fish) && Toggle(s.lock_time) && Toggle(s.no_camera) &&
        Toggle(s.hide_damage) && Toggle(s.hide_ui) && s.time_minutes <= 1439;
}

using world::Action;

struct Context final {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::mutex mutex;
    Settings settings;
    std::string action_error, environment_error, fishing_error;
    std::uint32_t caught{};
    std::atomic<bool> running{}, ready{};
    std::atomic<Action> action{Action::None};
    // Only runtime-owned metadata and SDK GC handles survive a Game callback.
    native::Cache metadata;
    world::Environment environment;
    world::Fishing fishing;
    world::PortablePages pages;
    world::Fog fog;
    bool initialized{};
    Settings applied;
    Settings effective;
    std::string last_diagnostic;
    std::chrono::steady_clock::time_point next_tick{}, next_environment{};
};

void Log(Context& c, std::string_view detail) noexcept {
    try {
        if (c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(detail));
    } catch (...) {}
}
void Diagnostic(Context& c, std::string_view detail) noexcept {
    try {
        if (detail == c.last_diagnostic) return;
        c.last_diagnostic.assign(detail);
        Log(c, std::string("WorldTools: ").append(detail));
    } catch (...) {}
}

std::string ErrorText(Context& c, std::string_view result) {
    if (result.starts_with("ERR|")) result.remove_prefix(4);
    const auto code = result.substr(0, result.find('|'));
    if (code == "in_battle") return c.text.Text("error.in_battle", "Leave combat before using star healing");
    if (code == "no_healing_charge") return c.text.Text("error.no_healing_charge", "Star healing has no charge or is not unlocked");
    if (code == "no_weather") return c.text.Text("error.no_weather", "This scene has no alternate weather");
    if (code == "no_bait") return c.text.Text("error.no_bait", "Select fishing bait with remaining stock");
    if (code == "bait_mismatch") return c.text.Text("error.bait_mismatch", "Select bait suitable for this fishing spot");
    return c.text.Text("error.unavailable", "This operation is unavailable in the current scene");
}

void QueueAction(Context& c, Action action) {
    if (!c.ready.load()) return;
    Action expected = Action::None;
    static_cast<void>(c.action.compare_exchange_strong(expected, action));
}

CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    std::vector<FeatureHotkeys::Entry> entries;
    const auto toggle = [&](const char* id, const char* key, const char* english, int Settings::*member) {
        entries.push_back({id, key, english,
            [&c, member] { std::scoped_lock lock(c.mutex); return c.settings.*member != 0; },
            [&c, member](bool value, bool transient) {
                c.effective.*member = value;
                if (!transient) {
                    std::scoped_lock lock(c.mutex); c.settings.*member = value;
                    if (!c.config.Queue(Json(c.settings))) Log(c, "WorldTools settings could not be queued for saving");
                }
            }, {}});
    };
    toggle("fishing", "settings.fishing", "Automatic fishing", &Settings::auto_fish);
    toggle("lock-time", "settings.lock_time", "Lock time of day", &Settings::lock_time);
    toggle("combat-camera", "settings.no_camera", "Disable combat camera changes", &Settings::no_camera);
    toggle("damage-numbers", "settings.hide_damage", "Hide damage numbers", &Settings::hide_damage);
    toggle("game-interface", "settings.hide_ui", "Hide game interface", &Settings::hide_ui);
    const auto action = [&](const char* id, const char* key, const char* english, Action command) {
        entries.push_back({id, key, english, {}, {}, [&c, command] { QueueAction(c, command); }});
    };
    action("weather", "action.weather", "Next weather", Action::Weather);
    action("healing", "action.heal", "Star healing", Action::Heal);
    action("fog", "action.fog", "Reveal map fog", Action::Fog);
    action("outlines", "action.outline", "Toggle gathering outlines", Action::Outline);
    action("shop", "page.shop", "Shop", Action::Shop);
    action("entrust-shop", "page.entrust_shop", "Entrust shop", Action::EntrustShop);
    action("cooking", "page.cook", "Cooking", Action::Cook);
    action("mail", "page.mail", "Mail", Action::Mail);
    action("formation", "page.formation", "Formation", Action::Formation);
    action("kibo-box", "page.pet_box", "Kibo box", Action::PetBox);
    action("home-center", "page.home_center", "Home center", Action::HomeCenter);
    action("home-research", "page.home_science", "Home research", Action::HomeScience);
    action("quick-crafting", "page.quick_product", "Quick crafting", Action::QuickProduct);
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}

CabbirdStatusV1 CABBIRD_CALL GameTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        native::Runtime runtime(*api, &c.metadata);
        c.initialized = true;
        if (!c.pages.RefreshHook()) Diagnostic(c, "Formation hook dispatch coverage was lost");
        if (!c.fog.RefreshHooks()) Diagnostic(c, "Map fog hook dispatch coverage was lost");
        c.ready.store(true);
        const Settings s = c.effective;
        const auto now = std::chrono::steady_clock::now();
        if (s != c.applied || now >= c.next_environment) {
            c.next_environment = now + std::chrono::milliseconds(1500);
            const auto detail = c.environment.Apply(runtime, s.lock_time != 0, s.time_minutes,
                s.no_camera != 0, s.hide_damage != 0, s.hide_ui != 0);
            if (!detail.empty()) Diagnostic(c, detail);
            { std::scoped_lock lock(c.mutex);
              c.environment_error = detail.empty() ? std::string{} : ErrorText(c, detail); }
            c.applied = s;
        }
        if (s.auto_fish || c.fishing.wait.table || c.fishing.loop.table || c.fishing.wait_events.queue || c.fishing.loop_events.queue) {
            std::string detail;
            try {
                xlua::Values values(runtime);
                c.fishing.Tick(runtime, values, s.auto_fish != 0, now);
                detail = c.fishing.note;
            } catch (const std::exception& error) { detail = error.what(); Diagnostic(c, detail); }
            std::scoped_lock lock(c.mutex);
            c.caught = c.fishing.caught;
            c.fishing_error = detail.empty() ? std::string{} : ErrorText(c, detail);
        }
        const auto action = c.action.exchange(Action::None);
        if (action != Action::None) {
            std::string detail;
            try {
                if (action == Action::Weather) world::NextWeather(runtime);
                else if (action == Action::Fog) c.fog.Reveal(runtime);
                else {
                    xlua::Values values(runtime);
                    if (action == Action::Heal) world::StarHeal(runtime, values);
                    else if (action == Action::Outline) values.CallMethod(values.GetGlobal("L_PlayerManager"), "switchCollectGizmos");
                    else c.pages.Open(runtime, values, action);
                }
            } catch (const std::exception& error) { detail = error.what(); Diagnostic(c, detail); }
            std::scoped_lock lock(c.mutex);
            c.action_error = detail.empty() ? std::string{} : ErrorText(c, detail);
        }
        return Ok();
    } catch (const std::exception& error) {
        Diagnostic(*static_cast<Context*>(raw), error.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        Diagnostic(*static_cast<Context*>(raw), "Game update failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        native::Runtime runtime(*api, &c.metadata);
        bool success = c.pages.ReleaseHook();
        try {
            std::string redraw_error;
            if (!c.fog.Restore(runtime, redraw_error)) success = false;
            if (!redraw_error.empty()) Diagnostic(c, redraw_error);
        }
        catch (const std::exception& error) { Diagnostic(c, error.what()); success = false; }
        const auto detail = c.environment.Apply(runtime, false, 720, false, false, false);
        if (!detail.empty()) { Diagnostic(c, detail); success = false; }
        if (c.fishing.wait.table || c.fishing.loop.table || c.fishing.wait_events.queue ||
            c.fishing.loop_events.queue || !c.pages.cooking.empty()) {
            try {
                xlua::Values values(runtime);
                try { c.fishing.Stop(runtime, values); }
                catch (const std::exception& error) { Diagnostic(c, error.what()); success = false; }
                try { c.pages.RestoreCooking(runtime, values); }
                catch (const std::exception& error) { Diagnostic(c, error.what()); success = false; }
            } catch (const std::exception& error) { Diagnostic(c, error.what()); success = false; }
        }
        if (!success) return Status(CABBIRD_STATUS_V1_FAILED);
        c.initialized = false;
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        c.ready.store(false);
        c.action.store(Action::None);
        if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
        return c.initialized ? c.il2cpp->with_runtime_v2(c.il2cpp->user, Restore, &c) : Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load()) return;
        { std::scoped_lock lock(c.mutex); c.effective = c.settings; }
        CabbirdWindowStateV1 window{sizeof(window)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &window)) || !window.open)
            c.hotkeys.CancelCapture();
        static_cast<void>(c.hotkeys.Update());
        const auto now = std::chrono::steady_clock::now();
        if (now < c.next_tick && !c.effective.auto_fish && !c.fishing.wanted &&
            c.action.load() == Action::None && c.effective == c.applied) return;
        c.next_tick = now + std::chrono::milliseconds(150);
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, GameTick, &c);
        if (!Succeeded(status)) c.ready.store(false);
    } catch (...) {}
}

void Button(Context& c, const std::string& label, Action action) {
    const bool enabled = c.ready.load() && c.action.load() == Action::None;
    if (c.ui->button_enabled(c.ui->user, StringView(label), 0, 0, enabled)) QueueAction(c, action);
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) { c.hotkeys.CancelCapture(); return; }
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow { Context& c; ~EndWindow() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) { c.hotkeys.CancelCapture(); return; }
        c.hotkeys.DrawTabbed(c.ui, c.text.Text("tab.features", "Features"), [&] {
            Settings s, before;
            std::string action_error, environment_error, fishing_error;
            std::uint32_t caught{};
            { std::scoped_lock lock(c.mutex);
              s = before = c.settings; action_error = c.action_error;
              environment_error = c.environment_error; fishing_error = c.fishing_error; caught = c.caught; }
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.fishing", "Automatic fishing")), &s.auto_fish);
            if (s.auto_fish && caught != 0) {
                const auto count = std::to_string(caught);
                const std::array<std::string_view, 1> args{count};
                c.ui->text(c.ui->user, StringView(c.text.Format("fishing.caught", "Caught: {0}", args)));
            }
            if (s.auto_fish && !fishing_error.empty()) c.ui->text(c.ui->user, StringView(fishing_error));
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.lock_time", "Lock time of day")), &s.lock_time);
            c.ui->input_uint32(c.ui->user, StringView(c.text.Text("settings.time_minutes", "Minutes after midnight")), &s.time_minutes, 1, 60);
            s.time_minutes = std::min(s.time_minutes, 1439u);
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.no_camera", "Disable combat camera changes")), &s.no_camera);
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_damage", "Hide damage numbers")), &s.hide_damage);
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_ui", "Hide game interface")), &s.hide_ui);
            if (!environment_error.empty()) c.ui->text(c.ui->user, StringView(environment_error));
            c.ui->separator(c.ui->user);
            Button(c, c.text.Text("action.weather", "Next weather"), Action::Weather);
            Button(c, c.text.Text("action.heal", "Star healing"), Action::Heal);
            Button(c, c.text.Text("action.fog", "Reveal map fog"), Action::Fog);
            Button(c, c.text.Text("action.outline", "Toggle gathering outlines"), Action::Outline);
            if (!action_error.empty()) c.ui->text(c.ui->user, StringView(action_error));
            c.ui->separator(c.ui->user);
            Button(c, c.text.Text("page.shop", "Shop"), Action::Shop);
            Button(c, c.text.Text("page.entrust_shop", "Entrust shop"), Action::EntrustShop);
            Button(c, c.text.Text("page.cook", "Cooking"), Action::Cook);
            Button(c, c.text.Text("page.mail", "Mail"), Action::Mail);
            Button(c, c.text.Text("page.formation", "Formation"), Action::Formation);
            Button(c, c.text.Text("page.pet_box", "Kibo box"), Action::PetBox);
            Button(c, c.text.Text("page.home_center", "Home center"), Action::HomeCenter);
            Button(c, c.text.Text("page.home_science", "Home research"), Action::HomeScience);
            Button(c, c.text.Text("page.quick_product", "Quick crafting"), Action::QuickProduct);
            if (s != before && Valid(s)) {
                std::scoped_lock lock(c.mutex);
                // Merge only controls edited by this Render frame; a concurrent
                // Game hotkey may have changed another desired setting meanwhile.
                const auto merge = [&](auto member) { if (s.*member != before.*member) c.settings.*member = s.*member; };
                merge(&Settings::auto_fish); merge(&Settings::lock_time); merge(&Settings::no_camera);
                merge(&Settings::hide_damage); merge(&Settings::hide_ui); merge(&Settings::time_minutes);
                if (!c.config.Queue(Json(c.settings))) Log(c, "WorldTools settings could not be queued for saving");
            }
        });
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto runtime = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        if (runtime && runtime->struct_size >= sizeof(CabbirdIl2CppServiceV2)) c->il2cpp = runtime.get();
        c->pages.hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        c->pages.cache = &c->metadata;
        c->fog.hooks = c->pages.hooks;
        c->fog.cache = &c->metadata;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->ui || !c->ui->text || !c->ui->checkbox ||
            !c->ui->button_enabled || !c->ui->button || !c->ui->same_line || !c->ui->input_uint32 || !c->ui->separator ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->begin || !c->windows->end || !c->windows->state ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->pages.hooks ||
            !c->pages.hooks->create || !c->pages.hooks->release || !c->pages.hooks->refresh ||
            !c->pages.hooks->begin_callback || !c->pages.hooks->end_callback || !c->pages.hooks->with_runtime || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto config_status = c->config.Bind(host, "world-tools-settings", Schema());
        if (!Succeeded(config_status)) return config_status;
        if (const auto value = c->config.Read()) {
            const auto saved = value->get<Settings>();
            if (Valid(saved)) c->settings = saved;
        }
        const auto hotkey_status = BindHotkeys(*c, host);
        if (!Succeeded(hotkey_status)) return hotkey_status;
        const auto cleanup_status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup_status)) return cleanup_status;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "World Tools");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec); spec.id = StringView("world-tools"); spec.title = StringView(title);
        spec.initial_width = 410; spec.initial_height = 610;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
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
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.world-tools"), StringView("World Tools"), StringView("Cabbird"),
        StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
