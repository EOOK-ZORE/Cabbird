#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

namespace cabbird::plugins::xlua {
using Object = CabbirdIl2CppObjectV1;

// Borrowed only inside the current Game runtime callback. This adapter accesses
// existing engine values/functions; it has no source loader or evaluator. All
// feature algorithms, state machines and predicates belong to the C++ caller.
class Values final {
public:
    explicit Values(native::Runtime& runtime) : runtime_(runtime) {
        auto* ready=runtime_.Invoke(runtime_.Method("Lens.Framework.Managers.LuaManager","IsLuaStarted","System.Boolean",{},true));
        if(!runtime_.Value<bool>(ready))throw std::runtime_error("Game scripting values are not ready");
        env_=runtime_.Invoke(runtime_.Method("Lens.Framework.Managers.LuaManager","GetLuaEnv","XLua.LuaEnv",{},true));
        if(!env_)throw std::runtime_error("Game scripting environment is unavailable");
    }
    native::Runtime& Runtime() const noexcept {return runtime_;}
    Object* GetGlobal(std::string_view name) {
        auto* globals=runtime_.Invoke(runtime_.Method("XLua.LuaEnv","get_Global","XLua.LuaTable"),env_);
        return Get(globals,name);
    }
    Object* GetConfig(std::string_view name) {
        return runtime_.Invoke(runtime_.Method("Lens.Framework.Managers.LuaManager","GetConfigTable","XLua.LuaTable",{"System.String"},true),
            nullptr,{runtime_.String(name)});
    }
    Object* NewTable() {
        return runtime_.Invoke(runtime_.Method("XLua.LuaEnv","NewTable","XLua.LuaTable"),env_);
    }
    Object* Get(Object* table,std::string_view name) {
        if(!table)return nullptr;
        return runtime_.Invoke(runtime_.Method("XLua.LuaTable","get_Item","System.Object",{"System.String"}),table,{runtime_.String(name)});
    }
    Object* Get(Object* table,Object* key) {
        if(!table)return nullptr;
        return runtime_.Invoke(runtime_.Method("XLua.LuaTable","get_Item","System.Object",{"System.Object"}),table,{key});
    }
    Object* Path(Object* table,std::initializer_list<std::string_view> keys) {
        for(const auto key:keys){table=Get(table,key);if(!table)break;}return table;
    }
    void Set(Object* table,std::string_view name,Object* value) {
        if(!table)throw std::runtime_error("Game data table is missing");
        runtime_.Invoke(runtime_.Method("XLua.LuaTable","set_Item","System.Void",{"System.String","System.Object"}),table,{runtime_.String(name),value});
    }
    void Set(Object* table,Object* key,Object* value) {
        if(!table||!key)throw std::runtime_error("Game data table or key is missing");
        runtime_.Invoke(runtime_.Method("XLua.LuaTable","set_Item","System.Void",{"System.Object","System.Object"}),table,{key,value});
    }
    std::vector<Object*> Keys(Object* table) {
        if(!table)return {};
        return runtime_.Items(runtime_.Invoke(runtime_.Method("XLua.LuaTable","GetKeys","System.Collections.IEnumerable"),table));
    }
    std::int32_t Length(Object* table) {
        if(!table)return 0;
        return runtime_.Value<std::int32_t>(runtime_.Invoke(runtime_.Method("XLua.LuaTable","get_Length","System.Int32"),table));
    }
    Object* MetaTable(Object* table) {
        if(!table)return nullptr;
        return runtime_.Invoke(runtime_.Method("XLua.LuaTable","GetMetaTable","XLua.LuaTable"),table);
    }
    void SetMetaTable(Object* table,Object* meta) {
        if(!table)throw std::runtime_error("Game data table is missing");
        runtime_.Invoke(runtime_.Method("XLua.LuaTable","SetMetaTable","System.Void",{"XLua.LuaTable"}),table,{meta});
    }
    Object* Clone(Object* table) {
        auto* result=NewTable();
        for(auto* key:Keys(table))Set(result,key,Get(table,key));
        SetMetaTable(result,MetaTable(table));return result;
    }
    std::vector<Object*> Call(Object* function,std::span<Object* const> arguments={}) {
        if(!function)throw std::runtime_error("Existing game function is unavailable");
        auto* array=runtime_.Array(runtime_.Class("System.Object"),arguments.size());
        for(std::size_t i{};i<arguments.size();++i)runtime_.ArraySet(array,i,arguments[i]);
        auto* result=runtime_.Invoke(runtime_.Method("XLua.LuaFunction","Call","System.Object[]",{"System.Object[]"}),function,{array});
        return result?runtime_.Items(result):std::vector<Object*>{};
    }
    std::vector<Object*> Call(Object* function,std::initializer_list<Object*> arguments) {
        return Call(function,std::span<Object* const>(arguments.begin(),arguments.size()));
    }
    std::vector<Object*> CallMethod(Object* table,std::string_view name,std::span<Object* const> arguments={}) {
        std::vector<Object*> values;values.reserve(arguments.size()+1);values.push_back(table);
        values.insert(values.end(),arguments.begin(),arguments.end());return Call(Get(table,name),values);
    }
    std::vector<Object*> CallMethod(Object* table,std::string_view name,std::initializer_list<Object*> arguments) {
        return CallMethod(table,name,std::span<Object* const>(arguments.begin(),arguments.size()));
    }
    Object* String(std::string_view value) {return runtime_.String(value);}
    template<class T> Object* Box(T value) {return runtime_.Box<T>(value);}
    std::string Type(Object* value) const {
        return value?runtime_.View().TypeName(runtime_.Api().v1.il2cpp_class_get_type(runtime_.Api().v1.il2cpp_object_get_class(value))):std::string{};
    }
    bool IsTable(Object* value) const {return Type(value)=="XLua.LuaTable";}
    bool IsFunction(Object* value) const {return Type(value)=="XLua.LuaFunction";}
    bool Same(Object* left,Object* right) const {
        if(left==right)return true;
        if(!left||!right)return false;
        const auto& api=runtime_.Api().v1;
        auto* base=runtime_.Class("XLua.LuaBase");
        if(!api.il2cpp_class_is_assignable_from(base,api.il2cpp_object_get_class(left)) ||
            !api.il2cpp_class_is_assignable_from(base,api.il2cpp_object_get_class(right)))return false;
        // LuaBase.Equals compares the underlying Lua value, rather than the
        // managed wrapper allocated for each table/function lookup.
        const auto* equals=runtime_.Method(base,"Equals","System.Boolean",{"System.Object"});
        if(runtime_.Api().il2cpp_method_get_class(equals)!=base)
            throw std::runtime_error("Game table identity comparison is unavailable");
        return runtime_.Value<bool>(runtime_.Invoke(equals,left,{right}));
    }
    std::string Text(Object* value,std::string_view fallback={}) const {
        if(!value)return std::string(fallback);
        if(Type(value)!="System.String")throw std::runtime_error("Game value is not a string");
        const auto text=runtime_.View().ReadString(value);
        if(!text)throw std::runtime_error("Game value is not a valid string");return *text;
    }
    bool Boolean(Object* value,bool fallback=false) const {
        return value?runtime_.Value<bool>(value):fallback;
    }
    double Number(Object* value,double fallback=0) const {
        if(!value)return fallback;
        const auto type=Type(value);
        if(type=="System.Double")return runtime_.Value<double>(value);
        if(type=="System.Single")return runtime_.Value<float>(value);
        if(type=="System.Int32")return runtime_.Value<std::int32_t>(value);
        if(type=="System.UInt32")return runtime_.Value<std::uint32_t>(value);
        if(type=="System.Int64")return static_cast<double>(runtime_.Value<std::int64_t>(value));
        if(type=="System.UInt64")return static_cast<double>(runtime_.Value<std::uint64_t>(value));
        throw std::runtime_error("Game value is not numeric");
    }
    // Identity keys must use this operation, not double conversion.
    std::uint64_t Integer(Object* value,std::uint64_t fallback=0) const {
        if(!value)return fallback;
        const auto type=Type(value);
        if(type=="System.UInt64")return runtime_.Value<std::uint64_t>(value);
        if(type=="System.UInt32")return runtime_.Value<std::uint32_t>(value);
        if(type=="System.Int64"){
            const auto result=runtime_.Value<std::int64_t>(value);
            if(result<0)throw std::runtime_error("Game identity is negative");return static_cast<std::uint64_t>(result);
        }
        if(type=="System.Int32"){
            const auto result=runtime_.Value<std::int32_t>(value);
            if(result<0)throw std::runtime_error("Game identity is negative");return static_cast<std::uint64_t>(result);
        }
        const double result=Number(value);
        if(!std::isfinite(result)||result<0||result>9007199254740991.0||std::floor(result)!=result)
            throw std::runtime_error("Game numeric identity is not an exact integer");
        return static_cast<std::uint64_t>(result);
    }
private:
    native::Runtime& runtime_;
    Object* env_{}; // Borrowed only for this instance's synchronous callback.
};
}
