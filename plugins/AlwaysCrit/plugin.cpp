// Plugin origin: Uiharu.
// Source: https://github.com/CarolBcsi/Cabbird/tree/205ff48
// Forces critical hits for the controlled player's damage: after the game's own
// DamageElementBase.CreateCriticalRandom computed the roll, the detour rewrites the
// criticalRandom field to its minimum, so a hit with any critical rate crits.
//
// The method is resolved by name and the three fields the detour touches are taken from the
// per-client profile and re-checked against live metadata before the hook is installed. The
// detour only acts on damage whose attacker or source is the controlled player, so monsters
// and bosses keep the game's own roll.
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/localization.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;

constexpr std::string_view kModule = "GameAssembly.dll";
constexpr std::string_view kType = "Lens.Gameplay.Modules.BigWorld.DamageElementBase";
constexpr std::string_view kElementType = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr std::string_view kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr std::string_view kMethod = "CreateCriticalRandom";
constexpr std::string_view kContract = "uiharu.always-crit.v1";

struct Settings {
    int enabled{0};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Settings, enabled)
Json Schema() { return ObjectSchema({{"enabled", ToggleSchema()}}); }
bool Valid(const Settings& s) { return Toggle(s.enabled); }

struct Layout {
    std::uint32_t critical_random{}, attacker_entity{}, source_entity{}, controlled_entity{};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    cabbird::plugins::FeatureHotkeys hotkeys;
    std::mutex settings_mutex;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdHookServiceV1* hooks{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{}, hook{};
    Layout layout;
    std::uintptr_t target{};
    Settings settings;
    std::uintptr_t original{};
    // The controlled player's entity id, refreshed on every Game tick; the detour compares it
    // with the damage element's attacker/source instead of calling a service from the hook.
    std::atomic<std::int32_t> controlled{};
    std::atomic_bool enabled{false}, running{false};
    std::atomic<std::uint32_t> reported{};
    std::chrono::steady_clock::time_point nextBind{};
};
std::atomic<Context*> g_active{};

void LogOnce(Context& c, std::uint32_t bit, std::string_view key, std::string_view fallback) noexcept {
    try {
        if ((c.reported.fetch_or(bit) & bit) == 0 && c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(c.text.Text(key, fallback)));
    } catch (...) {}
}

// Managed instance method: void CreateCriticalRandom(). Native ABI is (self, MethodInfo*).
void CABBIRD_CALL CritDetour(std::uintptr_t self, std::uintptr_t method) noexcept {
    auto* c = g_active.load(std::memory_order_acquire);
    if (!c) return;
    CabbirdGenerationHandleV1 lease{};
    if (!Succeeded(c->hooks->begin_callback(c->hooks->user, c->hook, &lease))) return;
    struct Lease {
        const CabbirdHookServiceV1* hooks; CabbirdGenerationHandleV1 handle;
        ~Lease() { static_cast<void>(hooks->end_callback(hooks->user, handle)); }
    } held{c->hooks, lease};
    const auto original = c->original;
    if (!original) return;
    // Always run the original so normal damage behaviour is preserved when disabled.
    reinterpret_cast<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(original)(self, method);
    if (!self || !c->enabled.load(std::memory_order_acquire) || !c->core || !c->core->read_memory ||
        !c->core->write_memory) return;
    const auto read_id = [&](const std::uint32_t offset, std::int32_t& value) {
        return Succeeded(c->core->read_memory(c->core->user, self + offset,
            {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)}));
    };
    const auto controlled = c->controlled.load(std::memory_order_acquire);
    if (controlled == 0) return;
    std::int32_t attacker{}, source{};
    if (!read_id(c->layout.attacker_entity, attacker) || !read_id(c->layout.source_entity, source)) return;
    if (attacker != controlled && source != controlled) return;
    std::int32_t zero{};
    static_cast<void>(c->core->write_memory(c->core->user, self + c->layout.critical_random,
        CabbirdByteSpanV1{reinterpret_cast<const std::uint8_t*>(&zero), sizeof(zero)}));
}

CabbirdStatusV1 FieldsMatch(Context& c) noexcept {
    struct Field { std::string_view owner, name, type; std::uint32_t size, offset; };
    const Field fields[]{
        {kType, "<criticalRandom>k__BackingField", "System.Int32", sizeof(std::int32_t), c.layout.critical_random},
        {kElementType, "p_attackerEntityID", "System.Int32", sizeof(std::int32_t), c.layout.attacker_entity},
        {kElementType, "p_sourceEntityID", "System.Int32", sizeof(std::int32_t), c.layout.source_entity},
        {kData, "<entityId>k__BackingField", "System.Int32", sizeof(std::int32_t), c.layout.controlled_entity}};
    for (const auto& field : fields) {
        CabbirdUnityFieldRequestV1 request{sizeof(request), field.size,
            StringView(field.owner), StringView(field.name), StringView(field.type)};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        const auto status = c.metadata->resolve_instance_field(c.metadata->user, &request, &result);
        if (!Succeeded(status)) return status;
        if (result.offset != field.offset || result.storage_size != field.size)
            return Status(CABBIRD_STATUS_V1_CONFLICT);
    }
    return Ok();
}

