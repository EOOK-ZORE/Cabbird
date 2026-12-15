// Included by world.cpp inside its private namespace; shares the managed ABI helpers.
namespace local_tuning {
using Root = std::unique_ptr<ManagedRoot>;
Root Keep(ManagedObject* object) { return std::make_unique<ManagedRoot>(*api, object); }
ManagedObject* Value(const Root& root) { return root ? root->Get() : nullptr; }

struct Bindings {
    void *module_info{}, *module{}, *collection{}, *attr_proto{}, *sub_proto{}, *fight_attr{}, *attr_one{};
    void *modules{}, *submodules{}, *hero_modules{}, *combat{}, *display{}, *special{}, *basic_type{}, *duel_manager{};
    const void *populate_base{}, *populate_attr{}, *properties{}, *pack{}, *sync_attrs{};
    const void *hero_entity{}, *set_level{}, *in_duel{}, *nest_coop{};
    void *hero_manager{}, *runes{}, *systems{}, *skills{}, *preview{}, *preview_config{}, *preview_systems{};
    const void *rank_rows{}, *rank_value{}, *rank_limit{}, *rank_items{}, *rank_properties{}, *rune_table{}, *rune_skills{}, *system_skills{}, *sync_skills{};
} t;
struct Record {
    Root hero, original_combat, original_display, applied_combat, applied_display, entity, synced_combat;
    Root original_runes, applied_runes, original_systems, applied_systems, original_skills, applied_skills, synced_skills;
    std::uint32_t level{}, applied_level{}, rank{}, applied_rank{};
    bool dirty{true}, overlaid{}, max_rank{};
};
std::vector<std::unique_ptr<Record>> records;
MethodHook base_hook, attr_hook;
using Populate = void(*)(ManagedObject*, ManagedObject*, const void*);
Populate original_base{}, original_attr{};

void Bind() {
    if (Ready() && RankReady()) return;
    auto* hero = Class("Azur.Gameplay.PlayerModule", "HeroData");
    t.module_info = Class("Azur.Gameplay.PlayerModule", "AttrModuleInfo");
    t.module = Class("Azur.Gameplay.PlayerModule", "AttrModule");
    t.collection = Class("Azur.Gameplay.PlayerModule", "AttrInfoCollectionData");
    t.attr_proto = Class("Protocal.Cs", "HeroAttrInfo");
    t.sub_proto = Class("Protocal.Cs", "HeroAttrSubModuleInfo");
    t.fight_attr = Class("Protocal.Cs", "FightAttr");
    t.attr_one = Class("Protocal.Cs", "FightAttrOne");
    t.basic_type = api->FindField(Class("Protocal.Cs", "HeroAttrModuleType"), "HamtHeroBasic", "@enum32", true);
    t.modules = Field(t.module_info, "<moduels>k__BackingField");
    t.submodules = Field(t.module, "<subModules>k__BackingField");
    t.hero_modules = Field(hero, "attrModuleInfo");
    t.combat = Field(hero, "attrInfoCollection"); t.display = Field(hero, "displayAttrInfoCollection");
    auto* table = Class("Azur.Gameplay.Table", "TDHeroTable");
    t.special = Field(table, "SpecialAttList", true);
    t.properties = Method(table, "GetHeroConfigProperty", {"System.Int32", "System.Int32", "System.Int32"}, "@ref", true);
    t.pack = Method(Class("Lens.Gameplay.UI.Util", "GameUtil"), "PackHeroAttrModules",
        {"Azur.Gameplay.PlayerModule.AttrModuleInfo", "@ref", "@ref", "System.Boolean"}, "System.Void", true);
    t.sync_attrs = Method(Class("Lens.Gameplay.Modules.BigWorld", "EntityServerDataSyncUtility"), "SyncAttrDatas",
        {"System.Int32", "@ref"}, "System.Void", true);
    t.in_duel = Method(Class("Lens.Gameplay.Modules.BigWorld", "KiboDuelAPI"), "IsInKiBoDuel", {}, "System.Boolean", true);
    t.duel_manager = Field(Class("Lens.Gameplay.Modules.Azur", "AzurWorld"), "<KiboDuelSystemMgr>k__BackingField", true);
    t.nest_coop = Method(Class("Lens.Gameplay.KiboDuel", "KiboDuelSystemManager"), "get_isNestCoop", {}, "System.Boolean");
    t.hero_entity = Method(Class("Lens.Gameplay.Modules.BigWorld", "EntityManager"), "GetHeroByUUID", {"System.UInt64"}, "@ref", true);
    t.set_level = Method(Class("Lens.Gameplay.Modules.BigWorld", "BaseData"), "SetLevel", {"System.Int32"}, "System.Void");
    t.populate_base = Method(hero, "Populate", {"Protocal.Cs.HeroItemInfo"}, "System.Void");
    t.populate_attr = Method(hero, "Populate", {"Protocal.Cs.HeroAttrInfo"}, "System.Void");
    auto* manager = Class("Azur.Gameplay.PlayerModule", "HeroManager");
    auto* ranks = Class("Azur.Gameplay.Table", "TDTalentRankTable");
    auto* rank = Class("Azur.Gameplay.Table", "TDTalentRank");
    t.hero_manager = Field(Class("Lens.Gameplay.Modules.Azur", "AzurWorld"), "<heroMgr>k__BackingField", true);
    t.runes = Field(hero, "runeIds"); t.systems = Field(hero, "systemSkillLevel"); t.skills = Field(hero, "skillDic");
    t.preview = Class("Azur.Gameplay.PlayerModule", "HeroPreviewData");
    t.preview_config = api->FindField(t.preview, "configId", "System.Int32", false);
    t.preview_systems = Field(t.preview, "systemSkillLevel");
    t.rank_rows = Method(ranks, "GetTalentRankTplsByHeroId", {"System.Int32"}, "@ref", true);
    t.rank_value = Method(rank, "get_rank", {}, "System.Int32");
    t.rank_limit = Method(rank, "get_rankLevelLimit", {}, "System.Int32");
    t.rank_items = Method(rank, "get_rankBreakthroughItem", {}, "@ref");
    t.rank_properties = Method(manager, "GetHeroStarGiftByHeroIdAndRank", {"System.Int32", "System.Int32", "@ref"}, "@ref");
    t.rune_table = Method(Class("Azur.Gameplay.Table", "TDTalentRuneTable"), "GetData", {"System.Int32", "System.Boolean"}, "Azur.Gameplay.Table.TDTalentRune", true);
    t.rune_skills = Method(Class("Azur.Gameplay.Table", "TDTalentRune"), "get_runeSkill", {}, "@ref");
    t.system_skills = Method(manager, "GetHeroAllSystemSkills", {"Azur.Gameplay.PlayerModule.HeroPreviewData"}, "@ref");
    t.sync_skills = Method(Class("Lens.Gameplay.Modules.BigWorld", "EntityServerDataSyncUtility"), "SyncServerSkillLevel",
        {"System.Int32", "System.Collections.Generic.Dictionary<System.Int32,System.Int32>"}, "System.Void", true);
}
bool Ready() {
    return t.module_info && t.module && t.collection && t.attr_proto && t.sub_proto && t.fight_attr && t.attr_one && t.basic_type &&
        t.modules && t.submodules && t.hero_modules && t.combat && t.display && t.special && t.properties &&
        t.pack && t.sync_attrs && t.hero_entity && t.set_level && t.populate_base && t.populate_attr &&
        sb.handle_entity && sb.entity_data && sb.hero_guid && sb.hero_config && sb.alive_guid && t.in_duel && t.duel_manager && t.nest_coop;
}
bool RankReady() {
    return Ready() && t.hero_manager && t.runes && t.systems && t.skills && t.preview && t.preview_config && t.preview_systems &&
        t.rank_rows && t.rank_value && t.rank_limit && t.rank_items && t.rank_properties && t.rune_table && t.rune_skills && t.system_skills && t.sync_skills;
}
Record* Find(ManagedObject* hero) {
    for (auto& record : records) if (Value(record->hero) == hero) return record.get();
    return nullptr;
}
ManagedObject* Baseline(ManagedObject* hero, void* field) {
    if (auto* r = Find(hero); r && r->overlaid) {
        if (field == t.combat) return Value(r->original_combat);
        if (field == t.display) return Value(r->original_display);
        if (field == t.systems) return Value(r->original_systems);
        if (field == t.skills) return Value(r->original_skills);
        if (field == t.runes) return Value(r->original_runes);
    }
    return Read(hero, field);
}
void Capture(Record& r) {
    auto* hero = Value(r.hero);
    r.level = Read32(hero, sb.hero_stats[0]);
    r.rank = Read32(hero, sb.hero_stats[1]);
    r.original_combat = Keep(Read(hero, t.combat)); r.original_display = Keep(Read(hero, t.display));
    r.original_runes = Keep(Read(hero, t.runes)); r.original_systems = Keep(Read(hero, t.systems)); r.original_skills = Keep(Read(hero, t.skills));
    r.overlaid = false; r.dirty = true;
    for (auto& [guid, trial] : virtual_heroes::created) {
        (void)guid;
        if (Value(trial.attribute_source) != hero) continue;
        auto* dependent = Value(trial.object);
        if (!dependent) continue;
        api->field_set_value(dependent, t.hero_modules, Read(hero, t.hero_modules));
        if (auto* local = Find(dependent)) {
            local->original_combat = Keep(Value(r.original_combat)); local->original_display = Keep(Value(r.original_display));
            local->original_systems = Keep(Value(r.original_systems));
            local->dirty = true;
        } else {
            api->field_set_value(dependent, t.combat, Value(r.original_combat));
            api->field_set_value(dependent, t.display, Value(r.original_display));
            if (t.systems) api->field_set_value(dependent, t.systems, Value(r.original_systems));
        }
    }
}
// Restore local growth fields and private caches
// before native synchronization, then refresh after all native callers return.
void BeforePopulate(Record& r) {
    if (!r.overlaid) return;
    auto* hero = Value(r.hero);
    const auto lv = Read32(hero, sb.hero_stats[0]);
    if (lv == r.applied_level) api->field_set_value(hero, sb.hero_stats[0], &r.level); else r.level = lv;
    const auto rank = Read32(hero, sb.hero_stats[1]);
    if (rank == r.applied_rank) api->field_set_value(hero, sb.hero_stats[1], &r.rank); else r.rank = rank;
    for (const auto& fields : {std::tuple{t.runes, &r.original_runes, &r.applied_runes},
                              std::tuple{t.systems, &r.original_systems, &r.applied_systems},
                              std::tuple{t.skills, &r.original_skills, &r.applied_skills}}) {
        auto [field, original, applied] = fields;
        if (!field) continue;
        if (Read(hero, field) == Value(*applied)) api->field_set_value(hero, field, Value(*original));
        else *original = Keep(Read(hero, field));
    }
    if (Read(hero, t.combat) == Value(r.applied_combat)) api->field_set_value(hero, t.combat, Value(r.original_combat));
    else r.original_combat = Keep(Read(hero, t.combat));
    if (Read(hero, t.display) == Value(r.applied_display)) api->field_set_value(hero, t.display, Value(r.original_display));
    else r.original_display = Keep(Read(hero, t.display));
    r.overlaid = false;
    r.dirty = true;
}
void PopulateHook(MethodHook& hook, Populate original, ManagedObject* hero, ManagedObject* data, const void* method) {
    const auto passthrough = [&] { if (original) original(hero, data, method); };
    if (!hook.MatchesMethod(method) || !api || !api->RunHook(hook, [&] {
        CallbackLease lease;
        if (!api->IsGameThread()) { passthrough(); return; }
        if (auto* r = Find(hero)) BeforePopulate(*r);
        passthrough();
        if (auto* r = Find(hero)) Capture(*r);
    }, passthrough)) passthrough();
}
void BaseHook(ManagedObject* hero, ManagedObject* data, const void* method) { PopulateHook(base_hook, original_base, hero, data, method); }
void AttrHook(ManagedObject* hero, ManagedObject* data, const void* method) { PopulateHook(attr_hook, original_attr, hero, data, method); }
bool Install(std::string& error) {
    if (!Ready()) { error = "Local hero growth metadata is unavailable"; return false; }
    if (!base_hook.Healthy() || !attr_hook.Healthy()) { error = "Hero growth synchronization hook coverage was lost"; return false; }
    if (!base_hook.Installed() && !base_hook.Install(*api, t.populate_base, reinterpret_cast<void*>(&BaseHook), reinterpret_cast<void**>(&original_base), error)) return false;
    return attr_hook.Installed() || attr_hook.Install(*api, t.populate_attr, reinterpret_cast<void*>(&AttrHook), reinterpret_cast<void**>(&original_attr), error);
}

ManagedObject* CopyMap(ManagedObject* source, std::string& error) {
    auto* copy = virtual_heroes::New(api->object_get_class(source), error);
    if (!copy) return nullptr;
    ManagedRoot root(*api, copy);
    const auto* add = Method(api->object_get_class(copy), "Add", {"System.Int32", "@ref"}, "System.Void");
    if (!virtual_heroes::Pairs(source, [&](ManagedObject* pair) {
        auto key = virtual_heroes::Id(pair, "Key", error);
        auto* value = virtual_heroes::Get(pair, "Value", "@ref", error);
        void* args[]{&key, value}; Call(add, copy, args, error); return error.empty();
    }, error)) return nullptr;
    return copy;
}
using Deltas = std::unordered_map<std::uint32_t, std::int64_t>;
bool PropertyDelta(ManagedObject* properties, int sign, Deltas& delta, std::string& error) {
    ManagedRoot root(*api, properties);
    auto* special = ReadStatic(t.special); ManagedRoot special_root(*api, special);
    if (!special) { error = "Hero attribute units are unavailable"; return false; }
    const auto* contains = Method(api->object_get_class(special), "Contains", {"System.Int32"}, "System.Boolean");
    return virtual_heroes::Pairs(properties, [&](ManagedObject* pair) {
        auto id = virtual_heroes::Id(pair, "Key", error);
        auto* value = virtual_heroes::Get(pair, "Value", "System.Single", error);
        if (!value || !error.empty()) return false;
        float number{}; std::memcpy(&number, api->object_unbox(value), sizeof(number));
        void* key[]{&id}; bool scaled{};
        if (!Boolean(Call(contains, special, key, error), scaled) || !error.empty()) return false;
        // FightAttr stores percentage units as integers scaled by 10000.
        delta[id] += sign * std::llround(static_cast<double>(number) * (scaled ? 10000.0 : 1.0));
        return true;
    }, error);
}
bool LevelDelta(std::uint32_t config, std::uint32_t from, std::uint32_t to, std::uint32_t rank, Deltas& delta, std::string& error,
                std::uint32_t source_config, std::uint32_t source_rank) {
    if (!source_config) source_config = config;
    if (from == to && source_rank == rank && source_config == config) return true;
    for (int sign : {-1, 1}) {
        auto level = sign < 0 ? from : to;
        auto current_config = sign < 0 ? source_config : config;
        auto current_rank = sign < 0 ? source_rank : rank;
        void* args[]{&current_config, &level, &current_rank}; auto* properties = Call(t.properties, nullptr, args, error);
        if (!properties || !error.empty()) return false;
        if (!PropertyDelta(properties, sign, delta, error)) return false;
    }
    return true;
}
bool BuildCollections(Record& r, const Deltas& delta, Root& combat, Root& display, std::string& error) {
    auto* source = Read(Value(r.hero), t.hero_modules);
    if (!source) { error = "Hero attribute modules have not loaded"; return false; }
    ManagedRoot source_root(*api, source);
    auto* original_modules = Read(source, t.modules);
    if (!original_modules) { error = "Hero attribute modules are empty"; return false; }
    auto* modules = CopyMap(original_modules, error); if (!modules) return false;
    ManagedRoot modules_root(*api, modules);
    // Keep all server modules intact. Append a delta to a private copy of the
    // basic module, then use the native packer for percentages and extra values.
    std::int32_t basic{}; api->field_static_get_value(t.basic_type, &basic);
    void* key[]{&basic}; auto* mk = api->object_get_class(modules);
    bool exists{}; Boolean(Call(Method(mk, "ContainsKey", {"System.Int32"}, "System.Boolean"), modules, key, error), exists);
    auto* original = exists ? Call(Method(mk, "get_Item", {"System.Int32"}, "@ref"), modules, key, error) : nullptr;
    ManagedRoot original_root(*api, original);
    auto* module = api->object_new(t.module); if (!module) { error = "Local attribute module allocation failed"; return false; }
    ManagedRoot module_root(*api, module);
    Call(Method(t.module, ".ctor", {"System.Int32"}, "System.Void"), module, key, error);
    auto* submodules = original ? CopyMap(Read(original, t.submodules), error) : Read(module, t.submodules);
    if (!submodules || !error.empty()) return false;
    ManagedRoot submodules_root(*api, submodules); api->field_set_value(module, t.submodules, submodules);
    std::uint32_t sub_id{};
    if (!virtual_heroes::Pairs(submodules, [&](ManagedObject* pair) {
        sub_id = (std::max)(sub_id, virtual_heroes::Id(pair, "Key", error) + 1); return error.empty();
    }, error)) return false;
    auto* sub = virtual_heroes::New(t.sub_proto, error); if (!sub) return false;
    ManagedRoot sub_root(*api, sub);
    auto* attrs = virtual_heroes::New(t.fight_attr, error); if (!attrs) return false;
    ManagedRoot attrs_root(*api, attrs);
    auto* list = virtual_heroes::Get(attrs, "attrs", "@ref", error); if (!list) return false;
    ManagedRoot list_root(*api, list);
    const auto* add = Method(api->object_get_class(list), "Add", {"Protocal.Cs.FightAttrOne"}, "System.Void");
    for (const auto& entry : delta) {
        auto id = entry.first; auto amount = entry.second;
        if (!amount) continue;
        auto* one = virtual_heroes::New(t.attr_one, error); if (!one) return false;
        ManagedRoot one_root(*api, one);
        virtual_heroes::Put(one, "attrId", "System.Int32", &id, error);
        virtual_heroes::Put(one, "attrVal", "System.Int64", &amount, error);
        void* args[]{one}; Call(add, list, args, error);
        if (!error.empty()) return false;
    }
    virtual_heroes::Put(sub, "subModuleId", "System.UInt32", &sub_id, error);
    virtual_heroes::Put(sub, "attrs", "Protocal.Cs.FightAttr", attrs, error);
    void* sub_args[]{&sub_id, sub};
    Call(Method(api->object_get_class(submodules), "Add", {"System.Int32", "@ref"}, "System.Void"), submodules, sub_args, error);
    void* module_args[]{&basic, module};
    Call(Method(mk, "set_Item", {"System.Int32", "@ref"}, "System.Void"), modules, module_args, error);
    auto* empty = virtual_heroes::New(t.attr_proto, error); if (!empty) return false;
    ManagedRoot empty_root(*api, empty);
    auto* local = api->object_new(t.module_info); if (!local) { error = "Local attribute container allocation failed"; return false; }
    ManagedRoot local_root(*api, local); void* ctor_args[]{empty};
    Call(Method(t.module_info, ".ctor", {"Protocal.Cs.HeroAttrInfo"}, "System.Void"), local, ctor_args, error);
    api->field_set_value(local, t.modules, modules);
    combat = Keep(virtual_heroes::New(t.collection, error)); display = Keep(virtual_heroes::New(t.collection, error));
    if (!Value(combat) || !Value(display) || !error.empty()) return false;
    auto* dictionary = virtual_heroes::Get(Value(combat), "attrDic", "@ref", error);
    if (!dictionary || !error.empty()) return false;
    auto* dictionary_class = api->object_get_class(dictionary);
    auto* combat_dic = virtual_heroes::New(dictionary_class, error);
    ManagedRoot combat_dic_root(*api, combat_dic);
    auto* display_dic = virtual_heroes::New(dictionary_class, error);
    ManagedRoot display_dic_root(*api, display_dic);
    if (!combat_dic || !display_dic || !error.empty()) return false;
    bool skill_attributes = true; void* pack_args[]{local, combat_dic, display_dic, &skill_attributes};
    Call(t.pack, nullptr, pack_args, error);
    void* combat_args[]{combat_dic}; void* display_args[]{display_dic};
    const auto* set = Method(t.collection, "SetAttrInfoes", {"@ref"}, "System.Void");
    Call(set, Value(combat), combat_args, error); Call(set, Value(display), display_args, error);
    return error.empty();
}

#include "world_talent.hpp"

bool SyncEntity(Record& r, std::uint32_t level, ManagedObject* combat, ManagedObject* skills, std::string& error) {
    // Match HeroStore.SyncHeroDataToEntity's mode boundary. Duel/co-op entities
    // have their own attribute source and must not consume the world overlay.
    if (True(t.in_duel, nullptr, error)) { r.entity.reset(); return true; }
    if (!error.empty()) return false;
    auto* duel_manager = ReadStatic(t.duel_manager);
    if (!duel_manager || True(t.nest_coop, duel_manager, error)) { r.entity.reset(); return error.empty(); }
    if (!error.empty()) return false;
    auto guid = Read64(Value(r.hero), sb.hero_guid); void* args[]{&guid};
    auto* handle = Call(t.hero_entity, nullptr, args, error); if (!handle || !error.empty()) return error.empty();
    ManagedRoot handle_root(*api, handle);
    auto* entity = Call(sb.handle_entity, handle, nullptr, error); if (!entity || !error.empty()) { r.entity.reset(); return error.empty(); }
    ManagedRoot entity_root(*api, entity);
    auto* data = Read(entity, sb.entity_data);
    if (!data) return true;
    auto* hero_class = Class("Lens.Gameplay.Modules.BigWorld", "HeroData");
    auto* actual_class = api->object_get_class(data);
    while (actual_class && actual_class != hero_class) actual_class = api->class_get_parent(actual_class);
    if (!actual_class) return true;
    ManagedRoot data_root(*api, data);
    if (Read64(data, sb.alive_guid) != guid || virtual_heroes::Id(data, "configId", error) != Read32(Value(r.hero), sb.hero_config)) return error.empty();
    if (virtual_heroes::Id(data, "level", error) != level) { void* level_args[]{&level}; Call(t.set_level, data, level_args, error); }
    const bool changed_entity = entity != Value(r.entity);
    if (changed_entity || combat != Value(r.synced_combat) || r.dirty) {
        if (!combat) { error = "Hero combat attributes are unavailable"; return false; }
        auto id = virtual_heroes::Id(data, "entityId", error);
        // ToList, rather than reinitializing the entity, preserves live actions,
        // skill levels, current HP and the dynamic buff/effect state.
        auto* list = Call(Method(t.collection, "ToList", {}, "@ref"), combat, nullptr, error);
        ManagedRoot list_root(*api, list); void* sync_args[]{&id, list};
        Call(t.sync_attrs, nullptr, sync_args, error);
        if (!error.empty()) return false;
        r.entity = Keep(entity); r.synced_combat = Keep(combat);
    }
    if ((r.max_rank || Value(r.synced_skills)) && t.sync_skills && skills &&
        (changed_entity || skills != Value(r.synced_skills) || r.dirty)) {
        auto id = virtual_heroes::Id(data, "entityId", error); void* skill_args[]{&id, skills};
        Call(t.sync_skills, nullptr, skill_args, error);
        if (!error.empty()) return false;
        r.synced_skills = r.max_rank ? Keep(skills) : Root{};
    }
    return true;
}
bool Update(Record& r, std::string& error) {
    auto* hero = Value(r.hero);
    if (r.overlaid && Read32(hero, sb.hero_stats[0]) != r.applied_level) {
        r.level = Read32(hero, sb.hero_stats[0]);
        r.dirty = true;
    }
    if (r.overlaid && Read32(hero, sb.hero_stats[1]) != r.applied_rank) {
        r.rank = Read32(hero, sb.hero_stats[1]); r.dirty = true;
    }
    const auto level = hero_max_level ? (std::max)(r.level, settings::kMaxLevel) : r.level;
    const auto config = Read32(hero, sb.hero_config);
    auto rank = r.rank;
    if (hero_max_rank) {
        if (!r.dirty && r.max_rank && r.applied_level == level) rank = r.applied_rank;
        else if (!RankLimit(config, level, r.rank, rank, error)) return false;
    }
    const bool rebuild = r.dirty || r.max_rank != hero_max_rank || r.applied_rank != rank || r.applied_level != level;
    if (rebuild) {
        Deltas delta;
        auto source_config = config, source_level = r.level, source_rank = r.rank;
        auto* source_runes = Value(r.original_runes);
        // Trial records borrow server modules from a template. Their configured
        // integers are not the level/grade that produced those borrowed modules.
        const auto trial = virtual_heroes::created.find(Read64(hero, sb.hero_guid));
        if (trial != virtual_heroes::created.end()) {
            auto* source = Value(trial->second.attribute_source);
            if (!source) { error = "Trial hero attribute source is unavailable"; return false; }
            source_config = Read32(source, sb.hero_config);
            if (auto* baseline = Find(source)) {
                source_level = baseline->level; source_rank = baseline->rank; source_runes = Value(baseline->original_runes);
            } else {
                source_level = Read32(source, sb.hero_stats[0]); source_rank = Read32(source, sb.hero_stats[1]); source_runes = Read(source, t.runes);
            }
        }
        if ((hero_max_level || hero_max_rank) && !LevelDelta(config, source_level, level, rank, delta, error, source_config, source_rank)) return false;
        Root runes = Keep(Value(r.original_runes)), systems = Keep(Value(r.original_systems)), skills = Keep(Value(r.original_skills));
        if (hero_max_rank) {
            if (!FullRankRunes(config, rank, runes, error)) return false;
            if (!TalentProperties(source_config, source_rank, source_runes, -1, delta, error) ||
                !TalentProperties(config, rank, Value(runes), 1, delta, error) ||
                !TalentSkills(r, config, rank, Value(runes), source_config, source_rank, source_runes, systems, skills, error)) return false;
        }
        Root combat, display;
        if (std::any_of(delta.begin(), delta.end(), [](const auto& entry) { return entry.second != 0; })) {
            if (!BuildCollections(r, delta, combat, display, error)) return false;
        } else { combat = Keep(Value(r.original_combat)); display = Keep(Value(r.original_display)); }
        if (!Value(combat)) { error = "Hero attributes have not loaded"; return false; }
        // Commit only after both new caches are complete. Never mutate a cache
        // shared with a server record or a synthetic hero's template.
        r.applied_combat = std::move(combat); r.applied_display = std::move(display);
        r.applied_runes = std::move(runes); r.applied_systems = std::move(systems); r.applied_skills = std::move(skills);
        r.applied_level = level; r.applied_rank = rank; r.max_rank = hero_max_rank;
        api->field_set_value(hero, sb.hero_stats[0], &r.applied_level);
        api->field_set_value(hero, sb.hero_stats[1], &r.applied_rank);
        api->field_set_value(hero, t.combat, Value(r.applied_combat));
        api->field_set_value(hero, t.display, Value(r.applied_display));
        for (const auto& [field, value] : {std::pair{t.runes, Value(r.applied_runes)},
                                         std::pair{t.systems, Value(r.applied_systems)}, std::pair{t.skills, Value(r.applied_skills)}})
            if (field) api->field_set_value(hero, field, value);
        r.overlaid = true;
    }
    if (!SyncEntity(r, r.applied_level, Read(hero, t.combat), Read(hero, t.skills), error)) return false;
    r.dirty = false; return true;
}
bool HasChanges() { return !records.empty(); }
bool Tick(std::string& error) {
    if (!hero_max_level && !hero_max_rank) {
        std::string first_error;
        for (auto& r : records) BeforePopulate(*r);
        for (auto& r : records) {
            std::string detail;
            if (!SyncEntity(*r, r->level, Value(r->original_combat), Value(r->original_skills), detail) && first_error.empty()) first_error = detail;
        }
        if (!first_error.empty()) { error = first_error; return false; }
        records.clear(); return true;
    }
    if (!base_hook.Healthy() || !attr_hook.Healthy()) {
        for (auto& r : records) BeforePopulate(*r);
        error = "Hero growth synchronization hook coverage was lost"; return false;
    }
    if (True(b.loading, nullptr, error)) return true;
    if (!error.empty()) return false;
    auto* player = Player(error); if (!player) return false;
    ManagedRoot player_root(*api, player);
    auto* store = Read(player, sb.hero_store); if (!store) { error = "Hero store is not active"; return false; }
    ManagedRoot store_root(*api, store);
    std::vector<Entry> heroes;
    if (!Dictionary(Read(store, sb.hero_dictionary), false, heroes, error)) return false;
    std::unordered_set<ManagedObject*> present;
    for (auto& entry : heroes) present.insert(Value(entry.value));
    for (auto it = records.begin(); it != records.end();) {
        if (present.contains(Value((*it)->hero))) { ++it; continue; }
        BeforePopulate(**it);
        it = records.erase(it);
    }
    for (auto& entry : heroes) {
        auto* hero = Value(entry.value);
        if (!hero) continue;
        // A base-info packet can precede attributes. Leave that record real
        // until native attribute modules arrive, rather than publishing half a refresh.
        if (!Read(hero, t.hero_modules) || !Read(hero, t.combat) || !Read(hero, t.display)) continue;
        auto* r = Find(hero);
        if (!r) {
            auto created = std::make_unique<Record>(); created->hero = Keep(hero); Capture(*created);
            r = created.get(); records.push_back(std::move(created));
        }
        if (!Update(*r, error)) return false;
    }
    return true;
}
bool Stop(std::string& error) {
    std::string first_error;
    for (auto& r : records) BeforePopulate(*r);
    for (auto& r : records) {
        std::string detail;
        if (!SyncEntity(*r, r->level, Value(r->original_combat), Value(r->original_skills), detail) && first_error.empty()) first_error = detail;
    }
    records.clear();
    std::string base_error, attr_error;
    const bool base_removed = base_hook.Remove(base_error);
    const bool attr_removed = attr_hook.Remove(attr_error);
    if (first_error.empty()) first_error = !base_removed ? base_error : attr_error;
    // A failed drain still owns callbacks, so retain their bindings for Stop's retry.
    if (base_removed && attr_removed) { t = {}; original_base = original_attr = nullptr; }
    error = first_error;
    return base_removed && attr_removed && error.empty();
}
} // namespace local_tuning
