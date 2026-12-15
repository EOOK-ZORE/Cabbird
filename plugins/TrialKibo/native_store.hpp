#pragma once

// Included in the plugin namespace after its managed data helpers. No script
// source is produced: C++ owns all selection, construction and synchronization.
namespace native_trial {
namespace managed=cabbird::plugins::native;
using Values=cabbird::plugins::xlua::Values;
inline managed::Cache metadata;
struct Access {
    managed::Runtime runtime;
    Values values;
    explicit Access(Context& borrowed):runtime(borrowed.Extended(),&metadata),values(runtime){}
};
inline Object* First(const std::vector<Object*>& values){return values.empty()?nullptr:values.front();}
inline Object* PetStore(Access& access) {
    auto* store=access.values.GetGlobal("L_PetStore");
    if(!store)throw std::runtime_error("The current kibo store is unavailable");return store;
}
inline Object* PetList(Access& access,Object* store) {
    auto* list=access.values.Path(store,{"data","petList"});
    if(!list)throw std::runtime_error("The current kibo list is unavailable");return list;
}
inline Object* FindNumericKey(Values& values,Object* table,std::uint64_t id) {
    for(auto* key:values.Keys(table)) {
        const auto type=values.Type(key);
        if(type=="System.Double"||type=="System.Single"||type=="System.UInt64"||type=="System.Int64"||
            type=="System.UInt32"||type=="System.Int32")if(values.Integer(key)==id)return key;
    }
    return nullptr;
}
inline Object* NumericKey(Values& values,std::uint64_t id) {
    // Lua numeric indexes use exact numbers; large identifiers retain UInt64.
    return id<=9007199254740991ULL?values.Box<double>(static_cast<double>(id)):values.Box<std::uint64_t>(id);
}
inline void LogOptionalFailure(std::string_view operation,const std::exception& error) {
    g_files.LogWarning("TrialKibo: "+std::string(operation)+": "+error.what());
}
inline Object* GetNumeric(Values& values,Object* table,std::uint64_t id) {
    if(!table)return nullptr;
    if(auto* value=values.Get(table,NumericKey(values,id)))return value;
    // Older stores may expose their exact UInt64 index as boxed userdata.
    if(id<=9007199254740991ULL)if(auto* value=values.Get(table,values.Box<std::uint64_t>(id)))return value;
    auto* key=FindNumericKey(values,table,id);return key?values.Get(table,key):nullptr;
}
inline void SetNumeric(Values& values,Object* table,std::uint64_t id,Object* value) {
    auto* numeric=NumericKey(values,id);
    if(values.Get(table,numeric)){values.Set(table,numeric,value);return;}
    if(id<=9007199254740991ULL) {
        auto* exact=values.Box<std::uint64_t>(id);
        if(values.Get(table,exact)){values.Set(table,exact,value);return;}
    }
    auto* key=FindNumericKey(values,table,id);values.Set(table,key?key:NumericKey(values,id),value);
}
template<class T> void Number(Values& values,Object* table,std::string_view key,T value){values.Set(table,key,values.Box<T>(value));}
inline void Notify(Access& access,Object* store,std::uint64_t guid,std::uint32_t box) {
    auto& values=access.values;auto* events=values.Get(store,"event");auto* call=values.Get(store,"call");
    if(!events||!call)return;
    for(const auto name:{"refreshPet","refreshPetBox","refreshSinglePetBox","refreshPetDatas"}) {
        // A zero box requests a whole-cottage refresh, not a box at index zero.
        if(!box&&std::string_view(name)=="refreshSinglePetBox")continue;
        try {
        auto* event=values.Get(events,name);if(!event)continue;
        if(std::string_view(name)=="refreshPet") {
            // petState's refresh subscriber consumes a pet table, not its GUID.
            // A removed pet has no per-pet notification; whole-box events follow.
            auto* item=GetNumeric(values,PetList(access,store),guid);
            if(item)values.CallMethod(store,"call",{event,item});
        }
        else if(std::string_view(name)=="refreshSinglePetBox")values.CallMethod(store,"call",{event,values.Box<std::uint32_t>(box)});
        else values.CallMethod(store,"call",{event});
        } catch(const std::exception& error) {LogOptionalFailure(std::string("Notify ")+name,error);}
    }
}
inline Object* Genes(Values& values,const std::vector<Gene>& genes) {
    auto* result=values.NewTable();
    for(std::size_t i{};i<genes.size();++i) {
        auto* item=values.NewTable();Number(values,item,"gene_id",genes[i].id);Number(values,item,"gene_lv",genes[i].level);
        Number(values,item,"pos",genes[i].pos?genes[i].pos:static_cast<std::uint32_t>(i+1));
        SetNumeric(values,result,i+1,item);
    }
    return result;
}
inline Object* Comprehension(Values& values,const std::uint32_t* dimensions=nullptr) {
    const std::array<std::uint32_t,6> attributes{5,1,3,230,7,229};auto* result=values.NewTable();
    for(std::size_t i{};i<attributes.size();++i) {
        const auto level=dimensions&&dimensions[i]>=1&&dimensions[i]<=10?dimensions[i]:6U;auto* item=values.NewTable();
        Number(values,item,"attr_id",attributes[i]);Number(values,item,"cur_exp",0U);Number(values,item,"feed_fruit",false);
        Number(values,item,"init_level",level);Number(values,item,"level",level);
        Number(values,item,"value",(attributes[i]==7?160U:70U)+level*10U);SetNumeric(values,result,i+1,item);
    }
    return result;
}
inline void Synchronize(Access& access,std::uint64_t guid,std::uint64_t seed_guid,std::uint32_t config,
                       std::string_view name,std::uint32_t level,std::uint32_t rank,std::uint32_t feature,
                       std::uint32_t special,std::uint32_t box,std::uint32_t slot,const std::vector<Gene>& genes,
                       const std::function<void(Values&,Object*)>& customize={}) {
    auto& values=access.values;auto* store=PetStore(access);auto* list=PetList(access,store);
    auto* payload=values.NewTable();
    Number(values,payload,"guid",guid);Number(values,payload,"id",config);Number(values,payload,"petId",config);Number(values,payload,"config_id",config);
    Number(values,payload,"lv",level);Number(values,payload,"base_lv",level);Number(values,payload,"rank",rank);
    Number(values,payload,"feature",feature);Number(values,payload,"special",special);Number(values,payload,"box_id",box*100U+slot);
    values.Set(payload,"pet_name",values.String(name));
    for(const auto key:{"hero_id","exp","favor_val","daily_favor_count","color","color_mat_id","colorMatId","wear_skin_id",
        "gene_state","gene_value","ur_pos","speed","canteen_id","capacity_id","roulette_pos","show_build_guid","work_status",
        "work_build","work_start_time","auto_work_state","station_time","tour_state","card_index","enemy_type","enemyType","type","mutation_times"})Number(values,payload,key,0U);
    for(const auto key:{"is_lock","canNotRelease","work_pause","work_hungry"})Number(values,payload,key,false);
    for(const auto key:{"satiety","satiety_val"})Number(values,payload,key,100U);
    for(const auto key:{"favor_lv","stage","node"})Number(values,payload,key,1U);
    Number(values,payload,"catch_item",1000008U);Number(values,payload,"catch_level",level);Number(values,payload,"catchLevel",level);
    Number(values,payload,"grade",5000U+level*50U);
    auto* mutation=values.NewTable();Number(values,mutation,"gene_id",0U);Number(values,mutation,"pos",0U);values.Set(payload,"mutation_info",mutation);
    values.Set(payload,"gene_infos",Genes(values,genes));auto* comprehension=Comprehension(values);
    values.Set(payload,"comprehension",comprehension);values.Set(payload,"kibo_comprehension",comprehension);
    for(const auto key:{"skills","talent_ids","labor_info_list","daily_favor_info_list"})values.Set(payload,key,values.NewTable());
    if(customize)customize(values,payload);
    if(values.Get(store,"rsp_syncPet")) {
        auto* message=values.NewTable();auto* pets=values.NewTable();SetNumeric(values,pets,1,payload);
        values.Set(message,"pets",pets);Number(values,message,"is_init",false);
        // The original sync handler can fail in a UI subscriber after updating
        // petList. Inspect that result, or use the existing local clone below.
        try {values.CallMethod(store,"rsp_syncPet",{message});}
        catch(const std::exception& error) {LogOptionalFailure("Synchronize rsp_syncPet",error);}
    }
    auto* item=GetNumeric(values,list,guid);
    if(!item) {
        auto* seed=GetNumeric(values,list,seed_guid);
        if(!seed) {const auto keys=values.Keys(list);if(!keys.empty())seed=values.Get(list,keys.front());}
        if(!seed)throw std::runtime_error("No owned kibo is available to seed the local UI model");
        item=values.Clone(seed);
        for(auto* key:values.Keys(payload))values.Set(item,key,values.Get(payload,key));
        SetNumeric(values,list,guid,item);
    }
    Number(values,item,"box_id",box*100U+slot);
    if(customize)customize(values,item);
    auto* data=values.Get(store,"data");auto* boxes=values.Get(data,"petBoxList");auto* slots=GetNumeric(values,boxes,box);
    if(slots)SetNumeric(values,slots,slot,values.Box<std::uint64_t>(guid));
    if(auto* index=values.Get(data,"petBoxIndex")) {
        auto* location=values.NewTable();Number(values,location,"index",box);Number(values,location,"slot",slot);SetNumeric(values,index,guid,location);
    }
    Notify(access,store,guid,box);
}
}
