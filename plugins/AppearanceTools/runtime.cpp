#include "runtime.hpp"
#include <cstring>
#include <mutex>

namespace cabbird::plugins::appearance {
namespace {std::vector<MethodHook*> g_hooks;std::uint64_t g_next_label{};}
void* Il2cpp::FindClass(std::string_view ns,std::string_view name)const{
    std::size_t count{};const auto& a=Api().v1;
    const auto** assemblies=a.il2cpp_domain_get_assemblies(a.il2cpp_domain_get(),&count);
    void* found{};
    for(std::size_t i=0;assemblies&&i<count;++i){const auto* image=a.il2cpp_assembly_get_image(assemblies[i]);
        auto* klass=image?a.il2cpp_class_from_name(image,std::string(ns).c_str(),std::string(name).c_str()):nullptr;
        if(klass){if(found&&found!=klass)return nullptr;found=klass;}}
    return found;
}
void* Il2cpp::FindClassUnique(std::string_view name)const{
    std::size_t count{};const auto& a=Api().v1;const auto** assemblies=a.il2cpp_domain_get_assemblies(a.il2cpp_domain_get(),&count);
    void* found{};
    for(std::size_t i=0;assemblies&&i<count;++i){const auto* image=a.il2cpp_assembly_get_image(assemblies[i]);if(!image)continue;
        const auto classes=Api().il2cpp_image_get_class_count(image);
        for(std::size_t j=0;j<classes;++j){auto* klass=Api().il2cpp_image_get_class(image,j);
            if(klass&&name==Api().il2cpp_class_get_name(klass)){if(found&&found!=klass)return nullptr;found=klass;}}}
    return found;
}
bool Il2cpp::TypeMatches(const void* type,std::string_view expected)const{
    if(!type)return false;
    if(expected=="@any")return true;
    const bool byref=type_is_byref(type);
    if(byref&&!expected.ends_with("&"))return false;
    const auto name=TypeName(type);
    if(expected==name)return true;
    auto* klass=class_from_type(type);if(!klass)return false;
    if(expected=="@ref")return !byref&&!class_is_valuetype(klass)&&!name.empty()&&!name.ends_with("*");
    if(expected=="@value")return !byref&&class_is_valuetype(klass);
    if(expected=="@enum32"){std::uint32_t alignment{};return !byref&&class_is_enum(klass)&&class_value_size(klass,&alignment)==4;}
    return false;
}
const void* Il2cpp::FindMethod(void* klass,std::string_view name,std::span<const std::string_view> params,std::string_view result,bool is_static)const{
    for(auto* current=klass;current;current=class_get_parent(current)){
        const void* found{};void* iterator{};
        while(const auto* method=class_get_methods(current,&iterator)){
            std::uint32_t flags{};
            if(name!=method_get_name(method)||params.size()!=method_get_param_count(method)||
                bool(method_get_flags(method,&flags)&0x10)!=is_static||!TypeMatches(method_get_return_type(method),result))continue;
            bool match=true;for(std::size_t i=0;i<params.size();++i)if(!TypeMatches(method_get_param(method,static_cast<std::uint32_t>(i)),params[i]))match=false;
            if(match){if(found)return nullptr;found=method;}}
        if(found)return found;
    }return nullptr;
}
void* Il2cpp::FindField(void* klass,std::string_view name,std::string_view expected,bool is_static)const{
    const auto& a=Api();
    auto* field=sdk::il2cpp::Context(a.v1).FindField(static_cast<CabbirdIl2CppClassV1*>(klass),std::string(name).c_str());
    if(!field||bool(a.v1.il2cpp_field_get_flags(field)&0x10)!=is_static||!TypeMatches(a.v1.il2cpp_field_get_type(field),expected))return nullptr;
    if(!is_static){
        auto* field_class=a.il2cpp_class_from_type(a.v1.il2cpp_field_get_type(field));if(!field_class)return nullptr;
        std::uint32_t alignment{};const auto bytes=a.il2cpp_class_is_valuetype(field_class)?a.il2cpp_class_value_size(field_class,&alignment):sizeof(void*);
        const auto offset=a.il2cpp_field_get_offset(field);const auto size=a.il2cpp_class_instance_size(static_cast<CabbirdIl2CppClassV1*>(klass));
        if(bytes<=0||size<=0||offset>static_cast<std::size_t>(size)||static_cast<std::size_t>(bytes)>static_cast<std::size_t>(size)-offset)return nullptr;
    }
    return field;
}
ManagedObject* Il2cpp::Invoke(const void* method,void* object,void** args,std::string& error)const{
    error.clear();ManagedObject* result{};ManagedObject* exception{};
    if(!sdk::il2cpp::Context(Api().v1).Invoke(static_cast<const CabbirdMethodInfoV1*>(method),static_cast<ManagedObject*>(object),args,&result,&exception)) {
        error=exception?"Managed appearance invocation failed":"Appearance method invocation failed";
        if(method)error+=": "+TypeName(class_get_type(method_get_class(method)))+"."+method_get_name(method);
        if(exception)error+=" ("+TypeName(class_get_type(object_get_class(exception)))+")";
    }
    return result;
}
ManagedObject* Il2cpp::ArrayElement(ManagedObject* array,std::size_t index,std::string& error)const{
    if(!array||index>=ArrayLength(array)||index>INT32_MAX){error="Appearance array index is outside its bounds";return nullptr;}
    const std::array<std::string_view,1> shape{"System.Int32"};
    const auto* method=FindMethod(object_get_class(array),"GetValue",shape,"System.Object",false);
    auto i=static_cast<std::int32_t>(index);void* args[]{&i};return Invoke(method,array,args,error);
}
bool MethodHook::Install(const Il2cpp& runtime,const void* method,void* detour,void** original,std::string& error){
    if(Installed()||!method||!original){error="Appearance method hook arguments are invalid";return false;}
    const auto* hooks=runtime.Hooks();if(!hooks){error="Method hook service is unavailable";return false;}
    const auto type=runtime.TypeName(runtime.class_get_type(runtime.method_get_class(method)));
    const auto name=std::string(runtime.method_get_name(method));const auto result=runtime.TypeName(runtime.method_get_return_type(method));
    std::vector<std::string> parameters;for(std::uint32_t i=0;i<runtime.method_get_param_count(method);++i)parameters.push_back(runtime.TypeName(runtime.method_get_param(method,i)));
    std::vector<CabbirdStringViewV1> views;for(const auto& parameter:parameters)views.push_back(sdk::StringView(parameter));
    std::uint32_t implementation{};const bool is_static=(runtime.method_get_flags(method,&implementation)&0x10)!=0;
    CabbirdUnityMethodHookRequestV1 request{};request.struct_size=sizeof(request);request.detour=detour;request.passthrough=reinterpret_cast<std::uintptr_t*>(original);
    request.method={sizeof(request.method),static_cast<std::uint32_t>(is_static?CABBIRD_UNITY_METHOD_V1_STATIC:CABBIRD_UNITY_METHOD_V1_INSTANCE),sdk::StringView("GameAssembly.dll"),sdk::StringView(type),sdk::StringView(name),sdk::StringView(result),views.data(),views.size()};
    const auto label="appearance-"+std::to_string(++g_next_label);request.label=sdk::StringView(label);request.abi_evidence=sdk::StringView(runtime.Evidence(method));
    runtime_=&runtime;method_=method;info_={sizeof(info_)};
    // Allocate registry bookkeeping before create can enable a callback source.
    g_hooks.push_back(this);
    const auto status=hooks->create(hooks->user,&request,&info_);
    if(!info_.handle.id)g_hooks.erase(std::remove(g_hooks.begin(),g_hooks.end(),this),g_hooks.end());
    healthy_=sdk::Succeeded(status);
    if(!healthy_){error=status.message.data?std::string(status.message.data,status.message.size):"Appearance method hook failed";return false;}
    return true;
}
bool MethodHook::Remove(std::string& error){
    if(!Installed())return true;
    const auto* hooks=runtime_->Hooks();const auto status=hooks->release(hooks->user,info_.handle);
    if(!sdk::Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND){error="Appearance method hook did not drain";return false;}
    g_hooks.erase(std::remove(g_hooks.begin(),g_hooks.end(),this),g_hooks.end());info_={sizeof(info_)};method_=nullptr;runtime_=nullptr;healthy_=true;return true;
}
bool MethodHook::Refresh(std::string& error){
    if(!Installed())return true;const auto* hooks=runtime_->Hooks();const auto status=hooks->refresh(hooks->user,info_.handle);
    healthy_=sdk::Succeeded(status);if(!healthy_)error="Appearance method dispatch ownership changed";return healthy_;
}
bool MethodHook::RefreshAll(const Il2cpp&,std::string& error){for(auto* hook:g_hooks)if(!hook->Refresh(error))return false;return true;}
} // namespace cabbird::plugins::appearance
