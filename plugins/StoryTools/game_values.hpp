#pragma once

#include "cabbird/plugin_support/xlua_values.hpp"
#include <optional>
#include <limits>
#include <charconv>

// Typed access to the game's existing stores. All selection, eligibility and
// sequencing belongs to C++; no source text is evaluated or registered.
namespace story_extension::game {
namespace n = cabbird::plugins::native;
using Object = n::Object;
class Values final {
public:
    explicit Values(n::Runtime& runtime) : r(runtime) {}
    n::Runtime& r;
    cabbird::plugins::xlua::Values& Lua() { if (!lua_) lua_.emplace(r); return *lua_; }
    bool Table(Object* value) const { return value && r.TypeName(value) == "XLua.LuaTable"; }
    Object* Global(std::string_view name) { return Lua().GetGlobal(name); }
    Object* NeedGlobal(std::string_view name) { auto* result = Global(name); n::Require(result != nullptr, "Game store unavailable: " + std::string(name)); return result; }
    const n::MethodInfo* Find(n::ClassInfo* cls, std::string_view name, std::size_t count, bool stat = false) {
        for (auto* owner = cls; owner; owner = r.Api().v1.il2cpp_class_get_parent(owner)) {
            const n::MethodInfo* selected{}; void* iterator{};
            while (const auto* method = r.Api().v1.il2cpp_class_get_methods(owner, &iterator)) {
                const auto* actual = r.Api().v1.il2cpp_method_get_name(method);
                if (!actual || actual != name || r.Api().v1.il2cpp_method_get_param_count(method) != count) continue;
                std::uint32_t implementation{};
                if (bool(r.Api().v1.il2cpp_method_get_flags(method, &implementation) & 0x10U) != stat) continue;
                bool byref{};
                for (std::uint32_t i{}; i < count; ++i) byref |= r.Api().il2cpp_type_is_byref(r.Api().v1.il2cpp_method_get_param(method, i));
                if (byref) continue;
                n::Require(!selected, "Game store method is ambiguous: " + std::string(name)); selected = method;
            }
            if (selected) return selected;
            if (name == ".ctor") break;
        }
        return nullptr;
    }
    bool Has(Object* owner, std::string_view name, std::size_t count = 0) {
        return owner && (Table(owner) ? Lua().IsFunction(Lua().Get(owner, name)) : Find(r.Api().v1.il2cpp_object_get_class(owner), name, count) != nullptr);
    }
    Object* Get(Object* owner, std::string_view name) {
        if (!owner) return nullptr;
        if (Table(owner)) return Lua().Get(owner, name);
        auto* cls = r.Api().v1.il2cpp_object_get_class(owner);
        if (const auto* getter = Find(cls, "get_" + std::string(name), 0)) return r.Invoke(getter, owner);
        const std::string fieldName(name);
        auto* field = r.Api().v1.il2cpp_class_get_field_from_name(cls, fieldName.c_str());
        if (!field) return nullptr;
        auto* type = r.Api().v1.il2cpp_field_get_type(field);
        return r.FieldBox(owner, r.Field(cls, name, r.TypeName(type)));
    }
    void Set(Object* owner, std::string_view name, Object* value) {
        n::Require(owner != nullptr, "Game store owner is unavailable");
        if (Table(owner)) { Lua().Set(owner, name, value); return; }
        auto* cls = r.Api().v1.il2cpp_object_get_class(owner);
        if (const auto* setter = Find(cls, "set_" + std::string(name), 1)) { Invoke(setter, owner, {value}); return; }
        const std::string fieldName(name);
        auto* field = r.Api().v1.il2cpp_class_get_field_from_name(cls, fieldName.c_str());
        n::Require(field != nullptr, "Game store field unavailable: " + fieldName);
        auto* resolved = r.Field(cls, name, r.TypeName(r.Api().v1.il2cpp_field_get_type(field)));
        r.SetBox(owner, resolved, Convert(r.Api().v1.il2cpp_field_get_type(field), value));
    }
    Object* Path(Object* owner, std::initializer_list<std::string_view> names) { for (auto name : names) owner = Get(owner, name); return owner; }
    std::vector<Object*> Results(Object* owner, std::string_view name, std::initializer_list<Object*> args = {}, bool function = false) {
        n::Require(owner != nullptr, "Game store owner is unavailable");
        if (Table(owner)) return function ? Lua().Call(Lua().Get(owner, name), args) : Lua().CallMethod(owner, name, args);
        const auto* method = Find(r.Api().v1.il2cpp_object_get_class(owner), name, args.size());
        n::Require(method != nullptr, "Game store method unavailable: " + std::string(name));
        return {Invoke(method, owner, args)};
    }
    Object* Call(Object* owner, std::string_view name, std::initializer_list<Object*> args = {}) {
        const auto values = Results(owner, name, args); return values.empty() ? nullptr : values.front();
    }
    Object* Function(Object* owner, std::string_view name, std::initializer_list<Object*> args = {}) {
        const auto values = Results(owner, name, args, true); return values.empty() ? nullptr : values.front();
    }
    Object* Static(std::string_view type, std::string_view name, std::initializer_list<Object*> args = {}) {
        const auto* method = Find(r.Class(type), name, args.size(), true);
        n::Require(method != nullptr, "Game static method unavailable: " + std::string(name)); return Invoke(method, nullptr, args);
    }
    Object* Store(std::string_view full) {
        auto* type = r.SystemType("Lens.Gameplay.UI.StoreManager");
        auto flags = r.Enum("System.Reflection.BindingFlags", "Public") | r.Enum("System.Reflection.BindingFlags", "Static");
        auto* method = r.Invoke(r.Method("System.Type", "GetMethod", "System.Reflection.MethodInfo", {"System.String", "System.Reflection.BindingFlags"}), type, {r.String("GetStore"), &flags});
        n::Require(method != nullptr, "StoreManager.GetStore generic method unavailable");
        n::Require(Bool(Call(method, "get_IsGenericMethodDefinition")), "Store accessor is not an open generic method");
        n::Require(r.Items(Call(method, "GetGenericArguments")).size() == 1 && r.Items(Call(method, "GetParameters")).empty(), "Store accessor generic shape mismatch");
        auto* types = r.Array(r.Class("System.Type"), 1); r.ArraySet(types, 0, r.SystemType(full));
        auto* closed = r.Invoke(r.Method("System.Reflection.MethodInfo", "MakeGenericMethod", "System.Reflection.MethodInfo", {"System.Type[]"}), method, {types});
        auto* arguments = r.Array(r.Class("System.Object"), 0);
        auto* result = r.Invoke(r.Method("System.Reflection.MethodBase", "Invoke", "System.Object", {"System.Object", "System.Object[]"}), closed, {nullptr, arguments});
        n::Require(result && r.Is(result, r.Class(full)), "Game store generic result mismatch"); return result;
    }
    std::vector<Object*> Items(Object* value) {
        if (!value) return {};
        if (!Table(value)) return r.Items(value);
        std::vector<Object*> result; for (auto* key : Lua().Keys(value)) result.push_back(Lua().Get(value, key)); return result;
    }
    std::vector<Object*> Keys(Object* value) { return !value ? std::vector<Object*>{} : Table(value) ? Lua().Keys(value) : r.Keys(value); }
    std::vector<Object*> Sequence(Object* value) {
        if (!value || !Table(value)) return Items(value);
        std::vector<Object*> result; const int count = Lua().Length(value);
        n::Require(count >= 0 && count <= 100000, "Game sequence size is invalid");
        for (int i = 1; i <= count; ++i) result.push_back(Lua().Get(value, Box(i)));
        return result;
    }
    Object* Index(Object* value, Object* key) { return Table(value) ? Lua().Get(value, key) : Call(value, "get_Item", {key}); }
    Object* List(const std::vector<Object*>& items) { auto* result = Lua().NewTable(); int i{}; for (auto* value : items) Lua().Set(result, Box(++i), value); return result; }
    Object* Table(std::initializer_list<std::pair<std::string_view, Object*>> fields) { auto* table = Lua().NewTable(); for (auto [key, value] : fields) Lua().Set(table, key, value); return table; }
    template<class T> Object* Box(T value) { return r.Box<T>(value); }
    std::int32_t Int(Object* value, std::int32_t fallback = 0) {
        if (!value) return fallback;
        if (r.TypeName(value) == "System.String") { const auto text = Text(value); std::int32_t result{}; const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result); n::Require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(), "Game integer text is invalid"); return result; }
        const double number = Number(value);
        n::Require(std::isfinite(number) && std::floor(number) == number && number >= INT32_MIN && number <= INT32_MAX, "Game integer is outside Int32 range"); return static_cast<std::int32_t>(number);
    }
    std::uint64_t Id(Object* value) { return value ? Integer(value) : 0; }
    bool Bool(Object* value, bool fallback = false) { return value ? r.Value<bool>(value) : fallback; }
    double Number(Object* value, double fallback = 0) {
        if (!value) return fallback; const auto type = r.TypeName(value);
        if (type == "System.Int32" || r.Matches(r.Api().v1.il2cpp_class_get_type(r.Api().v1.il2cpp_object_get_class(value)), "@enum32")) return r.Value<std::int32_t>(value);
        if (type == "System.UInt32") return r.Value<std::uint32_t>(value);
        if (type == "System.Int64") return static_cast<double>(r.Value<std::int64_t>(value));
        if (type == "System.UInt64") return static_cast<double>(r.Value<std::uint64_t>(value));
        if (type == "System.Single") return r.Value<float>(value);
        if (type == "System.Double") return r.Value<double>(value);
        throw std::runtime_error("Game value is not numeric");
    }
    std::string Text(Object* value) { n::Require(!value || r.TypeName(value) == "System.String", "Game text has the wrong type"); return value ? r.View().ReadString(value).value_or("") : ""; }
    bool Same(Object* a, Object* b) {
        const auto luaValue = [&](Object* object) { const auto type = r.TypeName(object); return type == "XLua.LuaTable" || type == "XLua.LuaFunction"; };
        return a == b || (a && b && luaValue(a) && luaValue(b) && Lua().Same(a, b));
    }
