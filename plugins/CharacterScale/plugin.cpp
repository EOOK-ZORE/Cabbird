// Scales the controlled character's model by writing UnityEngine.Transform.localScale
// through the live IL2CPP runtime. The entity's root transform comes from
// cabbird.unity.transform, so no game offset or class layout is needed here: only the
// engine's own Transform methods, resolved by name and verified by signature.
//
// WHY THERE IS ONE RECORD PER TRANSFORM RATHER THAN ONE RECORD
// -----------------------------------------------------------
// This plugin's first version kept a single "original scale" slot keyed by the target's
// identity, and discarded the record whenever the identity changed. Photo mode is exactly the
// case that broke: it drives a separate model, so entering it changes the identity, and the
// single slot then read the SCALED value we had written on the world character as that model's
// "original" -- which turned a 2x into a 4x on the next pass. Keeping one record per live
// transform makes each target remember its own pre-write size, so a world character and a photo
// model can both be scaled, in either order, without either one's value being mistaken for the
// other's baseline.
//
// THE SCALE WRITE IS HONEST, NOT COSMETIC
// ---------------------------------------
// `localScale` on the character root scales the whole node: meshes, bones and skinning follow,
// and so do any colliders attached to that same node. Position is untouched, so the pivot stays
// put. Nothing here compensates collider size, because that would mean guessing this game's
// component layout -- the kind of fact that belongs in a Profile, not in a plugin.
#include "camera_follow.hpp"
#include "scale_records.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/interop.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Runtime = cabbird::sdk::il2cpp::Context;

// There is deliberately NO upper bound: a model can be made as large as the caller wants.
// The lower bound is not a limit on taste but on arithmetic -- a scale of zero collapses the
// transform and Unity's own matrix math then divides by it.
constexpr double kMinimumFactor = 0.01;
constexpr double kDefaultFactor = 2.0;
// The slider needs finite bounds and ImGui CLAMPS the value into them while dragging, so its
// range has to contain whatever is set. It only ever GROWS, by a whole decade, and only when the
// factor is outside the range it already had -- which a drag can never cause, because a drag can
// only produce a value inside the current range. Widening on "factor reached the end" instead
// would multiply the factor by ten every frame while the knob is held against the edge.
constexpr double kSliderSpanFloor = 10.0;
constexpr std::chrono::milliseconds kReapplyInterval{500};
// The arrow keys step the factor.
//
// This reads VK_LEFT / VK_RIGHT, so the numpad arrows drive it too when NumLock is off (Windows
// reports them as the same key). That is accepted deliberately: the alternative -- reading
// GetAsyncKeyState's extended-key bit to tell them apart -- needs raw key state the host does not
// expose, and the user asked for the arrow keys.
//
// The consequence to know about: the game may bind the arrow keys itself (menus, camera). This
// plugin cannot consume the key, only observe it, so while the model is being scaled the game
// still receives the press. Arrow stepping therefore only runs while the feature is enabled, and
// never while the host UI holds keyboard focus.
constexpr int kArrowLeft = VK_LEFT;
constexpr int kArrowRight = VK_RIGHT;
// One press moves the factor by this ratio, and holding it repeats at this interval.
constexpr double kArrowStep = 1.1;
constexpr std::chrono::milliseconds kArrowRepeat{120};
constexpr std::chrono::milliseconds kArrowDelay{400};

struct Settings {
    int enabled{0};
    double factor{kDefaultFactor};
    int camera{0};
    // Virtual-key code that opens or closes the window; 0 is "unbound", which is the default.
    // The arrow keys that step the factor are read from the key bitmap, not bound here.
    unsigned int toggle_key{0};
    // Arrow stepping is on by default but switchable: the game may bind the arrow keys itself,
    // and this plugin can only observe them, never consume them.
    int arrows{1};
    bool operator==(const Settings&) const = default;
};
// Hand-written rather than NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE because `camera` was added after
// the first release: the generated reader uses `at()` for every member, so a document saved
// without that field would throw and silently reset the user's enable state and factor too.
// Reading each field with a default keeps an older document usable, which is the whole point of
// a persisted setting.
void from_json(const Json& json, Settings& settings) {
    settings.enabled = json.value("enabled", 0);
    settings.factor = json.value("factor", kDefaultFactor);
    settings.camera = json.value("camera", 0);
    settings.toggle_key = json.value("toggleKey", 0u);
    settings.arrows = json.value("arrows", 1);
}
void to_json(Json& json, const Settings& settings) {
    json = Json{{"enabled", settings.enabled},
                {"factor", settings.factor},
                {"camera", settings.camera},
                {"toggleKey", settings.toggle_key},
                {"arrows", settings.arrows}};
}

