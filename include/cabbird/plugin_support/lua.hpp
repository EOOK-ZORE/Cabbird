#pragma once
// Calls the game's own Lua VM through Lens.Framework.Managers.LuaManager (ported from Kibo).
// Every member must be called inside CabbirdIl2CppServiceV1::with_runtime, i.e. on Game.
#include "cabbird/sdk/il2cpp.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace cabbird::plugins {

using LuaRuntime = cabbird::sdk::il2cpp::Context;

class LuaBridge final {
public:
    // Resolves LuaManager.IsLuaStarted() and LuaManager.DoString(string). Cheap once bound.
    bool Bind(const LuaRuntime& runtime, std::string& error);
    bool Started(const LuaRuntime& runtime, std::string& error) const;
    // Runs a chunk and renders every returned value as text (nil, strings, numbers, booleans,
    // otherwise the managed type name). A Lua error surfaces as the managed exception message.
    bool Evaluate(const LuaRuntime& runtime, std::string_view source,
                  std::vector<std::string>& values, std::string& error) const;
    bool Bound() const noexcept { return do_string_ != nullptr; }
    void Reset() noexcept { is_started_ = nullptr; do_string_ = nullptr; }

private:
    const CabbirdMethodInfoV1* is_started_{};
    const CabbirdMethodInfoV1* do_string_{};
};

// Managed exception text for diagnostics; empty when no message can be read.
std::string ExceptionMessage(const LuaRuntime& runtime, CabbirdIl2CppObjectV1* exception);

}  // namespace cabbird::plugins


#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace cabbird::plugins {
namespace lua_detail {

using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Object = CabbirdIl2CppObjectV1;

inline constexpr std::uint32_t kMethodStatic = 0x10u;
inline constexpr std::size_t kMaximumStringUnits = 1u << 20;

inline bool ImageNameMatches(const char* actual, std::string_view expected) {
    if (!actual) return false;
    const std::string_view name(actual);
    return name == expected || (name.size() == expected.size() + 4 && name.starts_with(expected) &&
                                name.ends_with(".dll"));
}

// Both captured CN/Global images put LuaManager in Assembly-CSharp. Never bind a same-named
// class from another image.
inline Class* FindClassInImage(const LuaRuntime& runtime, std::string_view image_name, const char* namespaze,
                        const char* name) {
    const auto& api = runtime.Functions();
    std::size_t count{};
    auto* domain = api.il2cpp_domain_get();
    if (!domain) return nullptr;
    const auto** assemblies = api.il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count > 4096) return nullptr;
    Class* found{};
    for (std::size_t i = 0; i < count; ++i) {
        auto* image = api.il2cpp_assembly_get_image(assemblies[i]);
        if (image && ImageNameMatches(api.il2cpp_image_get_name(image), image_name)) {
            auto* klass = api.il2cpp_class_from_name(image, namespaze, name);
            if (klass && found && klass != found) return nullptr;
            if (klass) found = klass;
        }
    }
    return found;
}

// Exact shape match: static storage, return type and every parameter type.
inline const Method* FindStaticMethod(const LuaRuntime& runtime, Class* klass, const char* name,
                               std::initializer_list<const char*> parameters, std::string_view return_type) {
    const auto& api = runtime.Functions();
    const Method* found{};
    void* iterator{};
    while (const auto* method = api.il2cpp_class_get_methods(klass, &iterator)) {
        const char* candidate = api.il2cpp_method_get_name(method);
        if (!candidate || std::strcmp(candidate, name) != 0 ||
            api.il2cpp_method_get_param_count(method) != parameters.size())
            continue;
        std::uint32_t implementation{};
        if ((api.il2cpp_method_get_flags(method, &implementation) & kMethodStatic) == 0) continue;
        if (runtime.TypeName(api.il2cpp_method_get_return_type(method)) != return_type) continue;
        std::uint32_t index{};
        bool matches = true;
        for (const auto* expected : parameters) {
            if (runtime.TypeName(api.il2cpp_method_get_param(method, index++)) != expected) {
                matches = false;
                break;
            }
        }
        if (matches) {
            if (found) return nullptr;
            found = method;
        }
    }
    return found;
}

inline std::string ObjectTypeName(const LuaRuntime& runtime, Object* object) {
    const auto& api = runtime.Functions();
    auto* klass = api.il2cpp_object_get_class(object);
    return klass ? runtime.TypeName(api.il2cpp_class_get_type(klass)) : std::string{};
}