private:
    std::optional<cabbird::plugins::xlua::Values> lua_;
    std::uint64_t Integer(Object* value) {
        const auto type = r.TypeName(value);
        if (type == "System.UInt64") return r.Value<std::uint64_t>(value);
        if (type == "System.Int64") { const auto n = r.Value<std::int64_t>(value); n::Require(n >= 0, "Game identity is negative"); return static_cast<std::uint64_t>(n); }
        const double n = Number(value); n::Require(std::isfinite(n) && n >= 0 && n <= 9007199254740991.0 && std::floor(n) == n, "Game identity is not exact"); return static_cast<std::uint64_t>(n);
    }
    Object* Convert(const n::TypeInfo* expected, Object* value) {
        auto* cls = r.Api().il2cpp_class_from_type(expected);
        n::Require(cls && !r.Api().il2cpp_type_is_byref(expected), "Game argument metadata is invalid");
        if (!r.Api().il2cpp_class_is_valuetype(cls)) { n::Require(!value || r.Is(value, cls), "Game reference argument type mismatch"); return value; }
        n::Require(value != nullptr, "Game value argument is null");
        if (r.Is(value, cls)) return value;
        const auto type = r.TypeName(expected);
        if (type == "System.Boolean") return Box(Bool(value));
        if (type == "System.Int32" || r.Matches(expected, "@enum32")) return r.Box<std::int32_t>(Int(value), type);
        if (type == "System.UInt32") { const auto n = Id(value); n::Require(n <= UINT32_MAX, "Game argument exceeds UInt32"); return Box(static_cast<std::uint32_t>(n)); }
        if (type == "System.UInt64") return Box(Id(value));
        if (type == "System.Int64") { const auto n = Id(value); n::Require(n <= INT64_MAX, "Game argument exceeds Int64"); return Box(static_cast<std::int64_t>(n)); }
        if (type == "System.Single") return Box(static_cast<float>(Number(value)));
        if (type == "System.Double") return Box(Number(value));
        throw std::runtime_error("Game value argument type mismatch: " + type);
    }
    Object* Invoke(const n::MethodInfo* method, Object* owner, std::initializer_list<Object*> args) {
        std::vector<void*> parameters; parameters.reserve(args.size()); std::uint32_t i{};
        for (auto* argument : args) {
            const auto* expected = r.Api().v1.il2cpp_method_get_param(method, i++);
            auto* converted = Convert(expected, argument);
            parameters.push_back(r.Api().il2cpp_class_is_valuetype(r.Api().il2cpp_class_from_type(expected)) ? r.Payload(converted) : converted);
        }
        return r.Invoke(method, owner, parameters);
    }
};
} // namespace story_extension::game