Json Schema() {
    // No "maximum": the schema states the only hard bound there is, and it is the one below.
    Json f = {{"type", "number"}, {"minimum", kMinimumFactor}};
    // A virtual-key code is 1..254; 0 means unbound.
    Json key = {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}};
    return ObjectSchema({{"enabled", ToggleSchema()}, {"factor", f}, {"camera", ToggleSchema()},
                         {"toggleKey", key}, {"arrows", ToggleSchema()}});
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Toggle(s.camera) && Toggle(s.arrows) && std::isfinite(s.factor) &&
           s.factor >= kMinimumFactor && s.toggle_key <= 255u;
}
// A typed value is coerced into the accepted range instead of being discarded: below the floor
// it becomes the floor, and a non-finite entry leaves the previous value alone.
double NormalizeFactor(const double requested, const double previous) noexcept {
    if (!std::isfinite(requested)) return previous;
    return requested < kMinimumFactor ? kMinimumFactor : requested;
}
float SliderSpan(const double factor, const float previous) noexcept {
    const double limit = static_cast<double>(std::numeric_limits<float>::max());
    double span = previous >= static_cast<float>(kMinimumFactor) ? previous : kSliderSpanFloor;
    // Decades, stopping before the last step so the product cannot overflow to infinity.
    while (span < factor && span < limit / 10.0) span *= 10.0;
    if (span < kSliderSpanFloor) span = kSliderSpanFloor;
    return span > limit ? static_cast<float>(limit) : static_cast<float>(span);
}

// The engine's own Vector3: three floats, passed to a managed method by address.
struct Vector3 {
    float x, y, z;
};
static_assert(sizeof(Vector3) == 12);

using charscale::ScaleRecord;
using charscale::ScaleRecords;
using charscale::Vec3f;

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    const CabbirdUiServiceV1* ui{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityTransformServiceV1* transforms{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdHookServiceV1* hooks{};
    const CabbirdInputServiceV1* input{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::atomic<CabbirdGenerationHandleV1> toggle_hotkey{};
    // Window-toggle binding state. Render and Game domains both read these; the callback writes.
    std::atomic_bool capture_active{false};
    std::atomic_bool hotkey_error{false};
    std::mutex settings_mutex;
    Settings settings; // Snapshot and persistence are serialized across Game and Render.
    const Method* set_scale{};
    const Method* get_scale{};
    charscale::camera::Controller camera;
    std::atomic_bool enabled{false};
    std::atomic<double> factor{kDefaultFactor};
    std::atomic_bool follow_camera{false};
    // The slider's own upper bound, Render domain only.
    float slider_span{static_cast<float>(kSliderSpanFloor)};
    // Arrow-key repeat timing. Game domain only.
    std::chrono::steady_clock::time_point arrow_next{};
    bool arrow_held{};
    std::atomic_bool refresh{false};
    // Published from the Game domain so the window can say why the controls do nothing: either
    // the build has no usable engine method, or an engine-facing service is missing. Both are
    // permanent for the session, unlike "no character yet".
    std::atomic_bool unavailable{false};
    std::atomic_bool camera_unavailable{false};
    // A taken entry point is its own case: the user can fix it by disabling the plugin that
    // owns it, which is not true of a missing engine method.
    std::atomic_bool camera_conflict{false};
    // Game domain only, including the stop cleanup callback.
    ScaleRecords records;
    std::chrono::steady_clock::time_point nextApply{};
    // THE BASE CAMERA DISTANCE, FROZEN WHILE FOLLOW IS ACTIVE.
    //
    // `player.distance_to_camera` is measured from the camera's CURRENT position, so it grows by
    // the very offset this plugin writes. Feeding it back into the offset is a positive feedback
    // loop: each pass sees a larger distance and moves the camera further, which is the runaway
    // zoom this field exists to prevent. It is sampled only while the offset is zero -- i.e. while
    // the camera is where the game put it -- and then held until follow is turned off again.
    double base_distance{};
    bool base_distance_valid{};
    // Camera diagnostics: the offset is published from the Game domain, but only the detour can
    // prove it was consumed, so the two facts are reported separately.
    std::chrono::steady_clock::time_point offset_since{};
    std::atomic_bool camera_enabled_logged{}, camera_idle_logged{};
    std::atomic_bool apply_failure_logged{}, restore_failure_logged{}, save_failure_logged{},
        draw_failure_logged{}, cleanup_failure_logged{}, camera_failure_logged{};
};

// Reads one key from the host's bitmap. The snapshot is a 256-bit field, one bit per virtual key.
bool KeyDown(const CabbirdInputSnapshotV1& snapshot, unsigned key) noexcept {
    return key < 256U && (snapshot.keys[key / 8U] & (1U << (key % 8U))) != 0;
}

// A window-toggle hotkey callback. It only flips the window; the scale itself keeps its own
// switch, because opening the window must not silently enable scaling.
void CABBIRD_CALL OnToggleHotkey(void* raw, CabbirdGenerationHandleV1 handle,
                                 const CabbirdInputSnapshotV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        // A rebind in progress owns the keyboard: the key being pressed is the new binding, not
        // a request to toggle.
        if (c.capture_active.load()) return;
        const auto active = c.toggle_hotkey.load();
        if (handle.id == 0 || handle.id != active.id || handle.generation != active.generation) return;
        if (!c.windows || !c.windows->toggle || c.window.id == 0) return;
        static_cast<void>(c.windows->toggle(c.windows->user, c.window));
    } catch (...) {
    }
}

// Binds the window-toggle key, or clears it when `key` is 0. Releasing the previous binding only
// happens after the new one is accepted, so a failed bind leaves the old key working.
CabbirdStatusV1 BindToggleHotkey(Context& c, const std::uint32_t key) {
    CabbirdGenerationHandleV1 next{};
    if (key != 0) {
        if (!c.input || !c.input->register_hotkey) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        // The id carries the key so two different bindings are distinct generations.
        const std::string id = "character-scale.toggle." + std::to_string(key);
        CabbirdHotkeySpecV1 spec{sizeof(spec)};
        spec.id = StringView(id);
        spec.virtual_key = key;
        // Extra modifiers are allowed so the key works with or without Shift/Ctrl held.
        spec.flags = CABBIRD_HOTKEY_V1_ALLOW_EXTRA_MODIFIERS;
        const auto status =
            c.input->register_hotkey(c.input->user, &spec, OnToggleHotkey, &c, &next);
        if (!Succeeded(status)) return status;
    }
    const auto previous = c.toggle_hotkey.load();
    if (previous.id != 0) {
        const auto status = c.input->release_hotkey(c.input->user, previous);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
            if (next.id != 0) static_cast<void>(c.input->release_hotkey(c.input->user, next));
            return status;
        }
    }
    c.toggle_hotkey.store(next);
    return Ok();
}

