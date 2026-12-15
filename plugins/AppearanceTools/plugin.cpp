// Imported managed appearance behavior: CabbirdAP/Kibo and CarolBcsi/Kibo,
// AGPL-3.0-only. Game state is owned by Game; Render only edits native intents.
#include "runtime.hpp"
#include "world.hpp"
#include "appearance_settings.hpp"
#include "world_dorm.hpp"
#include "world_wardrobe.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace {
using namespace cabbird::sdk;
namespace appearance=cabbird::plugins::appearance;
using Json=nlohmann::json;
using namespace appearance::settings;
enum class Action{None,RestoreWardrobe,Refresh,Clear,Save,Load};
struct Context {
    explicit Context(const CabbirdHostApiV1* host):text(host){}
    Localizer text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdStorageServiceV1* storage{};
    ConfigSaveQueue save;
    cabbird::plugins::FeatureHotkeys hotkeys;
    CabbirdGenerationHandleV1 window{},cleanup{};
    std::mutex mutex;
    Settings settings,saved;
    std::array<std::uint32_t,kKeys.size()> effective=Settings{}.values;
    std::array<std::string,kKeys.size()> errors,feature_diagnostics;
    std::string action_error,last_diagnostic,pending_export,pending_import,record_path,runtime_error;
    std::array<char,128> record_file_input{};
    std::atomic<Action> action{Action::None};
    std::atomic_bool running{},busy{};
    appearance::Il2cpp runtime;
    std::array<std::uint32_t,kKeys.size()> applied=Settings{}.values;
    bool initialized{},selections_loaded{};
    std::uint64_t next_tick{};
};
CabbirdStatusV1 Failure(std::uint32_t code=CABBIRD_STATUS_V1_UNAVAILABLE){return {code,0,{}};}
void Log(Context& c,std::string_view error)noexcept{try{if(c.core&&c.core->log&&!error.empty())c.core->log(c.core->user,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,StringView("AppearanceTools: "+std::string(error)));}catch(...){}}
void Diagnostic(Context& c,std::string_view error)noexcept{try{if(!error.empty()&&error!=c.last_diagnostic){c.last_diagnostic=error;Log(c,error);}}catch(...){}}
void RecordError(Context& c)noexcept{try{std::scoped_lock lock(c.mutex);c.action_error=c.text.Text("error.record-file","Cannot read or write the record file");}catch(...){}}
void PersistLocked(Context& c){if(c.settings!=c.saved&&c.save.Queue(Encode(c.settings).dump()))c.saved=c.settings;}
void CABBIRD_CALL RecordIo(void* raw,CabbirdGenerationHandleV1)noexcept{
    auto& c=*static_cast<Context*>(raw);
    try{
        std::string file,output;{std::scoped_lock lock(c.mutex);file=c.record_path;output=std::move(c.pending_export);}
        CabbirdStatusV1 status{};
        if(!output.empty())status=c.storage->write_atomic(c.storage->user,StringView(file),{reinterpret_cast<const std::uint8_t*>(output.data()),output.size()});
        else{
            std::size_t size{};status=c.storage->read(c.storage->user,StringView(file),{nullptr,0},&size);
            if(Succeeded(status)&&size>0&&size<=1024*1024){
                std::string input(size,'\0');status=c.storage->read(c.storage->user,StringView(file),{reinterpret_cast<std::uint8_t*>(input.data()),input.size()},&size);
                if(Succeeded(status)&&size<=input.size()){input.resize(size);std::scoped_lock lock(c.mutex);c.pending_import=std::move(input);}
            }else if(Succeeded(status))status=Failure(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
        }
        if(!Succeeded(status)){if(status.message.data)Log(c,{status.message.data,status.message.size});RecordError(c);}
    }catch(...){Log(c,"Appearance record file operation failed");RecordError(c);}
    c.busy.store(false);
}
void ScheduleRecords(Context& c){
    {std::scoped_lock lock(c.mutex);c.record_path=c.settings.file;}
    CabbirdGenerationHandleV1 task{};c.busy.store(true);
    if(!Succeeded(c.scheduler->schedule(c.scheduler->user,0,RecordIo,&c,&task))){c.busy.store(false);std::scoped_lock lock(c.mutex);c.action_error=c.text.Text("error.record-file","Cannot read or write the record file");}
}
CabbirdStatusV1 CABBIRD_CALL GameTick(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
    auto& c=*static_cast<Context*>(raw);
    try{
        if(!api)return Failure();appearance::Il2cpp::Borrow borrow(c.runtime,*api);
        std::string detail;
        if(!c.initialized){
            if(!appearance::world::Initialize(c.runtime,detail)){
                Diagnostic(c,detail);
                const auto defaults=Settings{}.values;
                std::scoped_lock lock(c.mutex);
                for(std::size_t i=0;i<kKeys.size();++i)
                    if(c.settings.values[i]!=defaults[i])c.errors[i]=c.text.Text("error.feature","This setting is unavailable in the current game state");
                if(c.action.exchange(Action::None)!=Action::None)c.action_error=c.text.Text("error.operation","This operation is unavailable in the current game state");
                return Failure();
            }
            c.initialized=true;
        }
        Settings desired;std::string imported;
        {std::scoped_lock lock(c.mutex);desired=c.settings;desired.values=c.effective;imported=std::move(c.pending_import);}
        if(!c.selections_loaded){
            if(!appearance::world::LoadSelections(desired.records,detail)){Diagnostic(c,detail);return Failure();}
            c.selections_loaded=true;
        }
        if(!appearance::MethodHook::RefreshAll(c.runtime,detail)){
            Diagnostic(c,detail);std::scoped_lock lock(c.mutex);c.runtime_error=c.text.Text("error.hook-coverage","Reload this plugin to restore its method hooks");return Failure();
        }
        {std::scoped_lock lock(c.mutex);c.runtime_error.clear();}
        if(!imported.empty()){
            if(!appearance::world::ImportSkinRecords(imported,detail)){Diagnostic(c,detail);std::scoped_lock lock(c.mutex);c.action_error=c.text.Text("error.record-data","The record file is invalid or incompatible");}
            else{
                const auto document=Json::parse(imported);const auto& flags=document.at("unlocks");
                std::scoped_lock lock(c.mutex);
                c.settings.values[0]=flags.at("playerDress").get<bool>();c.settings.values[1]=flags.at("heroSkins").get<bool>();c.settings.values[2]=flags.at("petSkins").get<bool>();c.settings.values[3]=flags.at("dormSkins").get<bool>();
                c.next_tick=0;c.action_error.clear();
            }
        }
        // Configure trial attributes before enabling local records.
        constexpr std::array<std::size_t,11> order{5,6,7,8,9,10,0,1,2,3,4};
        for(const auto i:order){
            if(c.applied[i]==desired.values[i])continue;
            if(appearance::world::Set(kKeys[i],desired.values[i],detail)){
                c.applied[i]=desired.values[i];std::scoped_lock lock(c.mutex);c.errors[i].clear();
            }else{
                Diagnostic(c,detail);std::scoped_lock lock(c.mutex);
                c.errors[i]=c.text.Text("error.feature","This setting is unavailable in the current game state");
                // Keep the requested value so the next Game tick retries after readiness or cleanup recovers.
            }
        }
        const auto action=c.action.exchange(Action::None);
        if(action!=Action::None){std::scoped_lock lock(c.mutex);c.action_error.clear();}
        bool succeeded=true;
        if(action==Action::RestoreWardrobe)succeeded=appearance::world::Action("restoreWardrobe",detail);
        else if(action==Action::Refresh)succeeded=appearance::world::Action("refreshHeroes",detail);
        else if(action==Action::Clear)succeeded=appearance::world::Action("clearLocalSkins",detail);
        else if(action==Action::Save){
            std::string output;succeeded=appearance::world::ExportSkinRecords(output,detail);
            if(succeeded){{std::scoped_lock lock(c.mutex);c.pending_export=std::move(output);}ScheduleRecords(c);}
        }else if(action==Action::Load)ScheduleRecords(c);
        if(action!=Action::None&&!succeeded){
            Diagnostic(c,detail);
            std::scoped_lock lock(c.mutex);c.action_error=c.text.Text("error.operation","This operation is unavailable in the current game state");
        }
        appearance::world::Tick();
        for(std::size_t i=0;i<kKeys.size();++i)if(c.applied[i]&&!IsTrialSetting(i)){
            const auto reason=appearance::world::Reason(kKeys[i]);
            if(reason!=c.feature_diagnostics[i]){c.feature_diagnostics[i]=reason;Log(c,reason);}
            if(c.applied[i]==desired.values[i]){std::scoped_lock lock(c.mutex);c.errors[i]=reason.empty()?std::string{}:c.text.Text("error.feature","This setting is unavailable in the current game state");}
        }
        const auto records=appearance::world::SaveSelections();
        {std::scoped_lock lock(c.mutex);c.settings.records=records;PersistLocked(c);}
        return Ok();
    }catch(const std::exception& e){Diagnostic(c,e.what());return Failure(CABBIRD_STATUS_V1_FAILED);}
    catch(...){Diagnostic(c,"Appearance Game callback failed");return Failure(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL CleanupGame(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
    auto& c=*static_cast<Context*>(raw);
    try{
        appearance::Il2cpp::Borrow borrow(c.runtime,*api);
        const auto records=c.initialized?appearance::world::SaveSelections():std::string{};
        {std::scoped_lock lock(c.mutex);if(c.selections_loaded)c.settings.records=records;PersistLocked(c);}
        std::string error;if(!appearance::world::Stop(error)){Log(c,error);return Failure(CABBIRD_STATUS_V1_FAILED);}
        c.initialized=false;return Ok();
    }catch(...){return Failure(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw)noexcept{
    auto& c=*static_cast<Context*>(raw);c.running.store(false);c.action.store(Action::None);
    if(!c.hotkeys.ReleaseHolds())return Failure(CABBIRD_STATUS_V1_FAILED);
    return c.il2cpp->with_runtime_v2(c.il2cpp->user,CleanupGame,&c);
}
void CABBIRD_CALL Update(void* raw,double)noexcept{
    auto& c=*static_cast<Context*>(raw);if(!c.running.load())return;
    try {
        {std::scoped_lock lock(c.mutex);c.effective=c.settings.values;}
        // Input runs every Game callback, including when all feature toggles are off.
        static_cast<void>(c.hotkeys.Update());
        const auto now=GetTickCount64();if(now<c.next_tick)return;c.next_tick=now+150;
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,GameTick,&c));
    }catch(...){Log(c,"Appearance update callback failed");}
}

void CABBIRD_CALL Draw(void* raw,const CabbirdUiServiceV1*)noexcept{
    auto& c=*static_cast<Context*>(raw);
    try{
        CabbirdWindowStateV1 state{sizeof(state)};
        if(!c.window.id||!Succeeded(c.windows->state(c.windows->user,c.window,&state))||!state.open){c.hotkeys.CancelCapture();return;}
        int visible{};if(!Succeeded(c.windows->begin(c.windows->user,c.window,0,&visible))){c.hotkeys.CancelCapture();return;}
        struct End{Context& c;~End(){c.windows->end(c.windows->user,c.window);}}end{c};if(!visible){c.hotkeys.CancelCapture();return;}
        c.hotkeys.DrawTabbed(c.ui, c.text.Text("tab.features", "Features"), [&] {
            std::scoped_lock lock(c.mutex);
            if(!c.runtime_error.empty())c.ui->text(c.ui->user,StringView(c.runtime_error));
            for(std::size_t i=0;i<kKeys.size();++i){
                const auto label=c.text.Text(kLabelKeys[i],kLabels[i]);
                if(IsTrialSetting(i)){if(c.ui->input_uint32(c.ui->user,StringView(label),&c.settings.values[i],1,5))c.errors[i].clear();c.settings.values[i]=std::clamp(c.settings.values[i],kMinimum[i],kMaximum[i]);}
                else{int value=c.settings.values[i]!=0;if(c.ui->checkbox(c.ui->user,StringView(label),&value))c.errors[i].clear();c.settings.values[i]=value;}
                if(!c.errors[i].empty())c.ui->text(c.ui->user,StringView(c.errors[i]));
            }
            c.ui->separator(c.ui->user);
            for(const auto& row:appearance::world_dorm::ReadOptions()){
                c.ui->text(c.ui->user,StringView(row.label.empty()?std::to_string(row.hero):row.label));
                for(const auto& option:row.options){
                    const auto name=option.item==0?c.text.Text("dorm.default","Default"):option.item==UINT32_MAX?c.text.Text("dorm.normal","Normal outfit"):option.label;
                    const auto label=name+"##dorm-"+std::to_string(row.hero)+'-'+std::to_string(option.item);
                    const int clicked=c.ui->button_selected
                        ?c.ui->button_selected(c.ui->user,StringView(label),0,0,row.selected==option.item,1)
                        :c.ui->button(c.ui->user,StringView(label),0,0);
                    if(clicked)appearance::world_dorm::Select(row.hero,option.item);
                }
            }
            const auto button=[&](std::string_view key,std::string_view fallback,Action action){if(c.ui->button_enabled(c.ui->user,StringView(c.text.Text(key,fallback)),0,0,!c.busy.load()&&((action!=Action::Save&&action!=Action::Load)||c.record_file_input[0])))c.action.store(action);};
            button("restore","Restore wardrobe",Action::RestoreWardrobe);button("refresh","Refresh characters",Action::Refresh);button("clear","Clear local records",Action::Clear);
            if(c.ui->input_text(c.ui->user,StringView(c.text.Text("record-file","Record file")),c.record_file_input.data(),c.record_file_input.size(),0)&&c.record_file_input[0])c.settings.file=c.record_file_input.data();
            button("save","Export records",Action::Save);button("load","Import records",Action::Load);
            if(!c.action_error.empty())c.ui->text(c.ui->user,StringView(c.action_error));
            PersistLocked(c);
        });
    }catch(...){try{c.hotkeys.CancelCapture();}catch(...){}Log(c,"Appearance Render callback failed");}
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host,void** output)noexcept{
    if(!host||!output)return Failure(CABBIRD_STATUS_V1_INVALID_ARGUMENT);*output=nullptr;
    try{
        auto c=std::make_unique<Context>(host);const Host services(host);
        c->core=services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();c->ui=services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();c->windows=services.Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->il2cpp=services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID,2).get();c->hooks=services.Query<CabbirdUnityMethodHookServiceV1>(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID).get();
        c->lifecycle=services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();c->config=services.Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        c->scheduler=services.Query<CabbirdSchedulerServiceV1>(CABBIRD_SCHEDULER_SERVICE_V1_ID).get();c->storage=services.Query<CabbirdStorageServiceV1>(CABBIRD_STORAGE_SERVICE_V1_ID).get();
        if(!c->core||!c->ui||c->ui->struct_size<sizeof(*c->ui)||!c->ui->checkbox||!c->ui->button_enabled||!c->ui->input_uint32||!c->ui->input_text||!c->ui->separator||!c->ui->text||!c->ui->button||
           !c->windows||c->windows->struct_size<sizeof(*c->windows)||!c->windows->register_window||!c->windows->state||!c->windows->begin||!c->windows->end||!c->windows->release_window||
           !c->il2cpp||c->il2cpp->struct_size<sizeof(*c->il2cpp)||!c->il2cpp->with_runtime_v2||!c->il2cpp->release_handles||
           !c->hooks||c->hooks->struct_size<sizeof(*c->hooks)||!c->hooks->create||!c->hooks->release||!c->hooks->refresh||!c->hooks->begin_callback||!c->hooks->end_callback||!c->hooks->with_runtime||
           !c->lifecycle||c->lifecycle->struct_size<sizeof(*c->lifecycle)||!c->lifecycle->register_stop_cleanup||!c->lifecycle->unregister_stop_cleanup||
           !c->config||c->config->struct_size<sizeof(*c->config)||!c->config->register_schema||!c->config->read||!c->config->write_atomic||
           !c->scheduler||c->scheduler->struct_size<sizeof(*c->scheduler)||!c->scheduler->schedule||!c->storage||c->storage->struct_size<sizeof(*c->storage)||!c->storage->read||!c->storage->write_atomic)return Failure();
        const auto profile=LoadProfile(services,"compatibility.profile.json",{"ap","GameAssembly.dll","il2cpp","appearance-dorm-v1"});
        if(!profile){Log(*c,profile.error());return Failure();}
        std::map<std::string,int,std::less<>> compatibility;
        for(const auto* key:{"dormSceneAck","dormExcludeCommand1","dormExcludeCommand2","dormDefaultLoading"})compatibility.emplace(key,profile.value().Value(key,65536,1));
        c->runtime.Configure(c->il2cpp,c->hooks,std::move(compatibility));
        const auto schema=Schema().dump();CabbirdGenerationHandleV1 registration{};
        auto status=c->config->register_schema(c->config->user,StringView(kConfigId),kConfigVersion,{reinterpret_cast<const std::uint8_t*>(schema.data()),schema.size()},&registration);if(!Succeeded(status))return status;
        c->save.Bind(host,c->config,kConfigId,kConfigVersion);
        std::uint32_t version{};std::size_t size{};status=c->config->read(c->config->user,StringView(kConfigId),&version,{nullptr,0},&size);
        if(status.code!=CABBIRD_STATUS_V1_NOT_FOUND){
            if(!Succeeded(status)||version<1||version>kConfigVersion||!size||size>1024*1024)return Failure();
            std::string source(size,'\0');status=c->config->read(c->config->user,StringView(kConfigId),&version,{reinterpret_cast<std::uint8_t*>(source.data()),source.size()},&size);
            if(!Succeeded(status)||version<1||version>kConfigVersion||size>source.size())return Failure();source.resize(size);c->settings=Decode(Json::parse(source),version);
        }
        c->saved=c->settings;
        c->effective=c->settings.values;std::memcpy(c->record_file_input.data(),c->settings.file.data(),c->settings.file.size());
        auto* state=c.get();std::vector<cabbird::plugins::FeatureHotkeys::Entry> entries;
        for(const std::size_t i:{0u,1u,2u,3u,4u,8u,9u,10u}) {
            entries.push_back({std::string("appearance.")+kLabelKeys[i],kLabelKeys[i],kLabels[i],
                [state,i]{std::scoped_lock lock(state->mutex);return state->settings.values[i]!=0;},
                [state,i](bool value,bool transient){std::scoped_lock lock(state->mutex);state->effective[i]=value;if(!transient){state->settings.values[i]=value;state->errors[i].clear();PersistLocked(*state);}if(state->effective[i]!=state->applied[i])state->next_tick=0;}, {}, {}});
        }
        struct HotAction{const char* key;const char* fallback;Action action;};
        for(const auto& item:std::array<HotAction,5>{{{"restore","Restore wardrobe",Action::RestoreWardrobe},{"refresh","Refresh characters",Action::Refresh},{"clear","Clear local records",Action::Clear},{"save","Export records",Action::Save},{"load","Import records",Action::Load}}}) {
            entries.push_back({std::string("appearance.")+item.key,item.key,item.fallback,{}, {},[state,action=item.action]{if(!state->busy.load()){state->action.store(action);state->next_tick=0;}},{}});
        }
        status=c->hotkeys.Bind(host,c->text,std::move(entries));if(!Succeeded(status))return status;
        if(version&&version<kConfigVersion&&!c->save.Queue(Encode(c->settings).dump()))return Failure();
        *output=c.release();return Ok();
    }catch(...){return Failure(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw)noexcept{
    auto& c=*static_cast<Context*>(raw);
    try{
        auto status=c.lifecycle->register_stop_cleanup(c.lifecycle->user,Cleanup,&c,&c.cleanup);if(!Succeeded(status))return status;
        const auto title=c.text.Text("window.title","Appearance Tools");CabbirdWindowSpecV1 spec{};spec.struct_size=sizeof(spec);spec.id=StringView("appearance-tools");spec.title=StringView(title);spec.initial_width=440;spec.initial_height=680;spec.minimum_width=330;spec.minimum_height=350;spec.maximum_width=1400;spec.maximum_height=1600;spec.default_open=1;
        status=c.windows->register_window(c.windows->user,&spec,&c.window);if(Succeeded(status))c.running.store(true);return status;
    }catch(...){return Failure(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw,std::uint32_t)noexcept{
    auto& c=*static_cast<Context*>(raw);c.running.store(false);
    try{
        {std::scoped_lock lock(c.mutex);PersistLocked(c);}const bool saved=c.save.Flush();
        if(c.cleanup.id){const auto status=c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.cleanup={};}
        if(c.window.id){const auto status=c.windows->release_window(c.windows->user,c.window);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.window={};}
        return c.hotkeys.Stop()&&saved?Ok():Failure(CABBIRD_STATUS_V1_FAILED);
    }catch(...){return Failure(CABBIRD_STATUS_V1_FAILED);}
}
void CABBIRD_CALL Unload(void* raw)noexcept{try{delete static_cast<Context*>(raw);}catch(...){}}
}
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor){
    if(!descriptor||descriptor->struct_size<sizeof(*descriptor)||descriptor->api_major!=CABBIRD_PLUGIN_API_V1_MAJOR)return Failure(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor={sizeof(*descriptor),CABBIRD_PLUGIN_API_V1_MAJOR,CABBIRD_PLUGIN_API_V1_MINOR,StringView("cabbird.appearance-tools"),StringView("Appearance Tools"),StringView("Cabbird / CarolBicsi / DayDreamerDD"),StringView("1.1.0"),Load,Start,Stop,Unload,Update,Draw};return Ok();
}
