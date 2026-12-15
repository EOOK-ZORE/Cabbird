#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/spatial.hpp"

#include <chrono>
#include <cmath>
#include <exception>
#include <optional>

namespace firstperson {
using cabbird::plugins::native::Object;
using cabbird::plugins::native::Require;
using cabbird::plugins::native::Runtime;
using Method = CabbirdMethodInfoV1;
using Handle = CabbirdIl2CppGCHandleV1;

struct Vector3 {
    float x{}, y{}, z{};
    bool operator==(const Vector3&) const = default;
};
struct Quaternion { float x{}, y{}, z{}, w{}; };
static_assert(sizeof(Vector3) == 12 && sizeof(Quaternion) == 16);

struct Settings {
    int enabled{1}, hide_model{1};
    float eye_height{1.6f}, forward_offset{0.05f}, fov{75.f};
    int auto_position{1};
    bool operator==(const Settings&) const = default;
};
enum class ApplyResult { NoCamera, OtherCamera, NoPlayer, Applied };
struct CameraPair {
    int main_id{}, rendered_id{};
    std::string main_name, rendered_name;
};

// A property is ours only while it still contains our last write. A fresh game
// value becomes the next baseline, including camera changes made during play.
template<class T> struct Override {
    bool applied{};
    T original{}, written{};
    template<class Write> void Apply(const T& current, const T& target, Write write) {
        if (current == target) {
            if (applied && current != written) applied = false;
            return;
        }
        if (!applied || current != written) original = current;
        written = target;
        applied = true; // Retain ownership even if a setter changes state then throws.
        write(target);
    }
    template<class Write> void Restore(const T& current, Write write) {
        if (applied && current == written) write(original);
        applied = false;
    }
};

// All methods, handles and mutable state below belong to the Game domain.
// Runtime metadata proves method shapes and value sizes; no fixed game layout
// or compatibility profile is required.
class CameraRuntime final {
public:
    void Prepare(Runtime& r) {
        if (ready_) return;
        alive_ = r.Method("UnityEngine.Object", "op_Implicit", "System.Boolean", {"UnityEngine.Object"}, true);
        equals_ = r.Method("UnityEngine.Object", "op_Equality", "System.Boolean", {"UnityEngine.Object", "UnityEngine.Object"}, true);
        instance_id_ = r.Method("UnityEngine.Object", "GetInstanceID", "System.Int32");
        name_ = r.Method("UnityEngine.Object", "get_name", "System.String");
        main_ = r.Method("Lens.Framework.Managers.CameraManager", "get_mainCamera", "UnityEngine.Camera", {}, true);
        output_ = r.Method("Cinemachine.CinemachineBrain", "get_OutputCamera", "UnityEngine.Camera");
        transform_ = r.Method("UnityEngine.Component", "get_transform", "UnityEngine.Transform");
        position_ = r.Method("UnityEngine.Transform", "get_position", "UnityEngine.Vector3");
        set_position_ = r.Method("UnityEngine.Transform", "set_position", "System.Void", {"UnityEngine.Vector3"});
        rotation_ = r.Method("UnityEngine.Transform", "get_rotation", "UnityEngine.Quaternion");
        fov_ = r.Method("UnityEngine.Camera", "get_fieldOfView", "System.Single");
        set_fov_ = r.Method("UnityEngine.Camera", "set_fieldOfView", "System.Void", {"System.Single"});
        near_ = r.Method("UnityEngine.Camera", "get_nearClipPlane", "System.Single");
        set_near_ = r.Method("UnityEngine.Camera", "set_nearClipPlane", "System.Void", {"System.Single"});
        game_object_ = r.Method("UnityEngine.Component", "get_gameObject", "UnityEngine.GameObject");
        renderers_ = r.Method("UnityEngine.GameObject", "GetComponentsInChildren", "UnityEngine.Component[]",
                              {"System.Type", "System.Boolean"});
        hidden_ = r.Method("UnityEngine.Renderer", "get_forceRenderingOff", "System.Boolean");
        set_hidden_ = r.Method("UnityEngine.Renderer", "set_forceRenderingOff", "System.Void", {"System.Boolean"});
        ready_ = true;
    }