// A one-shot informational record. Unlike LogOnce it takes an argument, and the caller has
// already claimed the flag, so it never consults one.
void LogInfo(Context& c, std::string_view key, std::string_view english,
             std::string_view argument) noexcept {
    if (!c.core || !c.core->log) return;
    try {
        const auto message = Format(c.text, key, english, {argument});
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
    } catch (...) {
    }
}

void LogOnce(Context& c, std::atomic_bool& reported, std::string_view key,
             std::string_view english) noexcept {
    if (!c.core || !c.core->log || reported.exchange(true)) return;
    try {
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(c.text.Text(key, english)));
    } catch (...) {
    }
}

// Resolve UnityEngine.Transform's local-scale pair once, by name and verified shape.
// No game class, field offset or RVA is involved: this is the engine's own API.
bool Resolve(Runtime& runtime, Context& c) noexcept {
    if (c.set_scale && c.get_scale) return true;
    auto* transform = runtime.FindClassAnyImage("UnityEngine", "Transform");
    if (!transform) return false;
    const auto* set = runtime.FindMethodBySignature(transform, "set_localScale", {"UnityEngine.Vector3"});
    const auto* get = runtime.FindMethodBySignature(transform, "get_localScale", {});
    if (!set || !get) return false;
    const auto& api = runtime.Functions();
    if (runtime.TypeName(api.il2cpp_method_get_return_type(set)) != "System.Void" ||
        runtime.TypeName(api.il2cpp_method_get_return_type(get)) != "UnityEngine.Vector3")
        return false;
    // Both must be instance members; a static overload with the same shape would be
    // the wrong call and the runtime would reject the instance argument.
    uint32_t impl_flags = 0;
    if ((api.il2cpp_method_get_flags(set, &impl_flags) & 0x10u) != 0) return false;
    if ((api.il2cpp_method_get_flags(get, &impl_flags) & 0x10u) != 0) return false;
    c.set_scale = set;
    c.get_scale = get;
    return true;
}

bool ReadScale(Runtime& runtime, const CabbirdIl2CppApiV1* api, const Method* method, Object* transform,
               float value[3]) noexcept {
    if (!api || !api->il2cpp_object_unbox || !method || !transform) return false;
    Object* boxed{};
    if (!runtime.Invoke(method, transform, nullptr, &boxed) || !boxed) return false;
    charscale::camera::Vec3 unboxed{};
    if (!charscale::camera::seh::UnboxVec3(api, boxed, unboxed)) return false;
    value[0] = unboxed.x;
    value[1] = unboxed.y;
    value[2] = unboxed.z;
    return true;
}

bool WriteScale(Runtime& runtime, const Method* method, Object* transform, const float value[3]) noexcept {
    if (!method || !transform) return false;
    Vector3 scale{value[0], value[1], value[2]};
    void* arguments[]{&scale};
    Object* ignored{};
    return runtime.Invoke(method, transform, arguments, &ignored);
}

