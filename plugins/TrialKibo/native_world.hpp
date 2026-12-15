#pragma once

namespace native_trial {
struct Vec3 {float x{},y{},z{};};
struct Quat {float x{},y{},z{},w{1};};
inline Object* Vector(Access& a,const Vec3& value) {
    auto* boxed=a.runtime.New("UnityEngine.Vector3",false);auto x=value.x,y=value.y,z=value.z;
    Call(a,boxed,".ctor","System.Void",{"System.Single","System.Single","System.Single"},{&x,&y,&z});return boxed;
}
inline Object* Rotation(Access& a,const Quat& value) {
    auto* boxed=a.runtime.New("UnityEngine.Quaternion",false);auto x=value.x,y=value.y,z=value.z,w=value.w;
    Call(a,boxed,".ctor","System.Void",{"System.Single","System.Single","System.Single","System.Single"},{&x,&y,&z,&w});return boxed;
}
inline Vec3 PositionValue(Access& a,Object* value) {
    managed::Require(a.runtime.TypeName(value)=="UnityEngine.Vector3","Position value type mismatch");
    return {a.runtime.Value<float>(Get(a,value,"x")),a.runtime.Value<float>(Get(a,value,"y")),a.runtime.Value<float>(Get(a,value,"z"))};
}
inline Quat RotationValue(Access& a,Object* value) {
    managed::Require(a.runtime.TypeName(value)=="UnityEngine.Quaternion","Rotation value type mismatch");
    return {a.runtime.Value<float>(Get(a,value,"x")),a.runtime.Value<float>(Get(a,value,"y")),a.runtime.Value<float>(Get(a,value,"z")),a.runtime.Value<float>(Get(a,value,"w"))};
}
inline Object* Entity(Access& a,Object* object) {
    if(!object)return nullptr;
    return a.runtime.Is(object,a.runtime.Class("Lens.Gameplay.Modules.BigWorld.EntityHandle"))?Get(a,object,"entity"):object;
}
inline Object* EntityById(Access& a,std::int32_t id) {
    return id>0?a.runtime.Invoke(a.runtime.Method("Lens.Gameplay.Modules.BigWorld.EntityManager","GetEntity",
        "Lens.Gameplay.Modules.BigWorld.EntityHandle",{"System.Int32"},true),nullptr,{&id}):nullptr;
}
inline Object* GameObject(Access& a,Object* object) {
    auto* entity=Entity(a,object);if(!entity)return nullptr;
    if(auto* go=MaybeGet(a,entity,"gameObject"))return go;
    if(auto* model=MaybeGet(a,entity,"model"))if(auto* go=MaybeGet(a,model,"gameObject"))return go;
    if(auto* transform=MaybeGet(a,entity,"transform"))return MaybeGet(a,transform,"gameObject");
    return nullptr;
}
inline Object* Transform(Access& a,Object* object){auto* go=GameObject(a,object);return go?Get(a,go,"transform"):nullptr;}
inline Object* Position(Access& a,Object* object) {
    if(auto* transform=Transform(a,object))return Get(a,transform,"position");
    return MaybeGet(a,Entity(a,object),"LogicPosition");
}
inline bool LivePose(Access& a,Vec3& position,Quat& rotation) {
    auto* player=MyPlayer(a);auto* handle=Call(a,player,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle");
    if(!Entity(a,handle)) {
        auto* hero=FormationHero(a,player);if(hero)handle=EntityById(a,static_cast<std::int32_t>(Integer(a,hero,"heroEntityId")));
    }
    auto* boxed=Position(a,handle);if(!boxed)return false;position=PositionValue(a,boxed);
    if(auto* transform=Transform(a,handle))rotation=RotationValue(a,Get(a,transform,"rotation"));
    if(std::abs(position.x)+std::abs(position.z)<0.5f&&std::abs(position.y)<0.5f)
        if(auto* logic=MaybeGet(a,Entity(a,handle),"LogicPosition"))position=PositionValue(a,logic);
    return std::isfinite(position.x)&&std::isfinite(position.y)&&std::isfinite(position.z)&&
        (std::abs(position.x)+std::abs(position.z)>=0.5f||std::abs(position.y)>=0.5f);
}
inline bool LedgerPose(Access& a,Vec3& position,Quat& rotation) {
    auto* p=Vector(a,{});auto* q=Rotation(a,{});
    const auto ready=a.runtime.Value<bool>(Call(a,World(a,"positionMgr"),"TryGetLiveControlling","System.Boolean",
        {"UnityEngine.Vector3&","UnityEngine.Quaternion&"},{a.runtime.Payload(p),a.runtime.Payload(q)}));
    if(ready){position=PositionValue(a,p);rotation=RotationValue(a,q);}return ready;
}
inline void SeedPose(Access& a,const Vec3& position,const Quat& rotation,bool all_sources) {
    auto* manager=World(a,"positionMgr");auto* p=Vector(a,position);auto* q=Rotation(a,rotation);
    for(const auto name:{"LiveControlling","Mount","SwitchControl","ClientPostTransfer","ClientSceneBirth","ServerSceneBirth","ServerSync","Photo"}) {
        if(!all_sources&&std::string_view(name)!="LiveControlling"&&std::string_view(name)!="Mount"&&std::string_view(name)!="SwitchControl")continue;
        auto source=a.runtime.Enum("Azur.Gameplay.PlayerModule.EPosLedgerSource",name);
        Call(a,manager,"Set","System.Void",{"Azur.Gameplay.PlayerModule.EPosLedgerSource","UnityEngine.Vector3","UnityEngine.Quaternion"},
            {&source,a.runtime.Payload(p),a.runtime.Payload(q)});
    }
}
inline Object* Mount(Access& a) {
    auto* data=Get(a,MyPlayer(a),"mountData");if(!data)return nullptr;
    auto* mount=Entity(a,EntityById(a,static_cast<std::int32_t>(Integer(a,data,"mountEntityId"))));
    if(auto* sub=MaybeGet(a,mount,"MountEntityHandle"))if(auto* entity=Entity(a,sub))return entity;
    return mount;
}
inline bool NeedsRescue(const Vec3& current,const Vec3& target) {
    const auto x=current.x-target.x,y=current.y-target.y,z=current.z-target.z;
    return (std::abs(current.x)+std::abs(current.z)<8&&std::abs(current.y)<8)||x*x+y*y+z*z>36;
}
inline bool Rescue(Access& a,const Vec3& position,const Quat& rotation) {
    auto* mount=Mount(a);if(!mount)return false;
    auto* current=Position(a,mount);if(current&&!NeedsRescue(PositionValue(a,current),position))return true;
    auto* p=Vector(a,position);auto* q=Rotation(a,rotation);
    auto* cls=a.runtime.Api().v1.il2cpp_object_get_class(mount);
    if(const auto* method=a.runtime.TryMethod(cls,"SetPosition","System.Void",{"UnityEngine.Vector3"}))a.runtime.Invoke(method,mount,{a.runtime.Payload(p)});
    Set(a,mount,"LogicPosition",p);
    if(auto* transform=Transform(a,mount)){Set(a,transform,"position",p);Set(a,transform,"rotation",q);}
    current=Position(a,mount);return current&&!NeedsRescue(PositionValue(a,current),position);
}
struct Detached {CabbirdIl2CppGCHandleV1 transform{},parent{};};
inline std::vector<Detached> detached;
inline void RestoreDetached(Access& a) {
    while(!detached.empty()) {
        auto& row=detached.back();auto* transform=Target(a,row.transform);managed::Require(transform!=nullptr,"Detached rider transform unavailable");
        if(!Get(a,transform,"parent")){bool keep=true;Call(a,transform,"SetParent","System.Void",{"UnityEngine.Transform","System.Boolean"},{Target(a,row.parent),&keep});}
        Release(a,row.transform);Release(a,row.parent);detached.pop_back();
    }
}
inline void Detach(Access& a,Object* object) {
    auto* transform=Transform(a,object);if(!transform||!Get(a,transform,"parent"))return;
    for(const auto& row:detached)if(Target(a,row.transform)==transform)return;
    Detached row;try{row.transform=Retain(a,transform);row.parent=Retain(a,Get(a,transform,"parent"));detached.push_back(row);}
    catch(...){Release(a,row.transform);Release(a,row.parent);throw;}
    bool keep=true;Call(a,transform,"SetParent","System.Void",{"UnityEngine.Transform","System.Boolean"},{nullptr,&keep});
}
inline bool Flash(Access& a,bool shiny,bool star,std::int32_t color) {
    RestoreDetached(a);auto* player=MyPlayer(a);
    if(a.runtime.Value<bool>(Call(a,player,"GetPlayerIsMountTransitioning","System.Boolean")))return false;
    auto* mount=Mount(a);if(!mount)return false;auto* transform=Transform(a,mount);auto* go=GameObject(a,mount);
    auto* original_position=transform?Get(a,transform,"position"):nullptr;auto* original_rotation=transform?Get(a,transform,"rotation"):nullptr;
    try {
        auto* mount_data=Get(a,player,"mountData");Detach(a,EntityById(a,static_cast<std::int32_t>(Integer(a,mount_data,"riderEntityId"))));
        Detach(a,Call(a,player,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle"));
        if(star)Call(a,mount,"OnSetStarColor","System.Void",{"System.Int32"},{&color});
        if(shiny) {
            bool enabled=true;
            if(const auto* active=a.runtime.TryMethod(a.runtime.Api().v1.il2cpp_object_get_class(mount),"SetFlashEffectActive","System.Void",{"System.Boolean"}))
                a.runtime.Invoke(active,mount,{&enabled});
            auto* target=go;Object* fallback{};
            auto* children=Call(a,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type"},{a.runtime.SystemType("UnityEngine.SkinnedMeshRenderer")});
            for(auto* renderer:a.runtime.Items(children)) {
                if(!renderer)continue;auto* child=Get(a,renderer,"gameObject");if(!child||child==go)continue;
                auto name=a.values.Text(Get(a,child,"name"));std::transform(name.begin(),name.end(),name.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
                if(!fallback)fallback=child;
                if(name.find("saddle")==name.npos&&name.find("weapon")==name.npos){target=child;break;}
            }
            if(target==go&&fallback)target=fallback;
            Call(a,World(a,"petMgr"),"InitFlashEffectSync","UnityEngine.GameObject",{"UnityEngine.GameObject"},{target});
        }
    } catch(...) {try{RestoreDetached(a);}catch(...){}throw;}
    RestoreDetached(a);
    if(transform&&original_position) {
        const auto current=PositionValue(a,Get(a,transform,"position"));
        if(std::abs(current.x)+std::abs(current.z)<8&&std::abs(current.y)<8){Set(a,transform,"position",original_position);Set(a,transform,"rotation",original_rotation);Set(a,mount,"LogicPosition",original_position);}
    }
    return shiny||star;
}
inline bool Energy(Access& a,int mode,double dt) {
    auto* player=MyPlayer(a);Object* handle{};
    const auto formation_size=a.runtime.Items(Get(a,Formation(a),"posData")).size();
    for(std::int32_t slot=-1;slot<static_cast<std::int32_t>(formation_size)&&!handle;++slot) {
        auto* hero=FormationHero(a,player,slot);if(!hero)continue;
        auto* create=Get(a,hero,"createData");if(!create)continue;const auto guid=Integer(a,create,"petGuid");
        if(!CurrentLocalPet(a,guid))continue;
        const auto pet_id=static_cast<std::int32_t>(Integer(a,hero,"petEntityId"));const auto hero_id=static_cast<std::int32_t>(Integer(a,hero,"heroEntityId"));
        if(pet_id<=0||hero_id<=0)continue;
        auto* candidate=EntityById(a,pet_id);auto* entity=Entity(a,candidate);
        if(!a.runtime.Is(entity,a.runtime.Class("Lens.Gameplay.Modules.BigWorld.PetEntity")))continue;
        auto* data=Get(a,entity,"data");auto* construction=Get(a,data,"createPetData");
        if(Integer(a,construction,"uid")!=guid||Integer(a,construction,"heroEntityId")!=static_cast<std::uint32_t>(hero_id)||
            Integer(a,data,"entityId")!=static_cast<std::uint32_t>(pet_id))continue;
        if(Entity(a,Get(a,data,"heroEntity"))!=Entity(a,EntityById(a,hero_id)))continue;
        handle=candidate;
    }
    if(!handle)return false;auto* data=Get(a,Entity(a,handle),"data");auto* alive=Get(a,data,"aliveProperty");
    const auto break_type=a.runtime.Enum("Lens.Gameplay.Modules.BigWorld.EPetJoinStrikeType","Break");
    auto trigger=[&]{SetNumber(a,data,"jointStrikeCoolDownTime",0.0f);SetNumber(a,data,"existPetBreakTarget",true);SetNumber(a,data,"jointStrikeType",break_type);};
    if(mode==2){trigger();return true;}
    const auto current=a.runtime.Value<float>(Get(a,alive,"sp"));const auto maximum=a.runtime.Value<float>(Get(a,alive,"maxSp"));
    if(!(maximum>0))return false;bool force=true;float next=maximum;
    if(mode==0) {
        auto* battle=a.runtime.Method("Lens.Gameplay.Modules.BigWorld.BattleManager","IsInBattle","System.Boolean",{"Lens.Gameplay.Modules.BigWorld.EntityHandle"},true);
        bool in_battle=a.runtime.Value<bool>(a.runtime.Invoke(battle,nullptr,{handle}));auto* hero=MaybeGet(a,data,"heroEntity");
        if(!in_battle&&hero)in_battle=a.runtime.Value<bool>(a.runtime.Invoke(battle,nullptr,{hero}));if(!in_battle)return true;
        auto* target=Entity(a,MaybeGet(a,data,"lockTarget"));
        if(!target&&Entity(a,hero))target=Entity(a,MaybeGet(a,Get(a,Entity(a,hero),"data"),"lockTarget"));
        if(target) {
            auto* target_data=Get(a,target,"data");
            if(a.values.Boolean(MaybeGet(a,target_data,"IsWeaknessPointBreak"))||a.values.Boolean(MaybeGet(a,target_data,"IsInBreakCombineState")))trigger();
        }
        if(current>=maximum)return true;
        std::int32_t attribute=110;bool final=true;
        auto rate=a.runtime.Value<float>(Call(a,alive,"GetBattlePropertyCurrentValue","System.Single",
            {"System.Int32","System.Boolean","System.Collections.Generic.List<System.Int32>"},{&attribute,&final,nullptr}));
        if(!std::isfinite(rate)||rate<maximum*0.02f)rate=maximum*0.08f;
        next=std::min(maximum,current+rate*static_cast<float>(dt));
    }
    Call(a,alive,"SetSp","System.Void",{"System.Single","System.Boolean"},{&next,&force});return true;
}
}