    // Put the previous frame back before the game's camera controller runs.
    // Otherwise a damped controller can feed our first-person position back
    // into its own third-person state.
    void BeginFrame(Runtime& r, const CabbirdUnityPlayerServiceV1* player_service,
                    const CabbirdUnityTransformServiceV1* transforms, const Settings& settings) {
        RestoreCamera(r, false);
        // transform.resolve is admitted only inside the host's ordinary Game
        // tick, not a method-hook runtime callback. Retain the validated target
        // here, then use its GC handle in the later camera-state callback.
        const auto player = cabbird::plugins::ReadPlayer(player_service);
        CabbirdUnityTransformResolveRequestV1 request{sizeof(request)};
        request.data = player.entity_id;
        CabbirdUnityTransformHandleV1 resolved{sizeof(resolved)};
        if (!cabbird::plugins::PlayerValid(player) ||
            !cabbird::sdk::Succeeded(transforms->resolve(transforms->user, &request, &resolved)) ||
            !resolved.transform || resolved.data != player.entity_id) {
            Restore(r);
            return;
        }
        auto* root = reinterpret_cast<Object*>(static_cast<std::uintptr_t>(resolved.transform));
        if (!Alive(r, root)) { Restore(r); return; }
        if (bound_data_ != player.entity_id || bound_generation_ != player.generation || Target(r, root_handle_) != root) {
            RestoreRenderers(r);
            ResetAvatar(r);
            Release(r, root_handle_);
            root_handle_ = Hold(r, root);
            bound_data_ = player.entity_id;
            bound_generation_ = player.generation;
        }
        if (settings.auto_position || !settings.hide_model) UpdateAvatar(r, root, settings);
        else ResetAvatar(r);
    }

    bool HasTarget() const noexcept { return root_handle_ != nullptr; }
    bool HasHead() const noexcept { return head_handle_ != nullptr; }
    std::uint64_t HeadRevision() const noexcept { return head_revision_; }
    const std::string& HeadName() const noexcept { return head_name_; }
    std::int32_t CameraFadeLayer() const noexcept { return camera_fade_layer_; }
    bool OwnsRenderAgent(Runtime& r, const CabbirdUnityPlayerServiceV1* service, Object* agent) const {
        const auto player = cabbird::plugins::ReadPlayer(service);
        return effects_active_ && !writing_fade_ && root_handle_ && model_handle_ && Target(r, model_handle_) == agent &&
            cabbird::plugins::PlayerValid(player) && player.entity_id == bound_data_ && player.generation == bound_generation_;
    }
    void RememberModelFade(float requested) noexcept {
        if (requested != 1.f || fade_override_.applied) fade_override_ = {true, requested, 1.f};
    }

    Object* OutputCamera(Runtime& r, Object* brain) {
        return Alive(r, brain) ? r.Invoke(output_, brain) : nullptr;
    }

    ApplyResult Apply(Runtime& r, const Settings& settings, const CabbirdUnityPlayerServiceV1* player_service,
                      Object* updated_camera) {
        auto* camera = r.Invoke(main_);
        if (!Alive(r, camera)) { Restore(r); return ApplyResult::NoCamera; }
        // A scene can contain several brains. Only modify the current gameplay
        // camera, comparing Unity identities rather than managed wrapper addresses.
        if (camera != updated_camera && !r.Value<bool>(r.Invoke(equals_, nullptr, {camera, updated_camera})))
            return ApplyResult::OtherCamera;
        const auto player = cabbird::plugins::ReadPlayer(player_service);
        if (!cabbird::plugins::PlayerValid(player) || player.entity_id != bound_data_ ||
            player.generation != bound_generation_) {
            Restore(r);
            return ApplyResult::NoPlayer;
        }
        auto* root = Target(r, root_handle_);
        if (!Alive(r, root)) { Restore(r); return ApplyResult::NoPlayer; }
        auto* camera_transform = r.Invoke(transform_, camera);
        if (!Alive(r, camera_transform)) { Restore(r); return ApplyResult::NoCamera; }

        if (Target(r, camera_handle_) != camera || Target(r, transform_handle_) != camera_transform) {
            RestoreCamera(r, true);
            camera_handle_ = Hold(r, camera);
            transform_handle_ = Hold(r, camera_transform);
        }
        auto* head = Target(r, head_handle_);
        Vector3 anchor{};
        if (settings.auto_position && Alive(r, head)) {
            anchor = ReadVector(r, head);
            auto* left = Target(r, left_eye_handle_);
            auto* right = Target(r, right_eye_handle_);
            if (Alive(r, left) && Alive(r, right)) {
                const auto a = ReadVector(r, left), b = ReadVector(r, right);
                anchor = {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f};
            }
        }
        else {
            anchor = ReadVector(r, root);
            anchor.y += settings.eye_height;
        }
        const auto forward = HorizontalForward(r, camera_transform);
        const Vector3 eye{anchor.x + forward.x * settings.forward_offset,
                          anchor.y,
                          anchor.z + forward.z * settings.forward_offset};
        Require(Finite(eye), "First-person position is invalid");
        position_override_.Apply(ReadVector(r, camera_transform), eye,
            [&](Vector3 value) { r.Invoke(set_position_, camera_transform, {&value}); });
        fov_override_.Apply(ReadFloat(r, fov_, camera), settings.fov,
            [&](float value) { r.Invoke(set_fov_, camera, {&value}); });
        const auto near_clip = ReadFloat(r, near_, camera);
        near_override_.Apply(near_clip, std::min(near_clip, 0.03f),
            [&](float value) { r.Invoke(set_near_, camera, {&value}); });

        if (!settings.hide_model) {
            RestoreRenderers(r);
            KeepModelVisible(r);
        }
        if (settings.hide_model) HideRenderers(r, root);
        effects_active_ = true;
        return ApplyResult::Applied;
    }

