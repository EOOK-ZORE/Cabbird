#pragma once

namespace native_trial {
struct HeroBinding {std::uint64_t guid{};CabbirdIl2CppGCHandleV1 hero{};};
inline std::vector<HeroBinding> formation_heroes;
inline bool formation_refresh_pending{};
inline Object* FormationHero(Access& access,Object* player,std::int32_t slot=-1) {
    return slot<0?Call(access,player,"GetFormationHero","Azur.Gameplay.PlayerModule.FormationHero"):
        Call(access,player,"GetFormationHero","Azur.Gameplay.PlayerModule.FormationHero",{"System.Int32"},{&slot});
}
inline Object* Hero(Access& access,Object* player,std::uint64_t guid) {
    return Call(access,Get(access,player,"heroData"),"GetHero","Azur.Gameplay.PlayerModule.HeroData",{"System.UInt64"},{&guid});
}
inline void RefreshFormation(Access& access,bool dispatch) {
    auto* pm=World(access,"playerMgr");auto* adapter=Get(access,pm,"myPlayerUnitAdapter");bool immediate=true;
    Call(access,adapter,"RefreshFormation","System.Void",{"System.Action","System.Boolean"},{nullptr,&immediate});
    auto* fm=World(access,"formationMgr");Call(access,fm,"RefreshMyPlayerFormationData","System.Void");
    if(dispatch)Call(access,fm,"TempDispatchSwitchToFormation","System.Void",{"System.Boolean"},{&immediate});
}
inline void Equip(Access& access,const Job& job,std::uint64_t guid) {
    if(const auto* reason=LocalPublicationFailure(access,guid))throw std::runtime_error(std::string("The local kibo publication is unavailable: ")+reason);
    auto* item=Target(access,LocalPetById(guid)->item);
    auto& r=access.runtime;auto& v=access.values;auto* player=MyPlayer(access);auto* formation=Formation(access);
    auto* heroes=Get(access,formation,"posData");auto* pets=Get(access,formation,"petData");
    const auto positions=r.Items(heroes);const auto pet_slots=r.Items(pets);
    std::uint64_t hero_guid{};std::int32_t slot=-1;
    if(job.equip_slot>=1&&job.equip_slot<=positions.size()) {
        slot=static_cast<std::int32_t>(job.equip_slot-1);hero_guid=v.Integer(positions[static_cast<std::size_t>(slot)]);
    }
    if(!hero_guid) {
        auto* current=FormationHero(access,player);auto* data=Get(access,current,"createData");hero_guid=Integer(access,data,"heroGuid");
        for(std::size_t i{};i<positions.size();++i)if(v.Integer(positions[i])==hero_guid){slot=static_cast<std::int32_t>(i);break;}
    }
    managed::Require(hero_guid&&slot>=0&&static_cast<std::size_t>(slot)<pet_slots.size(),"The selected formation kibo slot is unavailable");
    auto* hero=Hero(access,player,hero_guid);managed::Require(hero!=nullptr,"The selected hero data is unavailable");
    if(std::none_of(formation_heroes.begin(),formation_heroes.end(),[&](const HeroBinding& row){return row.guid==hero_guid&&Target(access,row.hero)==hero;})) {
        auto retained=Retain(access,hero);try{formation_heroes.push_back({hero_guid,retained});}catch(...){Release(access,retained);throw;}
    }
    formation_refresh_pending=true;
    Assign(access,ChangeKind::List,pets,{},r.Box<std::uint64_t>(guid),slot);
    // GetWearPet prefers a nonzero trailPetId. Bind the field actually consumed
    // by formation rebuilding, retaining its current value for Stop/Restore.
    const auto binding=Integer(access,hero,"trailPetId")?"trailPetId":"petId";
    Assign(access,ChangeKind::Member,hero,binding,r.Box<std::uint64_t>(guid));
    auto* hero_store=v.GetGlobal("L_HeroStore");
    Object* local{};
    if(hero_store&&v.Get(hero_store,"getHero")) {
        try {local=First(v.CallMethod(hero_store,"getHero",{v.Box<std::uint64_t>(hero_guid)}));}
        catch(const std::exception& error) {LogOptionalFailure("Read hero UI mirror",error);}
    }
    // HeroData was already bound above. Only a Lua table needs separate aliases;
    // the store may return the managed HeroData itself instead of a Lua mirror.
    if(v.IsTable(local)) {
        Assign(access,ChangeKind::Table,local,"pet_id",v.Box<std::uint64_t>(guid));
        Assign(access,ChangeKind::Table,local,"petId",v.Box<std::uint64_t>(guid));
    }
    managed::Require(item!=nullptr,"The trial kibo UI data is unavailable");
    Assign(access,ChangeKind::Table,item,"hero_id",v.Box<std::uint64_t>(hero_guid));
    Assign(access,ChangeKind::Member,CsPet(access,guid),"heroId",r.Box<std::uint64_t>(hero_guid));
    // HeroCreateData is rebuilt from GetWearPet and returned to ClassManager's
    // pool. A GC handle cannot make that transient record a safe restore target.
    Event(access,"L_HeroStore","heroSync",v.Box<std::uint64_t>(hero_guid));Event(access,"L_HeroStore","refreshHero",v.Box<std::uint64_t>(hero_guid));
    Event(access,"L_PetStore","refreshPetCombindHero",v.Box<std::uint64_t>(guid));Event(access,"L_PetStore","refreshPet",item);
    auto* form_store=v.GetGlobal("L_FormationStore");auto* events=form_store?v.Get(form_store,"event"):nullptr;
    if(events&&v.Get(form_store,"call"))for(auto* key:v.Keys(events)) {
        if(v.Type(key)!="System.String")continue;const auto name=v.Text(key);
        if(name.find("Pet")!=name.npos||name.find("pet")!=name.npos||name.find("Refresh")!=name.npos||name.find("Update")!=name.npos)
            try {v.CallMethod(form_store,"call",{v.Get(events,key)});}
            catch(const std::exception& error) {LogOptionalFailure("Formation event "+name,error);}
    }
    auto* adapter=Get(access,World(access,"playerMgr"),"myPlayerUnitAdapter");
    bool immediate=true;
    Call(access,adapter,"RefreshFormation","System.Void",{"System.Action","System.Boolean"},{nullptr,&immediate});
    Call(access,adapter,"RecreateFormationEntity","System.Void",{"System.UInt64","System.UInt64","System.Action"},{&hero_guid,&guid,nullptr});
}
inline bool RestoreFormation(Access& access) {
    const bool changed=!formation_changes.empty()||!formation_heroes.empty()||formation_refresh_pending;
    RestoreChanges(access);
    while(!formation_heroes.empty()) {
        auto& row=formation_heroes.back();auto* player=MyPlayer(access);auto* hero=Hero(access,player,row.guid);
        // A different login or a server replacement owns the current model.
        // Restore retained instances, but never recreate another model's entity.
        if(hero==Target(access,row.hero)) {
            auto pet=access.runtime.Value<std::uint64_t>(Call(access,hero,"GetWearPet","System.UInt64"));auto id=row.guid;
            auto* adapter=Get(access,World(access,"playerMgr"),"myPlayerUnitAdapter");
            Call(access,adapter,"RecreateFormationEntity","System.Void",{"System.UInt64","System.UInt64","System.Action"},{&id,&pet,nullptr});
            Event(access,"L_HeroStore","heroSync",access.values.Box<std::uint64_t>(id));
        }
        Release(access,row.hero);formation_heroes.pop_back();
    }
    if(formation_refresh_pending){RefreshFormation(access,true);formation_refresh_pending=false;}
    return changed;
}
inline void RemoveStore(Access& access,const std::vector<std::uint64_t>& guids) {
    auto& v=access.values;
    for(const auto guid:guids) {
        const auto* record=LocalPetById(guid);if(!record)continue;
        if(DictGet(access,Target(access,record->owned),access.runtime.Box<std::uint64_t>(guid)))continue;
        auto* store=Target(access,record->store);auto* list=Target(access,record->list);auto* item=Target(access,record->item);
        if(!item||!Same(access,GetNumeric(v,list,guid),item))continue;
        auto* data=v.Get(store,"data");const bool same_list=Same(access,v.Get(data,"petList"),list);
        auto* indexes=same_list?v.Get(data,"petBoxIndex"):nullptr;auto* boxes=same_list?v.Get(data,"petBoxList"):nullptr;
        auto* location=GetNumeric(v,indexes,guid);
        if(location) {
            const auto box=v.Integer(v.Get(location,"index"));const auto slot=v.Integer(v.Get(location,"slot"));
            auto* slots=GetNumeric(v,boxes,box);
            if(slots&&v.Integer(GetNumeric(v,slots,slot))==guid)SetNumeric(v,slots,slot,v.Box<double>(0));
        }
        if(indexes)SetNumeric(v,indexes,guid,nullptr);SetNumeric(v,list,guid,nullptr);
        if(same_list)Notify(access,store,guid,0);
    }
}
inline void RemoveNativePets(Access& access) {
    while(!local_pets.empty()) {
        auto& row=local_pets.back();auto* dictionary=Target(access,row.dictionary);auto* key=access.runtime.Box<std::uint64_t>(row.guid);
        auto* current=DictGet(access,dictionary,key);
        managed::Require(!current||row.native||DictGet(access,Target(access,row.owned),key),"An interrupted local publication has no verified object identity");
        if(NativeOwned(access,row,current))access.runtime.Invoke(access.runtime.Method("System.Collections.IDictionary","Remove","System.Void",{"System.Object"}),dictionary,{key});
        Release(access,row.native);Release(access,row.dictionary);Release(access,row.owned);Release(access,row.store);Release(access,row.list);Release(access,row.item);
        local_pets.pop_back();
    }
}
}
