#pragma once

namespace native_trial {
inline std::vector<std::uint64_t> local_guids;
inline bool Local(std::uint64_t guid){return std::find(local_guids.begin(),local_guids.end(),guid)!=local_guids.end();}
struct LocalPet {
    std::uint64_t guid{};
    CabbirdIl2CppGCHandleV1 native{},dictionary{},owned{},store{},list{},item{};
};
inline std::vector<LocalPet> local_pets;
inline LocalPet* LocalPetById(std::uint64_t guid) {
    for(auto& pet:local_pets)if(pet.guid==guid)return &pet;return nullptr;
}
inline void BeginLocalPet(Access& access,std::uint64_t guid,Object* dictionary,Object* owned,Object* store,Object* list) {
    LocalPet row;row.guid=guid;
    try {
        row.dictionary=Retain(access,dictionary);row.owned=Retain(access,owned);row.store=Retain(access,store);row.list=Retain(access,list);
        local_pets.push_back(row);
    } catch(...) {Release(access,row.dictionary);Release(access,row.owned);Release(access,row.store);Release(access,row.list);throw;}
}
inline void CaptureNativePet(Access& access,std::uint64_t guid) {
    auto* row=LocalPetById(guid);managed::Require(row!=nullptr,"The local publication record is unavailable");
    if(row->native)return;
    auto* object=DictGet(access,Target(access,row->dictionary),access.runtime.Box<std::uint64_t>(guid));
    if(object) {
        managed::Require(access.runtime.Is(object,access.runtime.Class("Lens.Gameplay.UI.PetData"))&&Integer(access,object,"guid")==guid,
            "The published local kibo identity is unavailable");
        row->native=Retain(access,object);
    }
}
inline void CaptureUiPet(Access& access,std::uint64_t guid) {
    auto* row=LocalPetById(guid);managed::Require(row!=nullptr,"The local UI publication record is unavailable");
    if(!row->item)row->item=Retain(access,GetNumeric(access.values,Target(access,row->list),guid));
}
inline const char* NativeOwnershipFailure(Access& access,const LocalPet& row,Object* object) {
    if(!object)return "petDic no longer contains the local entry";
    if(object!=Target(access,row.native))return "petDic points to another object";
    if(DictGet(access,Target(access,row.owned),access.runtime.Box<std::uint64_t>(row.guid)))return "the GUID now exists in ownPetDic";
    return nullptr;
}
inline bool NativeOwned(Access& access,const LocalPet& row,Object* object){return NativeOwnershipFailure(access,row,object)==nullptr;}
inline bool Recyclable(Access& access,std::uint64_t guid) {
    const auto* row=LocalPetById(guid);if(!row||!row->item)return false;
    auto* current=DictGet(access,Target(access,row->dictionary),access.runtime.Box<std::uint64_t>(guid));
    return NativeOwned(access,*row,current)&&Same(access,GetNumeric(access.values,Target(access,row->list),guid),Target(access,row->item));
}
inline Object* CsPet(Access& access,std::uint64_t guid) {
    if(Local(guid)) {
        const auto* row=LocalPetById(guid);
        managed::Require(row!=nullptr,"The local publication record is unavailable");
        // Local clones are published only in petDic. The game's Lua getter is
        // not the owner of that publication and can return another model/null.
        auto* object=DictGet(access,Target(access,row->dictionary),access.runtime.Box<std::uint64_t>(guid));
        if(const auto* reason=NativeOwnershipFailure(access,*row,object))throw std::runtime_error(std::string("The local kibo data is unavailable: ")+reason);
        return object;
    }
    return First(access.values.CallMethod(PetStore(access),"getCsPetData",{access.values.Box<std::uint64_t>(guid)}));
}
inline const char* LocalPublicationFailure(Access& access,std::uint64_t guid) {
    const auto* row=LocalPetById(guid);if(!row||!Local(guid))return "the GUID is not registered as local";
    auto* store=PetStore(access);if(!Same(access,store,Target(access,row->store)))return "the active Lua pet store changed";
    auto* object=DictGet(access,Target(access,row->dictionary),access.runtime.Box<std::uint64_t>(guid));
    if(const auto* reason=NativeOwnershipFailure(access,*row,object))return reason;
    auto* list=PetList(access,store);
    if(!Same(access,list,Target(access,row->list)))return "the active petList table changed";
    auto* item=GetNumeric(access.values,list,guid);
    if(!item)return "petList no longer contains the local entry";
    if(!Same(access,item,Target(access,row->item)))return "the local petList entry points to another object";
    return nullptr;
}
inline bool CurrentLocalPet(Access& access,std::uint64_t guid){return LocalPublicationFailure(access,guid)==nullptr;}
inline Object* FreshMember(Access& access,Object* object,std::string_view name,Object* prototype=nullptr,bool copy_dictionary=false) {
    auto* original=Get(access,object,name);if(!prototype)prototype=original;
    managed::Require(prototype!=nullptr,"The local kibo collection type is unavailable");
    auto* result=access.runtime.New(access.runtime.Api().v1.il2cpp_object_get_class(prototype));
    if(copy_dictionary&&original)CopyDictionary(access,original,result);
    Set(access,object,name,result);return result;
}
inline void SyncCombat(Access& access,std::uint64_t guid,std::uint32_t level,const std::uint32_t* dimensions,
                       const std::vector<SkillEntry>& skills,const std::vector<Gene>& genes,
                       std::uint32_t stage,std::uint32_t node,std::uint32_t skin,const std::uint32_t* talents,
                       std::string_view name) {
    auto& r=access.runtime;auto& v=access.values;auto* pet=CsPet(access,guid);
    managed::Require(pet!=nullptr,"The local kibo C# data is unavailable");
    SetNumber(access,pet,"lv",level);SetNumber(access,pet,"baseLv",level);
    SetNumber(access,pet,"starSoulStage",stage);SetNumber(access,pet,"starSoulNode",node);SetNumber(access,pet,"wearSkinId",skin);
    if(!name.empty())Set(access,pet,"petName",r.String(name));
    if(auto* list=FreshMember(access,pet,"talentIds")) {
        if(talents)for(std::size_t i{};i<3;++i)if(talents[i])ListAdd(access,list,r.Box<std::uint32_t>(talents[i]));
    }
    constexpr std::array<std::uint32_t,6> attributes{5,1,3,230,7,229};
    std::array<std::uint32_t,6> levels{},amounts{};
    for(std::size_t i{};i<attributes.size();++i) {
        levels[i]=dimensions&&dimensions[i]>=1&&dimensions[i]<=10?dimensions[i]:6U;
        amounts[i]=(attributes[i]==7?160U:70U)+levels[i]*10U;
    }
    // GetClonePet is not assumed to deep-copy mutable proto/container children.
    // These records and collections are owned by the local clone exclusively.
    auto* comprehension=FreshMember(access,pet,"comprehension");
    for(std::size_t i{};i<attributes.size();++i) {
        auto* item=r.New("Protocal.Cs.Comprehension");SetNumber(access,item,"attrId",attributes[i]);
        SetNumber(access,item,"level",levels[i]);SetNumber(access,item,"initLevel",levels[i]);SetNumber(access,item,"value",amounts[i]);
        SetNumber(access,item,"curExp",0U);SetNumber(access,item,"feedFruit",false);ListAdd(access,comprehension,item);
    }
    Set(access,pet,"kibo_comprehension",comprehension);
    auto* gene_list=FreshMember(access,pet,"geneInfos");
    for(std::size_t i{};i<std::min<std::size_t>(4,genes.size());++i) {
        auto* gene=r.New("Lens.Gameplay.UI.CNewGeneInfo");
        SetNumber(access,gene,"geneId",genes[i].id);SetNumber(access,gene,"geneLv",genes[i].level);
        SetNumber(access,gene,"pos",genes[i].pos>=1&&genes[i].pos<=4?genes[i].pos:static_cast<std::uint32_t>(i+1));ListAdd(access,gene_list,gene);
    }
    constexpr std::string_view context_type="Lens.Gameplay.UI.PetAttrCalcContext";
    constexpr std::string_view contribution_type="Lens.Gameplay.UI.PetAttrContributions";
    constexpr std::string_view dictionary_type="System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.Modules.BigWorld.AttrInfo>";
    auto* context=r.Invoke(r.Method(context_type,"Create",context_type,{"Lens.Gameplay.UI.PetData"},true),nullptr,{pet});
    SetNumber(access,context,"lv",level);Set(access,context,"configId",Get(access,pet,"configId"));SetNumber(access,context,"isKiboArena",false);
    for(std::size_t i{};i<attributes.size();++i) {
        auto id=static_cast<std::int32_t>(attributes[i]);double factor=amounts[i]/100.0;
        Call(access,context,"SetComprehensionFactorOverride","System.Void",{"System.Int32","System.Double"},{&id,&factor});
    }
    auto* non_gene=r.New(contribution_type);auto* gene_only=r.New(contribution_type);auto* total=r.New(contribution_type);
    auto config=r.Value<std::int32_t>(Get(access,pet,"configId"));auto target_level=static_cast<std::int32_t>(level);bool arena=false;
    auto* base=r.Invoke(r.Method("Azur.Gameplay.Table.TDTemplateValueTable","GetPetConfigAtt","@ref",
        {"System.Int32","System.Int32","System.Boolean"},true),nullptr,{&config,&target_level,&arena});
    for(auto* key:r.Keys(base)) {
        auto id=r.Value<std::int32_t>(key);if(std::find(attributes.begin(),attributes.end(),static_cast<std::uint32_t>(id))!=attributes.end())continue;
        auto value=r.Value<float>(DictGet(access,base,key));
        for(auto* contribution:{non_gene,total})Call(access,contribution,"AddBase","System.Void",{"System.Int32","System.Single"},{&id,&value});
    }
    for(const auto provider:{"PetBaseAttrProvider","PetCatalogAttrProvider","PetStarSoulAttrProvider","PetGeneAttrProvider"}) {
        auto* instance=r.New("Lens.Gameplay.UI."+std::string(provider));
        auto* individual=std::string_view(provider)=="PetGeneAttrProvider"?gene_only:non_gene;
        for(auto* contribution:{individual,total})Call(access,instance,"Calculate","System.Void",
            {context_type,dictionary_type,contribution_type},{context,Get(access,contribution,"Attrs"),contribution});
    }
    auto* previous_attributes=Get(access,pet,"attrDict");
    FreshMember(access,pet,"attrDict");FreshMember(access,pet,"nonGeneAttrDict");FreshMember(access,pet,"geneAttrDict");
    FreshMember(access,pet,"localAttrDict",previous_attributes);
    Set(access,pet,"attrInfoCollection",r.New("Azur.Gameplay.PlayerModule.AttrInfoCollectionData"));
    auto* all=Get(access,total,"Attrs");const auto count=r.Keys(all).size();
    if(count) {
        CopyDictionary(access,all,Get(access,pet,"attrDict"));
        CopyDictionary(access,Get(access,non_gene,"Attrs"),Get(access,pet,"nonGeneAttrDict"));
        CopyDictionary(access,Get(access,gene_only,"Attrs"),Get(access,pet,"geneAttrDict"));
        auto* local=Get(access,pet,"localAttrDict");if(local)CopyDictionary(access,all,local);else Set(access,pet,"localAttrDict",all);
    } else if(r.Keys(Get(access,pet,"attrDict")).empty()) {
        Object* best{};std::uint64_t best_level{};auto* list=PetList(access,PetStore(access));
        for(auto* key:v.Keys(list)) {
            const auto donor_guid=v.Integer(key);if(donor_guid==guid||Local(donor_guid))continue;
            auto* donor=CsPet(access,donor_guid);if(!donor||r.Keys(Get(access,donor,"attrDict")).empty())continue;
            const auto donor_level=Integer(access,donor,"lv");if(!best||donor_level>best_level){best=donor;best_level=donor_level;}
        }
        managed::Require(best!=nullptr,"No official attributes or owned kibo donor are available");
        CopyDictionary(access,Get(access,best,"attrDict"),Get(access,pet,"attrDict"));
    }
    Call(access,Get(access,pet,"attrInfoCollection"),"SetAttrInfoes","System.Void",{dictionary_type},{Get(access,pet,"attrDict")});
    SetNumber(access,pet,"hasServerAttr",true);SetNumber(access,pet,"attrDirty",false);
    auto* inherent=FreshMember(access,pet,"inherentSkills");auto* slots=FreshMember(access,pet,"petSlotInfo");
    auto* skill_levels=FreshMember(access,pet,"skillDic",nullptr,true);
    if(!skills.empty()) {
        for(auto* dictionary:{inherent,slots})r.Invoke(r.Method("System.Collections.IDictionary","Clear","System.Void"),dictionary);
        for(const auto& skill:skills) {
            const auto slot=skill.slot;
            if(!(slot==1||slot==2||slot==205||slot==206||(slot>=501&&slot<=508)||slot==601||slot==602||slot==604))continue;
            auto* entry=r.New("Lens.Gameplay.Modules.BigWorld.InjectData.SkillInfo");
            const auto bonus=slot==1||slot==2||slot==206||slot==601?StarSoulSkillBonus(stage,node):0U;
            const auto skill_level=(skill.level?skill.level:1U)+bonus;
            SetNumber(access,entry,"skillId",skill.id);SetNumber(access,entry,"skillSlot",slot);SetNumber(access,entry,"level",skill_level);SetNumber(access,entry,"type",0);
            DictSet(access,inherent,r.Box<std::int32_t>(static_cast<std::int32_t>(skill.id)),entry);
            DictSet(access,slots,r.Box<std::int32_t>(static_cast<std::int32_t>(slot)),entry);
            DictSet(access,skill_levels,r.Box<std::int32_t>(static_cast<std::int32_t>(skill.id)),r.Box<std::int32_t>(static_cast<std::int32_t>(skill_level)));
        }
    }
    Notify(access,PetStore(access),guid,0);
}
}