// The character root this frame, or null when there is no controlled character. The
// transform is re-resolved on every pass: a managed object address is not a handle and
// the scene may have replaced the entity since the last write.
bool ResolveRoot(Context& c, CabbirdUnityPlayerSnapshotV1& player, std::uint64_t& data,
                 std::uint64_t& transform) noexcept {
    data = 0;
    transform = 0;
    player = CabbirdUnityPlayerSnapshotV1{sizeof(player)};
    if (!c.player || !c.transforms) return false;
    if (!Succeeded(c.player->snapshot(c.player->user, &player)) || !PlayerValid(player)) return false;
    CabbirdUnityTransformResolveRequestV1 request{sizeof(request)};
    request.data = player.entity_id;
    CabbirdUnityTransformHandleV1 handle{sizeof(handle)};
    if (!Succeeded(c.transforms->resolve(c.transforms->user, &request, &handle)) ||
        handle.transform == 0 || handle.data != player.entity_id)
        return false;
    data = player.entity_id;
    transform = handle.transform;
    return true;
}

// Writes the requested scale to `transform` and records the pre-write value for it.
bool ScaleTo(Runtime& runtime, const CabbirdIl2CppApiV1* api, Context& c, const std::uint64_t data,
             const std::uint64_t transform_id, Object* transform, const double factor) noexcept {
    float current[3]{};
    if (!ReadScale(runtime, api, c.get_scale, transform, current)) return false;
    const Vec3f observed{current[0], current[1], current[2]};
    ScaleRecord& record = c.records.Observe(data, transform_id, observed);
    if (record.yielded) return true;
    const Vec3f target = ScaleRecords::Target(record, factor);
    // A no-op write is still success: the scale already is what the caller asked for.
    if (charscale::SameVec(observed, target)) return true;
    const float target_array[3]{target.x, target.y, target.z};
    if (!WriteScale(runtime, c.set_scale, transform, target_array)) return false;
    record.applied = target;
    return true;
}

// Camera follow wants the model to keep its on-screen size, which is a function of the scale the
// model actually has -- not of the requested factor, which the game may have overwritten.
double AppliedRatio(const Context& c, const std::uint64_t transform_id) noexcept {
    for (const auto& record : c.records.all())
        if (record.transform == transform_id) return ScaleRecords::Ratio(record);
    return 1.0;
}

