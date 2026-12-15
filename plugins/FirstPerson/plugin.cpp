#include "camera_runtime.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_method_hook.h"

namespace {
using namespace cabbird::plugins;
using cabbird::sdk::Ok;
using firstperson::Settings;
using firstperson::Runtime;
using Method = CabbirdMethodInfoV1;
using Object = CabbirdIl2CppObjectV1;
// Instance method with one by-reference CameraState parameter. Forward its
// opaque storage unchanged; the plugin never depends on CameraState's layout.
using PushCameraState = void (CABBIRD_CALL*)(Object*, void*, const Method*);
using ApplyFade = std::int32_t (CABBIRD_CALL*)(Object*, float, std::int32_t, const Method*);
using Clock = std::chrono::steady_clock;

Json Encode(const Settings& s) {
    return {{"enabled", s.enabled}, {"hideModel", s.hide_model}, {"eyeHeight", s.eye_height},
            {"forwardOffset", s.forward_offset}, {"fov", s.fov}, {"autoPosition", s.auto_position}, {"viewpointVersion", 2}};
}
Settings Decode(const Json& json) {
    Settings s{json.at("enabled").get<int>(), json.at("hideModel").get<int>(),
        json.at("eyeHeight").get<float>(), json.at("forwardOffset").get<float>(), json.at("fov").get<float>()};
    s.auto_position = json.value("autoPosition", 1);
    if (!json.contains("viewpointVersion")) s.forward_offset = Settings{}.forward_offset;
    return s;
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Toggle(s.hide_model) && Toggle(s.auto_position) && Range(s.eye_height, 0.1, 5) &&
           Range(s.forward_offset, -0.5, 0.5) && Range(s.fov, 40, 120);
}
Json Schema() {
    auto schema = ObjectSchema({{"enabled", ToggleSchema()}, {"hideModel", ToggleSchema()}, {"autoPosition", ToggleSchema()},
        {"eyeHeight", NumberSchema(0.1, 5)}, {"forwardOffset", NumberSchema(-0.5, 0.5)},
        {"fov", NumberSchema(40, 120)}, {"viewpointVersion", NumberSchema(2, 2)}});
    // Older schema-2 documents remain readable; the new switch defaults on.
    schema["required"] = {"enabled", "hideModel", "eyeHeight", "forwardOffset", "fov"};
    return schema;
}

enum class Issue { None, Bindings, Hook, Runtime, NoCameraUpdate };
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityTransformServiceV1* transforms{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    CabbirdUnityMethodHookInfoV1 hook{sizeof(hook)};
    CabbirdUnityMethodHookInfoV1 fade_hook{sizeof(fade_hook)};
    const Method *push_state{}, *apply_fade{};
    std::mutex settings_mutex;
    Settings settings, game_settings;
    std::atomic_bool enabled{true}, running{false};
    std::atomic<Issue> issue{Issue::None};
    std::atomic_bool save_logged{}, draw_logged{}, runtime_logged{}, hook_logged{};
    std::atomic_bool applied_logged{}, idle_logged{};
    std::atomic_bool visibility_state_logged{};
    std::atomic_bool visibility_unavailable{}, visibility_logged{}, fade_logged{};
    std::atomic_bool anchor_missing{};
    std::uint64_t logged_head_revision{};
    native::Cache cache;
    firstperson::CameraRuntime camera;
    Clock::time_point next_hook_attempt{}, next_fade_attempt{}, idle_since{};
    std::uint64_t applied_frames{}, observed_frames{}; // Game domain only.
    std::uint32_t idle_frames{};
    std::atomic_uint64_t camera_callbacks{}, game_callbacks{}, identity_mismatches{};
    std::atomic_uint32_t runtime_status{};
    std::atomic<firstperson::ApplyResult> last_apply{firstperson::ApplyResult::NoCamera};
    std::vector<int> observed_cameras;
    std::string camera_details;
};
std::atomic<Context*> active{};
std::uintptr_t original{}; // Published by the host before it enables the detour.
std::uintptr_t original_fade{};

void LogOnce(Context& c, std::atomic_bool& logged, std::string_view key, std::string_view english) noexcept {
    if (logged.exchange(true) || !c.core || !c.core->log) return;
    try { c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(c.text.Text(key, english))); }
    catch (...) {}
}
void Save(Context& c) {
    if (!c.config.Queue(Encode(c.settings)))
        LogOnce(c, c.save_logged, "log.save", "First Person: settings could not be queued for saving");
}
void LogDetail(Context& c, std::atomic_bool& logged, const char* reason) noexcept {
    if (logged.exchange(true) || !c.core || !c.core->log) return;
    try {
        const auto message = Format(c.text, "log.detail", "First Person: {0}", {reason});
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(message));
    } catch (...) {}
}