    CameraPair DescribeCameras(Runtime& r, Object* rendered) {
        auto* main = r.Invoke(main_);
        CameraPair pair;
        if (Alive(r, main)) {
            pair.main_id = r.Value<std::int32_t>(r.Invoke(instance_id_, main));
            pair.main_name = r.View().ReadString(r.Invoke(name_, main)).value_or("");
        }
        if (Alive(r, rendered)) {
            pair.rendered_id = r.Value<std::int32_t>(r.Invoke(instance_id_, rendered));
            pair.rendered_name = r.View().ReadString(r.Invoke(name_, rendered)).value_or("");
        }
        return pair;
    }

    struct ModelVisibility { float camera, combined; };
    std::optional<ModelVisibility> ReadModelVisibility(Runtime& r) {
        auto* agent = Target(r, model_handle_);
        if (!agent) return std::nullopt;
        return ModelVisibility{ReadModelFade(r, agent), r.Value<float>(r.Invoke(combined_fade_, agent))};
    }

    void Restore(Runtime& r) {
        if (!ready_) return;
        std::exception_ptr failure;
        RestoreStep(failure, [&] { RestoreEffects(r); });
        ReleaseAvatarBindings(r);
        Release(r, root_handle_);
        bound_data_ = bound_generation_ = 0;
        if (failure) std::rethrow_exception(failure);
    }

