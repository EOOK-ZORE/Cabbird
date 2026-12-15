#pragma once
#include "map_runtime.hpp"
#include <type_traits>
#include <vector>

namespace player_teleport {
// Borrowed for one Game callback. Containers are traversed through their real
// methods; retained results have GC roots until this accessor leaves the callback.
class TrackedAccess final {
public:
    explicit TrackedAccess(const CabbirdIl2CppApiV2& api) : extended(api), runtime(api.v1), v1(api.v1) {
        Require(MetadataApiAvailable(&api) && api.il2cpp_object_new && api.il2cpp_class_is_enum &&
            api.il2cpp_method_get_class, "Tracked target IL2CPP v2 API is unavailable");
    }
    TrackedAccess(const TrackedAccess&) = delete;
    TrackedAccess& operator=(const TrackedAccess&) = delete;
    ~TrackedAccess() { for (auto root : roots) v1.il2cpp_gchandle_free(root); }
    Object* Keep(Object* object) {
        if (!object) return nullptr;
        auto root = v1.il2cpp_gchandle_new(object, false);
        Require(root != nullptr, "Tracked target GC root is unavailable");
        try { roots.push_back(root); } catch (...) { v1.il2cpp_gchandle_free(root); throw; }
        return object;
    }
    std::string Name(Object* object) const {
        return object ? runtime.TypeName(v1.il2cpp_class_get_type(v1.il2cpp_object_get_class(object))) : std::string{};
    }
    Class* FindClass(const char* ns, const char* name) const {
        return Managed(runtime, extended).FindClass(ns, name);
    }
    const Method* Shape(Class* cls, const char* name, const std::vector<std::string>& parameters,
                         const char* result, bool isStatic) const {
        for (auto* owner = cls; owner; owner = v1.il2cpp_class_get_parent(owner)) {
            const Method* found{};
            void* iterator{};
            while (const auto* method = v1.il2cpp_class_get_methods(owner, &iterator)) {
                auto* candidate = v1.il2cpp_method_get_name(method);
                if (!candidate || std::strcmp(candidate, name) || v1.il2cpp_method_get_param_count(method) != parameters.size()) continue;
                std::uint32_t implementation{};
                if (((v1.il2cpp_method_get_flags(method, &implementation) & 0x10U) != 0) != isStatic ||
                    (*result && runtime.TypeName(v1.il2cpp_method_get_return_type(method)) != result)) continue;
                bool same = true;
                for (std::uint32_t i = 0; i < parameters.size(); ++i)
                    if (runtime.TypeName(v1.il2cpp_method_get_param(method, i)) != parameters[i]) same = false;
                if (!same) continue;
                Require(!found, std::string("Ambiguous tracked method: ") + name);
                found = method;
            }
            if (found) return found;
        }
        return nullptr;
    }
    // The selected game methods have fixed invocation contracts. Closed generic
    // result identities are then verified by the collection methods that use them.
    const Method* MethodNamed(Class* cls, const char* name, int count) const {
        const std::string_view key(name);
        if (key == "get_CurWorldId") return Shape(cls,name,{},"System.Int32",false);
        if (key == "get_MapMgr") return Shape(cls,name,{},"Azur.Gameplay.MapManager.MapManager",true);
        if (key == "get_WorldMapMgr") return Shape(cls,name,{},"Azur.Gameplay.World.WorldMapMgr",true);
        if (key == "GetMapNodeDic") return Shape(cls,name,{"System.Int32","System.Boolean"},
            "System.Collections.Generic.Dictionary<Azur.Gameplay.MapManager.mapSievingType,System.Collections.Generic.List<Lens.Gameplay.UI.MapNodeBase>>",false);
        if (key == "RefreshNodeTraceState" || key == "TeleportAndTraceNodeLogic" || key == "OnClick_Confirm")
            return Shape(cls,name,{},"System.Void",false);
        if (key == "IsTaskTargetInCurrentScene") return Shape(cls,name,{"System.Int32"},"System.Boolean",true);
        if (key == "OpenTaskJumpTarget") return Shape(cls,name,{"System.Int32","System.Action<System.Boolean>","System.Boolean"},"System.Void",true);
        if (key == "GetAllPages") {
            const auto* method = Shape(cls,name,{"Azur.Gameplay.EUIGroup"},"System.Collections.Generic.List<Azur.Gameplay.UI.Page>",true);
            if (!method) return nullptr;
            auto* group = extended.il2cpp_class_from_type(v1.il2cpp_method_get_param(method,0));
            std::uint32_t alignment{};
            Require(group && extended.il2cpp_class_is_enum(group) &&
                extended.il2cpp_class_value_size(group,&alignment) == sizeof(std::int32_t), "UI group enum size mismatch");
            return method;
        }
        if (key == "GetTraceTaskList") return Shape(cls,name,{},"System.Collections.Generic.List<System.Int32>",false);
        if (key == "TryGetLoadedTaskMetadata") return Shape(cls,name,{"System.Int32"},"Azur.Gameplay.Task.TaskActiveMetadata",false);
        if (key == "GetData" && count == 2) return Shape(cls,name,{"System.Int32","System.Int32"},"Azur.Gameplay.Table.TDWorldmap",true);
        if (key == "get_Position") return Shape(cls,name,{},"UnityEngine.Vector3",false);
        if (key == "GetWorldMapCreatePos") {
            ValidateVector();
            return Shape(cls,name,{"System.Int32","UnityEngine.Vector3&"},"System.Boolean",false);
        }
        return nullptr;
    }
    Object* Invoke(const Method* method, Object* object, void** args, Object** exception) {
        if (exception) *exception = nullptr;
        if (!method) return nullptr;
        void* self = object;
        if (object && extended.il2cpp_class_is_valuetype(extended.il2cpp_method_get_class(method)))
            self = v1.il2cpp_object_unbox(object);
        Object* result{};
        if (!runtime.Invoke(method, static_cast<Object*>(self), args, &result, exception)) {
            Require(exception && *exception, "Tracked native invocation failed");
            return nullptr;
        }
        return Keep(result);
    }
    Object* Call(const Method* method, Object* object = nullptr, void** args = nullptr) {
        Require(method != nullptr, "Tracked method shape is unavailable");
        Object* result{}, *exception{};
        void* self = object;
        if (object && extended.il2cpp_class_is_valuetype(extended.il2cpp_method_get_class(method))) self = v1.il2cpp_object_unbox(object);
        Require(runtime.Invoke(method, static_cast<Object*>(self), args, &result, &exception), "Tracked managed call failed");
        return Keep(result);
    }
    template<class T> T Value(Object* boxed) const {
        Require(boxed != nullptr, "Tracked scalar value is unavailable");
        auto* cls = v1.il2cpp_object_get_class(boxed);
        const auto name = Name(boxed);
        std::uint32_t alignment{};
        Require(extended.il2cpp_class_is_valuetype(cls) && extended.il2cpp_class_value_size(cls,&alignment) == sizeof(T),
            "Tracked scalar size mismatch");
        if constexpr (std::is_floating_point_v<T>) {
            Require(name == (sizeof(T) == 4 ? "System.Single" : "System.Double"), "Tracked scalar type mismatch");
        } else if constexpr (std::is_same_v<T,bool>) {
            Require(name == "System.Boolean", "Tracked scalar type mismatch");
        } else if constexpr (std::is_integral_v<T>) {
            const char* expected = std::is_signed_v<T> ? (sizeof(T) == 8 ? "System.Int64" : "System.Int32")
                : (sizeof(T) == 8 ? "System.UInt64" : "System.UInt32");
            Require(name == expected, "Tracked scalar type mismatch");
        } else {
            Require(name == "UnityEngine.Vector3", "Tracked vector type mismatch");
            ValidateVector();
        }
        T result{}; std::memcpy(&result,v1.il2cpp_object_unbox(boxed),sizeof(result)); return result;
    }
    Field* FindField(Class* cls, const char* name) const { return runtime.FindField(cls,name); }
    bool Reference(Field* field, bool isStatic) const {
        if (!field || (((v1.il2cpp_field_get_flags(field)&0x10U)!=0) != isStatic)) return false;
        const auto* type = v1.il2cpp_field_get_type(field);
        auto* cls = extended.il2cpp_class_from_type(type);
        return cls && !extended.il2cpp_class_is_valuetype(cls) && !extended.il2cpp_type_is_byref(type);
    }
    bool Static(Class* cls, const char* name, Object** output) {
        *output = nullptr;
        auto* field = FindField(cls,name);
        if (!Reference(field,true)) return false;
        v1.il2cpp_field_static_get_value(field,output); Keep(*output); return true;
    }
    bool Reference(Object* object, Class* cls, const char* name, Object** output) {
        *output = nullptr;
        if (!object || !cls || !v1.il2cpp_class_is_assignable_from(cls,v1.il2cpp_object_get_class(object))) return false;
        auto* field = FindField(cls,name);
        if (!Reference(field,false)) return false;
        v1.il2cpp_field_get_value(object,field,output); Keep(*output); return true;
    }
    template<class T> bool Scalar(Object* object, Class* cls, const char* name, T* output) const {
        if (!object || !cls || !v1.il2cpp_class_is_assignable_from(cls,v1.il2cpp_object_get_class(object))) return false;
        auto* field = FindField(cls,name);
        if (!field || (v1.il2cpp_field_get_flags(field)&0x10U)) return false;
        auto* valueClass = extended.il2cpp_class_from_type(v1.il2cpp_field_get_type(field));
        std::uint32_t alignment{};
        if (!valueClass || !extended.il2cpp_class_is_valuetype(valueClass) || extended.il2cpp_class_value_size(valueClass,&alignment) != sizeof(T)) return false;
        const auto type = runtime.TypeName(v1.il2cpp_field_get_type(field));
        if constexpr (std::is_floating_point_v<T>) {
            if (type != (sizeof(T)==4 ? "System.Single" : "System.Double")) return false;
        } else if constexpr (std::is_integral_v<T>) {
            const bool number = type == "System.Int32" || type == "System.UInt32" || type == "System.Int64" || type == "System.UInt64" ||
                type == "System.Boolean" || type == "System.Byte" || type == "System.SByte" || extended.il2cpp_class_is_enum(valueClass);
            if (!number) return false;
        } else {
            if (type != "UnityEngine.Vector3") return false;
            ValidateVector();
        }
        v1.il2cpp_field_get_value(object,field,output); return true;
    }
    Object* BoxField(Object* object, const char* name) {
        if (!object) return nullptr;
        auto* field = FindField(v1.il2cpp_object_get_class(object),name);
        if (!field || (v1.il2cpp_field_get_flags(field)&0x10U)) return nullptr;
        auto* cls = extended.il2cpp_class_from_type(v1.il2cpp_field_get_type(field));
        std::uint32_t alignment{};
        if (!cls || !extended.il2cpp_class_is_valuetype(cls) || extended.il2cpp_class_value_size(cls,&alignment) <= 0) return nullptr;
        auto* box = Keep(extended.il2cpp_object_new(cls));
        Require(box != nullptr, "Tracked structure box allocation failed");
        auto* storage = v1.il2cpp_object_unbox(box);
        Require(storage != nullptr, "Tracked structure payload unavailable");
        v1.il2cpp_field_get_value(object,field,storage); return box;
    }
    struct Pair { Object *key{}, *value{}; };
    std::vector<Pair> Entries(Object* dictionary, std::size_t maximum = 4096) {
        std::vector<Pair> values;
        if (!dictionary) return values;
        Require(Name(dictionary).starts_with("System.Collections.Generic.Dictionary<"),
            "Tracked dictionary type mismatch");
        auto* cls = v1.il2cpp_object_get_class(dictionary);
        auto* enumerator = Call(Shape(cls,"GetEnumerator",{},"",false),dictionary);
        Require(enumerator != nullptr, "Dictionary enumerator unavailable");
        auto* enumClass = v1.il2cpp_object_get_class(enumerator);
        auto* move = Shape(enumClass,"MoveNext",{},"System.Boolean",false);
        auto* current = Shape(enumClass,"get_Current",{},"",false);
        while (Value<bool>(Call(move,enumerator))) {
            Require(values.size() < maximum, "Tracked dictionary exceeds its scan budget");
            auto* pair = Call(current,enumerator);
            const auto name = Name(pair);
            Require(name.starts_with("System.Collections.Generic.KeyValuePair<"), "Dictionary item is not a key/value pair");
            auto* pairClass = v1.il2cpp_object_get_class(pair);
            values.push_back({Call(Shape(pairClass,"get_Key",{},"",false),pair),Call(Shape(pairClass,"get_Value",{},"",false),pair)});
        }
        return values;
    }
    std::vector<Object*> Items(Object* list, std::size_t maximum = 4096) {
        std::vector<Object*> values;
        if (!list) return values;
        Require(Name(list).starts_with("System.Collections.Generic.List<"), "Tracked list type mismatch");
        auto* cls = v1.il2cpp_object_get_class(list);
        auto count = Value<std::int32_t>(Call(Shape(cls,"get_Count",{},"System.Int32",false),list));
        Require(count >= 0 && count <= 100000, "Tracked list count is invalid");
        const auto* item = Shape(cls,"get_Item",{"System.Int32"},"",false);
        for (std::int32_t index = 0; index < count && values.size() < maximum; ++index) {
            void* args[]{&index}; values.push_back(Call(item,list,args));
        }
        return values;
    }
    const CabbirdIl2CppApiV2& extended;
    const Runtime runtime;
    const CabbirdIl2CppApiV1& v1;
private:
    void ValidateVector() const {
        if (vector_validated_) return;
        MapRuntime{}.ValidateVector(Managed(runtime,extended),"Vector3",sizeof(Vec3),{"x","y","z"});
        vector_validated_ = true;
    }
    std::vector<CabbirdIl2CppGCHandleV1> roots;
    mutable bool vector_validated_{};
};
} // namespace player_teleport