struct CameraWork { Context& context; Object* brain; };
CabbirdStatusV1 CABBIRD_CALL ApplyAfterCameraState(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& work = *static_cast<CameraWork*>(raw);
    auto& c = work.context;
    std::optional<Runtime> runtime;
    try {
        c.game_callbacks.fetch_add(1, std::memory_order_relaxed);
        auto& r = runtime.emplace(*api, &c.cache);
        auto* camera = c.camera.OutputCamera(r, work.brain);
        const auto result = c.camera.Apply(r, c.game_settings, c.player, camera);
        c.last_apply.store(result);
        if (result == firstperson::ApplyResult::OtherCamera && c.observed_cameras.size() < 8) {
            const auto pair = c.camera.DescribeCameras(r, camera);
            if (std::find(c.observed_cameras.begin(), c.observed_cameras.end(), pair.rendered_id) == c.observed_cameras.end()) {
                c.observed_cameras.push_back(pair.rendered_id);
                const auto main_id = std::to_string(pair.main_id), rendered_id = std::to_string(pair.rendered_id);
                if (!c.camera_details.empty()) c.camera_details += "; ";
                c.camera_details += Format(c.text, "log.camera_identity", "manager={0} ({1}), updated={2} ({3})",
                    {pair.main_name, main_id, pair.rendered_name, rendered_id});
            }
        }
        if (result == firstperson::ApplyResult::Applied) {
            ++c.applied_frames;
            c.issue.store(Issue::None);
            if (!c.applied_logged.exchange(true) && c.core && c.core->log) {
                const auto message = c.text.Text("log.applied", "First Person: main camera override applied after native camera state submission");
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
            }
            if (c.applied_frames >= 5 && !c.game_settings.hide_model && !c.visibility_state_logged.load() && c.core && c.core->log) {
                if (const auto state = c.camera.ReadModelVisibility(r)) {
                    const auto camera_opacity = std::to_string(state->camera), combined = std::to_string(state->combined);
                    const auto message = Format(c.text, "log.visibility_state",
                        "First Person: controlled render opacity: camera={0}, combined={1}", {camera_opacity, combined});
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
                    c.visibility_state_logged.store(true);
                }
            }
        }
        return Ok();
    } catch (const std::exception& error) {
        if (runtime) { try { c.camera.Restore(*runtime); } catch (...) {} }
        c.issue.store(Issue::Runtime);
        LogDetail(c, c.runtime_logged, error.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        if (runtime) { try { c.camera.Restore(*runtime); } catch (...) {} }
        c.issue.store(Issue::Runtime);
        LogOnce(c, c.runtime_logged, "log.runtime", "First Person: camera update or restoration failed");
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}
void CABBIRD_CALL AfterCameraState(Object* brain, void* camera_state, const Method* method) noexcept {
    try {
        const auto passthrough = reinterpret_cast<PushCameraState>(original);
        auto* c = active.load(std::memory_order_acquire);
        if (!c) { if (passthrough) passthrough(brain, camera_state, method); return; }
        CabbirdGenerationHandleV1 lease{};
        if (!Succeeded(c->hooks->begin_callback(c->hooks->user, c->hook.handle, &lease))) {
            if (passthrough) passthrough(brain, camera_state, method);
            return;
        }
        struct End {
            Context& c; CabbirdGenerationHandleV1 lease;
            ~End() { static_cast<void>(c.hooks->end_callback(c.hooks->user, lease)); }
        } end{*c, lease};
        try {
            c->camera_callbacks.fetch_add(1, std::memory_order_relaxed);
            // Let Cinemachine write its natural transform and lens first.
            if (passthrough) passthrough(brain, camera_state, method);
            if (!c->running.load() || !c->enabled.load() || c->issue.load() == Issue::Hook) return;
            if ((c->hook.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) && method != c->push_state) {
                c->identity_mismatches.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            CameraWork work{*c, brain};
            const auto status = c->hooks->with_runtime(c->hooks->user, lease, ApplyAfterCameraState, &work);
            c->runtime_status.store(status.code);
            if (!Succeeded(status)) c->issue.store(Issue::Runtime);
        } catch (...) { c->issue.store(Issue::Runtime); }
    } catch (...) {}
}

struct FadeWork { Context& context; Object* agent; std::int32_t layer; float value; };
CabbirdStatusV1 CABBIRD_CALL FilterModelFade(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& work = *static_cast<FadeWork*>(raw);
    auto& c = work.context;
    try {
        Runtime r(*api, &c.cache);
        if (!c.game_settings.hide_model && work.layer == c.camera.CameraFadeLayer() &&
            c.camera.OwnsRenderAgent(r, c.player, work.agent)) {
            const auto requested = work.value;
            c.camera.RememberModelFade(requested);
            work.value = 1.f;
            if (requested != 1.f && !c.fade_logged.exchange(true) && c.core && c.core->log) {
                const auto opacity = std::to_string(requested);
                const auto message = Format(c.text, "log.visibility",
                    "First Person: intercepted controlled render agent camera fade request {0}", {opacity});
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
            }
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_UNAVAILABLE); }
}
std::int32_t CABBIRD_CALL BeforeModelFade(Object* owner, float value, std::int32_t layer, const Method* method) noexcept {
    try {
        const auto passthrough = reinterpret_cast<ApplyFade>(original_fade);
        auto* c = active.load(std::memory_order_acquire);
        if (!c) return passthrough ? passthrough(owner, value, layer, method) : 0;
        CabbirdGenerationHandleV1 lease{};
        if (!Succeeded(c->hooks->begin_callback(c->hooks->user, c->fade_hook.handle, &lease))) {
            return passthrough ? passthrough(owner, value, layer, method) : 0;
        }
        struct End {
            Context& c; CabbirdGenerationHandleV1 lease;
            ~End() { static_cast<void>(c.hooks->end_callback(c.hooks->user, lease)); }
        } end{*c, lease};
        try {
            if (c->running.load() && c->enabled.load() && !c->visibility_unavailable.load() &&
                (!(c->fade_hook.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) || method == c->apply_fade)) {
                FadeWork work{*c, owner, layer, value};
                if (Succeeded(c->hooks->with_runtime(c->hooks->user, lease, FilterModelFade, &work))) value = work.value;
            }
        } catch (...) {}
        return passthrough ? passthrough(owner, value, layer, method) : 0;
    } catch (...) { return 0; }
}

CabbirdStatusV1 ReleaseHook(Context& c) {
    if (c.fade_hook.handle.id) {
        const auto status = c.hooks->release(c.hooks->user, c.fade_hook.handle);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
        c.fade_hook = {sizeof(c.fade_hook)};
    }
    if (c.hook.handle.id) {
        const auto status = c.hooks->release(c.hooks->user, c.hook.handle);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
        c.hook = {sizeof(c.hook)};
    }
    active.store(nullptr, std::memory_order_release);
    c.next_hook_attempt = c.next_fade_attempt = c.idle_since = {};
    c.idle_frames = 0;
    c.visibility_unavailable.store(false);
    return Ok();
}
bool InstallHook(Context& c, Runtime& r) {
    if (c.hook.handle.id) {
        const bool available = Succeeded(c.hooks->refresh(c.hooks->user, c.hook.handle));
        c.issue.store(available ? Issue::None : Issue::Hook);
        return available;
    }
    const auto now = Clock::now();
    if (now < c.next_hook_attempt) return false;
    // An owner can release a conflicting hook while this plugin remains
    // enabled. Retry that known failure without requiring a setting change.
    c.next_hook_attempt = now + std::chrono::seconds(1);
    // Verified in the shipped CN dump and GameAssembly: CameraManager's late
    // update calls Brain.ManualUpdate -> ProcessActiveCamera -> this final write.
    // The general SRP notification only observes the UI camera on this game.
    c.push_state = r.Method("Cinemachine.CinemachineBrain", "PushStateToUnityCamera", "System.Void",
        {"Cinemachine.CameraState&"});
    const CabbirdStringViewV1 parameters[]{StringView("Cinemachine.CameraState&")};
    CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
    request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE, StringView("GameAssembly.dll"),
        StringView("Cinemachine.CinemachineBrain"), StringView("PushStateToUnityCamera"), StringView("System.Void"),
        parameters, std::size(parameters)};
    request.detour = reinterpret_cast<void*>(AfterCameraState);
    request.passthrough = &original;
    request.label = StringView("cabbird.first-person.camera-state");
    active.store(&c, std::memory_order_release);
    const auto status = c.hooks->create(c.hooks->user, &request, &c.hook);
    if (!Succeeded(status)) {
        active.store(nullptr, std::memory_order_release);
        c.issue.store(Issue::Hook);
        if (status.message.data && status.message.size) {
            const std::string detail(status.message.data, status.message.size);
            LogDetail(c, c.hook_logged, detail.c_str());
        } else LogOnce(c, c.hook_logged, "log.hook", "First Person: native camera state hook is unavailable or already owned");
    } else c.issue.store(Issue::None);
    return Succeeded(status);
}

void InstallVisibilityHook(Context& c, Runtime& r) {
    if (c.game_settings.hide_model || !c.camera.HasTarget()) {
        c.visibility_unavailable.store(false);
        return;
    }
    if (c.fade_hook.handle.id) {
        c.visibility_unavailable.store(!Succeeded(c.hooks->refresh(c.hooks->user, c.fade_hook.handle)));
        return;
    }
    const auto now = Clock::now();
    if (now < c.next_fade_attempt) return;
    c.next_fade_attempt = now + std::chrono::seconds(1);
    c.visibility_unavailable.store(true);
    try {
        // CameraColliderMain's request path does not cover the final render
        // layer state. Intercept the setter on the controlled agent itself.
        constexpr const char* type = "Lens.Framework.Avatar.RenderBevAgent";
        c.apply_fade = r.Method(type, "ApplyFade", "Lens.Gameplay.Managers.ESetterStatus", {"System.Single", "Lens.Gameplay.Managers.ERenderLayer"});
        const auto* result_type = r.Api().v1.il2cpp_method_get_return_type(c.apply_fade);
        std::uint32_t alignment{};
        native::Require(r.Matches(result_type, "@enum32") &&
            r.Api().il2cpp_class_value_size(r.Api().il2cpp_class_from_type(result_type), &alignment) == sizeof(std::int32_t),
            "Fade setter result requires a 32-bit enum");
        const CabbirdStringViewV1 parameters[]{StringView("System.Single"), StringView("Lens.Gameplay.Managers.ERenderLayer")};
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE, StringView("GameAssembly.dll"),
            StringView(type), StringView("ApplyFade"), StringView("Lens.Gameplay.Managers.ESetterStatus"), parameters, std::size(parameters)};
        request.detour = reinterpret_cast<void*>(BeforeModelFade);
        request.passthrough = &original_fade;
        request.label = StringView("cabbird.first-person.model-visibility");
        const auto status = c.hooks->create(c.hooks->user, &request, &c.fade_hook);
        c.visibility_unavailable.store(!Succeeded(status));
        if (!Succeeded(status))
            LogOnce(c, c.visibility_logged, "log.visibility_hook", "First Person: model visibility hook is unavailable or already owned");
    } catch (const std::exception& error) { LogDetail(c, c.visibility_logged, error.what()); }
    catch (...) {
        LogOnce(c, c.visibility_logged, "log.visibility_hook", "First Person: model visibility hook is unavailable or already owned");
    }
}

CabbirdStatusV1 CABBIRD_CALL Frame(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    std::optional<Runtime> runtime;
    try {
        auto& r = runtime.emplace(*api, &c.cache);
        if (!c.enabled.load()) { c.camera.Restore(r); c.issue.store(Issue::None); return Ok(); }
        c.camera.Prepare(r);
        c.camera.BeginFrame(r, c.player, c.transforms, c.game_settings);
        c.anchor_missing.store(c.game_settings.auto_position && c.camera.HasTarget() && !c.camera.HasHead());
        if (c.game_settings.auto_position && c.camera.HasHead() && c.camera.HeadRevision() != c.logged_head_revision) {
            c.logged_head_revision = c.camera.HeadRevision();
            if (c.core && c.core->log) {
                const auto message = Format(c.text, "log.anchor", "First Person: automatic viewpoint bound to {0}", {c.camera.HeadName()});
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
            }
        }
        if (!InstallHook(c, r)) { c.camera.Restore(r); c.idle_since = {}; return Ok(); }
        InstallVisibilityHook(c, r);
        const auto now = Clock::now();
        if (!PlayerValid(ReadPlayer(c.player)) || c.applied_frames != c.observed_frames || c.idle_since == Clock::time_point{}) {
            c.observed_frames = c.applied_frames;
            c.idle_since = now;
            c.idle_frames = 0;
        } else if (c.applied_frames != 0) {
            if (c.idle_frames < 2) ++c.idle_frames;
            if (c.idle_frames == 2) {
                c.camera.RestoreEffects(r);
                ++c.idle_frames;
            }
            c.issue.store(Issue::None);
        } else if (now - c.idle_since >= std::chrono::seconds(3)) {
            c.issue.store(Issue::NoCameraUpdate);
            c.camera.RestoreEffects(r);
            if (!c.idle_logged.exchange(true) && c.core && c.core->log) {
                const auto callbacks = std::to_string(c.camera_callbacks.load());
                const auto game = std::to_string(c.game_callbacks.load());
                const auto identities = std::to_string(c.identity_mismatches.load());
                const auto status = std::to_string(c.runtime_status.load());
                const auto result = std::to_string(static_cast<int>(c.last_apply.load()));
                const auto message = Format(c.text, "log.no_update",
                    "First Person: no main camera update callback was applied; callbacks={0}, Game={1}, identity mismatches={2}, runtime status={3}, result={4}; {5}",
                    {callbacks, game, identities, status, result, c.camera_details});
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(message));
            }
        }
        return Ok();
    } catch (const std::exception& error) {
        if (runtime) { try { c.camera.Restore(*runtime); } catch (...) {} }
        c.issue.store(Issue::Bindings);
        LogDetail(c, c.runtime_logged, error.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        if (runtime) { try { c.camera.Restore(*runtime); } catch (...) {} }
        c.issue.store(Issue::Bindings);
        LogOnce(c, c.runtime_logged, "log.bindings", "First Person: required runtime camera methods are unavailable");
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}
CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try { Runtime r(*api, &c.cache); c.camera.Restore(r); return Ok(); }
    catch (const std::exception& error) {
        LogDetail(c, c.runtime_logged, error.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        LogOnce(c, c.runtime_logged, "log.runtime", "First Person: camera update or restoration failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        const bool holds_released = c.hotkeys.ReleaseHolds();
        c.enabled.store(false);
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, Restore, &c);
        return holds_released ? status : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        {
            std::scoped_lock lock(c.settings_mutex);
            c.game_settings = c.settings;
            c.enabled.store(c.settings.enabled != 0);
        }
        static_cast<void>(c.hotkeys.Update());
        const bool released = c.enabled.load() || Succeeded(ReleaseHook(c));
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, Frame, &c);
        if (!released) c.issue.store(Issue::Hook);
        else if (!Succeeded(status) && c.issue.load() == Issue::None) c.issue.store(Issue::Runtime);
    } catch (...) {
        c.issue.store(Issue::Runtime);
        LogOnce(c, c.runtime_logged, "log.runtime", "First Person: camera update or restoration failed");
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) {
            c.hotkeys.CancelCapture(); return;
        }
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) { c.hotkeys.CancelCapture(); return; }
        struct End { Context& c; ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) { c.hotkeys.CancelCapture(); return; }
        {
            std::scoped_lock lock(c.settings_mutex);
            const auto before = c.settings;
            auto& s = c.settings;
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.enabled", "First-person view")), &s.enabled);
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.auto_position", "Automatic viewpoint")), &s.auto_position);
            if (!s.auto_position)
                c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.eye_height", "Eye height (m)")), &s.eye_height, 0.1f, 5.f);
            else if (c.anchor_missing.load())
                c.ui->text(c.ui->user, StringView(c.text.Text("status.anchor", "Head bone unavailable; using manual eye height. Turn off automatic viewpoint to adjust it")));
            c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.forward_offset", "Forward offset (m)")), &s.forward_offset, -0.5f, 0.5f);
            c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.fov", "Field of view")), &s.fov, 40.f, 120.f);
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_model", "Hide own model")), &s.hide_model);
            if (c.ui->button(c.ui->user, StringView(c.text.Text("action.reset", "Reset settings")), 0.f, 0.f)) {
                const auto enabled = s.enabled;
                s = Settings{};
                s.enabled = enabled;
            }
            if (!Valid(s)) s = before;
            if (s != before) Save(c);
        }
        if (c.issue.load() == Issue::Hook)
            c.ui->text(c.ui->user, StringView(c.text.Text("status.hook", "Camera hook unavailable; check the plugin log")));
        else if (c.issue.load() == Issue::NoCameraUpdate)
            c.ui->text(c.ui->user, StringView(c.text.Text("status.no_update", "Main camera update callback was not observed; reload the plugin and check the log")));
        else if (c.issue.load() != Issue::None)
            c.ui->text(c.ui->user, StringView(c.text.Text("status.runtime", "Camera update failed; disable first-person view and check the plugin log")));
        if (c.visibility_unavailable.load())
            c.ui->text(c.ui->user, StringView(c.text.Text("status.visibility", "Model visibility hook unavailable; check the plugin log")));
        c.hotkeys.Draw(c.ui);
    } catch (...) {
        c.hotkeys.CancelCapture();
        LogOnce(c, c.draw_logged, "log.draw", "First Person: window update failed");
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        const auto runtime = cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = runtime && runtime->struct_size >= sizeof(*runtime.get()) ? runtime.get() : nullptr;
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->transforms = Query<CabbirdUnityTransformServiceV1>(host, CABBIRD_UNITY_TRANSFORM_SERVICE_V1_ID);
        c->hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        if (!c->ui || !c->ui->checkbox || !c->ui->slider_float || !c->ui->button || !c->ui->text ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->state ||
            !c->windows->begin || !c->windows->end || !c->lifecycle || !c->lifecycle->register_stop_cleanup ||
            !c->lifecycle->unregister_stop_cleanup || !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->player || !c->player->snapshot || !c->transforms || !c->transforms->resolve ||
            !c->hooks || !c->hooks->create || !c->hooks->refresh || !c->hooks->release ||
            !c->hooks->begin_callback || !c->hooks->end_callback || !c->hooks->with_runtime)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto status = c->config.Bind(host, "first-person-settings", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                const auto saved = Decode(*json);
                if (!Valid(saved)) throw std::runtime_error("Invalid first-person settings");
                c->settings = saved;
                if (!json->contains("viewpointVersion")) Save(*c);
            }
        } catch (...) {
            std::atomic_bool logged{};
            LogOnce(*c, logged, "log.settings", "First Person: invalid saved settings; using defaults");
        }
        c->enabled.store(c->settings.enabled != 0);
        auto* context = c.get();
        status = c->hotkeys.Bind(host, c->text, {{"enabled", "settings.enabled", "First-person view",
            [context] { std::scoped_lock lock(context->settings_mutex); return context->settings.enabled != 0; },
            [context](bool value, bool transient) {
                context->enabled.store(value);
                if (transient) return;
                std::scoped_lock lock(context->settings_mutex);
                context->settings.enabled = value;
                Save(*context);
            }, {}, {}}});
        if (!Succeeded(status)) return status;
        status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "First Person");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("first-person"); spec.title = StringView(title);
        spec.initial_width = 380; spec.initial_height = 260;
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
        auto result = ReleaseHook(c);
        const bool hotkeys_saved = c.hotkeys.Stop();
        const bool settings_saved = c.config.Stop();
        if ((!hotkeys_saved || !settings_saved) && Succeeded(result)) result = Status(CABBIRD_STATUS_V1_FAILED);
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

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) || descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.first-person"), StringView("First Person"), StringView("Cabbird"), StringView("1.0.0"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