CabbirdStatusV1 CABBIRD_CALL Apply(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) {
            c.unavailable.store(true);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        Runtime runtime(*api);
        if (!Resolve(runtime, c)) {
            // The engine's own local-scale pair is missing: this build cannot scale at all.
            c.unavailable.store(true);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
        std::uint64_t data{}, transform_id{};
        if (!ResolveRoot(c, player, data, transform_id)) {
            if (!c.player || !c.transforms) {
                c.unavailable.store(true);
                return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            }
            // No controlled character right now. Every record is kept: a loading screen can make
            // one pass unreadable without destroying the object, and the scale on it is still
            // ours to restore later.
            c.unavailable.store(false);
            return Ok();
        }
        auto* transform = reinterpret_cast<Object*>(static_cast<std::uintptr_t>(transform_id));
        if (!ScaleTo(runtime, api, c, data, transform_id, transform, c.factor.load()))
            return Status(CABBIRD_STATUS_V1_FAILED);
        c.unavailable.store(false);
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// Restores every recorded target whose scale is still the one we wrote. Targets the game has
// since changed are left alone: their value is the game's answer, not ours to overwrite.
bool RestoreAll(Runtime& runtime, const CabbirdIl2CppApiV1* api, Context& c) noexcept {
    bool complete = true;
    for (auto& record : c.records.all()) {
        if (record.yielded) continue;
        CabbirdUnityTransformResolveRequestV1 request{sizeof(request)};
        request.data = record.data;
        CabbirdUnityTransformHandleV1 handle{sizeof(handle)};
        if (!c.transforms || !Succeeded(c.transforms->resolve(c.transforms->user, &request, &handle)) ||
            handle.transform == 0 || handle.transform != record.transform ||
            handle.data != record.data)
            continue;  // The object is gone; its scale went with it.
        auto* transform = reinterpret_cast<Object*>(static_cast<std::uintptr_t>(handle.transform));
        float current[3]{};
        if (!ReadScale(runtime, api, c.get_scale, transform, current)) {
            complete = false;
            continue;
        }
        const Vec3f observed{current[0], current[1], current[2]};
        if (!charscale::SameVec(observed, record.applied)) continue;
        const float original_array[3]{record.original.x, record.original.y, record.original.z};
        if (!WriteScale(runtime, c.set_scale, transform, original_array)) complete = false;
    }
    // The table is cleared even after a failure: retrying a restore on every later tick would
    // re-write targets that were already put back, and a record whose target is gone has nothing
    // left to restore.
    c.records.Clear();
    return complete;
}

CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(*api);
        const bool camera_restored = c.camera.Restore(runtime);
        if (c.records.size() == 0)
            return camera_restored ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (!Resolve(runtime, c)) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        const bool scales_restored = RestoreAll(runtime, api, c);
        return camera_restored && scales_restored ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// The host runs this cleanup on the Game domain before Lifecycle Stop().
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.enabled.store(false);
    c.follow_camera.store(false);
    c.camera.SetOffset(0.0);
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
    if (!Succeeded(status))
        LogOnce(c, c.cleanup_failure_logged, "log.restore_failed",
                "Character scale could not restore the original model size.");
    return status;
}

CabbirdStatusV1 CABBIRD_CALL RestoreCamera(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto& c = *static_cast<Context*>(raw);
        return c.camera.Restore(Runtime(*api)) ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// Both publication and the post-LateUpdate hook run on the Game domain.
CabbirdStatusV1 CABBIRD_CALL UpdateCamera(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        // A missing metadata or hook service is permanent for this session; everything below is
        // transient (the camera has not spawned yet, or a class is not loaded yet).
        if (!c.metadata || !c.hooks) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(*api);
        // Publish reports WHY it failed: NOT_FOUND is a scene without a main camera (transient),
        // UNAVAILABLE is a method or field this build does not expose, FAILED is an ABI mismatch.
        // The caller reports only the permanent ones.
        const auto published = c.camera.Publish(c.metadata, runtime);
        if (!Succeeded(published)) return published;
        // Install only while follow is requested; disabling follow relinquishes the entry point.
        return c.camera.Install(c.hooks);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// Arrow keys change the factor while the plugin is enabled. Reads the host's key bitmap, so it
// needs no hotkey registration and cannot conflict with another plugin's bindings.
void StepFromArrows(Context& c) {
    {
        std::scoped_lock lock(c.settings_mutex);
        if (!c.settings.arrows) return;
    }
    if (!c.input || !c.input->snapshot) return;
    CabbirdInputSnapshotV1 snapshot{sizeof(snapshot)};
    if (!Succeeded(c.input->snapshot(c.input->user, &snapshot))) return;
    // While the user is typing in the host UI the arrows belong to the text field.
    if ((snapshot.capture_flags & (CABBIRD_INPUT_CAPTURE_V1_KEYBOARD |
                                   CABBIRD_INPUT_CAPTURE_V1_TEXT)) != 0) {
        c.arrow_next = {};
        return;
    }
    const bool left = KeyDown(snapshot, kArrowLeft);
    const bool right = KeyDown(snapshot, kArrowRight);
    if (!left && !right) {
        c.arrow_next = {};
        c.arrow_held = false;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!c.arrow_held) {
        // First press acts immediately; holding waits out the delay before repeating.
        c.arrow_held = true;
        c.arrow_next = now + kArrowDelay;
    } else {
        if (now < c.arrow_next) return;
        c.arrow_next = now + kArrowRepeat;
    }
    const double step = right ? kArrowStep : 1.0 / kArrowStep;
    std::scoped_lock lock(c.settings_mutex);
    if (!c.settings.arrows || !c.settings.enabled) return;
    const double requested = c.settings.factor * step;
    const double clamped = requested < kMinimumFactor ? kMinimumFactor : requested;
    if (!std::isfinite(clamped)) return;
    c.factor.store(clamped);
    // Persisted through the same path the window uses: the slider is a view of this value, so a
    // arrow-key change must survive a restart exactly like a drag does.
    c.settings.factor = clamped;
    c.refresh.store(true);
    if (!c.config.Queue(Json(c.settings)))
        LogOnce(c, c.save_failure_logged, "log.save_failed",
                "Character scale settings could not be queued for saving.");
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (c.enabled.load()) StepFromArrows(c);
        if (c.refresh.exchange(false)) c.nextApply = {};
        if (!c.enabled.load() || !c.follow_camera.load()) {
            c.base_distance_valid = false;
            if (c.camera.Active()) {
                const auto restored = c.il2cpp->with_runtime(c.il2cpp->user, RestoreCamera, &c);
                const auto released = c.camera.Release(c.hooks);
                if (!Succeeded(restored) || !Succeeded(released))
                    LogOnce(c, c.camera_failure_logged, "log.camera_failed",
                            "Character scale could not enable camera follow.");
            }
            c.camera_conflict.store(false);
            c.camera_unavailable.store(false);
        }
        if (!c.enabled.load()) {
            // One restore pass per disable: the table is cleared afterwards, because re-writing a
            // target on every tick would fight a value the game has since set itself. A failed
            // write is reported once in the log rather than retried forever.
            if (c.records.size() != 0) {
                const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Restore, &c);
                if (!Succeeded(status))
                    LogOnce(c, c.restore_failure_logged, "log.restore_failed",
                            "Character scale could not restore the original model size.");
            }
            c.camera.SetOffset(0.0);
            return;
        }
        // Poll while enabled even when a pass failed: a scene load replaces the character and its
        // transform, and the scale has to follow the new one.
        const auto now = std::chrono::steady_clock::now();
        if (now >= c.nextApply) {
            c.nextApply = now + kReapplyInterval;
            const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Apply, &c);
            // UNAVAILABLE and "no character yet" are normal states, not failures: the pass is
            // retried on the next interval and only a rejected managed call is logged.
            if (!Succeeded(status) && status.code == CABBIRD_STATUS_V1_FAILED)
                LogOnce(c, c.apply_failure_logged, "log.apply_failed",
                        "Character scale could not set the model scale.");
        }
        // Keeping the model the same size on screen means `distance * scale`, so the extra
        // distance is `distance * (scale - 1)` -- a multiple of how far away the camera already
        // is. A fixed number of metres was the first version's mistake: at 2x it moved the camera
        // back one metre when the camera sits five to eight metres away, which is invisible.
        //
        // The distance comes from the game's own camera-to-player reading, so scaling is 1:1 with
        // what the player sees rather than with a constant this plugin guessed.
        double offset = 0.0;
        if (!c.follow_camera.load()) {
            // Turning follow off drops the frozen distance, so the next activation samples the
            // game's own camera position again.
            c.base_distance_valid = false;
        } else {
            CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
            std::uint64_t data{}, transform_id{};
            if (ResolveRoot(c, player, data, transform_id)) {
                const double ratio = AppliedRatio(c, transform_id);
                // THE DISTANCE MUST BE MEASURED FROM THE GAME'S OWN CAMERA POSITION.
                //
                // `player.distance_to_camera` is measured from the camera's CURRENT position,
                // which already includes this plugin's offset. Using it here would feed the offset
                // back into its own input: every pass would see a larger distance and push the
                // camera further, which is the runaway zoom this code has to prevent. The detour
                // publishes the position the game computed BEFORE the offset, so the natural
                // distance stays constant however far the camera is pushed.
                float natural_x{}, natural_y{}, natural_z{};
                const bool have_natural = c.camera.NaturalCamera(natural_x, natural_y, natural_z);
                if (have_natural && std::isfinite(player.position[0])) {
                    const double dx = static_cast<double>(natural_x) - player.position[0];
                    const double dy = static_cast<double>(natural_y) - player.position[1];
                    const double dz = static_cast<double>(natural_z) - player.position[2];
                    const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (std::isfinite(distance) && distance > 0.0) {
                        c.base_distance = distance;
                        c.base_distance_valid = true;
                    }
                }
                // A shrunken model needs the camera CLOSER, which would push it into the character
                // and through geometry. Only the larger direction is applied; below 1x the camera
                // stays where the game put it.
                if (ratio > 1.0 && c.base_distance_valid && c.base_distance > 0.0)
                    offset = c.base_distance * (ratio - 1.0);
                // Recorded once, when the offset first becomes real: it is the difference
                // between "the switch is on" and "the camera is actually moving".
                if (offset > 0.0 && !c.camera_enabled_logged.exchange(true)) {
                    c.offset_since = now;
                    LogInfo(c, "log.camera_enabled",
                            "Character scale: camera follow active, moving the camera back by {0} m",
                            Number(offset));
                }
            }
        }
        c.camera.SetOffset(offset);
        if (!c.follow_camera.load()) return;
        const auto camera_status = c.il2cpp->with_runtime(c.il2cpp->user, UpdateCamera, &c);
        // Each failure is a different thing for the user, so each gets its own state:
        //   * CONFLICT  -- another plugin owns RunAfterLateUpdate (BetterPose hooks it too);
        //   * UNAVAILABLE -- this build lacks the engine method or the hook service;
        //   * FAILED    -- the direct-call ABI check did not match.
        // A camera that has not spawned yet resolves on a later tick, so NOT_FOUND is not shown.
        c.camera_conflict.store(camera_status.code == CABBIRD_STATUS_V1_CONFLICT);
        c.camera_unavailable.store(camera_status.code == CABBIRD_STATUS_V1_UNAVAILABLE ||
                                   camera_status.code == CABBIRD_STATUS_V1_FAILED);
        if (!Succeeded(camera_status) && camera_status.code == CABBIRD_STATUS_V1_FAILED)
            LogOnce(c, c.camera_failure_logged, "log.camera_failed",
                    "Character scale could not enable camera follow.");
        // A non-zero offset only proves the Game domain published it. Three distinct faults look
        // identical from outside, so each is reported once with its own text.
        if (offset > 0.0 && c.offset_since != std::chrono::steady_clock::time_point{} &&
            now - c.offset_since > std::chrono::seconds(3)) {
            if (!c.camera.Installed()) {
                LogOnce(c, c.camera_idle_logged, "log.camera_not_installed",
                        "Character scale: the post-LateUpdate hook was not installed, so camera follow cannot run.");
            } else if (c.camera.AppliedFrames() == 0) {
                LogOnce(c, c.camera_idle_logged, "log.camera_idle",
                        "Character scale: the post-LateUpdate hook is installed but ran no passes on the game thread.");
            }
        }
    } catch (...) {
        auto& c = *static_cast<Context*>(raw);
        LogOnce(c, c.apply_failure_logged, "log.apply_failed",
                "Character scale could not set the model scale.");
    }
}

