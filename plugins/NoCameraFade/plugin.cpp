// Plugin origin: initcool.
// Source: https://github.com/CarolBcsi/Cabbird/tree/9352402
// Local camera fade thresholds, resolved from metadata without fixed game offsets.
// Each instance is rooted while its original values belong to this generation.
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <chrono>

namespace {
using namespace cabbird::plugins;
using cabbird::sdk::Ok;
using Object = CabbirdIl2CppObjectV1;
using Field = CabbirdFieldInfoV1;
using Runtime = cabbird::sdk::il2cpp::Context;
constexpr std::string_view kTargetType = "Gameplay.Utility.CinemachineExtensions.CameraColliderMain";
constexpr std::array<const char*, 9> kFields{{"void_distance", "hide_distance", "void_start_angle",
    "void_max_angle", "void_npc_distance", "void_npc_radius", "void_npc_angle",
    "void_start_angle_mount", "void_max_angle_mount"}};

struct Owned {
    CabbirdIl2CppGCHandleV1 root{};
    std::array<float, kFields.size()> original{};
    std::array<bool, kFields.size()> changed{};
};
struct PluginState {
    explicit PluginState(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    std::mutex settings_mutex;
    int desired{1};
    bool effective{true}; // Game only, never serialized.
    const CabbirdUiServiceV1* ui{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdWindowServiceV1* windows{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    CabbirdIl2CppClassV1* target{};
    const CabbirdMethodInfoV1* find{};
    const CabbirdMethodInfoV1* alive{};
    std::array<Field*, kFields.size()> fields{};
    std::vector<Owned> owned; // Game only; instances are held through GC handles.
    std::chrono::steady_clock::time_point next_scan{};
    bool bound{};
    std::atomic_bool runtime_reported{}, save_reported{};
};

void LogOnce(PluginState& c, std::atomic_bool& reported, std::string_view key, std::string_view english) noexcept {
    try {
        if (!reported.exchange(true) && c.core && c.core->log)
            c.core->log(c.core->user,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,StringView(c.text.Text(key,english)));
    } catch (...) {}
}
// Caller owns settings_mutex. Persistence contains desired state only.
void SaveSettings(PluginState& c) {
    if (!c.config.Queue(Json{{"enabled",c.desired}}))
        LogOnce(c,c.save_reported,"log.save","Camera fade settings could not be queued for saving.");
}

bool Bind(PluginState& c, const CabbirdIl2CppApiV2& api) {
    if (c.bound) return true;
    Runtime runtime(api.v1);
    auto* target=runtime.FindClassAnyImage("Gameplay.Utility.CinemachineExtensions","CameraColliderMain");
    auto* unity_object=runtime.FindClassAnyImage("UnityEngine","Object");
    if (!target || !unity_object) return false;
    std::array<Field*,kFields.size()> fields{};
    const auto instance_size=api.il2cpp_class_instance_size(target);
    for (std::size_t i{};i<fields.size();++i) {
        const CabbirdUnityFieldRequestV1 request{sizeof(request),sizeof(float),StringView(kTargetType),
            StringView(kFields[i]),StringView("System.Single")};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        auto* field=api.v1.il2cpp_class_get_field_from_name(target,kFields[i]);
        if (!Succeeded(c.metadata->resolve_instance_field(c.metadata->user,&request,&result)) || !field ||
            (api.v1.il2cpp_field_get_flags(field)&0x10U) ||
            runtime.TypeName(api.v1.il2cpp_field_get_type(field))!="System.Single" ||
            result.storage_size!=sizeof(float) || api.il2cpp_field_get_offset(field)!=result.offset ||
            instance_size<0 || result.offset>static_cast<std::uint32_t>(instance_size) ||
            sizeof(float)>static_cast<std::uint32_t>(instance_size)-result.offset) return false;
        fields[i]=field;
    }
    const CabbirdStringViewV1 parameters[]{StringView("System.Type"),StringView("UnityEngine.FindObjectsInactive"),
        StringView("UnityEngine.FindObjectsSortMode")};
    const CabbirdUnityMethodRequestV1 request{sizeof(request),CABBIRD_UNITY_METHOD_V1_STATIC,
        StringView("GameAssembly.dll"),StringView("UnityEngine.Object"),StringView("FindObjectsByType"),
        StringView("UnityEngine.Object[]"),parameters,std::size(parameters)};
    CabbirdUnityMethodResultV1 result{sizeof(result)};
    auto* find=runtime.FindMethodBySignature(unity_object,"FindObjectsByType",{"System.Type",
        "UnityEngine.FindObjectsInactive","UnityEngine.FindObjectsSortMode"});
    std::uint32_t implementation{};
    if (!Succeeded(c.metadata->resolve_method(c.metadata->user,&request,&result)) || !find ||
        runtime.TypeName(api.v1.il2cpp_method_get_return_type(find))!="UnityEngine.Object[]" ||
        !(api.v1.il2cpp_method_get_flags(find,&implementation)&0x10U)) return false;
    const CabbirdStringViewV1 alive_parameters[]{StringView("UnityEngine.Object")};
    const CabbirdUnityMethodRequestV1 alive_request{sizeof(alive_request),CABBIRD_UNITY_METHOD_V1_STATIC,
        StringView("GameAssembly.dll"),StringView("UnityEngine.Object"),StringView("op_Implicit"),
        StringView("System.Boolean"),alive_parameters,std::size(alive_parameters)};
    CabbirdUnityMethodResultV1 alive_result{sizeof(alive_result)};
    auto* alive=runtime.FindMethodBySignature(unity_object,"op_Implicit",{"UnityEngine.Object"});
    std::uint32_t alive_implementation{};
    if (!Succeeded(c.metadata->resolve_method(c.metadata->user,&alive_request,&alive_result)) || !alive ||
        runtime.TypeName(api.v1.il2cpp_method_get_return_type(alive))!="System.Boolean" ||
        !(api.v1.il2cpp_method_get_flags(alive,&alive_implementation)&0x10U)) return false;
    c.target=target;c.find=find;c.alive=alive;c.fields=fields;c.bound=true;
    return true;
}

bool IsAlive(const PluginState& c,const CabbirdIl2CppApiV2& api,Object* object) {
    if (!object || !c.alive || !api.v1.il2cpp_object_unbox) return false;
    Runtime runtime(api.v1);
    void* arguments[]{object};
    Object* boxed{};
    if (!runtime.Invoke(c.alive,nullptr,arguments,&boxed) || !boxed) return false;
    const auto* flag=static_cast<const std::uint8_t*>(api.v1.il2cpp_object_unbox(boxed));
    return flag!=nullptr && *flag!=0;
}

bool Discover(PluginState& c,const CabbirdIl2CppApiV2& api) {
    Runtime runtime(api.v1);
    auto* type=api.v1.il2cpp_class_get_type(c.target);
    auto* type_object=type?api.v1.il2cpp_type_get_object(type):nullptr;
    if (!type_object) return false;
    std::int32_t include_inactive=1,sort_mode=0;
    void* arguments[]{type_object,&include_inactive,&sort_mode};
    Object* array{};
    if (!runtime.Invoke(c.find,nullptr,arguments,&array) || !array) return false;
    const auto count=api.v1.il2cpp_array_length(array);
    if(count>std::numeric_limits<std::uint32_t>::max())return false;
    for (std::uint32_t index{};index<count;++index) {
        Object* object{};
        if (!runtime.ArrayReferenceAt(array,index,&object)) return false;
        if (!object || !IsAlive(c,api,object)) continue;
        if (api.v1.il2cpp_object_get_class(object)!=c.target) return false;
        if (std::any_of(c.owned.begin(),c.owned.end(),[&](const Owned& value) {
            return api.v1.il2cpp_gchandle_get_target(value.root)==object;
        })) continue;
        Owned value{};
        for (std::size_t i{};i<c.fields.size();++i) {
            api.v1.il2cpp_field_get_value(object,c.fields[i],&value.original[i]);
            if (!std::isfinite(value.original[i])) return false;
        }
        // Allocate bookkeeping before creating the root.
        c.owned.push_back(value);
        c.owned.back().root=api.v1.il2cpp_gchandle_new(object,false);
        if (!c.owned.back().root) {c.owned.pop_back();return false;}
    }
    return true;
}

bool ApplyOwned(PluginState& c,const CabbirdIl2CppApiV2& api,bool& stale) {
    stale=false;
    for (std::size_t index{};index<c.owned.size();) {
        auto& value=c.owned[index];
        auto* object=api.v1.il2cpp_gchandle_get_target(value.root);
        if (!object || api.v1.il2cpp_object_get_class(object)!=c.target) return false;
        if (!IsAlive(c,api,object)) {
            api.v1.il2cpp_gchandle_free(value.root);
            c.owned[index]=c.owned.back();
            c.owned.pop_back();
            stale=true;
            continue;
        }
        for (std::size_t i{};i<c.fields.size();++i) {
            float current{};api.v1.il2cpp_field_get_value(object,c.fields[i],&current);
            if (!std::isfinite(current)) return false;
            // A game-side change becomes the new original before reapplying.
            if (current!=0.f) {
                value.original[i]=current;
                value.changed[i]=true;
                float zero{};api.il2cpp_field_set_value(object,c.fields[i],&zero);
            }
        }
        ++index;
    }
    return true;
}

bool RestoreOwned(PluginState& c,const CabbirdIl2CppApiV2& api) {
    while (!c.owned.empty()) {
        auto& value=c.owned.back();
        auto* object=api.v1.il2cpp_gchandle_get_target(value.root);
        if (!object || api.v1.il2cpp_object_get_class(object)!=c.target) return false;
        if (IsAlive(c,api,object)) {
            for (std::size_t i{};i<c.fields.size();++i) if (value.changed[i]) {
                float current{};api.v1.il2cpp_field_get_value(object,c.fields[i],&current);
                if (current==0.f) api.il2cpp_field_set_value(object,c.fields[i],&value.original[i]);
                value.changed[i]=false; // Preserve another owner's newer value.
            }
        }
        api.v1.il2cpp_gchandle_free(value.root);
        c.owned.pop_back();
    }
    return true;
}

CabbirdStatusV1 CABBIRD_CALL Work(void* raw,const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c=*static_cast<PluginState*>(raw);
        if (!api || api->struct_size<sizeof(*api) || api->api_version!=2 ||
            api->v1.struct_size<sizeof(api->v1) || api->v1.api_version!=1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!c.effective) return RestoreOwned(c,*api)?Ok():Status(CABBIRD_STATUS_V1_FAILED);
        if (!Bind(c,*api)) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto now=std::chrono::steady_clock::now();
        if (now>=c.next_scan) {
            if (!Discover(c,*api)) {
                c.next_scan=now+std::chrono::milliseconds(500);
                return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            }
            c.next_scan=now+std::chrono::milliseconds(c.owned.empty()?500:3000);
        }
        bool stale{};
        if (!ApplyOwned(c,*api,stale)) {
            c.next_scan={};
            return Status(CABBIRD_STATUS_V1_FAILED);
        }
        if (stale) {
            c.next_scan={};
            if (Discover(c,*api)) {
                c.next_scan=now+std::chrono::milliseconds(c.owned.empty()?500:3000);
                stale=false;
                if (!ApplyOwned(c,*api,stale)) {
                    c.next_scan={};
                    return Status(CABBIRD_STATUS_V1_FAILED);
                }
                if (stale) c.next_scan={};
            }
        }
        return Ok();
    } catch (...) {return Status(CABBIRD_STATUS_V1_FAILED);}
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c=*static_cast<PluginState*>(raw);
        const bool holds=c.hotkeys.ReleaseHolds();
        c.effective=false;
        const auto status=c.owned.empty()?Ok():c.il2cpp->with_runtime_v2(c.il2cpp->user,Work,&c);
        return !holds?Status(CABBIRD_STATUS_V1_FAILED):status;
    } catch (...) {return Status(CABBIRD_STATUS_V1_FAILED);}
}
void CABBIRD_CALL Update(void* raw,double) noexcept {
    auto& c=*static_cast<PluginState*>(raw);
    try {
        {std::scoped_lock lock(c.settings_mutex);c.effective=c.desired!=0;}
        static_cast<void>(c.hotkeys.Update());
        if (!c.effective && c.owned.empty()) return;
        const auto status=c.il2cpp->with_runtime_v2(c.il2cpp->user,Work,&c);
        if (!Succeeded(status)) LogOnce(c,c.runtime_reported,"log.runtime","Camera fade thresholds could not be applied or restored.");
    } catch (...) {LogOnce(c,c.runtime_reported,"log.runtime","Camera fade thresholds could not be applied or restored.");}
}
void CABBIRD_CALL Draw(void* raw,const CabbirdUiServiceV1*) noexcept {
    auto& c=*static_cast<PluginState*>(raw);
    try {
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user,c.window,0,&visible))) {c.hotkeys.CancelCapture();return;}
        struct End {PluginState& c;~End(){static_cast<void>(c.windows->end(c.windows->user,c.window));}} end{c};
        if (!visible) {c.hotkeys.CancelCapture();return;}
        std::scoped_lock lock(c.settings_mutex);
        if (c.ui->checkbox(c.ui->user,StringView(c.text.Text("toggle.enabled","Keep the character visible on camera switch")),&c.desired)) SaveSettings(c);
        c.hotkeys.Draw(c.ui);
    } catch (...) {c.hotkeys.CancelCapture();}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host,void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output=nullptr;
    try {
        auto c=std::make_unique<PluginState>(host);
        c->core=Query<CabbirdCoreServiceV1>(host,CABBIRD_CORE_SERVICE_V1_ID);
        c->ui=Query<CabbirdUiServiceV1>(host,CABBIRD_UI_SERVICE_V1_ID);
        c->windows=Query<CabbirdWindowServiceV1>(host,CABBIRD_WINDOW_SERVICE_V1_ID);
        c->metadata=Query<CabbirdUnityMetadataServiceV1>(host,CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->lifecycle=Query<CabbirdGameLifecycleServiceV1>(host,CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        const auto il2cpp=cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID,2);
        c->il2cpp=il2cpp && il2cpp->struct_size>=sizeof(*il2cpp.get())?il2cpp.get():nullptr;
        if (!c->core || !c->core->log || !c->ui || !c->ui->checkbox ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->begin || !c->windows->end ||
            !c->metadata || !c->metadata->resolve_method || !c->metadata->resolve_instance_field ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto status=c->config.Bind(host,"camera-fade-settings",ObjectSchema({{"enabled",ToggleSchema()}}));
        if (!Succeeded(status)) return status;
        try {if (const auto saved=c->config.Read()) {const int value=saved->at("enabled").get<int>();if(Toggle(value))c->desired=value;}} catch (...) {}
        status=c->hotkeys.Bind(host,c->text,{{"enabled","toggle.enabled","Keep the character visible on camera switch",
            [owner=c.get()]{std::scoped_lock lock(owner->settings_mutex);return owner->desired!=0;},
            [owner=c.get()](bool value,bool transient){
                owner->effective=value;
                if(!transient){std::scoped_lock lock(owner->settings_mutex);owner->desired=value;SaveSettings(*owner);}
            },{}, {}}});
        if (!Succeeded(status)) return status;
        status=c->lifecycle->register_stop_cleanup(c->lifecycle->user,Cleanup,c.get(),&c->cleanup);
        if (!Succeeded(status)) return status;
        *output=c.release();return Ok();
    } catch (...) {return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c=*static_cast<PluginState*>(raw);
        const auto title=c.text.Text("window.title","No Camera Fade");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id=StringView("no-camera-fade");spec.title=StringView(title);
        spec.initial_width=420;spec.initial_height=150;spec.minimum_width=240;spec.minimum_height=90;
        spec.maximum_width=8192;spec.maximum_height=8192;
        return c.windows->register_window(c.windows->user,&spec,&c.window);
    } catch (...) {return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw,std::uint32_t) noexcept {
    try {
        auto& c=*static_cast<PluginState*>(raw);
        const bool hotkeys=c.hotkeys.Stop();
        const bool settings=c.config.Stop();
        if (!c.owned.empty()) return Status(CABBIRD_STATUS_V1_FAILED);
        if(c.window.id) {
            const auto status=c.windows->release_window(c.windows->user,c.window);
            if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;
            c.window={};
        }
        if(c.cleanup.id) {
            const auto status=c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);
            if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;
            c.cleanup={};
        }
        return hotkeys&&settings?Ok():Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {return Status(CABBIRD_STATUS_V1_FAILED);}
}
void CABBIRD_CALL Unload(void* raw) noexcept {try{delete static_cast<PluginState*>(raw);}catch(...){}}
}

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if(!descriptor||descriptor->struct_size<sizeof(*descriptor)||descriptor->api_major!=CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor={sizeof(*descriptor),CABBIRD_PLUGIN_API_V1_MAJOR,CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("initcool.no-camera-fade"),StringView("No Camera Fade"),StringView("initcool"),StringView("1.1.0"),
        Load,Start,Stop,Unload,Update,Draw};
    return Ok();
}
