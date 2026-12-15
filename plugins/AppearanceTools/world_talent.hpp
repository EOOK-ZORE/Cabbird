// Included inside local_tuning; builds private talent projections from native tables.
std::uint32_t ListCount(ManagedObject* list, std::string& error) {
    return list ? virtual_heroes::Id(list, "Count", error) : 0;
}
ManagedObject* ListItem(ManagedObject* list, std::uint32_t index, std::string_view shape, std::string& error) {
    void* args[]{&index};
    return Call(Method(api->object_get_class(list), "get_Item", {"System.Int32"}, shape), list, args, error);
}
bool TalentInteger(ManagedObject* boxed, std::uint32_t& value, std::string& error) {
    if (!error.empty()) return false;
    if (Integer(boxed, value)) return true;
    error = "Hero talent configuration did not return an integer";
    return false;
}
template<class F> bool RankRows(std::uint32_t config, F&& visit, std::string& error) {
    void* args[]{&config}; auto* rows = Call(t.rank_rows, nullptr, args, error);
    if (!rows || !error.empty()) return false;
    ManagedRoot root(*api, rows);
    return virtual_heroes::Pairs(rows, [&](ManagedObject* pair) {
        auto* row = virtual_heroes::Get(pair, "Value", "Azur.Gameplay.Table.TDTalentRank", error);
        if (!row || !error.empty()) return false;
        ManagedRoot row_root(*api, row); std::uint32_t rank{}, level{};
        if (!TalentInteger(Call(t.rank_value, row, nullptr, error), rank, error) ||
            !TalentInteger(Call(t.rank_limit, row, nullptr, error), level, error)) return false;
        return visit(row, rank, level);
    }, error);
}
bool RankLimit(std::uint32_t config, std::uint32_t level, std::uint32_t current, std::uint32_t& result, std::string& error) {
    // rankLevelLimit is the minimum level required to reach this rank.
    // Never downgrade a legitimate server rank when its character level is lower.
    result = current;
    return RankRows(config, [&](ManagedObject*, std::uint32_t rank, std::uint32_t minimum) {
        if (minimum <= level) result = (std::max)(result, rank);
        return true;
    }, error);
}
bool FullRankRunes(std::uint32_t config, std::uint32_t rank, Root& runes, std::string& error) {
    bool found{};
    if (!RankRows(config, [&](ManagedObject* row, std::uint32_t stage, std::uint32_t) {
        if (stage != rank) return true;
        auto* items = Call(t.rank_items, row, nullptr, error);
        if (!items || !error.empty()) return false;
        ManagedRoot items_root(*api, items);
        runes = Keep(virtual_heroes::New(api->object_get_class(items), error));
        if (!Value(runes) || !error.empty()) return false;
        const auto* add = Method(api->object_get_class(items), "Add", {"System.Int32"}, "System.Void");
        const auto count = ListCount(items, error);
        // The list describes slots, so repeated rune IDs and their order matter.
        // Copy it privately; never mutate table data or the server equipment list.
        for (std::uint32_t i = 0; i < count && error.empty(); ++i) {
            std::uint32_t id{};
            if (!TalentInteger(ListItem(items, i, "System.Int32", error), id, error)) return false;
            void* args[]{&id}; Call(add, Value(runes), args, error);
        }
        found = true;
        return error.empty();
    }, error)) return false;
    if (!found) error = "Current hero talent rank configuration is unavailable";
    return found;
}
bool TalentProperties(std::uint32_t config, std::uint32_t rank, ManagedObject* runes, int sign, Deltas& delta, std::string& error) {
    auto* manager = ReadStatic(t.hero_manager);
    if (!manager) { error = "Hero talent manager is not active"; return false; }
    ManagedRoot manager_root(*api, manager); void* args[]{&config, &rank, runes};
    // Native preview calculation sums completed ranks and consumed rune attributes;
    // it neither consumes inventory nor sends upgrade/reward requests.
    auto* properties = Call(t.rank_properties, manager, args, error);
    return properties && error.empty() && PropertyDelta(properties, sign, delta, error);
}
using SkillBonuses = std::unordered_map<std::uint32_t, std::int32_t>;
bool RuneBonuses(ManagedObject* runes, SkillBonuses& bonuses, std::string& error) {
    const auto count = ListCount(runes, error);
    for (std::uint32_t i = 0; i < count && error.empty(); ++i) {
        std::uint32_t id{};
        if (!TalentInteger(ListItem(runes, i, "System.Int32", error), id, error)) return false;
        if (!id) continue;
        bool warn = false; void* args[]{&id, &warn}; auto* rune = Call(t.rune_table, nullptr, args, error);
        if (!rune || !error.empty()) return false;
        ManagedRoot rune_root(*api, rune); auto* skills = Call(t.rune_skills, rune, nullptr, error);
        if (!error.empty()) return false;
        ManagedRoot skills_root(*api, skills);
        const auto skill_count = ListCount(skills, error);
        for (std::uint32_t j = 0; j < skill_count && error.empty(); ++j) {
            auto* pair = ListItem(skills, j, "@ref", error); if (!pair || !error.empty()) return false;
            ManagedRoot pair_root(*api, pair); std::uint32_t type{}, amount{};
            if (ListCount(pair, error) < 2) { if (error.empty()) error = "Hero talent skill bonus pair is incomplete"; return false; }
            if (!TalentInteger(ListItem(pair, 0, "System.Int32", error), type, error) ||
                !TalentInteger(ListItem(pair, 1, "System.Int32", error), amount, error)) return false;
            bonuses[type] += static_cast<std::int32_t>(amount);
        }
    }
    return error.empty();
}
bool TalentBonuses(std::uint32_t config, std::uint32_t rank, ManagedObject* runes, SkillBonuses& bonuses, std::string& error) {
    if (!RankRows(config, [&](ManagedObject* row, std::uint32_t stage, std::uint32_t) {
        // Match GetHeroStarGiftByHeroIdAndRank: only stages below the current one
        // have consumed their full rune list. Current-stage equipment is supplied separately.
        if (stage >= rank) return true;
        auto* items = Call(t.rank_items, row, nullptr, error);
        if (!error.empty()) return false;
        ManagedRoot items_root(*api, items); return RuneBonuses(items, bonuses, error);
    }, error)) return false;
    return RuneBonuses(runes, bonuses, error);
}
bool TalentSkills(Record& r, std::uint32_t config, std::uint32_t rank, ManagedObject* runes,
                  std::uint32_t source_config, std::uint32_t source_rank, ManagedObject* source_runes,
                  Root& systems, Root& skills, std::string& error) {
    systems = Keep(Value(r.original_systems)); skills = Keep(Value(r.original_skills));
    SkillBonuses before, after;
    if (!TalentBonuses(source_config, source_rank, source_runes, before, error) || !TalentBonuses(config, rank, runes, after, error)) return false;
    if (before == after) return true;
    auto* source = Value(r.original_systems); auto* original = Value(r.original_skills);
    if (!source || !original) { error = "Hero skill levels have not loaded"; return false; }
    systems = Keep(virtual_heroes::New(api->object_get_class(source), error));
    if (!Value(systems) || !error.empty()) return false;
    const auto* add = Method(api->object_get_class(source), "Add", {"System.Int32"}, "System.Void");
    const auto count = ListCount(source, error);
    for (std::uint32_t i = 0; i < count && error.empty(); ++i) {
        std::uint32_t level{};
        if (!TalentInteger(ListItem(source, i, "System.Int32", error), level, error)) return false;
        auto effective = (std::max)(1, static_cast<std::int32_t>(level) + after[i] - before[i]);
        void* args[]{&effective}; Call(add, Value(systems), args, error);
    }
    skills = Keep(virtual_heroes::New(api->object_get_class(original), error));
    if (!Value(skills) || !error.empty()) return false;
    const auto* set = Method(api->object_get_class(original), "set_Item", {"System.Int32", "System.Int32"}, "System.Void");
    if (!virtual_heroes::Pairs(original, [&](ManagedObject* pair) {
        auto id = virtual_heroes::Id(pair, "Key", error), level = virtual_heroes::Id(pair, "Value", error);
        if (!error.empty()) return false;
        void* args[]{&id, &level}; Call(set, Value(skills), args, error); return error.empty();
    }, error)) return false;
    auto* preview = virtual_heroes::New(t.preview, error); if (!preview) return false;
    ManagedRoot preview_root(*api, preview);
    api->field_set_value(preview, t.preview_config, &config);
    api->field_set_value(preview, t.preview_systems, Value(systems));
    auto* manager = ReadStatic(t.hero_manager); if (!manager) { error = "Hero talent manager is not active"; return false; }
    ManagedRoot manager_root(*api, manager); void* args[]{preview};
    auto* mapped = Call(t.system_skills, manager, args, error); if (!mapped || !error.empty()) return false;
    ManagedRoot mapped_root(*api, mapped);
    return virtual_heroes::Pairs(mapped, [&](ManagedObject* pair) {
        auto id = virtual_heroes::Id(pair, "Key", error);
        auto* value = virtual_heroes::Get(pair, "Value", "Azur.Gameplay.PlayerModule.HeroSkillMap", error);
        if (!value || !error.empty()) return false;
        ManagedRoot value_root(*api, value);
        auto* field = api->FindField(api->object_get_class(value), "skillLevel", "System.Int32", false);
        if (!field) { error = "Hero skill map level metadata is unavailable"; return false; }
        auto level = Read32(value, field); void* skill_args[]{&id, &level};
        Call(set, Value(skills), skill_args, error); return error.empty();
    }, error);
}