std::string KeyName(Context& c, std::uint32_t key) {
    if (key == 0) return c.text.Text("hotkey.none", "Unassigned");
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    const LONG parameter = static_cast<LONG>((scan & 0xffu) << 16u) |
                           ((scan & 0xff00u) ? (1L << 24u) : 0);
    wchar_t name[64]{};
    const int count = GetKeyNameTextW(parameter, name, static_cast<int>(std::size(name)));
    char utf8[256]{};
    const int bytes = count > 0 ? WideCharToMultiByte(CP_UTF8, 0, name, count, utf8,
                                                     sizeof(utf8), nullptr, nullptr) : 0;
    return bytes > 0 ? std::string(utf8, bytes) : std::to_string(key);
}

void DrawContent(Context& c, Settings& s) {
    const auto* ui = c.ui;
    ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Scale the character model")),
                 &s.enabled);
    // The slider covers the current factor, so the knob sits inside the track and dragging never
    // snaps a typed value back down.
    const double limit = static_cast<double>(std::numeric_limits<float>::max());
    float dragged = static_cast<float>(std::min(s.factor, limit));
    c.slider_span = SliderSpan(s.factor, c.slider_span);
    if (ui->slider_float(ui->user, StringView(c.text.Text("settings.factor", "Model scale factor")),
                         &dragged, static_cast<float>(kMinimumFactor), c.slider_span))
        s.factor = dragged;
    // Direct entry for the exact value, including anything above the slider's current span.
    double typed = s.factor;
    if (ui->input_double(ui->user,
                         StringView(c.text.Text("settings.factor_exact", "Exact scale factor")), &typed,
                         0.5, 2.0)) {
        s.factor = NormalizeFactor(typed, s.factor);
        c.slider_span = SliderSpan(s.factor, c.slider_span);
    }
    ui->checkbox(ui->user,
                 StringView(c.text.Text("settings.camera", "Move the camera back with the model")),
                 &s.camera);
    // Numpad arrows are a fixed, unregistered binding: they read the key bitmap, so they need no
    // hotkey slot and cannot collide with another plugin's bindings. Stated here because there is
    // nowhere else the user could discover it.
    ui->checkbox(ui->user, StringView(c.text.Text("settings.arrows", "Arrow keys change the factor")),
                 &s.arrows);
    // The window-toggle key. Default is unbound; pressing the button starts a capture, and the
    // next key the user presses becomes the binding. This polls `was_pressed` rather than using a
    // dedicated capture entry point, which is what the other plugins do and the only one this ABI
    // exposes.
    const bool capturing = c.capture_active.load();
    {
        std::string label = capturing ? c.text.Text("hotkey.capture", "Press a key...")
                                      : Format(c.text, "hotkey.toggle", "Window toggle key: {0}",
                                               {KeyName(c, s.toggle_key)});
        label += "###character-scale.toggle-key";
        if (ui->button(ui->user, StringView(label), 0.0f, 0.0f)) {
            c.capture_active.store(!capturing);
            c.hotkey_error.store(false);
        }
    }
    if (s.toggle_key != 0 &&
        ui->button(ui->user, StringView(c.text.Text("hotkey.clear", "Clear hotkey")), 0.0f, 0.0f)) {
        if (Succeeded(BindToggleHotkey(c, 0))) {
            s.toggle_key = 0;
            c.capture_active.store(false);
            c.hotkey_error.store(false);
        } else c.hotkey_error.store(true);
    }
    // Use the capture state at the start of this frame, excluding the activation click.
    if (capturing && c.capture_active.load() && c.input && c.input->was_pressed) {
        for (std::uint32_t key = VK_BACK; key < 255; ++key) {
            if (key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU ||
                (key >= VK_LSHIFT && key <= VK_RMENU) || key == VK_LWIN || key == VK_RWIN)
                continue;
            int pressed = 0;
            if (!Succeeded(c.input->was_pressed(c.input->user, key, &pressed)) || !pressed) continue;
            if (key == VK_ESCAPE) {
                // Esc cancels and keeps whatever was bound before.
                c.capture_active.store(false);
                break;
            }
            if (!Succeeded(BindToggleHotkey(c, key))) {
                c.hotkey_error.store(true);
            } else {
                s.toggle_key = key;
                c.hotkey_error.store(false);
                c.capture_active.store(false);
            }
            break;
        }
    }
    if (c.hotkey_error.load())
        ui->text(ui->user, StringView(c.text.Text("hotkey.error",
                                                  "Could not bind the hotkey, it may be in use")));
    if (ui->button(ui->user, StringView(c.text.Text("settings.reset", "Restore original size")), 0.0f,
                   0.0f)) {
        s.enabled = 0;
        s.factor = kDefaultFactor;
        c.slider_span = static_cast<float>(kSliderSpanFloor);
    }
    // Only states the user cannot fix by waiting are worth naming: an unbound build or a missing
    // service. "No character loaded yet" stays silent; the scale applies when one appears.
    if (s.enabled && c.unavailable.load())
        ui->text(ui->user, StringView(c.text.Text("status.unavailable",
                                                  "Character scale services are unavailable")));
    if (s.enabled && s.camera && c.camera_conflict.load())
        ui->text(ui->user, StringView(c.text.Text("status.camera_conflict",
                                                  "Camera follow is off: another plugin owns the post-LateUpdate hook")));
    else if (s.enabled && s.camera && c.camera_unavailable.load())
        ui->text(ui->user, StringView(c.text.Text("status.camera_unavailable",
                                                  "Camera follow is unavailable on this build")));
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open)
            return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow {
            Context& c;
            ~EndWindow() { static_cast<void>(c.windows->end(c.windows->user, c.window)); }
        } end{c};
        if (!visible) return;
        Settings before;
        {
            std::scoped_lock lock(c.settings_mutex);
            before = c.settings;
        }
        auto edited = before;
        DrawContent(c, edited);
        if (edited != before && Valid(edited)) {
            std::scoped_lock lock(c.settings_mutex);
            // Merge only edited fields: an arrow step during Draw must survive unrelated UI edits.
            if (edited.enabled != before.enabled) c.settings.enabled = edited.enabled;
            if (edited.factor != before.factor) c.settings.factor = edited.factor;
            if (edited.camera != before.camera) c.settings.camera = edited.camera;
            if (edited.arrows != before.arrows) c.settings.arrows = edited.arrows;
            if (edited.toggle_key != before.toggle_key) c.settings.toggle_key = edited.toggle_key;
            c.enabled.store(c.settings.enabled != 0);
            c.factor.store(c.settings.factor);
            c.follow_camera.store(c.settings.camera != 0);
            c.refresh.store(true);
            if (!c.config.Queue(Json(c.settings)))
                LogOnce(c, c.save_failure_logged, "log.save_failed",
                        "Character scale settings could not be queued for saving.");
        }
    } catch (...) {
        auto& c = *static_cast<Context*>(raw);
        LogOnce(c, c.draw_failure_logged, "log.draw_failed", "Character scale window update failed.");
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->transforms = Query<CabbirdUnityTransformServiceV1>(host, CABBIRD_UNITY_TRANSFORM_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        c->input = Query<CabbirdInputServiceV1>(host, CABBIRD_INPUT_SERVICE_V1_ID);
        if (!c->ui || !c->ui->text || !c->ui->checkbox || !c->ui->slider_float || !c->ui->button ||
            !c->ui->input_double || !c->il2cpp || !c->il2cpp->with_runtime || !c->windows ||
            !c->windows->register_window || !c->windows->release_window || !c->windows->state ||
            !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, "character-scale-settings", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                const auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = loaded;
            }
        } catch (...) {
        }
        // The engine-facing services are optional: an unbound build reports UNAVAILABLE at query
        // time, and the window then explains the state.
        if (c->player && !c->player->snapshot) c->player = nullptr;
        if (c->transforms && (!c->transforms->resolve || !c->transforms->position)) c->transforms = nullptr;
        if (c->metadata && (!c->metadata->resolve_method || !c->metadata->resolve_instance_field))
            c->metadata = nullptr;
        if (c->hooks && (!c->hooks->create || !c->hooks->release || !c->hooks->begin_callback ||
                         !c->hooks->end_callback))
            c->hooks = nullptr;
        if (c->input && (!c->input->register_hotkey || !c->input->release_hotkey ||
                         !c->input->snapshot || !c->input->was_pressed))
            c->input = nullptr;
        c->enabled.store(c->settings.enabled);
        c->factor.store(c->settings.factor);
        c->follow_camera.store(c->settings.camera != 0);
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(),
                                                                 &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Character Scale");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("character-scale");
        spec.title = StringView(title);
        spec.initial_width = 380;
        spec.initial_height = 240;
        spec.minimum_width = 100;
        spec.minimum_height = 100;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        if (c.settings.toggle_key != 0 && !Succeeded(BindToggleHotkey(c, c.settings.toggle_key)))
            c.hotkey_error.store(true);
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.enabled.store(false);
        c.follow_camera.store(false);
        // Game cleanup has already restored Unity state; Lifecycle only releases drained resources.
        auto result = c.camera.Release(c.hooks);
        const auto hotkey = c.toggle_hotkey.load();
        if (hotkey.id != 0 && c.input && c.input->release_hotkey) {
            const auto status = c.input->release_hotkey(c.input->user, hotkey);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.toggle_hotkey.store({});
            else if (Succeeded(result)) result = status;
        }
        if (!c.config.Stop() && Succeeded(result)) result = Status(CABBIRD_STATUS_V1_FAILED);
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
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {
    }
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d),
          CABBIRD_PLUGIN_API_V1_MAJOR,
          CABBIRD_PLUGIN_API_V1_MINOR,
          StringView("cabbird.character-scale"),
          StringView("Character Scale"),
          StringView("Cabbird"),
          StringView("1.4.1"),
          Load,
          Start,
          Stop,
          Unload,
          Update,
          Draw};
    return Ok();
}