// Game domain only: metadata resolution, field validation and the hook install all belong to the
// observed game frame.
CabbirdStatusV1 EnsureWork(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (c.hook.id) return Ok();
        const auto now = std::chrono::steady_clock::now();
        if (now < c.nextBind) return Ok();
        c.nextBind = now + std::chrono::seconds(2);
        const auto fields = FieldsMatch(c);
        if (fields.code == CABBIRD_STATUS_V1_NOT_FOUND || fields.code == CABBIRD_STATUS_V1_UNAVAILABLE) return Ok();
        if (!Succeeded(fields)) {
            LogOnce(c, 1, "log.mismatch", "Always Crit: the damage fields do not match the compatibility profile.");
            return Ok();
        }
        CabbirdUnityMethodRequestV1 request{sizeof(request), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView(kModule), StringView(kType), StringView(kMethod), StringView("System.Void"), nullptr, 0};
        CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
        const auto status = c.metadata->resolve_method(c.metadata->user, &request, &resolved);
        if (status.code == CABBIRD_STATUS_V1_NOT_FOUND || status.code == CABBIRD_STATUS_V1_UNAVAILABLE) return Ok();
        if (!Succeeded(status) || resolved.address == 0) {
            LogOnce(c, 2, "log.mismatch", "Always Crit: game metadata does not match its compatibility profile.");
            return Ok();
        }
        c.target = resolved.address;
        CabbirdHookRequestV1 hookRequest{sizeof(hookRequest), CABBIRD_HOOK_V1_FUNCTION, c.target,
            reinterpret_cast<void*>(&CritDetour), StringView("always-crit.roll")};
        // The host writes the trampoline and handle before enabling the hook inside create.
        g_active.store(&c, std::memory_order_release);
        const auto created = c.hooks->create(c.hooks->user, &hookRequest, &c.original, &c.hook);
        if (!Succeeded(created)) {
            g_active.store(nullptr, std::memory_order_release);
            c.hook = {};
            c.original = 0;
            LogOnce(c, 4, "log.hook", "Always Crit: the critical roll hook could not be installed.");
            return Ok();
        }
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            StringView(c.text.Text("log.ready", "Always Crit: critical roll hook installed.")));
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void EnsureHook(Context& c) noexcept {
    if (c.hook.id || !c.il2cpp) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < c.nextBind) return;
    static_cast<void>(c.il2cpp->with_runtime(c.il2cpp->user, EnsureWork, &c));
}

bool ReleaseHook(Context& c) noexcept {
    if (!c.hook.id) return true;
    // Release first: while the hook can still fire, the context behind it must stay reachable.
    const auto status = c.hooks->release(c.hooks->user, c.hook);
    if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
    g_active.store(nullptr, std::memory_order_release);
    c.hook = {};
    c.original = 0;
    return true;
}

// Refresh the controlled player's entity id; Game domain (on_update) only.
void RefreshControlled(Context& c) noexcept {
    if (!c.player || !c.player->snapshot || !c.core || !c.core->read_memory) {
        c.controlled.store(0);
        return;
    }
    CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
    if (!Succeeded(c.player->snapshot(c.player->user, &snapshot)) ||
        !(snapshot.flags & CABBIRD_UNITY_PLAYER_V1_VALID) ||
        (snapshot.flags & CABBIRD_UNITY_PLAYER_V1_IDENTITY_PROXIMITY) || snapshot.entity_id == 0) {
        c.controlled.store(0);
        return;
    }
    std::int32_t id{};
    if (!Succeeded(c.core->read_memory(c.core->user,
            static_cast<std::uintptr_t>(snapshot.entity_id) + c.layout.controlled_entity,
            {reinterpret_cast<std::uint8_t*>(&id), sizeof(id)}))) {
        c.controlled.store(0);
        return;
    }
    c.controlled.store(id);
}

void SaveSettings(Context& c) {
    if (!c.config.Queue(Json(c.settings)))
        LogOnce(c, 64, "log.save_failed", "Always Crit settings could not be queued for saving.");
}

CabbirdStatusV1 BindFeatureHotkeys(Context& c,const CabbirdHostApiV1* host) {
    return c.hotkeys.Bind(host,c.text,{{
        "enabled", "settings.enabled", "Always Crit",
        [&c] {std::scoped_lock lock(c.settings_mutex);return c.settings.enabled!=0;},
        [&c](bool value,bool transient) {
            c.enabled.store(value);
            if (transient) return;
            std::scoped_lock lock(c.settings_mutex);c.settings.enabled=value;SaveSettings(c);
        }, {}, {}
    }});
}

