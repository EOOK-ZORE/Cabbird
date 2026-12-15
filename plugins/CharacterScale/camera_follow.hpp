// Camera follow for Character Scale.
//
// WHY THE HOOK POINT IS `RunAfterLateUpdate` AND NOT A RENDER ENTRY
// -------------------------------------------------------------
// The first version hooked `UniversalRenderPipeline.RenderCameraStack`, on the reasoning that
// CameraTools hooks the same entry. The game's own log proved that wrong: the plugin recorded
// "camera follow active, moving the camera back 33.895 m" and then, three seconds later, "the
// render hook ran no frames". `RenderCameraStack` is simply not called on this build, so the
// offset was published every tick and consumed by nobody.
//
// `Lens.Framework.UpdateSource.RunAfterLateUpdate` is the point BetterPose already uses on this
// game, and it sits exactly where this feature needs to be: AFTER the game's camera controller
// has written its position in LateUpdate, and BEFORE anything renders. A write there is therefore
// what the frame actually shows, with no need to undo it inside the same callback.
//
// WHY THERE IS STILL NO PER-FRAME RESTORE, BUT A BASE TRACKING
// ------------------------------------------------------------
// With a render-entry hook the value had to be put back immediately, because the render call
// itself was the only consumer. Here the write survives to the frame boundary, and the next
// frame's LateUpdate is expected to compute the camera position again from the game's own state.
// So nothing is restored during the frame -- but a controller that READS the camera's current
// position (a damped follow, for instance) would then read back our offset and compound it.
//
// The defence is to remember what we wrote and what it was written from. On the next pass, if the
// live position is still exactly the value we wrote, nobody recomputed it, so the base is the
// remembered base; otherwise the live value is a fresh one from the game and becomes the base.
// That is correct whether or not the controller rewrites, and it cannot accumulate.
//
// THREADING
// ---------
// `RunAfterLateUpdate` runs on the game thread, which is why the direct native calls below are
// safe here. They are still verified against the engine's own `il2cpp_runtime_invoke` result
// before the hook is installed: a mismatched calling convention reads garbage, and garbage
// silently renders an unmodified frame, which is indistinguishable from "the feature is off".
//
// The hook callback takes a `begin_callback` lease for its whole duration. Without one the host
// cannot know this code is still on the stack and will report a drained unload while it runs.
#pragma once

#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace charscale::camera {
using cabbird::sdk::StringView;
using cabbird::sdk::Succeeded;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Runtime = cabbird::sdk::il2cpp::Context;

inline CabbirdStatusV1 Status(std::uint32_t code) noexcept {
    return {code, 0, {nullptr, 0}};
}

struct Vec3 {
    float x, y, z;
};
struct Quat {
    float x, y, z, w;
};
static_assert(sizeof(Vec3) == 12 && sizeof(Quat) == 16);

// Windows x64 IL2CPP ABI. Only the `*_Injected` shape is used, on purpose: it returns void and
// writes through a pointer argument, so it needs no hidden-return-buffer handling.
using InjectedVec3Fn = void (CABBIRD_CALL*)(Object*, Vec3*, const Method*);
using InjectedQuatFn = void (CABBIRD_CALL*)(Object*, Quat*, const Method*);
// `RunAfterLateUpdate` is a static parameterless void method; the MethodInfo travels in RCX,
// the same shape BetterPose calls.
using AfterLateFn = void (CABBIRD_CALL*)(const Method*);

