#pragma once
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"
#include <Windows.h>
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <type_traits>

namespace cabbird::plugins::appearance {
using ManagedObject=CabbirdIl2CppObjectV1;
class MethodHook;
class Il2cpp final {
public:
    void Configure(const CabbirdIl2CppServiceV2* runtime,const CabbirdUnityMethodHookServiceV1* hooks,
                   std::map<std::string,int,std::less<>> compatibility){runtime_=runtime;hooks_=hooks;compatibility_=std::move(compatibility);}
    class Borrow final {
    public:
        Borrow(Il2cpp& runtime,const CabbirdIl2CppApiV2& api):runtime_(runtime),previous_(runtime.api_){
            if(api.struct_size<sizeof(api)||api.api_version!=2||api.v1.struct_size<sizeof(api.v1)||api.v1.api_version!=1)
                throw std::runtime_error("Invalid IL2CPP V2 runtime contract");
            runtime_.api_=&api;
        }
        ~Borrow(){runtime_.api_=previous_;}
    private:Il2cpp& runtime_;const CabbirdIl2CppApiV2* previous_{};
    };
    const CabbirdIl2CppApiV2& Api()const {if(!api_)throw std::runtime_error("Managed access outside the Game callback");return *api_;}
    bool IsGameThread()const noexcept{return api_!=nullptr;}
    int Compatibility(std::string_view key)const{return compatibility_.at(std::string(key));}
    void* FindClass(std::string_view ns,std::string_view name)const;
    void* FindClassUnique(std::string_view name)const;
    const void* FindMethod(void* klass,std::string_view name,std::span<const std::string_view> params,std::string_view result,bool is_static)const;
    std::string TypeName(const void* type)const{return sdk::il2cpp::Context(Api().v1).TypeName(static_cast<const CabbirdIl2CppTypeV1*>(type));}
    bool TypeMatches(const void* type,std::string_view expected)const;
    void* FindField(void* klass,std::string_view name,std::string_view expected,bool is_static)const;
    ManagedObject* Invoke(const void* method,void* object,void** args,std::string& error)const;
    std::string String(ManagedObject* object)const{const auto text=sdk::il2cpp::Context(Api().v1).ReadString(object,1024*1024);return text?*text:std::string{};}
    std::size_t ArrayLength(ManagedObject* object)const{return object?Api().v1.il2cpp_array_length(object):0;}
    ManagedObject* ArrayElement(ManagedObject* array,std::size_t index,std::string& error)const;
    void Evidence(const void* method,std::string_view key){evidence_[method]=std::string(key);}
    const std::string& Evidence(const void* method)const{const auto found=evidence_.find(method);static const std::string empty;return found==evidence_.end()?empty:found->second;}
    const CabbirdUnityMethodHookServiceV1* Hooks()const{return hooks_;}
    template<class F,class G>bool RunHook(const MethodHook& hook,F&& action,G&& passthrough);
    void* object_get_class(ManagedObject* value)const{return Api().v1.il2cpp_object_get_class(value);}
    void* class_get_parent(void* value)const{return Api().v1.il2cpp_class_get_parent(static_cast<CabbirdIl2CppClassV1*>(value));}
    const void* class_get_type(void* value)const{return Api().v1.il2cpp_class_get_type(static_cast<CabbirdIl2CppClassV1*>(value));}
    bool class_is_valuetype(void* value)const{return value&&Api().il2cpp_class_is_valuetype(static_cast<CabbirdIl2CppClassV1*>(value));}
    bool class_is_enum(void* value)const{return value&&Api().il2cpp_class_is_enum(static_cast<CabbirdIl2CppClassV1*>(value));}
    int32_t class_value_size(void* value,uint32_t* align)const{return Api().il2cpp_class_value_size(static_cast<CabbirdIl2CppClassV1*>(value),align);}
    void* class_from_type(const void* value)const{return Api().il2cpp_class_from_type(static_cast<const CabbirdIl2CppTypeV1*>(value));}
    const char* class_get_name(void* value)const{return Api().il2cpp_class_get_name(static_cast<CabbirdIl2CppClassV1*>(value));}
    const char* class_get_namespace(void* value)const{return Api().il2cpp_class_get_namespace(static_cast<CabbirdIl2CppClassV1*>(value));}
    const void* class_get_methods(void* value,void** iterator)const{return Api().v1.il2cpp_class_get_methods(static_cast<CabbirdIl2CppClassV1*>(value),iterator);}
    const char* method_get_name(const void* value)const{return Api().v1.il2cpp_method_get_name(static_cast<const CabbirdMethodInfoV1*>(value));}
    uint32_t method_get_param_count(const void* value)const{return Api().v1.il2cpp_method_get_param_count(static_cast<const CabbirdMethodInfoV1*>(value));}
    const void* method_get_param(const void* value,uint32_t index)const{return Api().v1.il2cpp_method_get_param(static_cast<const CabbirdMethodInfoV1*>(value),index);}
    const void* method_get_return_type(const void* value)const{return Api().v1.il2cpp_method_get_return_type(static_cast<const CabbirdMethodInfoV1*>(value));}
    uint32_t method_get_flags(const void* value,uint32_t* flags)const{return Api().v1.il2cpp_method_get_flags(static_cast<const CabbirdMethodInfoV1*>(value),flags);}
    void* method_get_class(const void* value)const{return Api().il2cpp_method_get_class(static_cast<const CabbirdMethodInfoV1*>(value));}
    bool type_is_byref(const void* value)const{return Api().il2cpp_type_is_byref(static_cast<const CabbirdIl2CppTypeV1*>(value));}
    ManagedObject* type_get_object(const void* value)const{return Api().v1.il2cpp_type_get_object(static_cast<const CabbirdIl2CppTypeV1*>(value));}
    void* object_unbox(ManagedObject* value)const{return Api().v1.il2cpp_object_unbox(value);}
    ManagedObject* object_new(void* klass)const{return Api().il2cpp_object_new(static_cast<CabbirdIl2CppClassV1*>(klass));}
    const void* object_get_virtual_method(ManagedObject* object,const void* method)const{return Api().il2cpp_object_get_virtual_method(object,static_cast<const CabbirdMethodInfoV1*>(method));}
    ManagedObject* array_new(void* klass,std::size_t count)const{return Api().il2cpp_array_new(static_cast<CabbirdIl2CppClassV1*>(klass),count);}
    ManagedObject* string_new_len(const char* value,unsigned length)const{return Api().il2cpp_string_new_len(value,length);}
    const void* field_get_type(void* field)const{return Api().v1.il2cpp_field_get_type(static_cast<CabbirdFieldInfoV1*>(field));}
    std::size_t field_get_offset(void* field)const{return Api().il2cpp_field_get_offset(static_cast<CabbirdFieldInfoV1*>(field));}
    void field_get_value(ManagedObject* object,void* field,void* value)const{Api().v1.il2cpp_field_get_value(object,static_cast<CabbirdFieldInfoV1*>(field),value);}
    void field_set_value(ManagedObject* object,void* field,void* value)const{Api().il2cpp_field_set_value(object,static_cast<CabbirdFieldInfoV1*>(field),value);}
    void field_static_get_value(void* field,void* value)const{Api().v1.il2cpp_field_static_get_value(static_cast<CabbirdFieldInfoV1*>(field),value);}
    void* gchandle_new(ManagedObject* value,bool pin)const{return Api().v1.il2cpp_gchandle_new(value,pin);}
    ManagedObject* gchandle_get_target(void* value)const{return Api().v1.il2cpp_gchandle_get_target(value);}
    void gchandle_free(void* value)const{
        if(api_)Api().v1.il2cpp_gchandle_free(value);
        else if(runtime_&&value){const CabbirdIl2CppGCHandleV1 handles[]{value};static_cast<void>(runtime_->release_handles(runtime_->user,handles,1));}
    }
private:
    const CabbirdIl2CppApiV2* api_{};
    const CabbirdIl2CppServiceV2* runtime_{};
    const CabbirdUnityMethodHookServiceV1* hooks_{};
    std::map<std::string,int,std::less<>> compatibility_;
    std::map<const void*,std::string> evidence_;
};
class ManagedRoot final {
public:
    ManagedRoot(const Il2cpp& runtime,ManagedObject* value,bool pinned=false):runtime_(&runtime),handle_(value?runtime.gchandle_new(value,pinned):nullptr){}
    ~ManagedRoot(){Reset();}
    ManagedRoot(const ManagedRoot&)=delete;
    ManagedObject* Get()const{return handle_?runtime_->gchandle_get_target(handle_):nullptr;}
    void Reset(){if(handle_)runtime_->gchandle_free(handle_);handle_=nullptr;}
private:const Il2cpp* runtime_;void* handle_{};
};
class MethodHook final {
public:
    bool Install(const Il2cpp& runtime,const void* method,void* detour,void** original,std::string& error);
    bool Disable(std::string& error){return Remove(error);}
    bool Remove(std::string& error);
    bool Refresh(std::string& error);
    bool Installed()const noexcept{return info_.handle.id!=0;}
    bool Healthy()const noexcept{return healthy_;}
    bool MatchesMethod(const void* actual)const noexcept{return !(info_.flags&CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED)||(actual&&actual==method_);}
    std::string CoverageError()const{return healthy_?std::string{}:"Verified method dispatch coverage was lost";}
    static bool RefreshAll(const Il2cpp& runtime,std::string& error);
    CabbirdGenerationHandleV1 Handle()const{return info_.handle;}
private:
    const Il2cpp* runtime_{};const void* method_{};CabbirdUnityMethodHookInfoV1 info_{sizeof(info_)};bool healthy_{true};
};
template<class F,class G>bool Il2cpp::RunHook(const MethodHook& hook,F&& action,G&& passthrough){
    CabbirdGenerationHandleV1 lease{};
    if(!hooks_||!sdk::Succeeded(hooks_->begin_callback(hooks_->user,hook.Handle(),&lease)))return false;
    struct End{const CabbirdUnityMethodHookServiceV1* hooks;CabbirdGenerationHandleV1 lease;~End(){hooks->end_callback(hooks->user,lease);}}end{hooks_,lease};
    struct Invocation{Il2cpp* runtime;std::remove_reference_t<F>* action;bool executed{};} invocation{this,&action};
    const auto callback=[](void* raw,const CabbirdIl2CppApiV2* api)->CabbirdStatusV1{
        auto& call=*static_cast<Invocation*>(raw);
        try{Borrow borrow(*call.runtime,*api);call.executed=true;(*call.action)();return sdk::Ok();}
        catch(...){return {CABBIRD_STATUS_V1_FAILED,0,{}};}
    };
    hooks_->with_runtime(hooks_->user,lease,callback,&invocation);
    // Passthrough on another thread still belongs to this generation and keeps
    // both leases until the original returns. A denied new lease is handled by
    // the detour's immediate passthrough path outside this helper.
    if(!invocation.executed)passthrough();
    return true;
}
} // namespace cabbird::plugins::appearance
