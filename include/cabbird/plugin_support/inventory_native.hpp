#pragma once

// The inventory format and release rules follow CarolBcsi/Cabbird HomeInventory
// Existing game tables provide data; all export and selection work runs in C++
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace cabbird::plugins::inventory {
using cabbird::plugins::native::Object;
using cabbird::plugins::native::Runtime;
using cabbird::plugins::native::Require;
using Json = nlohmann::json;
inline std::string ReadText(Runtime& r, Object* object) {
    if (!object) return {};
    const auto value = r.View().ReadString(object);
    Require(static_cast<bool>(value), "Managed text is invalid");
    return value.value();
}
constexpr auto World = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto StoreType = "Lens.Gameplay.UI.PetStore";
constexpr auto HomeType = "Lens.Gameplay.UI.Home.HomeStore";

inline Object* Static(Runtime& r, const char* owner, const char* method, const char* result) {
    return r.Invoke(r.Method(owner, method, result, {}, true));
}
inline Object* Call(Runtime& r, Object* object, const char* method, const char* result,
                    std::initializer_list<std::string_view> parameters = {}, std::initializer_list<void*> args = {}) {
    Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
inline Object* Manager(Runtime& r) { return Static(r, World, "get_petMgr", "Azur.Gameplay.PlayerModule.PetManager"); }
inline Object* Store(Runtime& r) { return Call(r, Manager(r), "get_m_PetStore", StoreType); }
inline Object* Home(Runtime& r) { return Static(r, HomeType, "GetStore", HomeType); }
inline Object* OwnPets(Runtime& r, Object* store) {
    return Call(r, store, "GetOwnPetDic", "System.Collections.Generic.Dictionary<System.UInt64,Lens.Gameplay.UI.PetData>");
}
inline std::uint32_t Owner(Runtime& r) {
    auto* player = Static(r, World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager");
    return player ? r.Value<std::uint32_t>(Call(r, player, "get_myPlayerId", "System.UInt32")) : 0;
}
inline bool Protected(Runtime& r, Object* pet) {
    if (r.Read<bool>(pet, "canNotRelease", "System.Boolean") ||
        r.Read<bool>(pet, "isLock", "System.Boolean") ||
        r.Read<std::uint64_t>(pet, "heroId", "System.UInt64") != 0 ||
        r.Read<std::uint32_t>(pet, "roulettePos", "System.UInt32") != 0 ||
        r.Read<std::uint32_t>(pet, "showBuildGuid", "System.UInt32") != 0 ||
        r.Read<std::int32_t>(pet, "workStatus", "Protocal.Cs.PetStationedWorkStatusType") != 0 ||
        r.Read<std::int32_t>(pet, "special", "Protocal.Cs.PetSpecialType") != 0 ||
        r.Read<std::uint32_t>(pet, "color", "System.UInt32") != 0 ||
        r.Read<std::uint32_t>(pet, "favorLv", "System.UInt32") >= 2) return true;
    auto* store = Store(r);
    auto id = r.Read<std::uint64_t>(pet, "guid", "System.UInt64");
    for (const auto* method : {"GetIsFlash", "GetIsColor", "GetIsSpecial"})
        if (r.Value<bool>(Call(r, store, method, "System.Boolean", {"System.UInt64"}, {&id}))) return true;
    auto* comprehension = r.Ref(pet, "comprehension", "System.Collections.Generic.List<Protocal.Cs.Comprehension>");
    Require(comprehension != nullptr, "Pet comprehension is unavailable");
    for (auto* item : r.Items(comprehension)) {
        Require(item != nullptr, "Pet comprehension entry is unavailable");
        if (r.Value<bool>(Call(r, item, "get_feedFruit", "System.Boolean"))) return true;
    }
    const auto caught = r.Read<std::uint32_t>(pet, "catchLevel", "System.UInt32");
    const auto level = r.Read<std::int32_t>(pet, "lv", "System.Int32");
    return caught ? static_cast<std::int64_t>(level) - caught >= 10 : level >= 30;
}

// Access only existing game functions and values. No source is constructed or
// evaluated here; notably no selection predicate lives in the game VM
class Data final {
public:
    explicit Data(Runtime& runtime) : r(runtime), x(runtime), templates(x.GetGlobal("L_GameTpl")),
        player(x.GetGlobal("L_PlayerStore")), petStore(x.GetGlobal("L_PetStore")) {}
    Runtime& r;
    cabbird::plugins::xlua::Values x;
    Object *templates{}, *player{}, *petStore{};

    Object* Optional(Object* table, std::string_view method, std::initializer_list<Object*> args = {}) {
        if (!table || !x.IsTable(table)) return nullptr;
        auto* function = x.Get(table, method);
        if (!x.IsFunction(function)) return nullptr;
        try { const auto result = x.CallMethod(table, method, args); return result.empty() ? nullptr : result.front(); }
        catch (const std::exception&) { return nullptr; }
    }
    Object* Get(Object* table, std::string_view key) { return x.IsTable(table) ? x.Get(table, key) : nullptr; }
    std::string Text(Object* value) {
        if (!value) return {};
        const auto type = x.Type(value);
        if (type == "System.String") return x.Text(value);
        if (type == "System.UInt64") return std::to_string(r.Value<std::uint64_t>(value));
        if (type == "System.Int64") return std::to_string(r.Value<std::int64_t>(value));
        if (type == "System.UInt32") return std::to_string(r.Value<std::uint32_t>(value));
        if (type == "System.Int32") return std::to_string(r.Value<std::int32_t>(value));
        if (type == "System.Double") {
            const auto number = r.Value<double>(value);
            return std::isfinite(number) && number >= 0 && number <= 9007199254740991.0 && std::floor(number) == number
                ? std::to_string(static_cast<std::uint64_t>(number)) : Json(number).dump();
        }
        return {};
    }
    double Number(Object* value, double fallback = 0) {
        if (!value) return fallback;
        if (x.Type(value) == "System.String") {
            const auto text = x.Text(value);
            double number{};
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
            return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(number) ? number : fallback;
        }
        try { const auto number = x.Number(value); return std::isfinite(number) ? number : fallback; }
        catch (const std::exception&) { return fallback; }
    }
    std::uint64_t Identity(Object* value) {
        if (x.Type(value) != "System.String") return x.Integer(value);
        const auto text = x.Text(value);
        std::uint64_t result{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        Require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(), "Game identity is not a UInt64");
        return result;
    }
    Json Value(Object* value, unsigned depth = 0) {
        if (!value || depth > 5) return nullptr;
        const auto type = x.Type(value);
        if (type == "System.String") return x.Text(value);
        if (type == "System.Boolean") return r.Value<bool>(value);
        if (type == "System.UInt64") return std::to_string(r.Value<std::uint64_t>(value));
        if (type == "System.Int64") return std::to_string(r.Value<std::int64_t>(value));
        if (type == "System.Int32") return r.Value<std::int32_t>(value);
        if (type == "System.UInt32") return r.Value<std::uint32_t>(value);
        if (type == "System.Double" || type == "System.Single") return Number(value);
        if (!x.IsTable(value)) return nullptr;
        auto keys = x.Keys(value);
        bool array = !keys.empty();
        std::map<std::size_t, Object*> indices;
        for (auto* key : keys) {
            const auto index = x.Type(key) == "System.String" ? -1.0 : Number(key, -1);
            if (index < 1 || index > static_cast<double>(keys.size()) || std::floor(index) != index) { array = false; break; }
            indices.emplace(static_cast<std::size_t>(index), key);
        }
        array = array && indices.size() == keys.size();
        if (array) {
            auto result = Json::array();
            for (const auto& [index, key] : indices) { static_cast<void>(index); result.push_back(Value(x.Get(value, key), depth + 1)); }
            return result;
        }
        auto result = Json::object();
        for (auto* key : keys) {
            auto* item = x.Get(value, key);
            if (x.IsFunction(item)) continue;
            const auto name = Text(key);
            if (!name.empty()) result[name] = Value(item, depth + 1);
        }
        return result;
    }
    Object* FirstTemplate(std::initializer_list<const char*> names) {
        for (const auto* name : names) if (auto* value = Optional(templates, name)) return value;
        return nullptr;
    }
    Object* TemplateFor(int sample, std::initializer_list<const char*> names) {
        if (sample <= 0 || !templates) return nullptr;
        const auto matches = [&](Object* table) { return table && Optional(table, "getTplById", {x.Box(sample)}); };
        for (const auto* name : names) if (auto* value = Optional(templates, name); matches(value)) return value;
        std::map<std::string, Object*> candidates;
        std::array<Object*, 2> sources{templates, x.Get(x.MetaTable(templates), "__index")};
        for (auto* source : sources) if (source && x.IsTable(source)) for (auto* key : x.Keys(source)) {
            const auto name = Text(key);
            if (!name.starts_with("get") || !name.ends_with("Tpl") || name.find("Duel") != name.npos) continue;
            std::string lower = name;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            bool relevant{};
            for (const auto* part : {"talent", "buff", "skill", "home", "pet", "gene", "dna", "labor"}) if (lower.find(part) != lower.npos) relevant = true;
            auto* function = x.Get(source, key);
            if (relevant && x.IsFunction(function)) candidates.emplace(name, function);
        }
        for (const auto& [name, function] : candidates) {
            static_cast<void>(name);
            try { const auto values = x.Call(function, {templates}); if (!values.empty() && matches(values.front())) return values.front(); }
            catch (const std::exception&) {}
        }
        return nullptr;
    }
    std::string TableText(Object* table, Object* row, std::initializer_list<const char*> names) {
        for (const auto* name : names) {
            const auto text = Text(Optional(table, name, {row}));
            if (!text.empty()) return text;
        }
        return {};
    }
    double TableNumber(Object* table, Object* row, std::initializer_list<const char*> names, double fallback = 0) {
        for (const auto* name : names) if (auto* value = Optional(table, name, {row})) return Number(value, fallback);
        return fallback;
    }
    void Player(Json& output) {
        const auto uid = Owner(r);
        Require(uid != 0, "Player is not active");
        auto* manager = Static(r, World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager");
        output["schema"] = 2;
        output["player_uid"] = std::to_string(r.Value<std::uint64_t>(Call(r, manager, "get_myDisplayPlayerId", "System.UInt64")));
        if (output["player_uid"] == "0") output["player_uid"] = std::to_string(uid);
        output["player_name"] = Text(Optional(player, "getPlayerName"));
        output["player_lv"] = static_cast<int>(Number(Optional(player, "getLv")));
        output["home_lv"] = static_cast<int>(Number(x.Get(Optional(player, "getPlayerBaseInfo"), "home_lv")));
    }
};

struct BuildInfo { std::uint32_t guid{}, id{}, block{}; };
struct RanchInfo { std::uint32_t block{}, slot{}; std::string role; };
struct Export final {
    std::uint32_t owner{};
    std::vector<std::uint64_t> guids;
    std::size_t next{};
    bool forRelease{};
    Json output;
    std::map<std::uint32_t, BuildInfo> builds;
    std::unordered_map<std::uint64_t, BuildInfo> stationed;
    std::unordered_map<std::uint64_t, RanchInfo> ranched;
    std::set<std::uint64_t> hub;
    std::map<std::uint32_t, std::string> boxNames;
    std::map<std::uint32_t, std::size_t> boxUsed;
    std::set<int> usedBuilds;
    void Clear() { *this = {}; }

    void Begin(Runtime& r, Data& d, bool release = false) {
        Clear(); owner = Owner(r); forRelease = release;
        Require(owner != 0, "Player is not active");
        d.Player(output);
        output["pets"] = Json::array(); output["ranchs"] = Json::array();
        auto* store = Store(r);
        for (auto* key : r.Keys(OwnPets(r, store))) guids.push_back(r.Value<std::uint64_t>(key));
        const auto count = r.Read<std::int32_t>(store, "m_petBoxNum", "System.Int32");
        const auto limit = r.Read<std::int32_t>(store, "m_petBoxLimit", "System.Int32");
        Require(count >= 0 && count <= 4096 && limit >= 0, "Pet box count is invalid");
        output["box_count"] = count; output["box_limit"] = limit;
        output["egg_count"] = r.Items(Call(r, store, "GetAllEgg", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>")).size();
        auto* names = r.Ref(store, "petBoxNameDict", "System.Collections.Generic.Dictionary<System.UInt32,System.String>");
        for (auto* key : r.Keys(names)) {
            auto index = r.Value<std::uint32_t>(key);
            auto* text = Call(r, names, "get_Item", "System.String", {"System.UInt32"}, {&index});
            boxNames[index] = ReadText(r, text);
        }
        for (int index = 1; index <= count; ++index) {
            auto& name = boxNames[static_cast<std::uint32_t>(index)];
            if (name.empty()) {
                for (const auto* method : {"getPetBoxCustomName", "getPetBoxDisplayName", "getPetBoxName"}) {
                    name = d.Text(d.Optional(d.petStore, method, {d.x.Box(index)}));
                    if (!name.empty()) break;
                }
            }
        }
        ReadHome(r, d);
    }

    void ReadAssignments(Runtime& r) {
        output["home_hub_pet_guids"] = Json::array();
        for (const auto* field : {"home_stationed_count", "home_stationed_limit", "home_labor_base", "home_labor_limit", "pasture_base", "pasture_limit"}) output[field] = 0;
        auto* home = Home(r);
        Require(home != nullptr, "Home assignments are unavailable");
        auto* list = r.Ref(home, "m_homeHubStationedPetGuidList", "System.Collections.Generic.List<System.UInt64>");
        Require(list != nullptr, "Home hub assignments are unavailable");
        for (auto* value : r.Items(list)) { const auto guid = r.Value<std::uint64_t>(value); if (guid) hub.insert(guid); }
        auto* buildList = Call(r, home, "GetBuildDatas", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
        Require(buildList != nullptr, "Home buildings are unavailable");
        for (auto* build : r.Items(buildList)) {
            Require(build != nullptr, "Home building entry is unavailable");
            BuildInfo info{r.Read<std::uint32_t>(build, "guid", "System.UInt32"),
                r.Read<std::uint32_t>(build, "buildId", "System.UInt32"), r.Read<std::uint32_t>(build, "blockId", "System.UInt32")};
            builds.emplace(info.guid, info); usedBuilds.insert(static_cast<int>(info.id));
            const auto pet = r.Read<std::uint64_t>(build, "petGuid", "System.UInt64");
            if (pet) stationed[pet] = info;
            auto* stationedPets = r.Ref(build, "stationedPetGuidList", "System.Collections.Generic.List<System.UInt64>");
            Require(stationedPets != nullptr, "Building assignments are unavailable");
            for (auto* guid : r.Items(stationedPets)) {
                const auto id = r.Value<std::uint64_t>(guid); if (id) stationed[id] = info;
            }
        }
        auto* ranchList = Call(r, home, "get_HomeRanchDataDic", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchData>");
        Require(ranchList != nullptr, "Ranch assignments are unavailable");
        auto ranches = r.Items(ranchList);
        for (auto* ranch : ranches) {
            Require(ranch != nullptr, "Ranch entry is unavailable");
            const auto block = r.Read<std::uint32_t>(ranch, "blockId", "System.UInt32");
            const auto pet = r.Read<std::uint64_t>(ranch, "harvestPetGuid", "System.UInt64");
            if (pet) ranched[pet] = {block, 0, "harvest"};
            Json products = Json::array();
            auto* productPets = r.Ref(ranch, "productPets", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchProductPetInfo>");
            Require(productPets != nullptr, "Ranch product pets are unavailable");
            for (auto* item : r.Items(productPets)) {
                Require(item != nullptr, "Ranch product pet entry is unavailable");
                const auto id = r.Read<std::uint64_t>(item, "petGuid", "System.UInt64");
                const auto slot = r.Read<std::uint32_t>(item, "slot", "System.UInt32");
                if (id) { ranched[id] = {block, slot, "product"}; products.push_back({{"slot", slot}, {"pet_guid", std::to_string(id)}}); }
            }
            std::sort(products.begin(), products.end(), [](const auto& a, const auto& b) { return a.at("slot") < b.at("slot"); });
            output["ranchs"].push_back({{"block_id", block}, {"lv", r.Read<std::uint32_t>(ranch, "lv", "System.UInt32")},
                {"harvest_pet_guid", std::to_string(pet)}, {"product_pets", products}});
        }
    }

    void ReadHome(Runtime& r, Data& d) {
        ReadAssignments(r);
        auto* luaHome = d.x.GetGlobal("L_HomeStore");
        output["home_stationed_count"] = static_cast<int>(d.Number(d.Optional(luaHome, "getCurPetStationedNum")));
        output["home_stationed_limit"] = static_cast<int>(d.Number(d.Optional(luaHome, "getUnlockedPetStationedNum")));
        std::int32_t first = 1, level = std::max(output.value("home_lv", 0), 2);
        auto* compared = r.Invoke(r.Method("Lens.Gameplay.UI.HomeLevelUtil", "CalculateScrollRendererCount",
            "System.Collections.Generic.List<Lens.Gameplay.UI.HomeLevelComparedData>", {"System.Int32", "System.Int32"}, true), nullptr, {&first, &level});
        const auto worker = r.Enum("Lens.Gameplay.Home.EHomeLevelPropertyType", "WorkerMax");
        const auto pasture = r.Enum("Lens.Gameplay.Home.EHomeLevelPropertyType", "PastureWokerMax");
        for (auto* item : r.Items(compared)) {
            if (!item) continue;
            const auto type = r.Read<std::int32_t>(item, "PropertyType", "Lens.Gameplay.Home.EHomeLevelPropertyType");
            if (type != worker && type != pasture) continue;
            const auto old = d.Number(r.Ref(item, "OldValue", "System.Object"));
            const auto latest = d.Number(r.Ref(item, "LatestValue", "System.Object"));
            output[type == worker ? "home_labor_base" : "pasture_base"] = old;
            output[type == worker ? "home_labor_limit" : "pasture_limit"] = output.value("home_lv", 0) <= 1 ? old : latest;
        }
        if (output.value("home_labor_limit", 0.0) > 0) output["home_stationed_limit"] = output["home_labor_limit"];
        std::sort(output["ranchs"].begin(), output["ranchs"].end(), [](const auto& a, const auto& b) { return a.at("block_id") < b.at("block_id"); });
    }

    Json ReadPet(Runtime& r, Data& d, Object* store, Object* pet, Object* raw) {
        const auto guid = r.Read<std::uint64_t>(pet, "guid", "System.UInt64");
        const auto box = r.Read<std::uint32_t>(pet, "boxId", "System.UInt32");
        const auto index = box / 100;
        ++boxUsed[index];
        auto work = r.Read<std::uint32_t>(pet, "workBuild", "System.UInt32");
        BuildInfo build;
        if (auto found = stationed.find(guid); found != stationed.end()) build = found->second;
        else if (auto workBuild = builds.find(work); workBuild != builds.end()) build = workBuild->second;
        RanchInfo ranch;
        if (auto found = ranched.find(guid); found != ranched.end()) ranch = found->second;
        const auto workState = r.Read<std::int32_t>(pet, "workStatus", "Protocal.Cs.PetStationedWorkStatusType");
        if (workState == 7) hub.insert(guid);
        const auto boolean = [&](const char* method) { auto id = guid; return r.Value<bool>(Call(r, store, method, "System.Boolean", {"System.UInt64"}, {&id})); };
        Json row{{"guid", std::to_string(guid)}, {"pet_id", r.Read<std::int32_t>(pet, "configId", "System.Int32")},
            {"name", ReadText(r, Call(r, pet, "GetPetName", "System.String"))}, {"lv", r.Read<std::int32_t>(pet, "lv", "System.Int32")},
            {"rank", r.Read<std::uint32_t>(pet, "rank", "System.UInt32")}, {"grade", r.Read<std::uint32_t>(pet, "grade", "System.UInt32")},
            {"is_lock", r.Read<bool>(pet, "isLock", "System.Boolean")}, {"can_not_release", r.Read<bool>(pet, "canNotRelease", "System.Boolean")},
            {"is_flash", boolean("GetIsFlash")}, {"is_color", boolean("GetIsColor")}, {"is_special", boolean("GetIsSpecial")},
            {"special", r.Read<std::int32_t>(pet, "special", "Protocal.Cs.PetSpecialType")}, {"color", r.Read<std::uint32_t>(pet, "color", "System.UInt32")},
            {"box_index", index}, {"box_slot", box % 100}, {"box_name", index ? boxNames[index] : std::string{}},
            {"work_build_guid", std::to_string(build.guid ? build.guid : work)}, {"work_build_id", build.id}, {"work_block_id", build.block},
            {"work_status", workState}, {"work_pause", r.Read<bool>(pet, "workPause", "System.Boolean")},
            {"capacity_id", r.Read<std::uint32_t>(pet, "capacityId", "System.UInt32")},
            {"show_build_guid", std::to_string(r.Read<std::uint32_t>(pet, "showBuildGuid", "System.UInt32"))},
            {"in_home_hub", hub.contains(guid) || workState != 0}, {"ranch_block_id", ranch.block}, {"ranch_role", ranch.role}, {"ranch_slot", ranch.slot},
            {"hero_id", std::to_string(r.Read<std::uint64_t>(pet, "heroId", "System.UInt64"))},
            {"speed", r.Read<std::uint32_t>(pet, "speed", "System.UInt32")}, {"mount_roulette_pos", r.Read<std::uint32_t>(pet, "roulettePos", "System.UInt32")},
            {"satiety", r.Read<std::uint32_t>(pet, "satietyVal", "System.UInt32")}, {"favor_lv", r.Read<std::uint32_t>(pet, "favorLv", "System.UInt32")},
            {"favor_val", r.Read<std::uint32_t>(pet, "favorVal", "System.UInt32")}, {"catch_lv", r.Read<std::uint32_t>(pet, "catchLevel", "System.UInt32")},
            {"catch_item", r.Read<std::uint32_t>(pet, "catchItem", "System.UInt32")}, {"feature_id", r.Read<std::uint32_t>(pet, "feature", "System.UInt32")}};
        auto id = guid;
        row["grade_rank"] = 0;
        row["panel_attrs"] = Json::object();
        for (const auto* method : {"getPetProperty", "getPetProperty_New", "getPetPropertyMap", "getPetOriginalProperty_New"}) {
            if (!row["panel_attrs"].empty() && row["grade_rank"].get<int>() > 0) break;
            auto* property = raw ? d.Optional(d.petStore, method, {raw}) : nullptr;
            if (!property) property = d.Optional(d.petStore, method, {d.x.Box(id)});
            if (!d.x.IsTable(property)) continue;
            if (row["grade_rank"].get<int>() == 0) row["grade_rank"] = static_cast<int>(d.Number(d.Get(property, "gradeRank")));
            if (row["panel_attrs"].empty()) for (int attr : {1, 3, 5, 7, 229, 230}) {
                auto* value = d.x.Get(property, d.x.Box(attr));
                if (!value) value = d.Get(property, std::to_string(attr));
                const auto number = d.Number(value);
                if (number > 0) row["panel_attrs"][std::to_string(attr)] = number;
            }
        }
        if (row["panel_attrs"].empty()) for (std::uint32_t attr : {1u, 3u, 5u, 7u, 229u, 230u}) {
            const auto value = r.Value<std::int32_t>(Call(r, store, "GetPetAttrFinalValue", "System.Int32", {"System.UInt64", "System.UInt32"}, {&id, &attr}));
            if (value > 0) row["panel_attrs"][std::to_string(attr)] = value;
        }
        row["comprehension"] = Json::array();
        auto* comprehension = r.Ref(pet, "comprehension", "System.Collections.Generic.List<Protocal.Cs.Comprehension>");
        Require(comprehension != nullptr, "Pet comprehension is unavailable");
        for (auto* item : r.Items(comprehension)) {
            Require(item != nullptr, "Pet comprehension entry is unavailable");
            row["comprehension"].push_back({{"attr_id", r.Value<std::uint32_t>(Call(r, item, "get_attrId", "System.UInt32"))},
                {"value", r.Value<std::int32_t>(Call(r, item, "get_value", "System.Int32"))},
                {"level", r.Value<std::uint32_t>(Call(r, item, "get_level", "System.UInt32"))},
                {"cur_exp", r.Value<std::uint32_t>(Call(r, item, "get_curExp", "System.UInt32"))},
                {"init_level", r.Value<std::uint32_t>(Call(r, item, "get_initLevel", "System.UInt32"))},
                {"feed_fruit", r.Value<bool>(Call(r, item, "get_feedFruit", "System.Boolean"))}});
        }
        row["labor_info"] = Json::array();
        auto* labor = Call(r, pet, "GetLaborInfoList", "System.Collections.Generic.List<Protocal.Cs.laborInfo>");
        Require(labor != nullptr, "Pet labor data is unavailable");
        for (auto* item : r.Items(labor)) {
            Require(item != nullptr, "Pet labor entry is unavailable");
            row["labor_info"].push_back({{"laborId", r.Value<std::uint32_t>(Call(r, item, "get_laborId", "System.UInt32"))},
                {"laborGrade", r.Value<std::uint32_t>(Call(r, item, "get_laborGrade", "System.UInt32"))},
                {"upperLaborGrade", r.Value<std::uint32_t>(Call(r, item, "get_upperLaborGrade", "System.UInt32"))},
                {"laborExp", r.Value<std::uint32_t>(Call(r, item, "get_laborExp", "System.UInt32"))}});
        }
        row["genes"] = Json::array();
        auto* genes = r.Ref(pet, "geneInfos", "System.Collections.Generic.List<Lens.Gameplay.UI.CNewGeneInfo>");
        Require(genes != nullptr, "Pet genes are unavailable");
        for (auto* item : r.Items(genes)) {
            Require(item != nullptr, "Pet gene entry is unavailable");
            row["genes"].push_back({{"gene_id", r.Read<std::uint32_t>(item, "geneId", "System.UInt32")},
                {"pos", r.Read<std::uint32_t>(item, "pos", "System.UInt32")}, {"gene_lv", r.Read<std::uint32_t>(item, "geneLv", "System.UInt32")}});
        }
        row["talent_ids"] = Json::array();
        auto* talents = r.Ref(pet, "talentIds", "System.Collections.Generic.List<System.UInt32>");
        Require(talents != nullptr, "Pet talents are unavailable");
        for (auto* item : r.Items(talents)) row["talent_ids"].push_back(r.Value<std::uint32_t>(item));
        row["skills"] = Json::array();
        for (auto* item : r.Items(r.Ref(pet, "skills", "System.Collections.Generic.List<Protocal.Cs.PetSkillInfo>"))) {
            if (item) row["skills"].push_back({{"skill_id", r.Value<std::uint32_t>(Call(r, item, "get_skillId", "System.UInt32"))},
                {"skill_lv", r.Value<std::uint32_t>(Call(r, item, "get_skillLv", "System.UInt32"))},
                {"skill_slot", r.Value<std::uint32_t>(Call(r, item, "get_skillSlot", "System.UInt32"))}, {"type", r.Value<std::uint32_t>(Call(r, item, "get_type", "System.UInt32"))}});
        }
        auto* mount = d.x.GetGlobal("L_MountManager");
        auto* speed = d.Optional(mount, "getMountSpeed", {d.x.Box(guid)});
        if (!speed && raw) speed = d.Optional(mount, "getMountSpeed", {raw});
        row["mount_speed"] = d.Number(speed);
        row["mutation_times"] = static_cast<int>(d.Number(d.Get(raw, "mutation_times")));
        row["mutation_info"] = d.Value(d.Get(raw, "mutation_info"));
        row["pet_talent_id"] = static_cast<int>(d.Number(d.Get(raw, "petTalentId")));
        row["six_dim_level"] = d.Value(raw ? d.Optional(d.petStore, "getPetComprehensionSixDimLevel", {raw}) : nullptr);
        row["uncertain_reasons"] = Json::array();
        if (row["grade_rank"].get<int>() <= 0) row["uncertain_reasons"].push_back("grade_rank");
        if (index && boxNames[index].empty()) row["uncertain_reasons"].push_back("box_name");
        row["uncertain"] = !row["uncertain_reasons"].empty();
        // Exports preserve additional game fields. Release rules use the
        // validated native collections above, which cannot silently become empty.
        if (!forRelease) for (const auto& [source, target] : std::array<std::pair<const char*, const char*>, 4>{{
            {"comprehension", "comprehension"}, {"laborInfoList", "labor_info"},
            {"gene_infos", "genes"}, {"talent_id", "talent_ids"}}}) {
            auto* value = d.Get(raw, source);
            if (d.x.IsTable(value)) row[target] = d.Value(value);
        }
        auto* rawSkills = d.Get(raw, "skills");
        if (!rawSkills || !d.x.IsTable(rawSkills) || d.x.Keys(rawSkills).empty()) rawSkills = d.Get(raw, "skillSlotInfo");
        if ((!rawSkills || !d.x.IsTable(rawSkills) || d.x.Keys(rawSkills).empty()) && raw)
            rawSkills = d.Optional(d.petStore, "getPetSkills", {d.x.Box(guid)});
        if (d.x.IsTable(rawSkills) && !d.x.Keys(rawSkills).empty()) row["skills"] = d.Value(rawSkills);
        return row;
    }

    bool Batch(Runtime& r, Data& d) {
        Require(owner && Owner(r) == owner, "Account changed during pet export");
        auto* store = Store(r);
        auto* list = d.Optional(d.petStore, "getPetList");
        std::unordered_map<std::uint64_t, Object*> raw;
        for (auto* key : d.x.Keys(list)) {
            auto* pet = d.x.Get(list, key);
            auto* guid = d.x.Get(pet, "guid");
            if (guid) raw.emplace(d.Identity(guid), pet);
        }
        auto* owned = OwnPets(r, store);
        const auto end = std::min(guids.size(), next + 60);
        for (; next < end; ++next) {
            auto guid = guids[next];
            if (!r.Value<bool>(Call(r, owned, "ContainsKey", "System.Boolean", {"System.UInt64"}, {&guid}))) continue;
            auto* pet = Call(r, owned, "get_Item", "Lens.Gameplay.UI.PetData", {"System.UInt64"}, {&guid});
            if (pet) output["pets"].push_back(ReadPet(r, d, store, pet, raw.contains(guid) ? raw.at(guid) : nullptr));
        }
        return next == guids.size();
    }
    Json Finish(Runtime& r, Data& d, bool releaseOnly = false);
};

inline Json Export::Finish(Runtime& r, Data& d, bool releaseOnly) {
    Require(owner && Owner(r) == owner && next == guids.size(), "Pet export is incomplete or its account changed");
    auto& pets = output["pets"];
    std::set<int> labors, genes, talents, skills, features, grades, catches, laborGrades;
    std::set<std::uint64_t> heroes;
    const auto number = [](const Json& value) {
        if (value.is_number()) return value.get<int>();
        if (!value.is_string()) return 0;
        const auto text = value.get<std::string>(); int result{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), result);
        return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? result : 0;
    };
    for (const auto& pet : pets) {
        for (const auto& row : pet.at("labor_info")) if (row.is_object()) {
            labors.insert(number(row.value("laborId", Json(0)))); laborGrades.insert(number(row.value("laborGrade", Json(0))));
        }
        for (const auto& row : pet.at("genes")) if (row.is_object()) genes.insert(number(row.value("gene_id", Json(0))));
        for (const auto& row : pet.at("talent_ids")) talents.insert(number(row));
        for (const auto& row : pet.at("skills")) {
            if (row.is_number() || row.is_string()) skills.insert(number(row));
            else if (row.is_object()) skills.insert(number(row.value("skill_id", row.value("skillId", row.value("id", Json(0))))));
        }
        features.insert(pet.value("feature_id", 0)); grades.insert(pet.value("pet_talent_id", 0)); catches.insert(pet.value("catch_item", 0));
        std::uint64_t id{};
        const auto text = pet.at("hero_id").get<std::string>();
        const auto conversion = std::from_chars(text.data(), text.data() + text.size(), id);
        if (conversion.ec == std::errc{} && id) heroes.insert(id);
    }
    const auto sample = [](const std::set<int>& values) { const auto found = values.upper_bound(0); return found == values.end() ? 0 : *found; };
    for (const auto* field : {"six_dim_names", "labor_names", "labor_efficiency", "home_talents", "skill_info", "gene_names", "gene_desc",
        "feature_names", "talent_grade_names", "comprehension_rank_names", "build_names", "catch_item_names", "hero_names",
        "gene_rarity", "talent_names", "talent_level", "rank_names"}) output[field] = Json::object();
    auto* geneTpl = d.TemplateFor(sample(genes), {"getPetDna", "getPetDnaTpl", "getPetGeneTpl", "getGeneTpl"});
    auto* talentTpl = d.TemplateFor(sample(talents), {"getHomeTalentTpl", "getPetHomeTalentTpl", "getHomePetTalentTpl", "getTalentTpl"});
    auto* laborTpl = d.FirstTemplate({"getHomeLaborTypeTpl", "getHomeLaborTpl", "getLaborTypeTpl", "getPetLaborTpl"});
    auto* gradeTpl = d.FirstTemplate({"getPetTalentGradeTpl", "getPetGradeTpl", "getPetTalentTpl"});
    if (releaseOnly) {
        Require(!sample(genes) || geneTpl, "Pet gene rarity table is unavailable");
        Require(!sample(talents) || talentTpl, "Home talent protection table is unavailable");
    }
    for (const auto id : talents) if (id > 0) {
        auto* row = d.Optional(talentTpl, "getTplById", {d.x.Box(id)});
        if (!row) { Require(!releaseOnly, "A pet talent has no authoritative level row"); continue; }
        const auto name = d.TableText(talentTpl, row, {"getTalentName", "getName", "getBuffName", "getSkillName", "getTitle"});
        const auto level = d.TableNumber(talentTpl, row, {"getTalentLevel", "getLevel", "getBuffLevel", "getSkillLevel"}, -1);
        Require(!releaseOnly || level >= 0, "Pet talent level is unavailable");
        const auto key = std::to_string(id);
        output["talent_names"][key] = name; output["talent_level"][key] = level;
        output["home_talents"][key] = {{"name", name}, {"level", level},
            {"desc", d.TableText(talentTpl, row, {"getTalentDescription", "getBuffDescription", "getSkillDescription", "getDesc", "getDescription", "getBuffDes", "getDes"})}};
    }
    for (const auto id : labors) if (id > 0) {
        auto* row = d.Optional(laborTpl, "getTplById", {d.x.Box(id)});
        if (row) output["labor_names"][std::to_string(id)] = d.TableText(laborTpl, row, {"getLaborName", "getName", "getTitle"});
    }
    constexpr std::array ranks{"F", "E", "D", "C", "B", "A", "S", "SS", "SSS"};
    for (int id = 1; id <= 12; ++id) {
        auto* row = d.Optional(gradeTpl, "getTplById", {d.x.Box(id)});
        const auto name = row ? d.Text(d.Get(row, "name")) : std::string{};
        const auto key = std::to_string(id);
        if (!name.empty()) output["talent_grade_names"][key] = {{"name", name}, {"range", d.Value(d.Get(row, "grade"))}};
        if (id <= 9) {
            output["rank_names"][key] = name.empty() ? std::string(ranks[static_cast<std::size_t>(id - 1)]) : name;
            output["comprehension_rank_names"][key] = output["rank_names"][key];
        }
    }
    auto* skillTpl = d.TemplateFor(sample(skills), {"getSkillTpl", "getPetSkillTpl"});
    auto* skillLvTpl = d.FirstTemplate({"getSkillLevelTpl"});
    const auto skillDescription = [&](int id) {
        auto* row = d.Optional(skillLvTpl, "getTplById", {d.x.Box(id), d.x.Box(1)});
        if (!row) row = d.Optional(skillLvTpl, "getTplById", {d.x.Box(id)});
        auto cd = d.TableNumber(skillLvTpl, row, {"getCd", "getCoolDown", "getSkillCd", "getCooldown"});
        if (!cd && row) for (const auto* field : {"cd", "coolDown", "skillCd"}) { cd = d.Number(d.Get(row, field)); if (cd) break; }
        return std::pair{d.TableText(skillLvTpl, row, {"getSkillDescribe", "getSkillDesc", "getDescribe", "getDesc", "getDescription", "getDes"}), cd};
    };
    for (const auto id : genes) if (id > 0) {
        auto* row = d.Optional(geneTpl, "getTplById", {d.x.Box(id)});
        if (!row) { Require(!releaseOnly, "A selected pet gene has no authoritative rarity row"); continue; }
        const auto key = std::to_string(id);
        auto rarity = d.Number(d.Get(row, "rarity"), -1);
        if (rarity < 0) rarity = d.TableNumber(geneTpl, row, {"getRarity", "getQuality", "getGrade"}, -1);
        Require(!releaseOnly || rarity >= 0, "Pet gene rarity is unavailable");
        output["gene_rarity"][key] = rarity;
        auto name = d.Text(d.Optional(d.petStore, "getGeneDisplayName", {d.x.Box(id)}));
        if (name.empty()) name = d.TableText(geneTpl, row, {"getName", "getGeneName", "getTitle"});
        output["gene_names"][key] = name;
        const auto skill = static_cast<int>(d.TableNumber(geneTpl, row, {"getSkill"}));
        output["gene_desc"][key] = {{"desc", skill > 0 ? skillDescription(skill).first : std::string{}}, {"rarity", rarity},
            {"score", d.Number(d.Get(row, "gradeScore"))}, {"type", d.Number(d.Get(row, "type"))}};
    }
    if (releaseOnly) {
        auto result = output;
        // Export keeps the game's dictionary/array form. Rules consume a flat
        // collection, as the original release scan did for keyed store records
        for (auto& pet : result["pets"]) for (const auto* field : {"comprehension", "labor_info", "genes", "talent_ids"}) {
            if (!pet[field].is_object()) continue;
            auto values = Json::array();
            for (const auto& value : pet[field]) values.push_back(value);
            pet[field] = std::move(values);
        }
        return result;
    }
    auto* battleTpl = d.FirstTemplate({"getBattleInfoTpl"});
    for (int id : {1, 3, 5, 7, 229, 230}) {
        auto* row = d.Optional(battleTpl, "getTplById", {d.x.Box(id)});
        const auto name = d.TableText(battleTpl, row, {"getName"});
        if (!name.empty()) output["six_dim_names"][std::to_string(id)] = name;
    }
    auto* efficiency = d.FirstTemplate({"getHomeLaborEfficiencyTpl"});
    for (const auto grade : laborGrades) if (grade > 0) {
        auto* row = d.Optional(efficiency, "getTplById", {d.x.Box(grade)});
        Json data = Json::object();
        if (row) for (const auto* field : {"GatherTimeReduct", "WaterTimeReduct", "SeedHarvest", "SeedRecycle", "PastureTimeReduct", "AccessoryTimeReduct", "EggTimeReduct", "TimeReduct"})
            if (auto* value = d.Get(row, field)) data[field] = d.Number(value);
        if (!data.empty()) output["labor_efficiency"][std::to_string(grade)] = std::move(data);
    }
    for (const auto id : skills) if (id > 0) {
        auto* row = d.Optional(skillTpl, "getTplById", {d.x.Box(id)});
        if (!row) continue;
        const auto description = skillDescription(id);
        output["skill_info"][std::to_string(id)] = {{"name", d.TableText(skillTpl, row, {"getName", "getSkillName", "getTitle"})},
            {"desc", description.first}, {"cd", description.second}, {"element", d.Value(d.Get(row, "skillElement"))}};
    }
    auto* featureTpl = d.FirstTemplate({"getPetFeatureTpl", "getFeatureTpl", "getPetPersonalityTpl"});
    for (const auto id : features) if (id > 0) {
        auto* row = d.Optional(featureTpl, "getTplById", {d.x.Box(id)});
        if (row) output["feature_names"][std::to_string(id)] = {{"name", d.TableText(featureTpl, row, {"getFeature", "getFeatureName", "getTitle"})}};
    }
    auto* buildTpl = d.FirstTemplate({"getHomeBuildingTpl", "getHomeBuildTpl"});
    for (const auto id : usedBuilds) if (id > 0) {
        auto* row = d.Optional(buildTpl, "getTplById", {d.x.Box(id)});
        const auto name = d.TableText(buildTpl, row, {"getName", "getBuildName", "getBuildingName", "getTitle"});
        if (!name.empty()) output["build_names"][std::to_string(id)] = name;
    }
    auto* common = d.FirstTemplate({"getCommonItemTpl"});
    for (const auto id : catches) if (id > 0) {
        auto* row = d.Optional(common, "getTplById", {d.x.Box(id)});
        const auto name = d.TableText(common, row, {"getName", "getItemName", "getTitle"});
        if (!name.empty()) output["catch_item_names"][std::to_string(id)] = name;
    }
    auto* heroStore = d.x.GetGlobal("L_HeroStore");
    auto* heroTpl = d.FirstTemplate({"getHeroTpl", "getHeroInfoTpl", "getRoleTpl"});
    std::unordered_map<std::string, Object*> heroByGuid;
    if (auto* all = d.Optional(heroStore, "getAllHero")) {
        if (d.x.IsTable(all)) for (auto* key : d.x.Keys(all)) {
            auto* hero = d.x.Get(all, key);
            auto id = d.Text(d.Optional(heroStore, "getHeroGuid", {hero}));
            if (id.empty() || id == "0") id = d.Text(key);
            if (!id.empty() && id != "0") heroByGuid[id] = hero;
        } else for (auto* hero : r.Items(all)) {
            const auto id = d.Text(d.Optional(heroStore, "getHeroGuid", {hero}));
            if (!id.empty() && id != "0") heroByGuid[id] = hero;
        }
    }
    for (const auto id : heroes) {
        const auto key = std::to_string(id);
        auto* hero = heroByGuid.contains(key) ? heroByGuid.at(key) : d.Optional(heroStore, "getHero", {d.x.Box(id)});
        auto config = static_cast<int>(d.Number(d.Optional(heroStore, "getHeroConfigId", {hero})));
        if (!config && d.x.IsTable(hero)) for (const auto* field : {"configId", "config_id", "heroConfigId", "hero_config_id", "heroId", "id"}) {
            config = static_cast<int>(d.Number(d.Get(hero, field))); if (config > 0) break;
        }
        auto* row = config > 0 ? d.Optional(heroTpl, "getTplById", {d.x.Box(config)}) : nullptr;
        output["hero_names"][key] = {{"config_id", config}, {"name", d.TableText(heroTpl, row, {"getName", "getHeroName", "getTitle"})}};
    }
    output["pet_catalog"] = Json::array();
    auto* catalog = d.Optional(d.x.GetGlobal("L_CatalogStore"), "getAllCatalog");
    auto* statuses = d.x.Get(catalog, "petCatalogMap");
    auto* detail = d.x.Get(catalog, "petCatalog");
    std::set<int> catalogIds;
    for (auto* table : {statuses, detail}) for (auto* key : d.x.Keys(table)) { const auto id = static_cast<int>(d.Number(key)); if (id > 0) catalogIds.insert(id); }
    for (const auto id : catalogIds) {
        const auto lookup = [&](Object* table) { auto* row = d.x.Get(table, d.x.Box(id)); return row ? row : d.x.Get(table, std::to_string(id)); };
        auto* row = lookup(detail);
        const auto rewards = static_cast<int>(d.Number(d.Get(row, "reportRewardTimes")));
        Json colors = Json::array(), tasks = Json::array();
        auto* rawColors = d.Get(row, "starColors");
        for (auto* key : d.x.Keys(rawColors)) { const auto value = d.Number(d.x.Get(rawColors, key)); if (value > 0) colors.push_back(value); }
        auto* rawTasks = d.Get(row, "tasks");
        for (auto* key : d.x.Keys(rawTasks)) {
            auto* task = d.x.Get(rawTasks, key);
            tasks.push_back({{"task_id", d.Number(d.Get(task, "task_id"))}, {"count", d.Number(d.Get(task, "count"))},
                {"complete", d.x.Boolean(d.Get(task, "complete"))}});
        }
        std::sort(colors.begin(), colors.end());
        std::sort(tasks.begin(), tasks.end(), [](const auto& a, const auto& b) { return a.at("task_id") < b.at("task_id"); });
        output["pet_catalog"].push_back({{"pet_id", id}, {"status", d.Number(lookup(statuses))},
            {"lv", d.Number(d.Get(row, "lv"))}, {"exp", d.Number(d.Get(row, "exp"))},
            {"rewarded_lv", d.Number(d.Get(row, "rewardedLv"))}, {"obtain_count", d.Number(d.Get(row, "obtainCount"))},
            {"report_reward_times", rewards}, {"star_colors", colors}, {"tasks", tasks},
            {"star_soul_remaining", std::max(0, 5 - rewards)}, {"star_soul_done", rewards >= 5}});
    }
    output["pet_catalog_count"] = output["pet_catalog"].size();
    output["home_hub_pet_guids"] = Json::array(); for (const auto id : hub) output["home_hub_pet_guids"].push_back(std::to_string(id));
    std::sort(pets.begin(), pets.end(), [](const auto& a, const auto& b) {
        return std::tuple{a.at("box_index"), a.at("box_slot"), a.at("pet_id")} < std::tuple{b.at("box_index"), b.at("box_slot"), b.at("pet_id")};
    });
    std::map<int, Json> species;
    std::map<int, std::set<int>> speciesBoxes;
    for (const auto& pet : pets) {
        const auto id = pet.at("pet_id").get<int>();
        if (id <= 0) continue;
        auto [it, inserted] = species.try_emplace(id);
        if (inserted) it->second = {{"pet_id", id}, {"name", pet.at("name")}, {"count", 0u}, {"flash_count", 0u}, {"color_count", 0u}, {"special_count", 0u}};
        auto& row = it->second;
        for (const auto* field : {"count", "flash_count", "color_count", "special_count"}) {
            const bool increment = std::string_view(field) == "count" || pet.at(std::string("is_") + std::string(field).substr(0, std::string(field).find('_'))).get<bool>();
            if (increment) row[field] = row[field].get<std::size_t>() + 1;
        }
        const auto box = pet.at("box_index").get<int>(); if (box > 0) speciesBoxes[id].insert(box);
    }
    output["species_counts"] = Json::array();
    for (auto& [id, row] : species) { row["boxes"] = speciesBoxes[id]; output["species_counts"].push_back(std::move(row)); }
    std::sort(output["species_counts"].begin(), output["species_counts"].end(), [](const auto& a, const auto& b) {
        return a.at("count") != b.at("count") ? a.at("count") > b.at("count") : a.at("pet_id") < b.at("pet_id");
    });
    output["boxes"] = Json::array();
    for (int index = 1; index <= output.at("box_count").get<int>(); ++index) output["boxes"].push_back({{"index", index},
        {"name", boxNames[static_cast<std::uint32_t>(index)]}, {"count", boxUsed[static_cast<std::uint32_t>(index)]}, {"limit", output["box_limit"]}});
    output["total_pets"] = pets.size(); output["unique_species"] = species.size();
    auto result = output;
    for (const auto* privateField : {"gene_rarity", "talent_names", "talent_level", "rank_names"}) result.erase(privateField);
    for (auto& pet : result["pets"]) pet.erase("can_not_release");
    return result;
}

inline Json Inventory(Runtime& r, Data& d) {
    Json output; d.Player(output);
    std::map<std::uint32_t, Json> items;
    std::map<std::uint32_t, std::uint64_t> seedAmounts;
    auto* common = d.FirstTemplate({"getCommonItemTpl"});
    const auto metadata = [&](std::uint32_t id) {
        auto* row = d.Optional(common, "getTplById", {d.x.Box(id)});
        return Json{{"id", id}, {"name", d.TableText(common, row, {"getName"})},
            {"bag_type", d.TableNumber(common, row, {"getBagType"})}, {"item_type", d.TableNumber(common, row, {"getType"})},
            {"rarity", d.TableNumber(common, row, {"getRarity"})}};
    };
    const auto add = [&](std::uint32_t id, std::uint64_t count, bool seeds) {
        if (!id || !count) return;
        auto [it, inserted] = items.try_emplace(id);
        if (inserted) { it->second = metadata(id); it->second.update({{"count", 0u}, {"bag_count", 0u}, {"seed_warehouse_count", 0u}}); }
        auto& row = it->second;
        row["count"] = row["count"].get<std::uint64_t>() + count;
        const auto field = seeds ? "seed_warehouse_count" : "bag_count";
        row[field] = row[field].get<std::uint64_t>() + count;
        if (seeds) seedAmounts[id] += count;
    };
    auto* bag = Static(r, World, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager");
    Require(bag != nullptr, "Inventory is not active");
    auto* bagItems = Call(r, bag, "getAllItem", "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.BagManager.BagItemData>");
    for (auto* key : r.Keys(bagItems)) {
        auto id = r.Value<std::int32_t>(key);
        if (id <= 0) continue;
        const auto count = r.Value<std::int32_t>(Call(r, bag, "getItemNumByItemId", "System.Int32", {"System.Int32"}, {&id}));
        if (count > 0) add(static_cast<std::uint32_t>(id), static_cast<std::uint64_t>(count), false);
    }
    if (auto* home = Home(r)) {
        for (auto* build : r.Items(Call(r, home, "GetBuildDatas", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>"))) {
            auto* automatic = build ? r.Ref(build, "auto", "Lens.Gameplay.UI.Home.HomeBuildAutoData") : nullptr;
            if (!automatic) continue;
            for (auto* seed : r.Items(r.Ref(automatic, "seeds", "System.Collections.Generic.List<Lens.Gameplay.UI.CommonItem>"))) {
                if (seed) add(r.Read<std::uint32_t>(seed, "itemId", "System.UInt32"), r.Read<std::uint32_t>(seed, "itemNum", "System.UInt32"), true);
            }
        }
    }
    output["items"] = Json::array(); for (auto& [id, item] : items) { static_cast<void>(id); output["items"].push_back(std::move(item)); }
    output["seed_warehouse"] = Json::array();
    for (const auto& [id, count] : seedAmounts) { auto row = metadata(id); row["count"] = count; output["seed_warehouse"].push_back(std::move(row)); }
    output["home_buildings"] = Json::array();
    if (auto* home = Home(r)) for (auto* row : r.Items(r.Ref(home, "m_buildId2HomeBagBuildData",
        "System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.UI.Home.HomeBagBuildData>"))) {
        if (!row) continue;
        const auto id = r.Read<std::int32_t>(row, "BuildId", "System.Int32");
        const auto total = r.Read<std::int32_t>(row, "TotalNum", "System.Int32");
        const auto used = r.Read<std::int32_t>(row, "UsedNum", "System.Int32");
        if (id > 0 && (total > 0 || used > 0)) output["home_buildings"].push_back({{"id", id}, {"total", total}, {"used", used}, {"available", std::max(0, total - used)}});
    }
    std::sort(output["home_buildings"].begin(), output["home_buildings"].end(), [](const auto& a, const auto& b) { return a.at("id") < b.at("id"); });
    output["item_count"] = output["items"].size(); output["seed_warehouse_count"] = output["seed_warehouse"].size();
    output["home_building_count"] = output["home_buildings"].size();
    return output;
}
} // namespace cabbird::plugins::inventory
