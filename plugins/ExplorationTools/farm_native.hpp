#pragma once

#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/native_aura.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/sdk/profile.hpp"
#include <algorithm>
#include <cmath>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <span>
#include <vector>

namespace exploration_farm {
struct WorkerOptions {
    int pick{},pickItems{},pickChests{},pickOculus{},pickBreakable{},pickIdle{},pickMaxSends{};
    float pickRange{},pickInterval{};
    int aura{},auraTargets{},auraHits{},auraFlash{},auraColorful{},auraIdle{};
    float auraRadius{},auraInterval{};
};
struct WorkerStats { std::uint64_t pickSent{},auraHits{},auraKills{}; };

// All selection, throttling and confirmation state belongs to C++. The only
// scripting calls below invoke the game's existing network sender with data.
class NativeWorkers final {
    using Runtime=cabbird::plugins::native::Runtime;
    using Object=CabbirdIl2CppObjectV1;
    using Class=CabbirdIl2CppClassV1;
    using Vec3=cabbird::plugins::automation::Vec3;
    using Inbox=cabbird::plugins::native::ReplyInbox;
    static constexpr const char* kWorld="Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr const char* kMap="Azur.Gameplay.World.Service.Map.MapService";
    static constexpr const char* kObjectType="Lens.Gameplay.Modules.Azur.EWorldObjectType";
    static constexpr const char* kInteractType="Protocal.Cs.WorldObjInteractType";
    struct Node { std::int32_t id{};Vec3 position{};int tool{},steps{1};bool needActive{},dynamic{}; };
    struct BreakMeta { int tool{},steps{1}; };
    struct Pending { Node node;int tool{},config{},steps{1};double at{}; };
    struct Request { std::int32_t id{};double sent{};Inbox reply; };
    struct ServerState { bool complete{},present{};std::uint32_t step{},hp{}; };
public:
    void Load(const CabbirdHostApiV1*,const cabbird::plugins::native_aura::Compatibility& aura,
              const cabbird::sdk::Profile& profile) {
        stateMessage_=profile.Value("stateMessage",INT32_MAX);
        discoveryMessage_=profile.Value("discoveryMessage",INT32_MAX);
        firstError_=profile.Value("firstError",INT32_MAX);
        lastError_=profile.Value("lastError",INT32_MAX);
        Require(stateMessage_&&discoveryMessage_&&firstError_<=lastError_&&lastError_-firstError_<=256,
            "Native pickup package configuration is invalid");
        aura_.Configure(aura);loaded_=true;
    }
    std::uint32_t PickupMask() const noexcept { return loaded_?15U:0U; }
    bool AuraNative() const noexcept { return loaded_; }
    bool Owned() const noexcept { return errorSet_||!requests_.empty()||aura_.Owned(); }
    WorkerStats Stats() const noexcept { return stats_; }
    // Diagnostics for the traversal: why the pickup worker did or did not collect a target.
    std::string Note(std::int32_t id) const {
        if(const auto found=notes_.find(id);found!=notes_.end())return found->second;
        const auto in=[&](const std::vector<Node>& nodes){return std::any_of(nodes.begin(),nodes.end(),[&](const Node& node){return node.id==id;});};
        if(!cacheReady_)return "pickup cache not built yet";
        const bool tracked=in(items_)||in(breaks_)||in(chests_)||in(oculi_)||in(live_)||in(liveEggs_);
        if(!tracked)return "not tracked by the pickup worker";
        if(pending_.contains(id))return "breaking in progress";
        if(tried_.contains(id))return "interaction sent, target still present";
        return "tracked, never attempted (out of range, inactive or option off)";
    }
    // The kibo eggs loaded near a point, with what the pickup worker knows about each of them.
    std::string NearbyEggs(const Vec3& point,double radius=12) const {
        std::string text;int count{};
        for(std::size_t i{};i<liveEggs_.size();++i){
            const auto& node=liveEggs_[i];
            if(Squared(node.position,point)>radius*radius)continue;
            if(count++)text+="; ";
            text+="entity "+std::to_string(i<liveEggEntities_.size()?liveEggEntities_[i]:0)+" id "+std::to_string(node.id)+
                " at "+std::to_string(static_cast<int>(std::sqrt(Squared(node.position,point))))+"m";
            if(node.id>0)text+=": "+Note(node.id);
        }
        return count?text:"none loaded";
    }
    bool Loading(std::int32_t id) const {
        const auto found=notes_.find(id);
        return found!=notes_.end()&&found->second.starts_with("world unit not loaded");
    }
    bool Hopeless(std::int32_t id) const {
        const auto found=notes_.find(id);
        return found!=notes_.end()&&(found->second.starts_with("unsupported")||found->second.starts_with("missing collection tool"));
    }
    void SetExcluded(std::span<const std::int32_t> ids) { excluded_={ids.begin(),ids.end()}; }
    std::vector<std::int32_t> ActiveIds(std::int32_t currentScene) const {
        if(currentScene!=city_)return {};
        std::set<std::int32_t> ids;
        for(const auto& [id,expires]:tried_)if(expires>=lastTime_)ids.insert(id);
        for(const auto& [id,value]:pending_){(void)value;ids.insert(id);}
        return {ids.begin(),ids.end()};
    }
    void Tick(const cabbird::plugins::automation::Runtime&,const CabbirdIl2CppApiV2& api,
              bool traversalRunning,const WorkerOptions& options) {
        Require(loaded_,"Native farm workers have no package configuration");
        const bool pickup=options.pick&&(traversalRunning||options.pickIdle)&&
            (options.pickItems||options.pickChests||options.pickOculus||options.pickBreakable);
        const bool aura=options.aura&&(traversalRunning||options.auraIdle);
        if(!pickup&&!aura&&!Owned()&&!auraActive_){ClearPickup();return;}
        Runtime r(api,&cache_);
        std::exception_ptr failure;
        const auto part=[&](auto&& operation){try{operation();}catch(...){if(!failure)failure=std::current_exception();}};
        part([&] {
            if(!pickup){StopPickup(r);return;}
            const auto now=Time(r);
            auto* world=r.Invoke(r.Method(kWorld,"get_Instance",kWorld,{},true));
            if(!world)return;
            const auto city=Property<std::int32_t>(r,world,"CurWorldId","System.Int32");
            if(city<=0)return;
            if(city_!=city||now<lastTime_){ResetPickup(r);city_=city;}
            lastTime_=now;
            Poll(r,now);
            Require(std::isfinite(options.pickInterval),"Pickup interval is invalid");
            if(now<nextPick_)return;
            nextPick_=now+std::max(.05,static_cast<double>(options.pickInterval));
            auto* service=r.Invoke(r.Method(kWorld,"get_service","Azur.Gameplay.World.Service.SceneService",{},true));
            auto* map=service?r.Ref(service,"map",kMap):nullptr;
            if(!map||!Property<bool>(r,map,"IsScenePrepared","System.Boolean"))return;
            const auto position=PlayerPosition(r);
            if(!position)return;
            TipFilter(r);
            if(now>=nextPrune_){
                nextPrune_=now+60;
                std::erase_if(tried_,[&](const auto& entry){return entry.second<now;});
                std::erase_if(pending_,[&](const auto& entry){return now-entry.second.at>10;});
            }
            if(!cacheReady_||now-cacheAt_>45)Build(r,map,city,now);
            if(!options.pickBreakable)pending_.clear();
            Pickup(r,map,*position,options,now);
        });
        part([&] {
            if(!aura){if(auraActive_||aura_.Owned())aura_.Stop(api);auraActive_=false;return;}
            const auto now=Time(r);
            Require(std::isfinite(options.auraInterval),"Aura interval is invalid");
            if(now<nextAura_&&now>=lastAura_)return;
            lastAura_=now;nextAura_=now+std::max(.05,static_cast<double>(options.auraInterval));
            auraActive_=true;
            const auto result=aura_.Pass(api,{options.auraRadius,
                static_cast<std::uint32_t>(std::clamp(options.auraTargets,1,20)),
                static_cast<std::uint32_t>(std::clamp(options.auraHits,1,64)),
                options.auraFlash!=0,options.auraColorful!=0,true});
            stats_.auraHits+=result.hits;stats_.auraKills+=result.kills;
            Require(result.error.empty(),result.error);
        });
        if(failure)std::rethrow_exception(failure);
    }
    void Reset(const cabbird::plugins::automation::Runtime&,const CabbirdIl2CppApiV2& api) {
        Runtime r(api,&cache_);ResetPickup(r);aura_.Stop(api);auraActive_=false;nextAura_=lastAura_=0;
    }
    void Stop(const cabbird::plugins::automation::Runtime&,const CabbirdIl2CppApiV2& api) {
        std::exception_ptr failure;
        try { if(errorSet_||!requests_.empty()){Runtime r(api,&cache_);StopPickup(r);}else ClearPickup(); }
        catch(...){failure=std::current_exception();}
        try { aura_.Stop(api);auraActive_=false;nextAura_=lastAura_=0; }
        catch(...){if(!failure)failure=std::current_exception();}
        if(failure)std::rethrow_exception(failure);
    }
private:
    static void Require(bool value,std::string_view error) { cabbird::plugins::native::Require(value,error); }
    static Class* ClassOf(Runtime& r,Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }
    static Object* Get(Runtime& r,Object* object,const char* name,const char* type) {
        return r.Invoke(r.Method(ClassOf(r,object),std::string("get_")+name,type),object);
    }
    template<class T> static T Property(Runtime& r,Object* object,const char* name,const char* type) {
        return r.Value<T>(Get(r,object,name,type),type);
    }
    static Vec3 Position(Runtime& r,Object* object) {
        Require(object!=nullptr,"Pickup position is unavailable");
        const Vec3 value{r.Read<float>(object,"x","System.Single"),r.Read<float>(object,"y","System.Single"),r.Read<float>(object,"z","System.Single")};
        Require(std::isfinite(value.x)&&std::isfinite(value.y)&&std::isfinite(value.z)&&
            std::abs(value.x)<1e8F&&std::abs(value.y)<1e8F&&std::abs(value.z)<1e8F,"Pickup position is invalid");
        return value;
    }
    static double Time(Runtime& r) {
        const auto value=r.Value<float>(r.Invoke(r.Method("UnityEngine.Time","get_realtimeSinceStartup","System.Single",{},true)));
        Require(std::isfinite(value)&&value>=0,"Game time is invalid");return value;
    }
    static std::optional<Vec3> PlayerPosition(Runtime& r) {
        auto* manager=r.Invoke(r.Method(kWorld,"get_playerMgr","Azur.Gameplay.PlayerModule.PlayerManager",{},true));
        auto* player=manager?Get(r,manager,"myPlayerData","Azur.Gameplay.PlayerModule.MyPlayerData"):nullptr;
        if(!player)return {};
        const auto* control=r.Method(ClassOf(r,player),"GetPlayerMainControl","Lens.Gameplay.Modules.BigWorld.EntityHandle",{"System.Boolean"});
        for(bool hero:{true,false}){
            try {
                auto* handle=r.Invoke(control,player,{&hero});
                if(!handle||!r.Value<bool>(r.Invoke(r.Method(ClassOf(r,handle),"IsValid","System.Boolean"),handle)))continue;
                auto* entity=Get(r,handle,"entity","Lens.Gameplay.Modules.BigWorld.Entity");
                auto* data=Data(r,entity);
                if(data)return Position(r,r.Invoke(r.Method(ClassOf(r,data),"GetPosition","UnityEngine.Vector3"),data));
            } catch (...) { if(!hero)throw; }
        }
        return {};
    }
    static bool Active(Runtime& r,Object* map,std::int32_t id) {
        return r.Value<bool>(r.Invoke(r.Method(kMap,"IsObjectActive","System.Boolean",{"System.Int32"}),map,{&id}));
    }
    static Object* Data(Runtime& r,Object* entity) {
        if(!entity)return nullptr;
        auto* data=r.Ref(entity,"data","@ref");
        Require(!data||r.Is(data,r.Class("Lens.Gameplay.Modules.BigWorld.BaseData")),"Pickup entity data type mismatch");
        return data;
    }
    static ServerState State(Runtime& r,Object* map,std::int32_t id) {
        auto* data=r.Invoke(r.Method(kMap,"GetServerData","Azur.Gameplay.World.Service.Map.ObjectServerData",{"System.Int32"}),map,{&id});
        if(!data)return {r.Value<bool>(r.Invoke(r.Method(kMap,"IsObjectComplete","System.Boolean",{"System.Int32"}),map,{&id})),false,0,0};
        auto* state=r.FieldBox(data,"stateData","Azur.Gameplay.World.Service.Map.CommonState.StateData");
        return {r.Read<bool>(data,"complete","System.Boolean"),true,
            r.Read<std::uint32_t>(state,"step","System.UInt32"),r.Read<std::uint32_t>(state,"curHp","System.UInt32")};
    }
    static Object* Table(Runtime& r,const char* owner,const char* row,std::int32_t id) {
        return r.Invoke(r.Method(owner,"GetData",row,{"System.Int32"},true),nullptr,{&id});
    }
    std::optional<BreakMeta> Metadata(Runtime& r,std::int32_t id) {
        if(id<=0)return {};
        if(const auto found=metadata_.find(id);found!=metadata_.end())return found->second;
        auto* spawner=Table(r,"Azur.Gameplay.Table.TDWorldSpawnerTable","Azur.Gameplay.Table.TDWorldSpawner",id);
        auto* item=spawner?Table(r,"Azur.Gameplay.Table.TDWorldItemTable","Azur.Gameplay.Table.TDWorldItem",Property<std::int32_t>(r,spawner,"resourceId","System.Int32")):nullptr;
        auto* value=item?Table(r,"Azur.Gameplay.Table.TDWorldBreakableTemplateTable","Azur.Gameplay.Table.TDWorldBreakableTemplate",Property<std::int32_t>(r,item,"templateId","System.Int32")):nullptr;
        if(!value){metadata_[id]={};return {};}
        int tool=Property<std::int32_t>(r,value,"toolTypeID","System.Int32");
        float steps=Property<float>(r,value,"allStep","System.Single");
        const auto overwrite=Property<std::int32_t>(r,item,"overwriteId","System.Int32");
        if(overwrite>0){
            auto* row=Table(r,"Azur.Gameplay.Table.TDWorldBreakableOverwriteTable","Azur.Gameplay.Table.TDWorldBreakableOverwrite",overwrite);
            if(row){
                const auto replaceTool=Property<std::int32_t>(r,row,"toolTypeID","System.Int32");
                const auto replaceSteps=Property<float>(r,row,"allStep","System.Single");
                if(replaceTool)tool=replaceTool;if(replaceSteps>0)steps=replaceSteps;
            }
        }
        Require(std::isfinite(steps),"Resource step count is invalid");
        if(tool<0||tool>2){metadata_[id]={};return {};}
        BreakMeta result{tool,static_cast<int>(std::clamp(std::floor(steps),1.F,20.F))};metadata_[id]=result;return result;
    }
    void BindEnums(Runtime& r) {
        if(enumsReady_)return;
        // Clients differ in which object types they define (the global client has no TreasureChest):
        // bind the names this client has and skip the rest instead of failing the whole collection.
        for(const char* name:{"Item","KiboEgg","Wumi","BreakableItem","PlayableBreakableItem","TreasureChest","Chest","ChestWooden","ChestSilver","ChestIron","ChestGold","PuzzleChestItem","ChestEnemies","Oculus"})
            if(r.TryField(kObjectType,name,kObjectType,true))objectTypes_.emplace(name,r.Enum(kObjectType,name));
        normal_=r.Enum(kInteractType,"InteractNormal");collect_=r.Enum(kInteractType,"InteractCollectTool");attacked_=r.Enum(kInteractType,"InteractAttacked");
        for(const char* name:{"TreasureChest","Chest","ChestWooden","ChestSilver","ChestIron","ChestGold","PuzzleChestItem","ChestEnemies"})
            if(const auto found=objectTypes_.find(name);found!=objectTypes_.end())chestTypes_.insert(found->second);
        enumsReady_=true;
    }
    void Build(Runtime& r,Object* map,std::int32_t city,double now) {
        BindEnums(r);
        std::vector<Node> items,breaks,chests,oculi;
        std::set<std::int32_t> chestSeen;
        const auto scan=[&](const char* name,std::vector<Node>& output,bool needActive=false,bool resource=false){
            const auto known=objectTypes_.find(name);
            if(known==objectTypes_.end())return;
            auto type=known->second;
            auto* ids=r.Invoke(r.Method(kMap,"GetObjectsIdByType","System.Collections.Generic.List<System.Int32>",{"System.Int32",kObjectType}),map,{&city,&type});
            for(const auto id:r.Ints(ids)){
                if(id<=0)continue;
                auto current=id;
                auto* row=r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmapTable","GetData","Azur.Gameplay.Table.TDWorldmap",{"System.Int32","System.Int32"},true),nullptr,{&current,&city});
                if(!row||Property<std::int32_t>(r,row,"id","System.Int32")!=id||Property<std::int32_t>(r,row,"cityId","System.Int32")!=city)continue;
                Node node{id,Position(r,Get(r,row,"Position","UnityEngine.Vector3")),0,1,needActive};
                if(resource){
                    const auto meta=Metadata(r,Property<std::int32_t>(r,row,"spawnerId","System.Int32"));
                    if(!meta){notes_[id]="unsupported resource (no breakable template or tool type out of range)";continue;}node.tool=meta->tool;node.steps=meta->steps;
                }
                if(&output==&chests&&!chestSeen.insert(id).second)continue;
                output.push_back(node);
            }
        };
        for(const char* name:{"Item","KiboEgg","Wumi"})scan(name,items);
        // Respawning kibo eggs stand at reborn positions and are not rows of TDWorldmap, so the scan
        // above misses them although the traversal visits them: track them for pickup as well.
        if(const auto egg=objectTypes_.find("KiboEgg");egg!=objectTypes_.end()){
            auto type=egg->second;
            const auto* reborn=r.TryMethod(kMap,"GetObjectsIdByTypeFromRebornPos","System.Collections.Generic.List<System.Int32>",{kObjectType});
            auto* mapManager=r.Invoke(r.Method(kWorld,"get_WorldMapMgr","Azur.Gameplay.World.WorldMapMgr",{},true));
            const auto* create=mapManager?r.TryMethod(ClassOf(r,mapManager),"GetWorldMapCreatePos","System.Boolean",{"System.Int32","UnityEngine.Vector3&"}):nullptr;
            std::set<std::int32_t> have;for(const auto& node:items)have.insert(node.id);
            if(reborn&&create)for(const auto id:r.Ints(r.Invoke(reborn,map,{&type}))){
                if(id<=0||have.contains(id))continue;
                std::int32_t wanted=id;Vec3 point{};
                if(!r.Value<bool>(r.Invoke(create,mapManager,{&wanted,&point}))||!std::isfinite(point.x)||!std::isfinite(point.y)||!std::isfinite(point.z)||
                   (point.x==0&&point.y==0&&point.z==0))continue;
                Node node{id,point,0,1,false};node.dynamic=true;items.push_back(node);have.insert(id);
            }
        }
        scan("BreakableItem",breaks,false,true);
        // The traversal visits PlayableBreakableItem (a BreakableItem subclass) under Resources; collect it too.
        scan("PlayableBreakableItem",breaks,false,true);
        for(const char* name:{"TreasureChest","Chest","ChestWooden","ChestSilver","ChestIron","ChestGold","PuzzleChestItem","ChestEnemies"})
            scan(name,chests,std::string_view(name)=="TreasureChest"||std::string_view(name)=="PuzzleChestItem"||std::string_view(name)=="ChestEnemies");
        auto* manager=r.Invoke(r.Method(kWorld,"get_WorldMapMgr","Azur.Gameplay.World.WorldMapMgr",{},true));
        if(manager){
            auto* units=r.Ref(manager,"m_AllWorldMapUnits","System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.Units.World.WorldUnit>");
            for(auto* unit:r.Items(units)){
                if(!unit||!chestTypes_.contains(r.Read<std::int32_t>(unit,"ObjectType",kObjectType)))continue;
                const auto id=Property<std::int32_t>(r,unit,"WorldMapId","System.Int32");
                if(id<=0||chestSeen.contains(id))continue;
                Object* position{};
                if(const auto* getter=r.TryMethod(ClassOf(r,unit),"get_Position","UnityEngine.Vector3"))position=r.Invoke(getter,unit);
                if(!position){
                    auto current=id;
                    auto* row=r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmapTable","GetData","Azur.Gameplay.Table.TDWorldmap",{"System.Int32","System.Int32"},true),nullptr,{&current,&city});
                    if(row&&Property<std::int32_t>(r,row,"id","System.Int32")==id&&Property<std::int32_t>(r,row,"cityId","System.Int32")==city)position=Get(r,row,"Position","UnityEngine.Vector3");
                }
                if(position){chestSeen.insert(id);chests.push_back({id,Position(r,position),0,1,true});}
            }
        }
        scan("Oculus",oculi);
        std::map<std::pair<int,int>,std::vector<std::size_t>> grid;
        for(std::size_t i{};i<items.size();++i)grid[{Cell(items[i].position.x),Cell(items[i].position.z)}].push_back(i);
        items_=std::move(items);breaks_=std::move(breaks);chests_=std::move(chests);oculi_=std::move(oculi);grid_=std::move(grid);
        cacheAt_=now;cacheReady_=true;
    }
    void LiveChests(Runtime& r,double now) {
        if(liveReady_&&now-liveAt_<1)return;
        std::vector<Node> result,eggs;std::vector<std::int32_t> eggEntities;
        std::optional<std::int32_t> eggType;
        if(const auto found=objectTypes_.find("KiboEgg");found!=objectTypes_.end())eggType=found->second;
        auto* all=r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.EntityManager","GetAllEntities","System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",{},true));
        for(auto* handle:r.Items(all)){
            if(!handle||!r.Value<bool>(r.Invoke(r.Method(ClassOf(r,handle),"IsValid","System.Boolean"),handle)))continue;
            auto* entity=Get(r,handle,"entity","Lens.Gameplay.Modules.BigWorld.Entity");
            auto* data=Data(r,entity);
            if(!data)continue;
            const auto* type=r.TryMethod(ClassOf(r,data),"get_worldType",kObjectType);
            if(!type)continue;
            const auto kind=r.Value<std::int32_t>(r.Invoke(type,data),kObjectType);
            const bool chest=chestTypes_.contains(kind),egg=eggType&&kind==*eggType;
            if(!chest&&!egg)continue;
            if(Property<std::int32_t>(r,data,"worldId","System.Int32")!=city_)continue;
            const auto id=Property<std::int32_t>(r,data,"worldMapId","System.Int32");
            const auto point=Position(r,r.Invoke(r.Method(ClassOf(r,data),"GetPosition","UnityEngine.Vector3"),data));
            if(chest){if(id>0)result.push_back({id,point,0,1,false});continue;}
            // Kibo eggs standing in the world: picked up by their world map id like the game does.
            Node node{id,point,0,1,false};node.dynamic=true;eggs.push_back(node);
            eggEntities.push_back(Property<std::int32_t>(r,data,"entityId","System.Int32"));
        }
        live_=std::move(result);liveEggs_=std::move(eggs);liveEggEntities_=std::move(eggEntities);liveAt_=now;liveReady_=true;
    }
    static int Cell(float value) { return static_cast<int>(std::floor(static_cast<double>(value)/12)); }
    bool Ready(const Node& node,double now) const {
        const auto tried=tried_.find(node.id);
        return !excluded_.contains(node.id)&&(tried==tried_.end()||tried->second<now);
    }
    static double Squared(const Vec3& a,const Vec3& b) {
        const double x=static_cast<double>(a.x)-b.x,y=static_cast<double>(a.y)-b.y,z=static_cast<double>(a.z)-b.z;return x*x+y*y+z*z;
    }
    void Interact(Runtime& r,Object* map,std::int32_t id,int kind,int tool,int config,double now) {
        const auto* method=r.Method(kMap,"TryInteractObject","System.Void",{"System.Int32","System.Int32","System.Boolean",kInteractType,"System.Boolean",
            "Azur.Gameplay.Core.Net.OnNetMsgCallback","System.Int32","System.Int32","Protocal.Cs.ExtWorldContext","System.UInt32","System.UInt32"});
        auto request=std::make_unique<Request>();request->id=id;request->sent=now;request->reply.Create(r);
        auto* callback=request->reply.Callback(r);int zero{};bool no{};std::uint32_t zero32{};
        requests_.push_back(std::move(request));
        // The retained BCL inbox also makes a synchronous response safe. Once
        // dispatch begins, an exception cannot make a late delegate call C++.
        // The game can throw for one object (e.g. a NullReferenceException when its world unit
        // is not loaded on this client). Cool that object down and keep collecting instead of
        // letting one failure stop the whole run; the retained request expires in Poll.
        try{r.Invoke(method,map,{&id,&zero,&no,&kind,&no,callback,&tool,&config,nullptr,&zero32,&zero32});}
        catch(const std::exception& error){
            // A NullReferenceException means the object's world unit has not streamed in yet
            // (typical right after a long teleport): retry shortly instead of giving up for a minute.
            const std::string what=error.what();
            if(what.find("NullReferenceException")!=std::string::npos){notes_[id]="world unit not loaded yet";tried_[id]=now+1;}
            else{notes_[id]="game rejected interaction: "+what.substr(0,160);tried_[id]=now+60;}
            return;
        }
        notes_.erase(id);
        ++stats_.pickSent;
    }
    void Poll(Runtime& r,double now) {
        for(auto it=requests_.begin();it!=requests_.end();){
            auto& request=**it;
            const auto reply=request.reply.Poll(r);
            if(reply){notes_[request.id]=reply->code!=0?"server replied code "+std::to_string(reply->code):std::string("server accepted the interaction");tried_[request.id]=now+(reply->code==0?60:8);request.reply.Reset(r);it=requests_.erase(it);}
            else if(now-request.sent>60){request.reply.Reset(r);it=requests_.erase(it);}
            else ++it;
        }
    }
    Object* Sender(cabbird::plugins::xlua::Values& values) {
        auto* net=values.GetGlobal("L_Net");Require(net!=nullptr,"Game network sender is unavailable");return net;
    }
    void Discover(Runtime& r,std::int32_t id) {
        cabbird::plugins::xlua::Values values(r);
        auto* packet=values.NewTable();auto* ids=values.NewTable();values.Set(ids,values.Box<std::int32_t>(1),values.Box(id));values.Set(packet,"u32s",ids);
        values.CallMethod(Sender(values),"sendMessage",{values.Box(static_cast<std::int32_t>(discoveryMessage_)),packet});
    }
    void StateZero(Runtime& r,const Node& node,int tool,int config,int steps) {
        cabbird::plugins::xlua::Values values(r);
        auto* packet=values.NewTable();auto* objects=values.NewTable();auto* entry=values.NewTable();auto* object=values.NewTable();auto* state=values.NewTable();
        values.Set(state,"step",values.Box(steps));values.Set(state,"complete",values.Box(false));values.Set(state,"cur_hp",values.Box<std::int32_t>(0));
        values.Set(object,"obj_id",values.Box(node.id));values.Set(object,"state_data",state);values.Set(entry,"obj",object);
        auto* vector=r.New("UnityEngine.Vector3",false);r.Set<float>(vector,"x","System.Single",node.position.x);r.Set<float>(vector,"y","System.Single",node.position.y);r.Set<float>(vector,"z","System.Single",node.position.z);
        auto* position=r.Invoke(r.Method("ProtoHelper","ToServerPos","Protocal.Cs.Position",{"UnityEngine.Vector3"},true),nullptr,{r.Payload(vector)});
        Require(position!=nullptr,"Server pickup position is unavailable");
        auto* wirePosition=values.NewTable();
        for(const char* axis:{"x","y","z"})values.Set(wirePosition,axis,Get(r,position,axis,"System.Int32"));
        values.Set(entry,"pos",wirePosition);values.Set(entry,"interact_type",values.Box(tool==0?attacked_:collect_));
        values.Set(entry,"tool_type",values.Box(tool));values.Set(entry,"tool_cfg_id",values.Box(config));
        values.Set(objects,values.Box<std::int32_t>(1),entry);values.Set(packet,"objs",objects);
        auto* controls=values.NewTable();values.Set(controls,"isMask",values.Box(false));
        values.CallMethod(Sender(values),"sendMessage",{values.Box(static_cast<std::int32_t>(stateMessage_)),packet,nullptr,nullptr,controls});
        ++stats_.pickSent;
    }
    void Pickup(Runtime& r,Object* map,const Vec3& position,const WorkerOptions& options,double now) {
        Require(std::isfinite(options.pickRange),"Pickup range is invalid");
        const double range=std::clamp(static_cast<double>(options.pickRange),1.0,70.0),range2=range*range;
        const auto start=stats_.pickSent;const auto budget=static_cast<std::uint64_t>(std::clamp(options.pickMaxSends,1,8));
        const auto room=[&]{return stats_.pickSent-start<budget;};
        for(auto it=pending_.begin();it!=pending_.end()&&room();){
            auto& pending=it->second;const auto id=it->first;
            if(excluded_.contains(id)||now<pending.at){++it;continue;}
            const auto state=State(r,map,id);
            if(state.complete){tried_[id]=now+60;it=pending_.erase(it);}
            else if(state.present&&state.step>=static_cast<std::uint32_t>(pending.steps)&&state.hp==0){
                // Set the default cooldown first: Interact() overwrites it with a shorter retry or a longer
                // cooldown when the game rejects the object, and that choice has to stand.
                tried_[id]=now+12;Interact(r,map,id,pending.tool==0?attacked_:collect_,pending.tool,pending.config,now);it=pending_.erase(it);
            }else{
                if(now-pending.at>1.2){StateZero(r,pending.node,pending.tool,pending.config,pending.steps);pending.at=now+.6;}
                ++it;
            }
        }
        if(options.pickChests&&room()){
            LiveChests(r,now);const Node* nearest{};double distance=range2;
            const auto consider=[&](const auto& nodes){for(const auto& node:nodes){
                if(!Ready(node,now))continue;const auto squared=Squared(node.position,position);if(squared>distance)continue;
                if(State(r,map,node.id).complete){tried_[node.id]=now+60;continue;}
                if(node.needActive&&!Active(r,map,node.id))continue;
                if(!nearest||squared<distance){nearest=&node;distance=squared;}
            }};
            consider(chests_);consider(live_);
            if(nearest){tried_[nearest->id]=now+4;Discover(r,nearest->id);Interact(r,map,nearest->id,normal_,0,0,now);}
        }
        if(options.pickItems&&room()){
            const auto span=std::max(1,static_cast<int>(std::ceil(range/12))),cx=Cell(position.x),cz=Cell(position.z);
            for(int x=cx-span;x<=cx+span&&room();++x)for(int z=cz-span;z<=cz+span&&room();++z){
                const auto found=grid_.find({x,z});if(found==grid_.end())continue;
                for(const auto index:found->second){
                    if(!room())break;const auto& node=items_[index];
                    if(!Ready(node,now)||Squared(node.position,position)>range2)continue;
                    if(State(r,map,node.id).complete){tried_[node.id]=now+60;continue;}
                    if(node.dynamic||Active(r,map,node.id)){tried_[node.id]=now+10;Interact(r,map,node.id,normal_,0,0,now);}
                }
            }
            LiveChests(r,now);
            for(const auto& node:liveEggs_){
                if(!room())break;
                if(node.id<=0||!Ready(node,now)||Squared(node.position,position)>range2)continue;
                if(State(r,map,node.id).complete){tried_[node.id]=now+60;continue;}
                tried_[node.id]=now+10;Interact(r,map,node.id,normal_,0,0,now);
            }
        }
        if(options.pickBreakable&&room()){
            auto* store=r.Invoke(r.Method("Lens.Gameplay.UI.CollectionToolStore","GetStore","Lens.Gameplay.UI.CollectionToolStore",{},true));
            std::array<int,3> tools{};
            if(store)for(int tool:{1,2})tools[tool]=r.Value<std::int32_t>(r.Invoke(r.Method(ClassOf(r,store),"GetBestToolConfigId","System.Int32",{"System.Int32"}),store,{&tool}));
            for(const auto& node:breaks_){
                if(!room())break;
                if(!Ready(node,now)||Squared(node.position,position)>range2||!Active(r,map,node.id))continue;
                const auto state=State(r,map,node.id);if(state.complete){tried_[node.id]=now+60;continue;}
                const auto config=tools[static_cast<std::size_t>(node.tool)];
                if(node.tool&&config<=0){notes_[node.id]="missing collection tool type "+std::to_string(node.tool);tried_[node.id]=now+10;continue;}
                if(node.tool&&!(state.present&&state.step>=static_cast<std::uint32_t>(node.steps)&&state.hp==0)){
                    StateZero(r,node,node.tool,config,node.steps);tried_[node.id]=now+12;pending_[node.id]={node,node.tool,config,node.steps,now+.35};
                }else{tried_[node.id]=now+12;Interact(r,map,node.id,node.tool==0?attacked_:collect_,node.tool,config,now);}
            }
        }
        if(options.pickOculus&&room())for(const auto& node:oculi_){
            if(!room())break;
            if(!Ready(node,now)||Squared(node.position,position)>range2||State(r,map,node.id).complete||!Active(r,map,node.id))continue;
            tried_[node.id]=now+10;Discover(r,node.id);Interact(r,map,node.id,normal_,0,0,now);
        }
    }
    void TipFilter(Runtime& r) {
        auto* field=r.Field("Azur.Gameplay.Core.Net.NetDefine","NetErrCodeIgnoreSet","System.Collections.Generic.HashSet<System.Int32>",true);
        auto* current=r.Static<Object*>(field);
        if(errorSet_&&r.Api().v1.il2cpp_gchandle_get_target(errorSet_)==current)return;
        RestoreTips(r);
        if(!current)return;
        errorSet_=r.Api().v1.il2cpp_gchandle_new(current,false);Require(errorSet_!=nullptr,"Pickup error filter could not be retained");
        auto* cls=ClassOf(r,current);
        const auto* contains=r.Method(cls,"Contains","System.Boolean",{"System.Int32"});
        const auto* add=r.Method(cls,"Add","System.Boolean",{"System.Int32"});
        for(auto code=firstError_;code<=lastError_;++code){
            auto value=static_cast<std::int32_t>(code);
            if(!r.Value<bool>(r.Invoke(contains,current,{&value}))&&r.Value<bool>(r.Invoke(add,current,{&value})))ownedErrors_.insert(value);
        }
    }
    void RestoreTips(Runtime& r) {
        if(!errorSet_)return;
        auto* current=r.Api().v1.il2cpp_gchandle_get_target(errorSet_);Require(current!=nullptr,"Pickup error filter owner is unavailable");
        const auto* remove=r.Method(ClassOf(r,current),"Remove","System.Boolean",{"System.Int32"});
        for(auto it=ownedErrors_.begin();it!=ownedErrors_.end();){auto code=*it;r.Invoke(remove,current,{&code});it=ownedErrors_.erase(it);}
        r.Api().v1.il2cpp_gchandle_free(errorSet_);errorSet_=nullptr;
    }
    void ClearPickup() {
        tried_.clear();pending_.clear();metadata_.clear();notes_.clear();items_.clear();breaks_.clear();chests_.clear();oculi_.clear();live_.clear();liveEggs_.clear();liveEggEntities_.clear();grid_.clear();
        city_=0;cacheReady_=liveReady_=false;cacheAt_=liveAt_=lastTime_=nextPick_=nextPrune_=0;
    }
    void ResetPickup(Runtime& r) {
        for(auto& request:requests_)request->reply.Reset(r);requests_.clear();ClearPickup();
    }
    void StopPickup(Runtime& r) { ResetPickup(r);RestoreTips(r); }
    cabbird::plugins::native::Cache cache_;
    cabbird::plugins::native_aura::Aura aura_;
    std::uint32_t stateMessage_{},discoveryMessage_{},firstError_{},lastError_{};
    bool loaded_{},enumsReady_{},cacheReady_{},liveReady_{},auraActive_{};
    std::int32_t city_{},normal_{},collect_{},attacked_{};
    double cacheAt_{},liveAt_{},lastTime_{},nextPick_{},nextPrune_{},nextAura_{},lastAura_{};
    WorkerStats stats_;
    std::map<std::string,std::int32_t,std::less<>> objectTypes_;
    std::set<std::int32_t> chestTypes_,excluded_,ownedErrors_;
    std::map<std::int32_t,std::optional<BreakMeta>> metadata_;
    std::map<std::int32_t,double> tried_;
    std::map<std::int32_t,std::string> notes_;
    std::map<std::int32_t,Pending> pending_;
    std::vector<std::unique_ptr<Request>> requests_;
    std::vector<Node> items_,breaks_,chests_,oculi_,live_,liveEggs_;std::vector<std::int32_t> liveEggEntities_;
    std::map<std::pair<int,int>,std::vector<std::size_t>> grid_;
    CabbirdIl2CppGCHandleV1 errorSet_{};
};
} // namespace exploration_farm
