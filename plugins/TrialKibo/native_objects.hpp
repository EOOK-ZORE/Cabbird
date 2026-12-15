#pragma once

#include <cmath>
#include <limits>
#include <utility>

// Private operations over the shared checked metadata runtime. No IL2CPP object
// layout, generated source, or borrowed API escapes a Game callback.
namespace native_trial {
inline Object* Get(Access& access,Object* object,std::string_view name) {
    managed::Require(object!=nullptr,"Managed member owner unavailable");
    auto& r=access.runtime;auto* cls=r.Api().v1.il2cpp_object_get_class(object);
    if(r.TryField(cls,name,"@ref"))return r.Ref(object,name);
    if(auto* field=r.TryField(cls,name,"@value"))return r.FieldBox(object,field);
    const auto getter="get_"+std::string(name);
    auto* method=r.TryMethod(cls,getter,"@ref");
    if(!method)method=r.TryMethod(cls,getter,"@value");
    managed::Require(method!=nullptr,"Managed member unavailable: "+std::string(name));
    return r.Invoke(method,object);
}
inline Object* MaybeGet(Access& access,Object* object,std::string_view name) {
    if(!object)return nullptr;
    auto& r=access.runtime;auto* cls=r.Api().v1.il2cpp_object_get_class(object);
    if(r.TryField(cls,name,"@ref")||r.TryField(cls,name,"@value")||
       r.TryMethod(cls,"get_"+std::string(name),"@ref")||r.TryMethod(cls,"get_"+std::string(name),"@value"))return Get(access,object,name);
    return nullptr;
}
inline void Set(Access& access,Object* object,std::string_view name,Object* value) {
    managed::Require(object!=nullptr,"Managed member owner unavailable");
    auto& r=access.runtime;auto* cls=r.Api().v1.il2cpp_object_get_class(object);
    auto* field=r.TryField(cls,name,"@ref");if(!field)field=r.TryField(cls,name,"@value");
    if(field){r.SetBox(object,field,value);return;}
    const auto getter="get_"+std::string(name);auto* get=r.TryMethod(cls,getter,"@ref");
    if(!get)get=r.TryMethod(cls,getter,"@value");
    managed::Require(get!=nullptr,"Managed property unavailable: "+std::string(name));
    const auto* type=r.Api().v1.il2cpp_method_get_return_type(get);auto* expected=r.Api().il2cpp_class_from_type(type);
    const bool scalar=r.Api().il2cpp_class_is_valuetype(expected);
    managed::Require((!value&&!scalar)||(value&&r.Is(value,expected)),"Managed property assignment type mismatch");
    r.Invoke(r.Method(cls,"set_"+std::string(name),"System.Void",{r.TypeName(type)}),object,
        {scalar?r.Payload(value):static_cast<void*>(value)});
}
template<class T> inline Object* Scalar(Access& access,Object* original,T value) {
    auto& r=access.runtime;managed::Require(original!=nullptr,"Managed scalar unavailable");
    const auto type=r.TypeName(original);
    auto checked=[&]<class U>() -> Object* {
        if constexpr(std::is_integral_v<T>&&!std::is_same_v<T,bool>&&std::is_integral_v<U>)
            managed::Require(std::in_range<U>(value),"Managed integer is out of range");
        else managed::Require(std::isfinite(static_cast<double>(value))&&
            static_cast<long double>(value)>=static_cast<long double>(std::numeric_limits<U>::lowest())&&
            static_cast<long double>(value)<=static_cast<long double>(std::numeric_limits<U>::max()),"Managed scalar is out of range");
        return r.Box<U>(static_cast<U>(value));
    };
    if(type=="System.Int32")return checked.template operator()<std::int32_t>();
    if(type=="System.UInt32")return checked.template operator()<std::uint32_t>();
    if(type=="System.Int64")return checked.template operator()<std::int64_t>();
    if(type=="System.UInt64")return checked.template operator()<std::uint64_t>();
    if(type=="System.Single")return checked.template operator()<float>();
    if(type=="System.Double")return checked.template operator()<double>();
    if(type=="System.Boolean")return r.Box<bool>(value!=0);
    if(r.Api().il2cpp_class_is_enum(r.Api().v1.il2cpp_object_get_class(original))) {
        managed::Require(std::in_range<std::int32_t>(static_cast<std::int64_t>(value)),"Managed enum is out of range");
        return r.Box<std::int32_t>(static_cast<std::int32_t>(value),type);
    }
    throw std::runtime_error("Unsupported managed scalar: "+type);
}
template<class T> inline void SetNumber(Access& access,Object* object,std::string_view name,T value) {
    Set(access,object,name,Scalar(access,Get(access,object,name),value));
}
inline std::uint64_t Integer(Access& access,Object* object,std::string_view name){return access.values.Integer(Get(access,object,name));}
inline Object* Call(Access& access,Object* object,std::string_view name,std::string_view result,
                    std::initializer_list<std::string_view> parameters={},std::initializer_list<void*> arguments={}) {
    managed::Require(object!=nullptr,"Managed method owner unavailable");
    return access.runtime.Invoke(access.runtime.Method(access.runtime.Api().v1.il2cpp_object_get_class(object),name,result,parameters),object,arguments);
}
inline Object* World(Access& access,std::string_view name) {
    auto& r=access.runtime;return r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld","get_"+std::string(name),"@ref",{},true));
}
inline Object* MyPlayer(Access& access){return Get(access,World(access,"playerMgr"),"myPlayerData");}
inline Object* Formation(Access& access) {
    auto* fm=World(access,"formationMgr");auto type=access.runtime.Value<std::uint32_t>(Call(access,fm,"GetCurFormationType","System.UInt32"));
    return Call(access,fm,"GetFormation","Azur.Gameplay.PlayerModule.Formation",{"System.UInt32"},{&type});
}
inline Object* ListGet(Access& access,Object* list,std::int32_t index) {
    return access.runtime.Invoke(access.runtime.Method("System.Collections.IList","get_Item","System.Object",{"System.Int32"}),list,{&index});
}
inline void ListSet(Access& access,Object* list,std::int32_t index,Object* value) {
    access.runtime.Invoke(access.runtime.Method("System.Collections.IList","set_Item","System.Void",{"System.Int32","System.Object"}),list,{&index,value});
}
inline void ListAdd(Access& access,Object* list,Object* value) {
    access.runtime.Invoke(access.runtime.Method("System.Collections.IList","Add","System.Int32",{"System.Object"}),list,{value});
}
inline void ClearList(Access& access,Object* list) {
    access.runtime.Invoke(access.runtime.Method("System.Collections.IList","Clear","System.Void"),list);
}
inline Object* DictGet(Access& access,Object* dictionary,Object* key) {
    return access.runtime.Invoke(access.runtime.Method("System.Collections.IDictionary","get_Item","System.Object",{"System.Object"}),dictionary,{key});
}
inline void DictSet(Access& access,Object* dictionary,Object* key,Object* value) {
    access.runtime.Invoke(access.runtime.Method("System.Collections.IDictionary","set_Item","System.Void",{"System.Object","System.Object"}),dictionary,{key,value});
}
inline void CopyDictionary(Access& access,Object* source,Object* destination) {
    managed::Require(source&&destination,"Managed attribute dictionary unavailable");
    access.runtime.Invoke(access.runtime.Method("System.Collections.IDictionary","Clear","System.Void"),destination);
    for(auto* key:access.runtime.Keys(source))DictSet(access,destination,key,DictGet(access,source,key));
}
inline bool Same(Access& access,Object* left,Object* right) {
    if(left==right)return true;if(!left||!right)return false;
    auto& r=access.runtime;auto* cls=r.Api().v1.il2cpp_object_get_class(left);
    if(cls!=r.Api().v1.il2cpp_object_get_class(right))return false;
    if(r.Api().il2cpp_class_is_valuetype(cls)) {
        const auto type=r.TypeName(left);
        managed::Require(type.starts_with("System.")||r.Api().il2cpp_class_is_enum(cls),"Unsupported ownership value comparison");
        std::uint32_t alignment{};const auto size=r.Api().il2cpp_class_value_size(cls,&alignment);
        managed::Require(size>0&&size<=16,"Invalid ownership scalar storage");
        return std::memcmp(r.Payload(left),r.Payload(right),static_cast<std::size_t>(size))==0;
    }
    return access.values.Same(left,right);
}
enum class ChangeKind { Member,Table,List };
struct Change {
    ChangeKind kind{};std::string key;std::int32_t index{};
    CabbirdIl2CppGCHandleV1 object{},original{},applied{};
};
inline std::vector<Change> formation_changes;
inline Object* Target(Access& access,CabbirdIl2CppGCHandleV1 handle){return handle?access.runtime.Keep(access.runtime.Api().v1.il2cpp_gchandle_get_target(handle)):nullptr;}
inline CabbirdIl2CppGCHandleV1 Retain(Access& access,Object* object) {
    if(!object)return {};
    auto result=access.runtime.Api().v1.il2cpp_gchandle_new(object,false);
    managed::Require(result!=nullptr,"Formation ownership GC handle unavailable");return result;
}
inline void Release(Access& access,CabbirdIl2CppGCHandleV1& handle){if(handle)access.runtime.Api().v1.il2cpp_gchandle_free(handle);handle={};}
inline Object* ReadChange(Access& access,const Change& change,Object* object) {
    if(change.kind==ChangeKind::Table)return access.values.Get(object,change.key);
    if(change.kind==ChangeKind::List)return ListGet(access,object,change.index);
    return Get(access,object,change.key);
}
inline bool SameChange(Access& access,const Change& change,Object* current,Object* applied) {
    if(Same(access,current,applied))return true;
    if(change.kind!=ChangeKind::Table||!current||!applied)return false;
    const auto numeric=[](std::string_view type){return type=="System.Int32"||type=="System.UInt32"||type=="System.Int64"||
        type=="System.UInt64"||type=="System.Double"||type=="System.Single";};
    if(!numeric(access.values.Type(current))||!numeric(access.values.Type(applied)))return false;
    // These table mutations are pet/hero identifiers. XLua may round-trip an
    // unsigned managed identifier as Int64/Int32 or an exact Lua number.
    // Compare exact nonnegative IDs, never a lossy double representation.
    try{return access.values.Integer(current)==access.values.Integer(applied);}catch(...){return false;}
}
inline void WriteChange(Access& access,const Change& change,Object* object,Object* value) {
    if(change.kind==ChangeKind::Table)access.values.Set(object,change.key,value);
    else if(change.kind==ChangeKind::List)ListSet(access,object,change.index,value);
    else Set(access,object,change.key,value);
}
inline void Assign(Access& access,ChangeKind kind,Object* object,std::string_view key,Object* value,std::int32_t index=0) {
    managed::Require(object!=nullptr,"Formation mutation target unavailable");
    Change* row{};
    for(auto& change:formation_changes)if(change.kind==kind&&change.key==key&&change.index==index&&Same(access,Target(access,change.object),object)){row=&change;break;}
    if(!row) {
        Change change{kind,std::string(key),index};
        try {change.object=Retain(access,object);change.original=Retain(access,ReadChange(access,change,object));formation_changes.push_back(change);}
        catch(...){Release(access,change.object);Release(access,change.original);throw;}
        row=&formation_changes.back();
    } else if(!SameChange(access,*row,ReadChange(access,*row,object),Target(access,row->applied))) {
        auto replacement=Retain(access,ReadChange(access,*row,object));Release(access,row->original);row->original=replacement;
    }
    auto applied=Retain(access,value);Release(access,row->applied);row->applied=applied;
    WriteChange(access,*row,object,value);
}
inline void RestoreChanges(Access& access) {
    while(!formation_changes.empty()) {
        auto& change=formation_changes.back();auto* object=Target(access,change.object);
        managed::Require(object!=nullptr,"Formation restore target unavailable");
        if(SameChange(access,change,ReadChange(access,change,object),Target(access,change.applied)))WriteChange(access,change,object,Target(access,change.original));
        Release(access,change.object);Release(access,change.original);Release(access,change.applied);formation_changes.pop_back();
    }
}
inline void Event(Access& access,std::string_view store_name,std::string_view name,Object* argument=nullptr) {
    try {
    auto& v=access.values;auto* store=v.GetGlobal(store_name);auto* events=store?v.Get(store,"event"):nullptr;
    auto* event=events?v.Get(events,name):nullptr;
    if(event&&v.Get(store,"call")){if(argument)v.CallMethod(store,"call",{event,argument});else v.CallMethod(store,"call",{event});}
    } catch(const std::exception& error) {LogOptionalFailure(std::string(store_name)+" event "+std::string(name),error);}
}
}