// Game domain under a lifecycle lease: the host runs this before on_stop, after ordinary
// callbacks were frozen and the hook was drained.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
    c.enabled.store(false);
    c.running.store(false);
    return ReleaseHook(c) ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        {std::scoped_lock lock(c.settings_mutex);c.enabled.store(c.settings.enabled!=0);}
        static_cast<void>(c.hotkeys.Update());
        EnsureHook(c);
        if (c.hook.id) RefreshControlled(c);
    } catch (...) {}
}

void DrawContents(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Always Crit")), &s.enabled);
    if (ui->button(ui->user, StringView(c.text.Text("settings.reset", "Reset to normal")), 0.0f, 0.0f))
        s.enabled = 0;
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) {c.hotkeys.CancelCapture();return;}
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) {c.hotkeys.CancelCapture();return;}
        struct End { Context& c; ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) {c.hotkeys.CancelCapture();return;}
        std::scoped_lock lock(c.settings_mutex);
        const auto before = c.settings;
        DrawContents(c);
        c.hotkeys.Draw(c.ui);
        if (c.settings != before && Valid(c.settings)) SaveSettings(c);
    } catch (...) { auto& c = *static_cast<Context*>(raw); c.hotkeys.CancelCapture(); LogOnce(c, 128, "log.draw_failed", "Always Crit window update failed."); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        std::string missing;
        const auto add_missing = [&](std::string_view id) {
            if (!missing.empty()) missing += ", ";
            missing += id;
        };
        if (!c->core || !c->core->log || !c->core->read_memory || !c->core->write_memory)
            add_missing(CABBIRD_CORE_SERVICE_V1_ID);
        if (!c->hooks || !c->hooks->create || !c->hooks->release || !c->hooks->begin_callback || !c->hooks->end_callback)
            add_missing(CABBIRD_HOOK_SERVICE_V1_ID);
        if (!c->ui || !c->ui->checkbox || !c->ui->button) add_missing(CABBIRD_UI_SERVICE_V1_ID);
        if (!c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->state ||
            !c->windows->begin || !c->windows->end) add_missing(CABBIRD_WINDOW_SERVICE_V1_ID);
        if (!c->metadata || !c->metadata->resolve_method || !c->metadata->resolve_instance_field)
            add_missing(CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        if (!c->il2cpp || !c->il2cpp->with_runtime) add_missing(CABBIRD_IL2CPP_SERVICE_V1_ID);
        if (!c->player || !c->player->snapshot) add_missing(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        if (!c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            add_missing(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!missing.empty()) {
            const std::string_view arguments[]{missing};
            if (c->core && c->core->log)
                c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(c->text.Format(
                    "log.missing_services", "Always Crit: required host services are unavailable: {0}", arguments)));
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        // The damage element fields are compatibility data: a profile that cannot supply them
        // leaves the roll untouched instead of writing through a guessed layout.
        if (auto profile = LoadProfile(Host(host), "compatibility.profile.json",
                {"ap", "GameAssembly.dll", "il2cpp", kContract})) {
            c->layout.critical_random = profile.value().Value("criticalRandom", 0x1000, 4);
            c->layout.attacker_entity = profile.value().Value("attackerEntity", 0x1000, 4);
            c->layout.source_entity = profile.value().Value("sourceEntity", 0x1000, 4);
            c->layout.controlled_entity = profile.value().Value("controlledEntity", 0x1000, 4);
        } else {
            LogOnce(*c, 1, "log.profile", "Always Crit: compatibility profile unavailable.");
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        const auto status = c->config.Bind(host, "always-crit-settings", Schema());
        if (!Succeeded(status)) return status;
        try { if (const auto json = c->config.Read()) { const auto loadedSettings = json->get<Settings>(); if (Valid(loadedSettings)) c->settings = loadedSettings; } }
        catch (...) {}
        c->enabled.store(c->settings.enabled != 0);
        const auto hotkeys = BindFeatureHotkeys(*c,host);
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
        const auto title = c.text.Text("window.title", "Always Crit");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("always-crit");
        spec.title = StringView(title);
        spec.initial_width = 360; spec.initial_height = 160;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        c.enabled.store(false);
        bool released = ReleaseHook(c);
        const bool hotkeys_saved = c.hotkeys.Stop();
        const bool settings_saved = c.config.Stop();
        const bool saved = hotkeys_saved && settings_saved;
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            released = released && (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND);
            c.window = {};
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            released = released && (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND);
            c.cleanup = {};
        }
        return saved && released ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        g_active.store(nullptr, std::memory_order_release);
        delete static_cast<Context*>(raw);
    } catch (...) {}
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
          StringView("uiharu.always-crit"), StringView("Always Crit"), StringView("Uiharu"), StringView("1.0.0"),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