inline std::string RenderValue(const LuaRuntime& runtime, Object* value) {
    if (!value) return "nil";
    const auto& api = runtime.Functions();
    const auto type = ObjectTypeName(runtime, value);
    if (type == "System.String") {
        if (auto text = runtime.ReadString(value, kMaximumStringUnits)) return *text;
        return "<unreadable string>";
    }
    const void* raw = (type == "System.Boolean" || type == "System.Int64" || type == "System.Int32" ||
                       type == "System.Double" || type == "System.Single")
                          ? api.il2cpp_object_unbox(value)
                          : nullptr;
    if (raw) {
        if (type == "System.Boolean") return *static_cast<const bool*>(raw) ? "true" : "false";
        if (type == "System.Int64") return std::to_string(*static_cast<const std::int64_t*>(raw));
        if (type == "System.Int32") return std::to_string(*static_cast<const std::int32_t*>(raw));
        if (type == "System.Double") return std::to_string(*static_cast<const double*>(raw));
        return std::to_string(*static_cast<const float*>(raw));
    }
    return "<" + (type.empty() ? std::string("object") : type) + ">";
}

}  // namespace lua_detail

inline std::string ExceptionMessage(const LuaRuntime& runtime, CabbirdIl2CppObjectV1* exception) {
    if (!exception) return {};
    const auto& api = runtime.Functions();
    std::string result = lua_detail::ObjectTypeName(runtime, exception);
    auto* klass = api.il2cpp_object_get_class(exception);
    if (const auto* get_message = klass ? runtime.FindMethod(klass, "get_Message", 0) : nullptr) {
        CabbirdIl2CppObjectV1* message{};
        if (runtime.Invoke(get_message, exception, nullptr, &message) && message)
            if (auto text = runtime.ReadString(message, lua_detail::kMaximumStringUnits)) result += ": " + *text;
    }
    return result;
}

inline bool LuaBridge::Bind(const LuaRuntime& runtime, std::string& error) {
    error.clear();
    if (Bound()) return true;
    const auto& api = runtime.Functions();
    // These tail exports are optional in the V1 host table, but exact Lua
    // method-shape validation requires both before any metadata is inspected.
    if (!api.il2cpp_method_get_flags || !api.il2cpp_method_get_return_type) {
        error = "Lua method metadata exports are unavailable";
        return false;
    }
    auto* klass = lua_detail::FindClassInImage(runtime, "Assembly-CSharp", "Lens.Framework.Managers", "LuaManager");
    if (!klass) {
        error = "Assembly-CSharp:Lens.Framework.Managers.LuaManager is not loaded";
        return false;
    }
    const auto* started = lua_detail::FindStaticMethod(runtime, klass, "IsLuaStarted", {}, "System.Boolean");
    const auto* evaluate = lua_detail::FindStaticMethod(runtime, klass, "DoString", {"System.String"}, "System.Object[]");
    if (!started || !evaluate) {
        error = "LuaManager method shapes do not match IsLuaStarted()/DoString(string)";
        return false;
    }
    is_started_ = started;
    do_string_ = evaluate;
    return true;
}

inline bool LuaBridge::Started(const LuaRuntime& runtime, std::string& error) const {
    error.clear();
    if (!is_started_) { error = "Lua bridge is not bound"; return false; }
    CabbirdIl2CppObjectV1* boxed{};
    CabbirdIl2CppObjectV1* exception{};
    if (!runtime.Invoke(is_started_, nullptr, nullptr, &boxed, &exception)) {
        error = exception ? ExceptionMessage(runtime, exception) : "IsLuaStarted faulted";
        return false;
    }
    const void* raw = boxed && lua_detail::ObjectTypeName(runtime, boxed) == "System.Boolean"
                          ? runtime.Functions().il2cpp_object_unbox(boxed)
                          : nullptr;
    if (!raw) { error = "IsLuaStarted did not return a Boolean"; return false; }
    return *static_cast<const bool*>(raw);
}

inline bool LuaBridge::Evaluate(const LuaRuntime& runtime, std::string_view source, std::vector<std::string>& values,
                         std::string& error) const {
    values.clear();
    error.clear();
    if (!do_string_) { error = "Lua bridge is not bound"; return false; }
    if (source.find('\0') != std::string_view::npos) { error = "Lua source contains a NUL character"; return false; }
    const auto& api = runtime.Functions();
    const std::string owned(source);
    auto* script = api.il2cpp_string_new(owned.c_str());
    if (!script) { error = "Managed string allocation failed"; return false; }
    void* arguments[]{script};
    CabbirdIl2CppObjectV1* response{};
    CabbirdIl2CppObjectV1* exception{};
    if (!runtime.Invoke(do_string_, nullptr, arguments, &response, &exception)) {
        error = exception ? ExceptionMessage(runtime, exception) : "DoString faulted";
        return false;
    }
    if (!response) return true;
    if (lua_detail::ObjectTypeName(runtime, response) != "System.Object[]") {
        error = "DoString did not return Object[]";
        return false;
    }
    const auto count = api.il2cpp_array_length(response);
    for (std::uint32_t i = 0; i < count; ++i) {
        CabbirdIl2CppObjectV1* element{};
        if (!runtime.ArrayReferenceAt(response, i, &element)) {
            error = "DoString result element could not be read";
            return false;
        }
        values.push_back(lua_detail::RenderValue(runtime, element));
    }
    return true;
}

}  // namespace cabbird::plugins