namespace seh {

inline bool UnboxVec3(const CabbirdIl2CppApiV1* api, Object* boxed, Vec3& out) noexcept {
    if (!api || !api->il2cpp_object_unbox || !boxed) return false;
    __try {
        const void* value = api->il2cpp_object_unbox(boxed);
        if (!value) return false;
        std::memcpy(&out, value, sizeof(out));
        return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool ReadPtr(std::uintptr_t address, std::uintptr_t& out) noexcept {
    __try {
        std::memcpy(&out, reinterpret_cast<const void*>(address), sizeof(out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

inline bool InjectedVec3(InjectedVec3Fn fn, Object* self, Vec3* value,
                         const Method* method) noexcept {
    if (!fn || !self || !value || !method) return false;
    __try {
        fn(self, value, method);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool InjectedQuat(InjectedQuatFn fn, Object* self, Quat* value,
                         const Method* method) noexcept {
    if (!fn || !self || !value || !method) return false;
    __try {
        fn(self, value, method);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace seh

// A resolved method with both the metadata address (for a direct native call) and the live
// MethodInfo the runtime itself handed back. Both are required: the address without the
// MethodInfo cannot be called, and the MethodInfo without a verified shape could be the wrong
// overload.
struct Entry {
    std::uintptr_t address{};
    const Method* method{};
    bool valid() const noexcept { return address != 0 && method != nullptr; }
};

// Forward of the camera's own rotation. Unity's basis is +Z forward.
inline Vec3 Forward(const Quat& q) noexcept {
    return {static_cast<float>(2.0 * (q.x * q.z + q.w * q.y)),
            static_cast<float>(2.0 * (q.y * q.z - q.w * q.x)),
            static_cast<float>(1.0 - 2.0 * (q.x * q.x + q.y * q.y))};
}

inline bool SameVec(const Vec3& a, const Vec3& b) noexcept {
    return std::memcmp(&a, &b, sizeof(Vec3)) == 0;
}

// Resolves and verifies one method by its complete runtime shape: the metadata service proves
// the shape exists and is unique, and the runtime lookup proves the MethodInfo we call is that
// shape.
inline Entry ResolveVerified(const CabbirdUnityMetadataServiceV1* metadata, const Runtime& runtime,
                             const char* ns, const char* type, const char* name,
                             const char* return_type, std::initializer_list<const char*> parameters,
                             bool is_static) {
    Entry entry;
    if (!metadata || !metadata->resolve_method) return entry;
    const std::string full_type =
        (ns && ns[0]) ? std::string(ns) + "." + type : std::string(type);
    std::vector<CabbirdStringViewV1> parameter_views;
    parameter_views.reserve(parameters.size());
    for (const char* parameter : parameters) parameter_views.push_back(StringView(parameter));

    CabbirdUnityMethodRequestV1 request{sizeof(request)};
    request.method_kind = is_static ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE;
    request.module_name = StringView("GameAssembly.dll");
    request.type_name = StringView(full_type);
    request.method_name = StringView(name);
    request.return_type = StringView(return_type);
    request.parameter_types = parameter_views.data();
    request.parameter_count = parameter_views.size();

    CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
    if (!Succeeded(metadata->resolve_method(metadata->user, &request, &resolved)) ||
        resolved.address == 0)
        return entry;

    auto* klass = runtime.FindClassAnyImage(ns, type);
    if (!klass) return entry;
    const auto* method = runtime.FindMethodBySignature(klass, name, parameters);
    if (!method) return entry;
    const auto& api = runtime.Functions();
    if (runtime.TypeName(api.il2cpp_method_get_return_type(method)) != return_type) return entry;
    uint32_t flags = 0;
    if (((api.il2cpp_method_get_flags(method, &flags) & 0x10u) != 0) != is_static) return entry;
    entry.address = resolved.address;
    entry.method = method;
    return entry;
}

// Shared controls are atomic; position tracking belongs to the Game thread. The LateUpdate
// body performs no allocation or locking.
struct State {
    std::atomic<Object*> camera{nullptr};
    std::atomic<Object*> transform{nullptr};
    std::atomic<double> offset{0.0};
    std::atomic<std::uintptr_t> cached_ptr_offset{0};
    std::atomic<bool> has_cached_ptr{false};

    std::atomic<std::uintptr_t> get_position{0};
    std::atomic<std::uintptr_t> set_position{0};
    std::atomic<std::uintptr_t> get_rotation{0};
    std::atomic<const Method*> get_position_method{nullptr};
    std::atomic<const Method*> set_position_method{nullptr};
    std::atomic<const Method*> get_rotation_method{nullptr};
    // Host output storage: written before the hook is enabled, unchanged until it is drained.
    std::uintptr_t hook_original{};
    CabbirdGenerationHandleV1 hook{};
    const CabbirdHookServiceV1* hooks{};
    // The thread that ran the install. LateUpdate is a game-thread callback; anything else
    // calling the same entry would make the direct native calls unsafe.
    std::atomic<std::uint32_t> game_thread{0};
    std::atomic<bool> running{false};
    // Published diagnostics; position tracking below is Game-thread-only.
    std::atomic<std::uint64_t> applied_frames{0};

    // Base tracking lives here rather than in Controller so the detour reads one object.
    Vec3 written{};
    Vec3 base{};
    bool has_write{};
    Object* written_transform{}; // Protected by the pinned transform handle, Game domain only.
    // The game's OWN camera position for the latest pass, published for the Game domain.
    //
    // This is the one camera position that never contains this plugin's write: it is what the
    // game computed before the offset was applied. The Game domain needs it to measure the
    // natural camera-to-player distance, and measuring from the live position instead would feed
    // the offset back into its own input -- the runaway zoom this field exists to prevent.
    std::atomic<float> natural_x{0.0f};
    std::atomic<float> natural_y{0.0f};
    std::atomic<float> natural_z{0.0f};
    std::atomic<bool> has_natural{false};
};

inline bool Alive(const State& state, Object* object) noexcept {
    if (!object) return false;
    const std::uintptr_t offset = state.cached_ptr_offset.load(std::memory_order_relaxed);
    if (!state.has_cached_ptr.load(std::memory_order_relaxed) || offset == 0) return false;
    std::uintptr_t native = 0;
    return seh::ReadPtr(reinterpret_cast<std::uintptr_t>(object) + offset, native) && native != 0;
}

inline bool ReadPosition(const State& state, Object* transform, Vec3& out) noexcept {
    const auto fn = reinterpret_cast<InjectedVec3Fn>(state.get_position.load(std::memory_order_relaxed));
    const auto method = state.get_position_method.load(std::memory_order_relaxed);
    if (!seh::InjectedVec3(fn, transform, &out, method)) return false;
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

inline bool ReadRotation(const State& state, Object* transform, Quat& out) noexcept {
    const auto fn = reinterpret_cast<InjectedQuatFn>(state.get_rotation.load(std::memory_order_relaxed));
    const auto method = state.get_rotation_method.load(std::memory_order_relaxed);
    if (!seh::InjectedQuat(fn, transform, &out, method)) return false;
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z) &&
           std::isfinite(out.w);
}

inline bool WritePosition(const State& state, Object* transform, const Vec3& value) noexcept {
    const auto fn = reinterpret_cast<InjectedVec3Fn>(state.set_position.load(std::memory_order_relaxed));
    const auto method = state.set_position_method.load(std::memory_order_relaxed);
    Vec3 copy = value;
    return seh::InjectedVec3(fn, transform, &copy, method);
}

// The offset actually applied this frame. Kept out of the detour's hot path so the arithmetic is
// one place and testable.
inline Vec3 OffsetFrom(const Vec3& base, const Quat& rotation, const double offset) noexcept {
    const Vec3 forward = Forward(rotation);
    return {static_cast<float>(base.x - forward.x * offset),
            static_cast<float>(base.y - forward.y * offset),
            static_cast<float>(base.z - forward.z * offset)};
}

// The detour. It runs inside the game thread's LateUpdate and must never allocate, lock, log, or
// throw across the boundary.
inline void CABBIRD_CALL Detour(const Method* method, State* state,
                                std::uintptr_t original_address,
                                const CabbirdHookServiceV1* hooks,
                                CabbirdGenerationHandleV1 hook) noexcept {
    const auto original = reinterpret_cast<AfterLateFn>(original_address);
    if (state == nullptr) return;

    // The lease is what lets the host know this code is on the stack. Without it a stop request
    // can unload the DLL mid-callback.
    CabbirdGenerationHandleV1 lease{};
    const bool leased = hooks && hooks->begin_callback &&
                        Succeeded(hooks->begin_callback(hooks->user, hook, &lease)) && lease.id != 0;
    struct LeaseGuard {
        const CabbirdHookServiceV1* hooks;
        CabbirdGenerationHandleV1 lease;
        ~LeaseGuard() noexcept {
            if (hooks && hooks->end_callback && lease.id != 0)
                static_cast<void>(hooks->end_callback(hooks->user, lease));
        }
    } guard{hooks, lease};

    // The game's own LateUpdate work runs first: the camera position we are about to read must be
    // the one this frame computed, not last frame's.
    if (original) original(method);

    if (!leased || !state->running.load(std::memory_order_acquire)) return;
    const std::uint32_t game_thread = state->game_thread.load(std::memory_order_relaxed);
    if (game_thread != 0 && GetCurrentThreadId() != game_thread) return;

    const double offset = state->offset.load(std::memory_order_relaxed);
    Object* camera = state->camera.load(std::memory_order_relaxed);
    Object* transform = state->transform.load(std::memory_order_relaxed);
    if (!camera || !transform || !Alive(*state, camera) || !Alive(*state, transform)) {
        state->has_write = false;
        state->has_natural.store(false, std::memory_order_release);
        return;
    }
    if (state->written_transform != transform) state->has_write = false;
    Vec3 live{};
    Quat rotation{};
    if (!ReadPosition(*state, transform, live) || !ReadRotation(*state, transform, rotation)) {
        state->has_write = false;
        return;
    }
    // If the live value is still exactly what we wrote, nothing recomputed it since: the base is
    // the one we remembered. Otherwise the game produced a fresh position and that is the base.
    // This is what makes the write non-accumulating whether or not the controller rewrites.
    const Vec3 base = (state->has_write && SameVec(live, state->written)) ? state->base : live;
    state->natural_x.store(base.x, std::memory_order_relaxed);
    state->natural_y.store(base.y, std::memory_order_relaxed);
    state->natural_z.store(base.z, std::memory_order_relaxed);
    state->has_natural.store(true, std::memory_order_release);
    if (!(offset > 1e-3)) {
        // Camera follow is off. Undo a write we still own, so turning the switch off returns the
        // camera to the game's own value immediately rather than at the next recomputation.
        if (state->has_write && SameVec(live, state->written))
            static_cast<void>(WritePosition(*state, transform, state->base));
        state->has_write = false;
        return;
    }
    const Vec3 moved = OffsetFrom(base, rotation, offset);
    if (!std::isfinite(moved.x) || !std::isfinite(moved.y) || !std::isfinite(moved.z)) {
        state->has_write = false;
        return;
    }
    if (!WritePosition(*state, transform, moved)) {
        state->has_write = false;
        return;
    }
    state->written = moved;
    state->base = base;
    state->has_write = true;
    state->written_transform = transform;
    state->applied_frames.fetch_add(1, std::memory_order_relaxed);
}

// The one static the detour needs. A hook body has no user pointer, so the active instance is
// published before create; host output slots are filled before enable, and cleared after drain.
inline std::atomic<State*> g_active{nullptr};

// Game-domain half: resolve, verify, publish, install, release.
struct Controller {
    State state;
    Entry after_late_update;
    // Cached so the per-frame publish does not walk every assembly twice a second.
    const Method* get_main{};
    const Method* get_transform{};
    // The value-returning getter, used only to check the direct call's ABI.
    const Method* plain_get_position{};
    CabbirdIl2CppGCHandleV1 camera_handle{};
    CabbirdIl2CppGCHandleV1 transform_handle{};
    bool attempted{};
    bool installed{};
    bool abi_verified{};
    // Why the last install attempt failed, for the window and the log. Not persisted state.
    CabbirdStatusV1 last_status{};

    std::uint64_t AppliedFrames() const noexcept {
        return state.applied_frames.load(std::memory_order_relaxed);
    }

    bool Installed() const noexcept { return installed; }
    bool Active() const noexcept { return installed || attempted || camera_handle || transform_handle; }

    // The game's own camera position from the latest detour pass, or false when none is known.
    // Read from the Game domain; the detour publishes it on the game thread.
    bool NaturalCamera(float& x, float& y, float& z) const noexcept {
        if (!state.has_natural.load(std::memory_order_acquire)) return false;
        x = state.natural_x.load(std::memory_order_relaxed);
        y = state.natural_y.load(std::memory_order_relaxed);
        z = state.natural_z.load(std::memory_order_relaxed);
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
    }

    // `m_CachedPtr` is the engine's own "is this native object still alive" field. Reading it
    // through its verified offset is what lets the detour reject a destroyed wrapper without
    // calling into the runtime.
    bool Resolve(const CabbirdUnityMetadataServiceV1* metadata, const Runtime& runtime) {
        if (state.get_position_method.load() && state.set_position_method.load() &&
            state.get_rotation_method.load() && after_late_update.valid() && state.has_cached_ptr.load())
            return true;
        if (!runtime.FindClassAnyImage("UnityEngine", "Transform") ||
            !runtime.FindClassAnyImage("UnityEngine", "Camera"))
            return false;

        const auto position = ResolveVerified(
            metadata, runtime, "UnityEngine", "Transform", "get_position_Injected", "System.Void",
            {"UnityEngine.Vector3&"}, false);
        const auto set_position = ResolveVerified(
            metadata, runtime, "UnityEngine", "Transform", "set_position_Injected", "System.Void",
            {"UnityEngine.Vector3&"}, false);
        const auto rotation = ResolveVerified(
            metadata, runtime, "UnityEngine", "Transform", "get_rotation_Injected", "System.Void",
            {"UnityEngine.Quaternion&"}, false);
        if (!position.valid() || !set_position.valid() || !rotation.valid()) return false;

        if (!after_late_update.valid()) {
            after_late_update = ResolveVerified(metadata, runtime, "Lens.Framework", "UpdateSource",
                                                "RunAfterLateUpdate", "System.Void", {}, true);
            if (!after_late_update.valid()) return false;
        }
        if (!plain_get_position) {
            const auto plain = ResolveVerified(metadata, runtime, "UnityEngine", "Transform",
                                               "get_position", "UnityEngine.Vector3", {}, false);
            if (!plain.valid()) return false;
            plain_get_position = plain.method;
        }

        state.get_position.store(position.address, std::memory_order_relaxed);
        state.get_position_method.store(position.method, std::memory_order_relaxed);
        state.set_position.store(set_position.address, std::memory_order_relaxed);
        state.set_position_method.store(set_position.method, std::memory_order_relaxed);
        state.get_rotation.store(rotation.address, std::memory_order_relaxed);
        state.get_rotation_method.store(rotation.method, std::memory_order_relaxed);

        CabbirdUnityFieldRequestV1 field{sizeof(field), sizeof(void*),
                                         StringView("UnityEngine.Object"),
                                         StringView("m_CachedPtr"), StringView("System.IntPtr")};
        CabbirdUnityFieldResultV1 field_result{sizeof(field_result)};
        if (!metadata || !metadata->resolve_instance_field ||
            !Succeeded(metadata->resolve_instance_field(metadata->user, &field, &field_result)) ||
            field_result.offset == 0 || field_result.storage_size != sizeof(void*))
            return false;
        state.cached_ptr_offset.store(field_result.offset, std::memory_order_relaxed);
        state.has_cached_ptr.store(true, std::memory_order_relaxed);
        return true;
    }

    // The direct call must agree with the engine's own invocation path before the detour is
    // allowed to use it. Both are made here, on the game thread: `il2cpp_runtime_invoke` and the
    // same `*_Injected` entry the detour will call.
    bool VerifyAbi(const CabbirdIl2CppApiV1* api, const Runtime& runtime) {
        if (abi_verified) return true;
        if (!api || !api->il2cpp_object_unbox || !plain_get_position) return false;
        Object* transform = state.transform.load(std::memory_order_acquire);
        if (!transform) return false;
        Vec3 direct{};
        if (!ReadPosition(state, transform, direct)) return false;
        Object* boxed = nullptr;
        if (!runtime.Invoke(plain_get_position, transform, nullptr, &boxed) || !boxed) return false;
        Vec3 managed{};
        if (!seh::UnboxVec3(api, boxed, managed)) return false;
        const bool match = std::fabs(direct.x - managed.x) < 1e-2f &&
                           std::fabs(direct.y - managed.y) < 1e-2f &&
                           std::fabs(direct.z - managed.z) < 1e-2f;
        abi_verified = match;
        return match;
    }

    // Restore only a position still owned by this plugin, on the Game domain.
    bool RestorePosition() noexcept {
        bool restored = true;
        Object* transform = state.transform.load(std::memory_order_relaxed);
        if (state.has_write && state.written_transform == transform && Alive(state, transform)) {
            Vec3 live{};
            restored = ReadPosition(state, transform, live);
            if (restored && SameVec(live, state.written))
                restored = WritePosition(state, transform, state.base);
        }
        if (restored) state.has_write = false;
        state.has_natural.store(false, std::memory_order_release);
        return restored;
    }

    // Pinned handles keep both managed wrappers alive across Update and LateUpdate.
    // Only Game callbacks touch these handles or Unity state.
    bool Restore(const Runtime& runtime) noexcept {
        state.running.store(false, std::memory_order_release);
        if (!RestorePosition()) return false;
        state.camera.store(nullptr, std::memory_order_release);
        state.transform.store(nullptr, std::memory_order_release);
        const auto& api = runtime.Functions();
        if (camera_handle) api.il2cpp_gchandle_free(camera_handle);
        if (transform_handle) api.il2cpp_gchandle_free(transform_handle);
        camera_handle = transform_handle = nullptr;
        state.written_transform = nullptr;
        return true;
    }

    CabbirdStatusV1 Publish(const CabbirdUnityMetadataServiceV1* metadata, const Runtime& runtime) {
        const auto& api = runtime.Functions();
        if (!api.il2cpp_gchandle_new || !api.il2cpp_gchandle_free || !api.il2cpp_object_unbox ||
            !Resolve(metadata, runtime))
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!get_main)
            get_main = runtime.FindMethodBySignature(
                runtime.FindClassAnyImage("UnityEngine", "Camera"), "get_main", {});
        if (!get_transform)
            get_transform = runtime.FindMethodBySignature(
                runtime.FindClassAnyImage("UnityEngine", "Component"), "get_transform", {});
        if (!get_main || !get_transform) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Object* camera = nullptr;
        Object* transform = nullptr;
        if (!runtime.Invoke(get_main, nullptr, nullptr, &camera) || !camera ||
            !runtime.Invoke(get_transform, camera, nullptr, &transform) || !transform ||
            !Alive(state, camera) || !Alive(state, transform)) {
            return Restore(runtime) ? Status(CABBIRD_STATUS_V1_NOT_FOUND)
                                    : Status(CABBIRD_STATUS_V1_FAILED);
        }
        if (camera != state.camera.load() || transform != state.transform.load()) {
            if (!Restore(runtime)) return Status(CABBIRD_STATUS_V1_FAILED);
            camera_handle = api.il2cpp_gchandle_new(camera, true);
            transform_handle = api.il2cpp_gchandle_new(transform, true);
            if (!camera_handle || !transform_handle) {
                static_cast<void>(Restore(runtime));
                return Status(CABBIRD_STATUS_V1_FAILED);
            }
            state.camera.store(camera, std::memory_order_release);
            state.transform.store(transform, std::memory_order_release);
        }
        if (!VerifyAbi(&api, runtime)) return Status(CABBIRD_STATUS_V1_FAILED);
        state.running.store(true, std::memory_order_release);
        return Status(CABBIRD_STATUS_V1_OK);
    }

    CabbirdStatusV1 Install(const CabbirdHookServiceV1* hooks) {
        if (installed) return Status(CABBIRD_STATUS_V1_OK);
        if (attempted) return last_status;
        if (!hooks || !hooks->create) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!after_late_update.valid()) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        if (!abi_verified) return Status(CABBIRD_STATUS_V1_FAILED);
        attempted = true;
        CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION,
                                     after_late_update.address,
                                     reinterpret_cast<void*>(&DetourEntry),
                                     StringView("cabbird.character-scale.after-late")};
        state.game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        state.hooks = hooks;
        g_active.store(&state, std::memory_order_release);
        // These exact output slots outlive the hook. The host fills both before Enable,
        // so even a detour entered inside create can acquire its lease and call original.
        const auto status = hooks->create(hooks->user, &request, &state.hook_original, &state.hook);
        if (!Succeeded(status) || state.hook_original == 0 || state.hook.id == 0) {
            g_active.store(nullptr, std::memory_order_release);
            last_status = Status(status.code == CABBIRD_STATUS_V1_CONFLICT
                                     ? CABBIRD_STATUS_V1_CONFLICT : CABBIRD_STATUS_V1_FAILED);
            return last_status;
        }
        installed = true;
        last_status = Status(CABBIRD_STATUS_V1_OK);
        return last_status;
    }

    // Lifecycle-safe: Unity restoration and GC handle release happen in Game cleanup.
    CabbirdStatusV1 Release(const CabbirdHookServiceV1* hooks) noexcept {
        state.running.store(false, std::memory_order_release);
        if (installed && hooks && hooks->release && state.hook.id != 0) {
            const auto status = hooks->release(hooks->user, state.hook);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
        }
        // No callback can read these output slots after release has drained the hook.
        if (g_active.load(std::memory_order_acquire) == &state)
            g_active.store(nullptr, std::memory_order_release);
        state.hook = {};
        state.hook_original = 0;
        state.hooks = nullptr;
        installed = false;
        attempted = false;
        state.offset.store(0.0, std::memory_order_relaxed);
        state.game_thread.store(0, std::memory_order_relaxed);
        return Status(CABBIRD_STATUS_V1_OK);
    }

    void SetOffset(double value) noexcept {
        state.offset.store(std::isfinite(value) && value > 0.0 ? value : 0.0,
                           std::memory_order_relaxed);
    }

    // A hook body receives no user pointer, so the trampoline address, the hook service and the
    // handle it needs for the lease all live in the published state. One Controller per plugin
    // generation is the invariant that makes a single published pointer sufficient.
    static void CABBIRD_CALL DetourEntry(const Method* method) noexcept {
        auto* state = g_active.load(std::memory_order_acquire);
        if (state == nullptr) return;
        Detour(method, state, state->hook_original, state->hooks, state->hook);
    }

};

}  // namespace charscale::camera