    void RestoreEffects(Runtime& r) {
        effects_active_ = false;
        std::exception_ptr failure;
        RestoreStep(failure, [&] { RestoreCamera(r, true); });
        RestoreStep(failure, [&] { RestoreRenderers(r); });
        RestoreStep(failure, [&] { RestoreModelFade(r); });
        if (failure) std::rethrow_exception(failure);
    }

private:
    struct Renderer { Handle handle{}; Override<bool> hidden; };
    template<class Restore> static void RestoreStep(std::exception_ptr& failure, Restore&& restore) noexcept {
        try { restore(); }
        catch (...) { if (!failure) failure = std::current_exception(); }
    }
    static bool Finite(Vector3 value) {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }
    static Object* Target(Runtime& r, Handle handle) {
        return handle ? r.Api().v1.il2cpp_gchandle_get_target(handle) : nullptr;
    }
    static Handle Hold(Runtime& r, Object* object) {
        auto handle = r.Api().v1.il2cpp_gchandle_new(object, false);
        Require(handle != nullptr, "First-person GC handle unavailable");
        return handle;
    }
    static void Release(Runtime& r, Handle& handle) {
        if (handle) r.Api().v1.il2cpp_gchandle_free(handle);
        handle = nullptr;
    }
    bool Alive(Runtime& r, Object* object) {
        return object && r.Value<bool>(r.Invoke(alive_, nullptr, {object}));
    }
    Vector3 ReadVector(Runtime& r, Object* object) {
        auto result = r.Value<Vector3>(r.Invoke(position_, object), "UnityEngine.Vector3");
        Require(Finite(result), "Unity position is invalid");
        return result;
    }
    float ReadFloat(Runtime& r, const Method* method, Object* object) {
        const auto result = r.Value<float>(r.Invoke(method, object));
        Require(std::isfinite(result) && result > 0.f, "Unity camera property is invalid");
        return result;
    }
    Vector3 HorizontalForward(Runtime& r, Object* transform) {
        const auto rotation = r.Value<Quaternion>(r.Invoke(rotation_, transform), "UnityEngine.Quaternion");
        const float length = rotation.x * rotation.x + rotation.y * rotation.y +
                             rotation.z * rotation.z + rotation.w * rotation.w;
        Require(std::isfinite(length) && std::fabs(length - 1.f) < 0.01f, "Unity rotation is invalid");
        // The right axis preserves yaw even when looking vertically downward.
        Vector3 forward{2.f * (rotation.w * rotation.y - rotation.x * rotation.z), 0.f,
                        1.f - 2.f * (rotation.y * rotation.y + rotation.z * rotation.z)};
        auto horizontal = std::hypot(forward.x, forward.z);
        if (horizontal < 0.001f) { // A rolled transform can have a vertical right axis.
            forward = {2.f * (rotation.x * rotation.z + rotation.w * rotation.y), 0.f,
                       1.f - 2.f * (rotation.x * rotation.x + rotation.y * rotation.y)};
            horizontal = std::hypot(forward.x, forward.z);
        }
        forward.x /= horizontal;
        forward.z /= horizontal;
        return forward;
    }
    void RestoreCamera(Runtime& r, bool release) {
        std::exception_ptr failure;
        RestoreStep(failure, [&] {
            if (position_override_.applied) {
                auto* transform = Target(r, transform_handle_);
                if (Alive(r, transform)) position_override_.Restore(ReadVector(r, transform),
                    [&](Vector3 value) { r.Invoke(set_position_, transform, {&value}); });
                else position_override_ = {};
            }
            if (release && !position_override_.applied) Release(r, transform_handle_);
        });
        RestoreStep(failure, [&] {
            if (fov_override_.applied || near_override_.applied) {
                auto* camera = Target(r, camera_handle_);
                if (Alive(r, camera)) {
                    RestoreStep(failure, [&] {
                        if (fov_override_.applied) fov_override_.Restore(ReadFloat(r, fov_, camera),
                            [&](float value) { r.Invoke(set_fov_, camera, {&value}); });
                    });
                    RestoreStep(failure, [&] {
                        if (near_override_.applied) near_override_.Restore(ReadFloat(r, near_, camera),
                            [&](float value) { r.Invoke(set_near_, camera, {&value}); });
                    });
                } else { fov_override_ = {}; near_override_ = {}; }
            }
            if (release && !fov_override_.applied && !near_override_.applied) Release(r, camera_handle_);
        });
        if (failure) std::rethrow_exception(failure);
    }
    void RestoreRenderer(Runtime& r, Renderer& renderer) {
        auto* object = Target(r, renderer.handle);
        if (renderer.hidden.applied) {
            if (Alive(r, object)) renderer.hidden.Restore(r.Value<bool>(r.Invoke(hidden_, object)),
                [&](bool value) { r.Invoke(set_hidden_, object, {&value}); });
            else renderer.hidden = {};
        }
        Release(r, renderer.handle);
    }
    void RestoreRenderers(Runtime& r) {
        std::exception_ptr failure;
        for (auto& renderer : hidden_renderers_)
            RestoreStep(failure, [&] { RestoreRenderer(r, renderer); });
        // Failed objects keep their original value and GC owner for the next
        // cleanup attempt; completed objects must not accumulate in quarantine.
        std::erase_if(hidden_renderers_, [](const auto& renderer) { return !renderer.handle; });
        next_refresh_ = {};
        if (failure) std::rethrow_exception(failure);
    }
    float ReadModelFade(Runtime& r, Object* agent) {
        auto layer = camera_fade_layer_;
        return r.Value<float>(r.Invoke(model_fade_, agent, {&layer}));
    }
    void WriteModelFade(Runtime& r, Object* agent, float value) {
        // Calls from our own apply/restore path enter the same hooked method.
        // Keep them distinct from the game's next requested fade baseline.
        writing_fade_ = true;
        struct End { bool& flag; ~End() { flag = false; } } end{writing_fade_};
        auto layer = camera_fade_layer_;
        r.Invoke(set_model_fade_, agent, {&value, &layer});
    }
    void RestoreModelFade(Runtime& r) {
        auto* agent = Target(r, model_handle_);
        if (agent && fade_override_.applied) {
            fade_override_.Restore(ReadModelFade(r, agent), [&](float value) { WriteModelFade(r, agent, value); });
        }
        fade_override_ = {};
    }
    void KeepModelVisible(Runtime& r) {
        auto* agent = Target(r, model_handle_);
        if (!agent) return;
        const auto current = ReadModelFade(r, agent);
        Require(std::isfinite(current), "Camera fade value is invalid");
        fade_override_.Apply(current, 1.f, [&](float value) {
            WriteModelFade(r, agent, value);
            Require(ReadModelFade(r, agent) == value, "Camera fade setter did not apply the requested value");
        });
    }
    void HideRenderers(Runtime& r, Object* root) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_refresh_) {
            auto* game_object = r.Invoke(game_object_, root);
            bool include_inactive = true;
            auto objects = r.Items(r.Invoke(renderers_, game_object,
                {r.SystemType("UnityEngine.Renderer"), &include_inactive}), 512);
            for (auto it = hidden_renderers_.begin(); it != hidden_renderers_.end();) {
                if (std::find(objects.begin(), objects.end(), Target(r, it->handle)) == objects.end()) {
                    RestoreRenderer(r, *it);
                    it = hidden_renderers_.erase(it);
                } else ++it;
            }
            hidden_renderers_.reserve(objects.size());
            for (auto* object : objects) {
                if (!Alive(r, object) || std::any_of(hidden_renderers_.begin(), hidden_renderers_.end(),
                    [&](const auto& item) { return Target(r, item.handle) == object; })) continue;
                hidden_renderers_.push_back({Hold(r, object), {}});
            }
            next_refresh_ = now + std::chrono::milliseconds(500);
        }
        for (auto& renderer : hidden_renderers_) {
            auto* object = Target(r, renderer.handle);
            if (Alive(r, object)) renderer.hidden.Apply(r.Value<bool>(r.Invoke(hidden_, object)), true,
                [&](bool value) { r.Invoke(set_hidden_, object, {&value}); });
        }
    }

    void ResetAvatar(Runtime& r) {
        std::exception_ptr failure;
        RestoreStep(failure, [&] { RestoreModelFade(r); });
        ReleaseAvatarBindings(r);
        if (failure) std::rethrow_exception(failure);
    }
    void ReleaseAvatarBindings(Runtime& r) {
        if (!fade_override_.applied) Release(r, model_handle_);
        Release(r, left_eye_handle_);
        Release(r, right_eye_handle_);
        Release(r, head_handle_);
        head_name_.clear();
        next_avatar_refresh_ = {};
        avatar_options_ = -1;
    }
    bool UpdateEyes(Runtime& r, Object* head) {
        // Rig identifiers observed on the game's actual eye joints, not UI text.
        constexpr std::string_view left_name = "LeftHeadEyeA02", right_name = "RightHeadEyeA02";
        Object *left{}, *right{};
        if (head) {
            bool include_inactive = false;
            const auto bones = r.Items(r.Invoke(renderers_, r.Invoke(game_object_, head),
                {r.SystemType("UnityEngine.Transform"), &include_inactive}), 512);
            for (auto* bone : bones) {
                if (!Alive(r, bone)) continue;
                const auto name = r.View().ReadString(r.Invoke(name_, bone)).value_or("");
                if (name == left_name) left = bone;
                else if (name == right_name) right = bone;
            }
            if (!Alive(r, left) || !Alive(r, right)) left = right = nullptr;
        }
        if (Target(r, left_eye_handle_) == left && Target(r, right_eye_handle_) == right) return false;
        Handle next_left{}, next_right{};
        try {
            next_left = left ? Hold(r, left) : nullptr;
            next_right = right ? Hold(r, right) : nullptr;
        } catch (...) { Release(r, next_left); throw; }
        Release(r, left_eye_handle_);
        Release(r, right_eye_handle_);
        left_eye_handle_ = next_left;
        right_eye_handle_ = next_right;
        head_name_ = left ? std::string(left_name) + " + " + std::string(right_name) :
            head ? r.View().ReadString(r.Invoke(name_, head)).value_or("") : "";
        return true;
    }
    void UpdateAvatar(Runtime& r, Object* root, const Settings& settings) {
        const auto now = std::chrono::steady_clock::now();
        auto* cached = Target(r, head_handle_);
        const auto options = settings.auto_position | ((!settings.hide_model) << 1);
        const bool eyes_alive = !left_eye_handle_ ||
            (Alive(r, Target(r, left_eye_handle_)) && Alive(r, Target(r, right_eye_handle_)));
        if (now < next_avatar_refresh_ && options == avatar_options_ && (!cached || Alive(r, cached)) && eyes_alive) return;
        if (settings.auto_position && !bone_agent_) {
            const auto* agent = r.Method("Lens.Framework.Avatar.AvatarBehaviour", "get_boneBev", "Lens.Framework.Avatar.BoneBevAgent");
            const auto* head = r.Method("Lens.Framework.Avatar.BoneBevAgent", "get_headRoot", "UnityEngine.Transform");
            bone_agent_ = agent;
            head_root_ = head;
        }
        if (!settings.hide_model && !render_agent_) {
            const auto* agent = r.Method("Lens.Framework.Avatar.AvatarBehaviour", "get_renderBev", "Lens.Framework.Avatar.RenderBevAgent");
            const auto* fade = r.Method("Lens.Framework.Avatar.RenderBevAgent", "GetFadeVal", "System.Single", {"Lens.Gameplay.Managers.ERenderLayer"});
            const auto* combined = r.Method("Lens.Framework.Avatar.RenderBevAgent", "GetFadeVal", "System.Single");
            const auto* setter = r.Method("Lens.Framework.Avatar.RenderBevAgent", "ApplyFade", "Lens.Gameplay.Managers.ESetterStatus",
                {"System.Single", "Lens.Gameplay.Managers.ERenderLayer"});
            const auto layer = r.Enum("Lens.Gameplay.Managers.ERenderLayer", "Camera");
            render_agent_ = agent;
            model_fade_ = fade;
            combined_fade_ = combined;
            set_model_fade_ = setter;
            camera_fade_layer_ = layer;
        }
        bool include_inactive = false;
        auto* game_object = r.Invoke(game_object_, root);
        auto avatars = r.Items(r.Invoke(renderers_, game_object,
            {r.SystemType("Lens.Framework.Avatar.AvatarBehaviour"), &include_inactive}), 64);
        Object *head{}, *model{};
        for (auto* avatar : avatars) {
            if (!Alive(r, avatar)) continue;
            if (settings.auto_position && !head) {
                auto* agent = r.Invoke(bone_agent_, avatar);
                auto* candidate = agent ? r.Invoke(head_root_, agent) : nullptr;
                if (Alive(r, candidate)) head = candidate;
            }
            if (!settings.hide_model && !model) model = r.Invoke(render_agent_, avatar);
            if ((!settings.auto_position || head) && (settings.hide_model || model)) break;
        }
        if (Target(r, model_handle_) != model) {
            RestoreModelFade(r);
            auto next = model ? Hold(r, model) : nullptr;
            Release(r, model_handle_);
            model_handle_ = next;
        }
        if (Target(r, head_handle_) != head) {
            auto next = head ? Hold(r, head) : nullptr;
            Release(r, left_eye_handle_);
            Release(r, right_eye_handle_);
            Release(r, head_handle_);
            head_handle_ = next;
            head_name_ = head ? r.View().ReadString(r.Invoke(name_, head)).value_or("") : "";
            ++head_revision_;
        }
        if (UpdateEyes(r, head)) ++head_revision_;
        // A replacement costume can keep the entity/root but replace its rig.
        // Reacquire the game's head mapping; live position/scale is read each pass.
        next_avatar_refresh_ = now + std::chrono::milliseconds(500);
        avatar_options_ = options;
    }

    bool ready_{};
    const Method *alive_{}, *equals_{}, *instance_id_{}, *name_{}, *main_{}, *output_{}, *transform_{}, *position_{}, *set_position_{}, *rotation_{},
                 *fov_{}, *set_fov_{}, *near_{}, *set_near_{}, *game_object_{}, *renderers_{},
                 *hidden_{}, *set_hidden_{};
    Handle camera_handle_{}, transform_handle_{}, root_handle_{};
    Override<Vector3> position_override_;
    Override<float> fov_override_, near_override_;
    std::vector<Renderer> hidden_renderers_;
    const Method *render_agent_{}, *model_fade_{}, *set_model_fade_{}, *combined_fade_{};
    Handle model_handle_{};
    Override<float> fade_override_;
    std::int32_t camera_fade_layer_{};
    int avatar_options_{-1};
    bool writing_fade_{}, effects_active_{};
    const Method *bone_agent_{}, *head_root_{};
    Handle head_handle_{}, left_eye_handle_{}, right_eye_handle_{};
    std::uint64_t head_revision_{};
    std::string head_name_;
    std::uint64_t bound_data_{}, bound_generation_{};
    std::chrono::steady_clock::time_point next_refresh_{};
    std::chrono::steady_clock::time_point next_avatar_refresh_{};
};
} // namespace firstperson
