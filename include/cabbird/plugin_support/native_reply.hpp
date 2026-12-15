#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/il2cpp.h"
#include <array>
#include <optional>

namespace cabbird::plugins::native {

struct Reply {
    std::int32_t code{};
    Object* payload{}; // Borrowed until Reset or the current Game callback ends.
};

// NetMessage returns decoded ProtoPoolBase responses to ProtoFactory after its
// synchronous callback. A managed GC root does not protect pooled object state.
// Payload consumers may retain it across frames only for protocol ids excluded
// by the game's actual read-only recycling whitelist. Code-only inbox users do
// not need this check. No guessed protocol ids or private object offsets are used.
inline void RequireUnpooledReply(Runtime& runtime, std::int32_t protocol_id) {
    Require(protocol_id > 0, "Reply protocol identifier is unavailable");
    auto* list = runtime.Static<Object*>(runtime.Field("ProtoFactory", "s_whiteList",
        "System.Collections.Generic.HashSet<System.Int32>", true));
    Require(list != nullptr, "Protocol recycling policy is not initialized");
    const auto pooled = runtime.Value<bool>(runtime.Invoke(runtime.Method(
        runtime.Api().v1.il2cpp_object_get_class(list), "Contains", "System.Boolean", {"System.Int32"}), list, {&protocol_id}));
    Require(!pooled, "This response is pooled and cannot be retained by a deferred reply inbox");
}

// One managed reply destination per request. The network retains a delegate to
// ConcurrentDictionary<int,object>.set_Item, never a plugin function or owner.
// Create/Callback/Poll/Reset run in Game. Only GC handles survive a callback.
// Release is the Lifecycle fallback after callbacks have drained. Owners that
// still need settlement/refund keep their inbox and return failed cleanup.
class ReplyInbox final {
public:
    ReplyInbox() = default;
    ReplyInbox(const ReplyInbox&) = delete;
    ReplyInbox& operator=(const ReplyInbox&) = delete;
    ReplyInbox(ReplyInbox&& other) noexcept
        : dictionary_(std::exchange(other.dictionary_, nullptr)), callback_(std::exchange(other.callback_, nullptr)) {}
    ReplyInbox& operator=(ReplyInbox&&) = delete;
    [[nodiscard]] bool Active() const noexcept { return dictionary_ != nullptr; }
    void Swap(ReplyInbox& other) noexcept {
        std::swap(dictionary_, other.dictionary_);
        std::swap(callback_, other.callback_);
    }

    void Create(Runtime& runtime, std::string_view callback_type = "Azur.Gameplay.Core.Net.OnNetMsgCallback") {
        Require(!Active() && !callback_, "Reset the previous reply inbox before creating another request");
        const auto& api = runtime.Api();
        auto* callback_class = runtime.Class(callback_type);
        runtime.Method(callback_class, "Invoke", "System.Void", {"System.Int32", "System.Object"});
        auto* callback_type_object = runtime.Keep(api.v1.il2cpp_type_get_object(api.v1.il2cpp_class_get_type(callback_class)));
        Require(callback_type_object != nullptr, "Managed callback type object unavailable");

        auto* dictionary = runtime.NewGeneric("System.Collections.Concurrent.ConcurrentDictionary`2, mscorlib",
            {"System.Int32", "System.Object"});
        Require(dictionary && runtime.TypeName(dictionary) == "System.Collections.Concurrent.ConcurrentDictionary<System.Int32,System.Object>",
            "Managed reply dictionary type mismatch");
        auto* dictionary_class = api.v1.il2cpp_object_get_class(dictionary);
        runtime.Method(dictionary_class, "set_Item", "System.Void", {"System.Int32", "System.Object"});
        auto* callback = runtime.Invoke(runtime.Method("System.Delegate", "CreateDelegate", "System.Delegate",
            {"System.Type", "System.Object", "System.String"}, true), nullptr,
            {callback_type_object, dictionary, runtime.String("set_Item")});
        Require(runtime.Is(callback, callback_class), "Managed reply delegate binding failed");

        const auto dictionary_handle = api.v1.il2cpp_gchandle_new(dictionary, false);
        Require(dictionary_handle != nullptr, "Managed reply dictionary GC handle unavailable");
        const auto callback_handle = api.v1.il2cpp_gchandle_new(callback, false);
        if (!callback_handle) {
            api.v1.il2cpp_gchandle_free(dictionary_handle);
            throw std::runtime_error("Managed reply callback GC handle unavailable");
        }
        dictionary_ = dictionary_handle;
        callback_ = callback_handle;
    }

    Object* Callback(Runtime& runtime) const {
        Require(callback_ != nullptr, "Managed reply callback has not been created");
        auto* value = runtime.Api().v1.il2cpp_gchandle_get_target(callback_);
        Require(value != nullptr, "Managed reply callback was released");
        return value;
    }

    std::optional<Reply> Poll(Runtime& runtime) const {
        if (!dictionary_) return {};
        auto* dictionary = runtime.Api().v1.il2cpp_gchandle_get_target(dictionary_);
        Require(dictionary != nullptr, "Managed reply dictionary was released");
        auto* cls = runtime.Api().v1.il2cpp_object_get_class(dictionary);
        const auto count = runtime.Value<std::int32_t>(runtime.Invoke(runtime.Method(cls, "get_Count", "System.Int32"), dictionary));
        if (count == 0) return {};
        Require(count == 1, "One request received conflicting response codes");
        // ConcurrentDictionary.Keys is a locked snapshot. The callback and the
        // polling Game frame need not be the same managed thread.
        const auto keys = runtime.Keys(dictionary, 1);
        Require(keys.size() == 1, "Managed reply dictionary has an inconsistent key count");
        const auto code = runtime.Value<std::int32_t>(keys.front());
        auto key = code;
        auto* value = runtime.Invoke(runtime.Method(cls, "get_Item", "System.Object", {"System.Int32"}), dictionary, {&key});
        return Reply{code, value};
    }

    void Reset(Runtime& runtime) noexcept {
        const auto& api = runtime.Api().v1;
        if (callback_) api.il2cpp_gchandle_free(std::exchange(callback_, nullptr));
        if (dictionary_) api.il2cpp_gchandle_free(std::exchange(dictionary_, nullptr));
    }

    bool Release(const CabbirdIl2CppServiceV1* service) noexcept { return ReleaseWith(service); }
    bool Release(const CabbirdIl2CppServiceV2* service) noexcept { return ReleaseWith(service); }

private:
    template<class Service> bool ReleaseWith(const Service* service) noexcept {
        try {
            std::array<CabbirdIl2CppGCHandleV1, 2> handles{};
            std::size_t count{};
            if (callback_) handles[count++] = callback_;
            if (dictionary_) handles[count++] = dictionary_;
            if (!count) return true;
            if (!service || !service->release_handles ||
                !sdk::Succeeded(service->release_handles(service->user, handles.data(), count))) return false;
            callback_ = dictionary_ = nullptr;
            return true;
        } catch (...) { return false; }
    }
    CabbirdIl2CppGCHandleV1 dictionary_{}, callback_{};
};
}
