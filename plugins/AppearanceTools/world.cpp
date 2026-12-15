// Appearance and local trial hero behavior imported from CarolBcsi/Kibo (AGPL-3.0-only).
#include "world.hpp"
#include "world_dorm.hpp"
#include "world_wardrobe.hpp"
#include "runtime.hpp"
#include "appearance_unlock_policy.hpp"
#include "appearance_settings.hpp"
#include "skin_cutin_mapping.hpp"
#include <optional>
#include <atomic>
#include <nlohmann/json.hpp>
#include <algorithm>

#include <charconv>
#include <chrono>
#include <cmath>
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <limits>
#include <set>
#include <type_traits>
#include <tuple>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cabbird::plugins::appearance::world {
namespace {
Il2cpp* api{};
bool initialized{};
struct Bindings {const void* loading{};} b;
template<class T> void MergeResolved(T*& current, T* candidate) { if (!current) current = candidate; }
template<class T, std::size_t Size> void MergeResolved(std::array<T, Size>& current, const std::array<T, Size>& candidate) {
    for (std::size_t i = 0; i < Size; ++i) MergeResolved(current[i], candidate[i]);
}
template<class T, class... Members> void MergeResolved(T& current, const T& candidate, Members... members) {
    (MergeResolved(current.*members, candidate.*members), ...);
}
ULONGLONG next_binding_retry{};
std::string skin_error, tuning_error;
bool hero_max_level{}, hero_max_rank{}, hero_max_tuning{};
ULONGLONG next_tuning_tick{};
bool HookFailure(std::string_view, std::string_view method, std::string& error) {
    if (error.empty()) error = std::string(method) + " hook installation failed";
    return false;
}

bool IsInteger(const void* type) {
    return api->TypeMatches(type, "System.Int32") || api->TypeMatches(type, "System.UInt32") ||
           api->TypeMatches(type, "@enum32");
}
// $id means the original ABI's 32-bit identifier (signed, unsigned, or enum).
// Managed invocation uses metadata, so there is no native parameter-layout guess.
const void* Method(void* klass, std::string_view name,
                   std::initializer_list<std::string_view> parameters,
                   std::string_view result, bool is_static = false) {
    if (!klass) return nullptr;
    for (auto* current = klass; current; current = api->class_get_parent(current)) {
        const void* found{};
        void* iterator{};
        while (const auto* method = api->class_get_methods(current, &iterator)) {
            if (name != api->method_get_name(method) ||
                parameters.size() != api->method_get_param_count(method)) continue;
            unsigned impl{};
            if (((api->method_get_flags(method, &impl) & 0x10) != 0) != is_static) continue;
            const auto* rt = api->method_get_return_type(method);
            if (!(result == "$id" ? IsInteger(rt) : api->TypeMatches(rt, result))) continue;
            bool match = true;
            unsigned index{};
            for (auto shape : parameters) {
                const auto* type = api->method_get_param(method, index++);
                if ((api->type_is_byref(type) && !shape.ends_with("&")) ||
                    !(shape == "$id" ? IsInteger(type) : api->TypeMatches(type, shape))) match = false;
            }
            if (!match) continue;
            if (found) return nullptr; // Ambiguous metadata is unavailable.
            found = method;
        }
        if (found) return found;
    }
    return nullptr;
}
struct ClassBinding { std::string namespc, name; void* klass{}; };
std::vector<ClassBinding> binding_classes;
void* Class(std::string_view ns, std::string_view name) {
    for (const auto& binding : binding_classes)
        if (binding.namespc == ns && binding.name == name) return binding.klass;
    auto* klass = api->FindClass(ns, name);
    if (klass) binding_classes.push_back({std::string(ns), std::string(name), klass});
    return klass;
}
void* Field(void* klass, std::string_view name, bool is_static = false) {
    return klass ? api->FindField(klass, name, "@ref", is_static) : nullptr;
}
ManagedObject* Read(ManagedObject* instance, void* field) {
    if (!field || !instance) return nullptr;
    ManagedObject* value{};
    api->field_get_value(instance, field, &value);
    return value;
}
ManagedObject* ReadStatic(void* field) {
    ManagedObject* value{};
    if (field) api->field_static_get_value(field, &value);
    return value;
}
ManagedObject* Call(const void* method, ManagedObject* object, void** args, std::string& error) {
    if (!method) { error = "Required home metadata is unavailable"; return nullptr; }
    void* instance = object;
    // Object.GetType and other inherited reference methods still receive the
    // boxed object, even when its actual runtime class is a value type.
    if (object && api->class_is_valuetype(api->method_get_class(method))) instance = api->object_unbox(object);
    return api->Invoke(method, instance, args, error);
}
bool Integer(ManagedObject* boxed, std::uint32_t& value) {
    if (!boxed) return false;
    auto* klass = api->object_get_class(boxed);
    if (!IsInteger(api->class_get_type(klass))) return false;
    std::memcpy(&value, api->object_unbox(boxed), sizeof(value));
    return true;
}
bool Boolean(ManagedObject* boxed, bool& value) {
    if (!boxed || !api->TypeMatches(api->class_get_type(api->object_get_class(boxed)), "System.Boolean")) return false;
    value = *static_cast<const bool*>(api->object_unbox(boxed));
    return true;
}
bool True(const void* method, ManagedObject* object, std::string& error) {
    bool value{};
    auto* boxed = Call(method, object, nullptr, error);
    if (!error.empty()) return false;
    if (!Boolean(boxed, value)) error = "Home predicate did not return Boolean";
    return value;
}
struct Entry {
    std::uint32_t key{};
    std::unique_ptr<ManagedRoot> value;
};
// Snapshot dictionaries through their public managed enumerator contract.
// No Dictionary/Entry/Enumerator struct layout is copied from the dump.
bool Dictionary(ManagedObject* dictionary, bool integer_keys, std::vector<Entry>& entries, std::string& error) {
    if (!dictionary) { error = "Home collection is not active"; return false; }
    ManagedRoot dictionary_root(*api, dictionary);
    auto* klass = api->object_get_class(dictionary);
    const auto* count_method = Method(klass, "get_Count", {}, "System.Int32");
    std::uint32_t count{};
    if (!Integer(Call(count_method, dictionary, nullptr, error), count) || !error.empty()) return false;
    if (count > 4096) { error = "Home collection exceeds the recovered 4096-entry bound"; return false; }
    const auto* begin = Method(klass, "GetEnumerator", {}, "@value");
    if (!begin) begin = Method(klass, "GetEnumerator", {}, "@ref");
    auto* enumerator = Call(begin, dictionary, nullptr, error);
    if (!enumerator || !error.empty()) return false;
    ManagedRoot enumerator_root(*api, enumerator);
    auto* enumerator_class = api->object_get_class(enumerator);
    const auto* move = Method(enumerator_class, "MoveNext", {}, "System.Boolean");
    const auto* current = Method(enumerator_class, "get_Current", {}, "@value");
    const auto* dispose = Method(enumerator_class, "Dispose", {}, "System.Void");
    if (!move || !current) { error = "Home dictionary enumerator shape is unavailable"; return false; }
    while (True(move, enumerator, error)) {
        if (entries.size() >= count) { error = "Home dictionary changed during enumeration"; break; }
        auto* pair = Call(current, enumerator, nullptr, error);
        if (!pair || !error.empty()) break;
        ManagedRoot pair_root(*api, pair);
        auto* pair_class = api->object_get_class(pair);
        if (std::string_view(api->class_get_namespace(pair_class)) != "System.Collections.Generic" ||
            !std::string_view(api->class_get_name(pair_class)).starts_with("KeyValuePair`")) {
            error = "Home dictionary did not return KeyValuePair"; break;
        }
        std::uint32_t key{};
        if (integer_keys) {
            auto* key_value = Call(Method(pair_class, "get_Key", {}, "$id"), pair, nullptr, error);
            if (!Integer(key_value, key)) { if (error.empty()) error = "Home dictionary key is not a 32-bit identifier"; break; }
        }
        auto* value = Call(Method(pair_class, "get_Value", {}, "@ref"), pair, nullptr, error);
        if (!error.empty()) break;
        entries.push_back({key, std::make_unique<ManagedRoot>(*api, value)});
    }
    if (dispose) { std::string disposal_error; Call(dispose, enumerator, nullptr, disposal_error); if (error.empty()) error = disposal_error; }
    return error.empty();
}
// Local appearance: original 0x180045B70 intercepts SendMsg rather than sending
// an unowned skin selection to the server. 0x18002A780/0x180047AD0 update the
// store and formation-create records before requesting a model refresh.
struct SkinBindings {
    void* player_manager_field{};
    void* hero_manager_field{};
    const void* player_data{};
    const void* adapter{};
    const void* player_id{};
    const void* refresh{};
    const void* mount_control{};
    const void* dispatch_refresh{};
    void* hero_store{};
    void* hero_dictionary{};
    void* pet_store_field{};
    const void* pet_entity{};
    const void* handle_entity{};
    void* entity_data{};
    void* kibo_class{};
    void* kibo_skin{};
    void* alive_guid{};
    const void* pet_store{};
    void* pet_dictionary{};
    void* formations{};
    void* creation_dictionary{};
    void* formation_creation{};
    void* formation_hero_status{};
    void* formation_pet_status{};
    void* hero_guid{};
    void* hero_config{};
    void* hero_owner{};
    void* hero_clothing{};
    std::array<void*, 4> hero_stats{};
    void* pet_guid{};
    void* pet_config{};
    void* pet_skin{};
    void* creation_hero_guid{};
    void* creation_hero_config{};
    void* creation_pet_guid{};
    void* creation_clothing{};
    void* creation_pet_skin{};
    void* pet_skin_ids{};
    const void* pet_table_instance{};
    const void* hero_clothing_ids{};
    const void* pet_table_data{};
    const void* pet_table_id{};
    const void* pet_table_kibo{};
    const void* send{};
    const void* has_hero{};
    void* packet_data{};
    void* hero_request{};
    const void* pet_populate{};
    const void* pet_sync_normal{};
    const void* pet_sync_trial{};
    void* pet_class{};
    void* pet_owner_hero{};
    void* pet_request{};
    void* pet_response{};
    const void* hero_request_guid{};
    const void* hero_request_skin{};
    const void* pet_request_guid{};
    const void* pet_request_skin{};
    const void* pet_response_ctor{};
    const void* pet_response_guid{};
    const void* pet_response_skin{};
} sb;
using SendFunction = void(*)(ManagedObject*, std::uint32_t, const void*);
using HasFunction = bool(*)(ManagedObject*, std::int32_t, const void*);
MethodHook send_hook, hero_hook, pet_sync_hook, pet_normal_hook, pet_trial_hook;
SendFunction original_send{};
HasFunction original_has_hero{};
using PetPopulateFunction = void(*)(ManagedObject*, ManagedObject*, const void*);
PetPopulateFunction original_pet_populate{};
PetPopulateFunction original_pet_normal{}, original_pet_trial{};
std::atomic<unsigned> skin_callbacks{};
std::atomic<bool> hero_enabled{}, pet_enabled{};
bool wardrobe_unlock_requested{};
struct CallbackLease {
    CallbackLease() { skin_callbacks.fetch_add(1, std::memory_order_acq_rel); }
    ~CallbackLease() { skin_callbacks.fetch_sub(1, std::memory_order_acq_rel); }
};
struct Change {
    std::unique_ptr<ManagedRoot> object;
    void* field{};
    std::uint32_t original{}, applied{};
    bool pet{};
};
std::vector<Change> skin_changes;
std::unordered_map<std::uint64_t, std::uint32_t> chosen_hero_skins, chosen_pet_skins;
std::unordered_map<std::uint32_t, std::uint32_t> chosen_hero_configs;
#include "world_skin_cutin.hpp"
struct PetIdentity { std::uint64_t guid{}, hero{}; std::uint32_t config{}; };
std::unordered_map<std::uint64_t, PetIdentity> pet_identities;
// Original 0x18002AF30 installs these clothing-sync and skill compatibility hooks.
// Metadata supplies every class/field/method; no original object offsets are used.
struct HeroSkillBindings {
    const void* using_clothing{}; const void* sync_hero{};
    const void* get_skill_two{};
    const void* priority{}; const void* slot{}; const void* no_slot{};
    const void* add_mapping{}; const void* is_skinned{};
    void* skills{}; void* no_slot_skills{}; void* skin_forward{};
    void* skin_reverse{}; void* grade_reverse{};
    void* skill_id{}; void* skill_priority{};
} kb;
std::array<MethodHook, 8> skill_hooks;
using UsingFunction = std::int32_t(*)(ManagedObject*, std::uint64_t, std::int32_t, const void*);
using SyncFunction = ManagedObject*(*)(ManagedObject*, ManagedObject*, const void*);
using SkillOneFunction = ManagedObject*(*)(ManagedObject*, std::int32_t, const void*);
using SkillTwoFunction = ManagedObject*(*)(ManagedObject*, std::int32_t, bool, const void*);
using PriorityFunction = std::int32_t(*)(ManagedObject*, std::int32_t, const void*);
using SlotFunction = std::int32_t(*)(ManagedObject*, std::int32_t, bool, const void*);
using MappingFunction = void(*)(ManagedObject*, std::int32_t, std::int32_t, const void*);
using SkinnedFunction = bool(*)(std::int32_t, std::int32_t, std::int32_t*, const void*);
UsingFunction original_using{};
SyncFunction original_sync{};
SkillOneFunction original_no_slot{};
SkillTwoFunction original_skill_two{};
PriorityFunction original_priority{};
SlotFunction original_slot{};
MappingFunction original_mapping{};
SkinnedFunction original_skinned{};
std::unique_ptr<ManagedRoot> expanded_pet_set;
std::vector<std::int32_t> added_pet_skins;
std::uint32_t pet_skin_catalog_count{};
bool pet_skin_catalog_known{};
ULONGLONG next_pet_catalog{};
std::string pet_catalog_error;
bool refresh_pending{};
ULONGLONG next_skin_tick{}, next_refresh{};
// Rebuild for a changed local selection, not for a replaced player-data snapshot.
// Synchronization can replace managed records while the displayed model stays alive.
std::unordered_map<std::uint32_t, std::uint32_t> refreshed_hero_skins;

void ResetHeroRefreshes() {
    refreshed_hero_skins.clear();
}

std::uint32_t Read32(ManagedObject* object, void* field) {
    std::uint32_t value{};
    if (object && field) api->field_get_value(object, field, &value);
    return value;
}
std::uint64_t Read64(ManagedObject* object, void* field) {
    std::uint64_t value{};
    if (object && field) api->field_get_value(object, field, &value);
    return value;
}
bool UInt64(ManagedObject* value, std::uint64_t& result) {
    if (!value) return false;
    const auto* type = api->class_get_type(api->object_get_class(value));
    if (!api->TypeMatches(type, "System.UInt64")) return false;
    std::memcpy(&result, api->object_unbox(value), sizeof(result));
    return true;
}
bool Change32(ManagedObject* object, void* field, std::uint32_t value, bool pet) {
    if (!object || !field) return false;
    const auto current = Read32(object, field);
    if (current == value) return false;
    auto it = std::find_if(skin_changes.begin(), skin_changes.end(), [&](const Change& change) {
        return change.object->Get() == object && change.field == field;
    });
    if (it == skin_changes.end()) {
        skin_changes.push_back({std::make_unique<ManagedRoot>(*api, object), field, current, value, pet});
    } else {
        // Preserve a subsequent server-sync value as the new restore baseline.
        if (current != it->applied) it->original = current;
        it->applied = value;
    }
    api->field_set_value(object, field, &value);
    return true;
}
void RestoreChanges(bool pet) {
    if (!pet) ResetHeroRefreshes();
    for (auto it = skin_changes.begin(); it != skin_changes.end();) {
        if (it->pet != pet) { ++it; continue; }
        auto* object = it->object->Get();
        if (object && Read32(object, it->field) == it->applied) {
            api->field_set_value(object, it->field, &it->original);
            if (it->field == sb.creation_clothing || it->field == sb.creation_pet_skin) refresh_pending = true;
        }
        it = skin_changes.erase(it);
    }
    // Refresh only if the formation itself was edited, not for catalog-only changes.
}
namespace local_tuning {
void Bind();
bool Ready();
bool RankReady();
bool Install(std::string& error);
bool Tick(std::string& error);
bool Stop(std::string& error);
bool HasChanges();
ManagedObject* Baseline(ManagedObject* hero, void* field);
}
bool TuningAvailable() {
    return b.loading && sb.player_manager_field && sb.player_data && sb.hero_store && sb.hero_dictionary &&
        std::all_of(sb.hero_stats.begin(), sb.hero_stats.end(), [](void* field) { return field != nullptr; });
}
ManagedObject* Player(std::string& error) {
    auto* manager = ReadStatic(sb.player_manager_field);
    if (!manager) { error = "Player manager is not active"; return nullptr; }
    return Call(sb.player_data, manager, nullptr, error);
}
bool ApplyTuning(std::string& error) {
    return local_tuning::Tick(error);
}
ManagedObject* Adapter(std::string& error) {
    auto* manager = ReadStatic(sb.player_manager_field);
    if (!manager) { error = "Player manager is not active"; return nullptr; }
    return Call(sb.adapter, manager, nullptr, error);
}
bool CreateRecords(ManagedObject* player, ManagedObject* adapter, std::uint64_t guid,
                   std::uint32_t config, std::uint32_t skin, bool pet, std::string& error,
                   bool refresh_model = true) {
    auto apply = [&](ManagedObject* create) {
        if (!create) return;
        const bool match = pet ? Read64(create, sb.creation_pet_guid) == guid :
            (Read64(create, sb.creation_hero_guid) == guid || Read32(create, sb.creation_hero_config) == config);
        if (!match) return;
        if (Change32(create, pet ? sb.creation_pet_skin : sb.creation_clothing, skin, pet) && refresh_model)
            refresh_pending = true;
    };
    std::vector<Entry> formation;
    if (auto* dictionary = Read(player, sb.formations)) {
        if (!Dictionary(dictionary, false, formation, error)) return false;
        for (auto& entry : formation) apply(Read(entry.value->Get(), sb.formation_creation));
    }
    std::vector<Entry> pending;
    if (auto* dictionary = Read(adapter, sb.creation_dictionary)) {
        if (!Dictionary(dictionary, false, pending, error)) return false;
        for (auto& entry : pending) apply(entry.value->Get());
    }
    return true;
}
bool ValidateHeroSkin(std::uint32_t config, std::uint32_t skin, std::string& error) {
    void* args[]{&config};
    auto* ids = Call(sb.hero_clothing_ids, nullptr, args, error);
    if (!ids || !error.empty()) return false;
    ManagedRoot root(*api, ids);
    const auto* contains = Method(api->object_get_class(ids), "Contains", {"System.Int32"}, "System.Boolean");
    void* find[]{&skin};
    bool valid{};
    if (!Boolean(Call(contains, ids, find, error), valid) || !valid) {
        if (error.empty()) error = "Skin does not belong to the selected hero's live clothing catalog";
        return false;
    }
    return true;
}
bool IsLocalHero(std::uint64_t guid, std::uint32_t owner, std::uint32_t local_owner) {
    // Recovered local/trial guard: a zero owner is normal for locally created
    // HeroData. Type-5 trial GUIDs are accepted; an explicit foreign owner is not.
    if (!local_owner || (owner && owner != local_owner)) return false;
    const auto guid_owner = static_cast<std::uint32_t>(guid);
    return !guid || !guid_owner || guid_owner == local_owner || (guid >> 56) == 5;
}
bool ApplyHeroRecords(ManagedObject* player, ManagedObject* hero, std::uint32_t owner,
                      std::uint32_t skin, const std::vector<ManagedObject*>& records,
                      std::string& error, bool refresh_model) {
    const auto guid = Read64(hero, sb.hero_guid);
    const auto config = Read32(hero, sb.hero_config);
    if (!IsLocalHero(guid, Read32(hero, sb.hero_owner), owner)) {
        if (error.empty()) error = "Selected hero does not belong to the local player";
        return false;
    }
    if (!ValidateHeroSkin(config, skin, error)) return false;
    bool changed{};
    for (auto* record : records) {
        if (record && Read32(record, sb.hero_config) == config &&
            IsLocalHero(Read64(record, sb.hero_guid), Read32(record, sb.hero_owner), owner))
            changed = Change32(record, sb.hero_clothing, skin, false) || changed;
    }
    auto* adapter = Adapter(error);
    if (!adapter || !CreateRecords(player, adapter, guid, config, skin, false, error, refresh_model)) return false;
    chosen_hero_configs[config] = skin;
    local_cutin::Prepare(config, skin);
    if (changed && refresh_model)
        if (auto* hero_manager = ReadStatic(sb.hero_manager_field)) Call(sb.dispatch_refresh, hero_manager, nullptr, error);
    if (error.empty()) {
        refreshed_hero_skins[config] = skin;
    }
    return error.empty();
}
bool ApplyHero(std::uint64_t guid, std::uint32_t skin, std::string& error, bool refresh_model = true) {
    auto* player = Player(error);
    if (!player) return false;
    ManagedRoot player_root(*api, player);
    auto* heroes = Read(player, sb.hero_store);
    if (!heroes) { error = "Hero store is not active"; return false; }
    ManagedRoot heroes_root(*api, heroes);
    const auto* get_hero = Method(api->object_get_class(heroes), "GetHero", {"System.UInt64"}, "Azur.Gameplay.PlayerModule.HeroData");
    void* args[]{&guid};
    auto* hero = Call(get_hero, heroes, args, error);
    if (!hero || !error.empty()) return false;
    ManagedRoot hero_root(*api, hero);
    auto* manager = ReadStatic(sb.player_manager_field);
    std::uint32_t owner{};
    if (!Integer(Call(sb.player_id, manager, nullptr, error), owner) || !error.empty()) return false;
    std::vector<Entry> entries;
    if (!Dictionary(Read(heroes, sb.hero_dictionary), false, entries, error)) return false;
    std::vector<ManagedObject*> records;
    records.reserve(entries.size());
    for (const auto& entry : entries) records.push_back(entry.value->Get());
    return ApplyHeroRecords(player, hero, owner, skin, records, error, refresh_model);
}
bool ResetHero(std::uint64_t guid, std::string& error) {
    auto* player = Player(error);
    if (!player || !error.empty()) return false;
    ManagedRoot player_root(*api, player);
    auto* store = Read(player, sb.hero_store);
    if (!store) { error = "Hero store is not active"; return false; }
    ManagedRoot store_root(*api, store);
    void* args[]{&guid};
    auto* hero = Call(Method(api->object_get_class(store), "GetHero", {"System.UInt64"},
        "Azur.Gameplay.PlayerModule.HeroData"), store, args, error);
    if (!hero || !error.empty()) { if (error.empty()) error = "Hero record is unavailable"; return false; }
    const auto config = Read32(hero, sb.hero_config);
    if (!config) { error = "Hero configuration is unavailable"; return false; }
    chosen_hero_configs.erase(config);
    local_cutin::mappings.erase(config);
    refreshed_hero_skins.erase(config);
    for (auto it = chosen_hero_skins.begin(); it != chosen_hero_skins.end();) {
        std::string detail;
        if (it->first == guid || ResolveHeroConfigId(it->first, detail) == config) it = chosen_hero_skins.erase(it);
        else ++it;
    }
    bool changed{};
    for (auto it = skin_changes.begin(); it != skin_changes.end();) {
        auto* object = it->object->Get();
        const bool match = !it->pet && object &&
            ((it->field == sb.hero_clothing && Read32(object, sb.hero_config) == config) ||
             (it->field == sb.creation_clothing &&
              (Read64(object, sb.creation_hero_guid) == guid || Read32(object, sb.creation_hero_config) == config)));
        if (!match) { ++it; continue; }
        if (Read32(object, it->field) == it->applied) {
            api->field_set_value(object, it->field, &it->original);
            changed = true;
        }
        it = skin_changes.erase(it);
    }
    if (changed) { refresh_pending = true; next_refresh = 0; }
    return true;
}
bool ApplySavedHeroes(std::string& error) {
    if (chosen_hero_configs.empty()) return true;
    auto* player = Player(error);
    if (!player || !error.empty()) return false;
    ManagedRoot player_root(*api, player);
    auto* heroes = Read(player, sb.hero_store);
    if (!heroes) { error = "Hero store is not active"; return false; }
    ManagedRoot heroes_root(*api, heroes);
    std::vector<Entry> records;
    if (!Dictionary(Read(heroes, sb.hero_dictionary), false, records, error)) return false;
    auto* manager = ReadStatic(sb.player_manager_field);
    std::uint32_t owner{};
    if (!manager || !Integer(Call(sb.player_id, manager, nullptr, error), owner) || !owner || !error.empty()) return false;
    std::unordered_map<std::uint32_t, std::vector<ManagedObject*>> selected_records;
    for (auto& entry : records) {
        auto* hero = entry.value->Get();
        if (!hero || !IsLocalHero(Read64(hero, sb.hero_guid), Read32(hero, sb.hero_owner), owner)) continue;
        const auto config = Read32(hero, sb.hero_config);
        const auto selected = chosen_hero_configs.find(config);
        if (selected == chosen_hero_configs.end() || !selected->second) continue;
        selected_records[config].push_back(hero);
    }
    // The snapshot roots above remain alive through all applications. Reuse
    // each configuration's records rather than enumerating the same managed
    // hero dictionary once again for every saved selection.
    for (const auto& [config, group] : selected_records) {
        auto* hero = group.front();
        const auto guid = Read64(hero, sb.hero_guid);
        const auto skin = chosen_hero_configs.at(config);
        const auto refreshed = refreshed_hero_skins.find(config);
        // Server sync can recreate creation records every second. Keep those
        // records selected without repeatedly destroying the displayed model.
        const bool refresh = refreshed == refreshed_hero_skins.end() || refreshed->second != skin;
        if (guid && !ApplyHeroRecords(player, hero, owner, skin, group, error, refresh)) return false;
    }
    // Unowned/unloaded configurations remain pending across login and virtual
    // GUID changes, rather than failing replay against a stale saved GUID.
    return error.empty();
}
bool ApplyPet(std::uint64_t guid, std::uint32_t skin, std::string& error) {
    auto* player = Player(error);
    if (!player) return false;
    ManagedRoot player_root(*api, player);
    auto* store = Call(sb.pet_store, player, nullptr, error);
    if (!store || !error.empty()) return false;
    ManagedRoot store_root(*api, store);
    const auto* get_pet = Method(api->object_get_class(store), "GetPet", {"System.UInt64", "System.Boolean"}, "Lens.Gameplay.UI.PetData");
    bool own_only = false;
    void* args[]{&guid, &own_only};
    auto* pet = Call(get_pet, store, args, error);
    if (!pet || !error.empty()) { if (error.empty()) error = "Pet record is unavailable"; return false; }
    ManagedRoot pet_root(*api, pet);
    if (skin) {
        bool warn = false;
        void* lookup[]{&skin, &warn};
        auto* config = Call(sb.pet_table_data, nullptr, lookup, error);
        if (!config || !error.empty()) return false;
        ManagedRoot config_root(*api, config);
        std::uint32_t actual{}, kibo{};
        if (!Integer(Call(sb.pet_table_id, config, nullptr, error), actual) || actual != skin ||
            !Integer(Call(sb.pet_table_kibo, config, nullptr, error), kibo) || kibo != Read32(pet, sb.pet_config)) {
            if (error.empty()) error = "Skin does not belong to the selected pet's live catalog";
            return false;
        }
    }
    pet_identities[guid] = {Read64(pet, sb.pet_guid), Read64(pet, sb.pet_owner_hero), Read32(pet, sb.pet_config)};
    Change32(pet, sb.pet_skin, skin, true);
    auto* adapter = Adapter(error);
    if (!adapter || !CreateRecords(player, adapter, guid, 0, skin, true, error)) return false;
    const auto canonical = Read64(pet, sb.pet_guid);
    // 0x180047AD0 also updates the live pet's KiBoData before recreating its model.
    if (auto* handle = Call(sb.pet_entity, player, nullptr, error)) {
        ManagedRoot handle_root(*api, handle);
        if (auto* entity = Call(sb.handle_entity, handle, nullptr, error)) {
            ManagedRoot entity_root(*api, entity);
            auto* data = Read(entity, sb.entity_data);
            if (data && api->object_get_class(data) == sb.kibo_class) {
                const auto live_guid = Read64(data, sb.alive_guid);
                if (live_guid == guid || live_guid == canonical ||
                    ((live_guid & 0x00ffffffffffffffULL) == (guid & 0x00ffffffffffffffULL)))
                    Change32(data, sb.kibo_skin, skin, true);
            }
        }
    }
    if (!error.empty()) return false;
    if (canonical != guid && !CreateRecords(player, adapter, canonical, 0, skin, true, error)) return false;
    return error.empty();
}
bool RestorePetSet(std::string& error) {
    if (!expanded_pet_set) return true;
    auto* set = expanded_pet_set->Get();
    const auto* remove = Method(api->object_get_class(set), "Remove", {"System.Int32"}, "System.Boolean");
    for (auto id : added_pet_skins) {
        void* args[]{&id};
        Call(remove, set, args, error);
        if (!error.empty()) return false;
    }
    added_pet_skins.clear(); expanded_pet_set.reset();
    return true;
}
bool PetCatalog(std::set<std::int32_t>& ids, std::string& error) {
    if (!sb.pet_table_instance || !sb.pet_table_id) { error = "Pet skin catalog metadata is unavailable"; return false; }
    bool parse = true; void* args[]{&parse};
    auto* table = Call(sb.pet_table_instance, nullptr, args, error);
    if (!table || !error.empty()) return false;
    ManagedRoot table_root(*api, table);
    auto* enumerator = Call(Method(api->object_get_class(table), "GetEnumerator", {}, "@value"), table, nullptr, error);
    if (!enumerator || !error.empty()) return false;
    ManagedRoot enum_root(*api, enumerator);
    auto* enum_class = api->object_get_class(enumerator);
    const auto* move = Method(enum_class, "MoveNext", {}, "System.Boolean");
    const auto* current = Method(enum_class, "get_Current", {}, "@value");
    std::size_t scanned{};
    while (True(move, enumerator, error)) {
        if (++scanned > 8192) { error = "Pet skin catalog exceeds its 8192-row bound"; break; }
        auto* pair = Call(current, enumerator, nullptr, error);
        if (!pair || !error.empty()) break;
        ManagedRoot pair_root(*api, pair);
        const auto* value = Method(api->object_get_class(pair), "get_Value", {}, "Azur.Gameplay.Table.TDPetSkin");
        auto* config = Call(value, pair, nullptr, error);
        if (!config || !error.empty()) break;
        ManagedRoot config_root(*api, config);
        std::uint32_t id{};
        if (!Integer(Call(sb.pet_table_id, config, nullptr, error), id)) { if (error.empty()) error = "Pet skin catalog id is unavailable"; break; }
        if (id && id <= INT32_MAX) ids.insert(static_cast<std::int32_t>(id));
    }
    const auto* dispose = Method(enum_class, "Dispose", {}, "System.Void");
    if (dispose) { std::string detail; Call(dispose, enumerator, nullptr, detail); if (error.empty()) error = detail; }
    if (!error.empty()) return false;
    pet_skin_catalog_count = static_cast<std::uint32_t>(ids.size()); pet_skin_catalog_known = true;
    pet_catalog_error.clear(); next_pet_catalog = GetTickCount64() + 5000;
    return true;
}
bool ExpandPetSet(std::string& error) {
    auto* player = Player(error);
    if (!player) return false;
    ManagedRoot player_root(*api, player);
    auto* store = Call(sb.pet_store, player, nullptr, error);
    if (!store || !error.empty()) return false;
    ManagedRoot store_root(*api, store);
    auto* set = Read(store, sb.pet_skin_ids);
    if (!set) { error = "Pet skin inventory is not active"; return false; }
    if (expanded_pet_set && expanded_pet_set->Get() == set) return true;
    std::set<std::int32_t> ids;
    if (!PetCatalog(ids, error) || !RestorePetSet(error)) return false;
    expanded_pet_set = std::make_unique<ManagedRoot>(*api, set);
    const auto* add = Method(api->object_get_class(set), "Add", {"System.Int32"}, "System.Boolean");
    for (auto id : ids) {
        bool inserted{}; void* item[]{&id};
        if (!Boolean(Call(add, set, item, error), inserted) || !error.empty()) {
            if (error.empty()) error = "Pet skin inventory Add did not return Boolean";
            std::string restore_error;
            if (!RestorePetSet(restore_error)) error += "; " + restore_error;
            return false;
        }
        if (inserted) added_pet_skins.push_back(id);
    }
    return true;
}
void RefreshModels(std::string& error, bool stopping = false) {
    const auto now = GetTickCount64();
    if (!refresh_pending || (!stopping && now < next_refresh)) return;
    // Busy formations and unavailable scene context are retried, but must not
    // enumerate their dictionaries again on every intervening game frame.
    next_refresh = now + 100;
    auto* player = Player(error);
    if (!player) return;
    ManagedRoot root(*api, player);
    // 0x18002ACE0 waits while mounted or formation creation is in progress.
    if (True(sb.mount_control, player, error) || !error.empty()) return;
    std::vector<Entry> formation;
    if (!Dictionary(Read(player, sb.formations), false, formation, error)) return;
    for (auto& entry : formation) {
        auto* f = entry.value->Get();
        if (Read32(f, sb.formation_hero_status) || Read32(f, sb.formation_pet_status)) return;
    }
    auto* adapter = Adapter(error);
    if (!adapter) return;
    bool force = true; void* args[]{nullptr, &force};
    Call(sb.refresh, adapter, args, error);
    if (error.empty()) { refresh_pending = false; next_refresh = GetTickCount64() + 900; }

}
bool HeroHookActive(const void* method, const MethodHook& hook, bool managed = true) {
    return hero_enabled.load(std::memory_order_acquire) && hook.MatchesMethod(method) &&
        (!managed || (api && api->IsGameThread()));
}
std::int32_t MappedSkill(ManagedObject* property, void* field, std::int32_t id, std::string& error) {
    auto* map = Read(property, field);
    if (!map) return 0;
    ManagedRoot root(*api, map);
    void* args[]{&id};
    auto* klass = api->object_get_class(map);
    bool contains{};
    if (!Boolean(Call(Method(klass, "ContainsKey", {"System.Int32"}, "System.Boolean"), map, args, error), contains) || !contains) return 0;
    std::uint32_t value{};
    if (!Integer(Call(Method(klass, "get_Item", {"System.Int32"}, "System.Int32"), map, args, error), value)) return 0;
    return static_cast<std::int32_t>(value);
}
ManagedObject* SkillInList(ManagedObject* list, std::int32_t id, std::string& error) {
    if (!list || id <= 0) return nullptr;
    ManagedRoot root(*api, list);
    auto* klass = api->object_get_class(list);
    std::uint32_t count{};
    if (!Integer(Call(Method(klass, "get_Count", {}, "System.Int32"), list, nullptr, error), count) || count > 256) return nullptr;
    const auto* get = Method(klass, "get_Item", {"System.Int32"}, "@ref");
    for (std::uint32_t i = 0; i < count; ++i) {
        void* args[]{&i};
        auto* skill = Call(get, list, args, error);
        if (!error.empty()) return nullptr;
        if (skill && Read32(skill, kb.skill_id) == static_cast<std::uint32_t>(id)) return skill;
    }
    return nullptr;
}
ManagedObject* SkillFallback(ManagedObject* property, std::int32_t id, std::string& error) {
    // 0x18002B1A0: direct -> skin reverse -> grade reverse(skin reverse)
    // -> grade reverse -> skin forward, always resolving against the real skill list.
    auto* list = Read(property, kb.skills);
    if (!list || id <= 0) return nullptr;
    ManagedRoot root(*api, list);
    if (auto* skill = SkillInList(list, id, error)) return skill;
    const auto reverse = MappedSkill(property, kb.skin_reverse, id, error);
    if (reverse > 0 && reverse != id) {
        if (auto* skill = SkillInList(list, reverse, error)) return skill;
        const auto graded = MappedSkill(property, kb.grade_reverse, reverse, error);
        if (auto* skill = SkillInList(list, graded, error)) return skill;
    }
    const auto graded = MappedSkill(property, kb.grade_reverse, id, error);
    if (graded > 0 && graded != id) if (auto* skill = SkillInList(list, graded, error)) return skill;
    const auto skinned = MappedSkill(property, kb.skin_forward, id, error);
    return skinned > 0 && skinned != id ? SkillInList(list, skinned, error) : nullptr;
}
ManagedObject* NoSlotLookup(ManagedObject* map, std::int32_t id, std::string& error) {
    if (!map || id <= 0) return nullptr;
    void* args[]{&id};
    auto* klass = api->object_get_class(map);
    bool contains{};
    if (!Boolean(Call(Method(klass, "ContainsKey", {"System.Int32"}, "System.Boolean"), map, args, error), contains) || !contains) return nullptr;
    return Call(Method(klass, "get_Item", {"System.Int32"}, "@ref"), map, args, error);
}
std::int32_t SelectedClothing(ManagedObject* hero) {
    if (!hero || !api || !api->IsGameThread()) return 0;
    std::string error;
    std::uint32_t local_owner{};
    auto* manager = ReadStatic(sb.player_manager_field);
    if (!manager || !Integer(Call(sb.player_id, manager, nullptr, error), local_owner) ||
        !IsLocalHero(Read64(hero, sb.hero_guid), Read32(hero, sb.hero_owner), local_owner)) return 0;
    const auto found = chosen_hero_configs.find(Read32(hero, sb.hero_config));
    return found != chosen_hero_configs.end() ? static_cast<std::int32_t>(found->second) : 0;
}
std::int32_t UsingClothingHookImpl(ManagedObject* store, std::uint64_t guid, std::int32_t config, const void* method) {
    CallbackLease lease;
    const auto result = original_using ? original_using(store, guid, config, method) : config;
    if (!store || !guid || !HeroHookActive(method, skill_hooks[0])) return result;
    try {
        std::string error;
        void* args[]{&guid};
        auto* hero = Call(Method(api->object_get_class(store), "GetHero", {"System.UInt64"}, "Azur.Gameplay.PlayerModule.HeroData"), store, args, error);
        if (const auto selected = SelectedClothing(hero); selected > 0) {

            return selected;
        }
    } catch (...) { skin_error = "Native exception in clothing lookup"; }
    return result;
}
std::int32_t UsingClothingHook(ManagedObject* store, std::uint64_t guid, std::int32_t config, const void* method) noexcept {
    std::int32_t result{};
    try { if (api && api->RunHook(skill_hooks[0], [&] { result = UsingClothingHookImpl(store, guid, config, method); }, [&] { try { result = original_using ? (original_using)(store, guid, config, method) : 0; } catch (...) { result = 0; } })) return result; } catch (...) {}
    try { return original_using ? (original_using)(store, guid, config, method) : 0; } catch (...) { return 0; }
}

ManagedObject* SyncHeroHookImpl(ManagedObject* store, ManagedObject* proto, const void* method) {
    CallbackLease lease;
    auto* hero = original_sync ? original_sync(store, proto, method) : nullptr;
    if (!hero || !HeroHookActive(method, skill_hooks[1])) return hero;
    try {
        ManagedRoot root(*api, hero);
        if (const auto selected = SelectedClothing(hero); selected > 0) {
            Change32(hero, sb.hero_clothing, selected, false);

        }
    } catch (...) { skin_error = "Native exception in clothing synchronization"; }
    return hero;
}
ManagedObject* SyncHeroHook(ManagedObject* store, ManagedObject* proto, const void* method) noexcept {
    ManagedObject* result{};
    try { if (api && api->RunHook(skill_hooks[1], [&] { result = SyncHeroHookImpl(store, proto, method); }, [&] { try { result = original_sync ? (original_sync)(store, proto, method) : nullptr; } catch (...) { result = nullptr; } })) return result; } catch (...) {}
    try { return original_sync ? (original_sync)(store, proto, method) : nullptr; } catch (...) { return nullptr; }
}

ManagedObject* GetSkillTwoHookImpl(ManagedObject* property, std::int32_t id, bool base_skill, const void* method) {
    CallbackLease lease;
    auto* result = original_skill_two ? original_skill_two(property, id, base_skill, method) : nullptr;
    if (result || !property || id <= 0 || !HeroHookActive(method, skill_hooks[2])) return result;
    if (!base_skill && original_skill_two) result = original_skill_two(property, id, true, method);
    if (result) {

        return result;
    }
    try { std::string error; result = SkillFallback(property, id, error);

        return result; }
    catch (...) { skin_error = "Native exception in skin skill lookup"; return result; }
}
ManagedObject* GetSkillTwoHook(ManagedObject* property, std::int32_t id, bool base_skill, const void* method) noexcept {
    ManagedObject* result{};
    try { if (api && api->RunHook(skill_hooks[2], [&] { result = GetSkillTwoHookImpl(property, id, base_skill, method); }, [&] { try { result = original_skill_two ? (original_skill_two)(property, id, base_skill, method) : nullptr; } catch (...) { result = nullptr; } })) return result; } catch (...) {}
    try { return original_skill_two ? (original_skill_two)(property, id, base_skill, method) : nullptr; } catch (...) { return nullptr; }
}

std::int32_t SkillPriorityHookImpl(ManagedObject* property, std::int32_t id, const void* method) {
    CallbackLease lease;
    const auto result = original_priority ? original_priority(property, id, method) : 1;
    if (result != 1 || !property || id <= 0 || !HeroHookActive(method, skill_hooks[3])) return result;
    try {
        std::string error;
        if (auto* skill = SkillFallback(property, id, error)) {
            const auto priority = static_cast<std::int32_t>(Read32(skill, kb.skill_priority));

            return priority;
        }
    } catch (...) { skin_error = "Native exception in skin skill priority"; }
    return result;
}
std::int32_t SkillPriorityHook(ManagedObject* property, std::int32_t id, const void* method) noexcept {
    std::int32_t result{};
    try { if (api && api->RunHook(skill_hooks[3], [&] { result = SkillPriorityHookImpl(property, id, method); }, [&] { try { result = original_priority ? (original_priority)(property, id, method) : 1; } catch (...) { result = 1; } })) return result; } catch (...) {}
    try { return original_priority ? (original_priority)(property, id, method) : 1; } catch (...) { return 1; }
}

std::int32_t SkillSlotHookImpl(ManagedObject* property, std::int32_t id, bool base_skill, const void* method) {
    CallbackLease lease;
    auto result = original_slot ? original_slot(property, id, base_skill, method) : 0;
    if (result || !property || id <= 0 || !original_slot || !HeroHookActive(method, skill_hooks[4])) return result;
    if (!base_skill) result = original_slot(property, id, true, method);
    if (result) return result;
    try {
        std::string error;
        auto mapped = MappedSkill(property, kb.skin_reverse, id, error);
        if (mapped > 0 && mapped != id) result = original_slot(property, mapped, true, method);
        if (!result) {
            mapped = MappedSkill(property, kb.grade_reverse, id, error);
            if (mapped > 0 && mapped != id) result = original_slot(property, mapped, true, method);
        }
    } catch (...) { skin_error = "Native exception in skin skill slot"; }

    return result;
}
std::int32_t SkillSlotHook(ManagedObject* property, std::int32_t id, bool base_skill, const void* method) noexcept {
    std::int32_t result{};
    try { if (api && api->RunHook(skill_hooks[4], [&] { result = SkillSlotHookImpl(property, id, base_skill, method); }, [&] { try { result = original_slot ? (original_slot)(property, id, base_skill, method) : 0; } catch (...) { result = 0; } })) return result; } catch (...) {}
    try { return original_slot ? (original_slot)(property, id, base_skill, method) : 0; } catch (...) { return 0; }
}

ManagedObject* NoSlotSkillHookImpl(ManagedObject* property, std::int32_t id, const void* method) {
    CallbackLease lease;
    auto* result = original_no_slot ? original_no_slot(property, id, method) : nullptr;
    if (result || !property || id <= 0 || !HeroHookActive(method, skill_hooks[5])) return result;
    try {
        std::string error;
        auto* map = Read(property, kb.no_slot_skills);
        if (!map) return result;
        ManagedRoot root(*api, map);
        result = NoSlotLookup(map, id, error);
        if (result) return result;
        auto mapped = MappedSkill(property, kb.skin_reverse, id, error);
        if (mapped > 0 && mapped != id) result = NoSlotLookup(map, mapped, error);
        if (result) return result;
        mapped = MappedSkill(property, kb.grade_reverse, id, error);
        if (mapped > 0 && mapped != id) result = NoSlotLookup(map, mapped, error);
    } catch (...) { skin_error = "Native exception in non-slot skin skill lookup"; }
    return result;
}
ManagedObject* NoSlotSkillHook(ManagedObject* property, std::int32_t id, const void* method) noexcept {
    ManagedObject* result{};
    try { if (api && api->RunHook(skill_hooks[5], [&] { result = NoSlotSkillHookImpl(property, id, method); }, [&] { try { result = original_no_slot ? (original_no_slot)(property, id, method) : nullptr; } catch (...) { result = nullptr; } })) return result; } catch (...) {}
    try { return original_no_slot ? (original_no_slot)(property, id, method) : nullptr; } catch (...) { return nullptr; }
}

void AddSkinMappingHookImpl(ManagedObject* property, std::int32_t from, std::int32_t to, const void* method) {
    CallbackLease lease;
    // Original 0x18002BDC0 is a no-op while local clothing is active.
    if (HeroHookActive(method, skill_hooks[6], false)) return;
    if (original_mapping) original_mapping(property, from, to, method);
}
void AddSkinMappingHook(ManagedObject* property, std::int32_t from, std::int32_t to, const void* method) noexcept {
    try { if (api && api->RunHook(skill_hooks[6], [&] { AddSkinMappingHookImpl(property, from, to, method); }, [&] { try { if (original_mapping) (original_mapping)(property, from, to, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_mapping) (original_mapping)(property, from, to, method); } catch (...) {}
}

bool IsSkinnedSkillHookImpl(std::int32_t hero, std::int32_t skill, std::int32_t* original, const void* method) {
    CallbackLease lease;
    if (HeroHookActive(method, skill_hooks[7], false)) { if (original) *original = 0; return false; }
    return original_skinned ? original_skinned(hero, skill, original, method) : false;
}
bool IsSkinnedSkillHook(std::int32_t hero, std::int32_t skill, std::int32_t* original, const void* method) noexcept {
    bool result{};
    try { if (api && api->RunHook(skill_hooks[7], [&] { result = IsSkinnedSkillHookImpl(hero, skill, original, method); }, [&] { try { result = original_skinned ? (original_skinned)(hero, skill, original, method) : false; } catch (...) { result = false; } })) return result; } catch (...) {}
    try { return original_skinned ? (original_skinned)(hero, skill, original, method) : false; } catch (...) { return false; }
}

bool SkillBindingsReady() {
    return kb.using_clothing && kb.sync_hero && kb.get_skill_two &&
        kb.priority && kb.slot && kb.no_slot && kb.add_mapping && kb.is_skinned &&
        kb.skills && kb.no_slot_skills && kb.skin_forward && kb.skin_reverse && kb.grade_reverse && kb.skill_id && kb.skill_priority;
}
bool InstallSkillHooks(std::string& error) {
    struct Entry { const void* method; void* detour; void** original; };
    const std::array<Entry, 8> entries{{
        {kb.using_clothing, reinterpret_cast<void*>(&UsingClothingHook), reinterpret_cast<void**>(&original_using)},
        {kb.sync_hero, reinterpret_cast<void*>(&SyncHeroHook), reinterpret_cast<void**>(&original_sync)},
        {kb.get_skill_two, reinterpret_cast<void*>(&GetSkillTwoHook), reinterpret_cast<void**>(&original_skill_two)},
        {kb.priority, reinterpret_cast<void*>(&SkillPriorityHook), reinterpret_cast<void**>(&original_priority)},
        {kb.slot, reinterpret_cast<void*>(&SkillSlotHook), reinterpret_cast<void**>(&original_slot)},
        {kb.no_slot, reinterpret_cast<void*>(&NoSlotSkillHook), reinterpret_cast<void**>(&original_no_slot)},
        {kb.add_mapping, reinterpret_cast<void*>(&AddSkinMappingHook), reinterpret_cast<void**>(&original_mapping)},
        {kb.is_skinned, reinterpret_cast<void*>(&IsSkinnedSkillHook), reinterpret_cast<void**>(&original_skinned)}
    }};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        if (!entry.method || skill_hooks[i].Installed()) continue;
        // CN GetSkill uses an interpreter thunk. Require the isolated hot route
        // as well as its native ABI before enabling this callback.
        if (i == 2) api->Evidence(entry.method, "skillGet");
        if (!skill_hooks[i].Install(*api, entry.method, entry.detour, entry.original, error)) return false;
    }
    return true;
}

// Local trial heroes, original 0x18005CB30 / 0x180061610. All game access
// follows managed metadata; these records do not grant server-side ownership.
namespace virtual_heroes {
struct Options {
    bool enabled{};
    std::uint32_t level{settings::kDefaultLevel}, rank{settings::kDefaultRank}, grade{settings::kDefaultGrade};
} options;
constexpr std::array<std::size_t,3> kTrialStatFields{0,1,3}; // lv, heroRank, heroGrade; never heroStar.
struct Binding {
    const void* all{}; const void* table{}; const void* usable{}; const void* collectible{};
    const void* max_rank{}; const void* rank_value{};
    const void* clothing{}; const void* clothing_id{}; const void* battle_id{}; const void* battle{};
    const void* attack{}; std::array<const void*,5> skill_lists{}; const void* refresh_skill{};
    const void* sync_base{}; const void* sync_attr{}; const void* sync_battle{};
    void* info{}; void* attr{}; void* battle_info{};
    void* config_map{}; void* soul{}; std::array<void*,4> borrowed{};
    void* skills{}; void* skill_info{}; void* formation_manager{};
    const void* sync_formation{}; const void* get_formation{}; const void* refresh_formation{}; const void* dispatch{};
    void* positions{}; void* control{};
} v;
struct MethodContract {
    void* owner{};
    std::string name, result;
    std::vector<std::string> parameters;
};
std::vector<MethodContract> validated_contracts;
struct Record { std::uint32_t config{}; std::unique_ptr<ManagedRoot> object, attribute_source; };
struct Formation { std::uint32_t type{}, index{}; std::vector<std::uint64_t> heroes; std::uint64_t control{}; };
std::unordered_map<std::uint64_t,Record> created;
std::unordered_map<std::uint64_t,std::uint64_t> replacements;
std::unordered_map<std::uint64_t,Formation> formations;
std::vector<std::uint64_t> owned;
std::unique_ptr<ManagedRoot> store_root;
std::string reason;
bool ready{}, reentry{}, owned_known{};
bool waiting_for_attributes{};
struct BuildStamp {
    std::unique_ptr<ManagedRoot> map;
    void* klass{};
    void* version_field{};
    const void* count_method{};
    std::uint32_t count{}, version{};
    std::array<std::uint32_t,3> stats{};
    bool complete{};
} build_stamp;
MethodHook formation_hook;
using FormationSync = void(*)(ManagedObject*,ManagedObject*,const void*);
FormationSync original_formation{};

ManagedObject* Get(ManagedObject* o, std::string_view property, std::string_view shape, std::string& error) {
    if (!o || !error.empty()) return nullptr;
    return Call(Method(api->object_get_class(o), std::string("get_")+std::string(property), {}, shape), o, nullptr, error);
}
std::uint32_t Id(ManagedObject* o, std::string_view property, std::string& error) {
    std::uint32_t result{};
    if (!Integer(Get(o,property,"$id",error),result) && error.empty()) error="Trial hero identifier metadata is unavailable";
    return result;
}
std::uint64_t Guid(ManagedObject* o, std::string_view property, std::string& error) {
    std::uint64_t result{};
    if (!UInt64(Get(o,property,"System.UInt64",error),result) && error.empty()) error="Trial hero GUID metadata is unavailable";
    return result;
}
bool Put(ManagedObject* o,std::string_view property,std::string_view shape,void* value,std::string& error) {
    if (!error.empty()) return false;
    if (!o) { error="Trial hero message is missing"; return false; }
    void* args[]{value};
    Call(Method(api->object_get_class(o),std::string("set_")+std::string(property),{shape},"System.Void"),o,args,error);
    return error.empty();
}
ManagedObject* New(void* klass,std::string& error) {
    if (!klass) { error="Trial hero constructor type is unavailable"; return nullptr; }
    auto* object=api->object_new(klass);
    if (!object) { error="Trial hero allocation failed"; return nullptr; }
    ManagedRoot root(*api,object); Call(Method(klass,".ctor",{},"System.Void"),object,nullptr,error);
    return error.empty()?object:nullptr;
}
template<class Fn> bool List(ManagedObject* list,std::string_view result,Fn&& callback,std::string& error) {
    if (!list) return true;
    ManagedRoot root(*api,list); auto* klass=api->object_get_class(list);
    std::uint32_t count{};
    if (!Integer(Call(Method(klass,"get_Count",{},"System.Int32"),list,nullptr,error),count)||!error.empty()) return false;
    if(count>4096){error="Trial hero collection exceeds 4096 entries";return false;}
    const auto* item=Method(klass,"get_Item",{"System.Int32"},result);
    for(std::uint32_t i=0;i<count;++i){void* args[]{&i};auto* value=Call(item,list,args,error);if(!error.empty())return false;
        ManagedRoot value_root(*api,value);if(!callback(value,i))return false;}
    return true;
}
template<class Fn> bool Pairs(ManagedObject* map,Fn&& callback,std::string& error) {
    if(!map)return true;
    ManagedRoot root(*api,map);auto* k=api->object_get_class(map);
    const auto* begin=Method(k,"GetEnumerator",{},"@value");if(!begin)begin=Method(k,"GetEnumerator",{},"@ref");
    auto* enumerator=Call(begin,map,nullptr,error);if(!enumerator||!error.empty())return false;
    ManagedRoot eroot(*api,enumerator);auto* ek=api->object_get_class(enumerator);
    const auto* move=Method(ek,"MoveNext",{},"System.Boolean");const auto* current=Method(ek,"get_Current",{},"@value");
    unsigned count{};bool success=true;
    while(True(move,enumerator,error)){
        if(++count>4096){error="Trial hero dictionary exceeds 4096 entries";success=false;break;}
        auto* pair=Call(current,enumerator,nullptr,error);if(!pair||!error.empty()){success=false;break;}
        ManagedRoot proot(*api,pair);if(!callback(pair)){success=false;break;}
    }
    std::string disposal;Call(Method(ek,"Dispose",{},"System.Void"),enumerator,nullptr,disposal);
    if(error.empty())error=disposal;return success&&error.empty();
}
bool Skills(ManagedObject* hero,std::uint32_t battle_id,std::string& error) {
    bool flag=false;void* args[]{&battle_id,&flag};auto* data=Call(v.battle,nullptr,args,error);
    if(!data||!error.empty())return false;ManagedRoot root(*api,data);
    std::unordered_map<std::uint32_t,std::uint32_t> values;
    std::uint32_t attack{};Integer(Call(v.attack,data,nullptr,error),attack);if(attack)values.emplace(attack,1);
    for(std::size_t i=0;i<v.skill_lists.size();++i){
        auto* list=Call(v.skill_lists[i],data,nullptr,error);if(!error.empty())return false;
        if(i<2){if(!Pairs(list,[&](ManagedObject* pair){auto id=Id(pair,"Value",error);auto slot=Id(pair,"Key",error);if(id)values.emplace(id,slot);return error.empty();},error))return false;}
        else if(!List(list,"System.Int32",[&](ManagedObject* item,std::uint32_t){std::uint32_t id{};if(!Integer(item,id))return false;if(id)values.emplace(id,0);return true;},error))return false;
    }
    auto* skills=Read(hero,v.skills);auto* infos=Read(hero,v.skill_info);
    if(!skills||!infos){error="Trial hero skill dictionaries are unavailable";return false;}
    ManagedRoot sr(*api,skills),ir(*api,infos);
    const auto* set=Method(api->object_get_class(infos),"set_Item",{"System.Int32","@ref"},"System.Void");
    if(!set){error="Trial hero skill-info dictionary signature is unavailable";return false;}
    auto* info_class=api->class_from_type(api->method_get_param(set,1));
    auto* id_field=api->FindField(info_class,"skillId","System.Int32",false);
    auto* level_field=api->FindField(info_class,"level","System.Int32",false);
    auto* slot_field=api->FindField(info_class,"skillSlot","System.Int32",false);
    auto* type_field=api->FindField(info_class,"type","System.Int32",false);
    if(!id_field||!level_field||!slot_field||!type_field){error="Trial hero SkillInfo field contract is unavailable";return false;}
    for(const auto& item:values){
        std::uint32_t id=item.first,slot=item.second;
        std::uint32_t level=1,zero=0;void* refresh[]{&id,&level,skills};Call(v.refresh_skill,nullptr,refresh,error);if(!error.empty())return false;
        auto* info=New(info_class,error);if(!info)return false;ManagedRoot infor(*api,info);
        api->field_set_value(info,id_field,&id);api->field_set_value(info,level_field,&level);
        api->field_set_value(info,slot_field,&slot);api->field_set_value(info,type_field,&zero);
        void* add[]{&id,info};Call(set,infos,add,error);if(!error.empty())return false;
    }
    return true;
}
bool RemoveRecord(ManagedObject* store,std::uint64_t guid,std::uint32_t config,std::string& error) {
    auto* map=Read(store,sb.hero_dictionary);auto* configs=Read(store,v.config_map);
    if(map){void* args[]{&guid};Call(Method(api->object_get_class(map),"Remove",{"System.UInt64"},"System.Boolean"),map,args,error);if(!error.empty())return false;}
    if(configs){void* args[]{&config};Call(Method(api->object_get_class(configs),"Remove",{"System.Int32"},"System.Boolean"),configs,args,error);if(!error.empty())return false;}
    return true;
}
struct Registration {
    ManagedObject* store;std::uint64_t guid;std::uint32_t config;bool complete{};
    ~Registration(){if(complete)return;try{std::string error;if(RemoveRecord(store,guid,config,error))created.erase(guid);else reason=error;}catch(...){reason="Trial hero rollback failed";}}
};
bool Restore(std::string& error) {
    auto* store=store_root?store_root->Get():nullptr;
    if(store){auto* map=Read(store,sb.hero_dictionary);auto* configs=Read(store,v.config_map);
        for(auto& [guid,record]:created){
            if(map){void* args[]{const_cast<std::uint64_t*>(&guid)};Call(Method(api->object_get_class(map),"Remove",{"System.UInt64"},"System.Boolean"),map,args,error);if(!error.empty())return false;}
            if(configs){void* args[]{&record.config};Call(Method(api->object_get_class(configs),"Remove",{"System.Int32"},"System.Boolean"),configs,args,error);if(!error.empty())return false;}
        }
    }
    created.clear();formations.clear();replacements.clear();owned.clear();owned_known=false;store_root.reset();
    build_stamp={};waiting_for_attributes=false;return true;
}
bool TrialStats(std::uint32_t config, std::array<std::uint32_t,3>& values, std::string& error) {
    void* args[]{&config};
    auto* row=Call(v.max_rank,nullptr,args,error);
    if(!row||!error.empty())return false;
    ManagedRoot root(*api,row);std::uint32_t maximum{};
    if(!Integer(Call(v.rank_value,row,nullptr,error),maximum)||!error.empty())return false;
    if(!maximum){error="Trial hero talent rank configuration is unavailable";return false;}
    values={options.level,(std::min)(options.rank,maximum),options.grade};
    return true;
}
bool ApplyTrialStats(ManagedObject* hero, std::uint32_t config, std::string& error) {
    std::array<std::uint32_t,3> values{};
    if(!TrialStats(config,values,error))return false;
    for(std::size_t i=0;i<values.size();++i)api->field_set_value(hero,sb.hero_stats[kTrialStatFields[i]],&values[i]);
    return true;
}
bool Build(std::string& error) {
    error.clear();
    if(!options.enabled)return true;
    waiting_for_attributes=false;
    auto* player=Player(error);if(!player)return false;ManagedRoot pr(*api,player);
    auto* store=Read(player,sb.hero_store);if(!store){error="Trial hero store is not active";return false;}
    if(store_root&&store_root->Get()!=store&&!Restore(error))return false;
    if(!store_root)store_root=std::make_unique<ManagedRoot>(*api,store);
    auto* hero_map=Read(store,sb.hero_dictionary);
    if(!hero_map){waiting_for_attributes=true;error="Owned hero list is not loaded";return false;}
    if(!build_stamp.map||build_stamp.map->Get()!=hero_map){
        build_stamp={};build_stamp.map=std::make_unique<ManagedRoot>(*api,hero_map);
        build_stamp.klass=api->object_get_class(hero_map);
        build_stamp.version_field=api->FindField(build_stamp.klass,"_version","System.Int32",false);
        build_stamp.count_method=Method(build_stamp.klass,"get_Count",{},"System.Int32");
    }
    std::uint32_t map_count{},map_version{};
    if(!Integer(Call(build_stamp.count_method,hero_map,nullptr,error),map_count)||!error.empty())return false;
    if(build_stamp.version_field)api->field_get_value(hero_map,build_stamp.version_field,&map_version);
    // Maxima are a separate overlay. Construct trial records at their configured
    // baseline so toggling tuning cannot write rank/star or emit a grade event.
    const std::array<std::uint32_t,3> stats{options.level,options.rank,options.grade};
    if(build_stamp.complete&&build_stamp.version_field&&map_count==build_stamp.count&&map_version==build_stamp.version){
        if(stats!=build_stamp.stats)for(auto& [guid,record]:created){
            (void)guid;if(!ApplyTrialStats(record.object->Get(),record.config,error))return false;
        }
        build_stamp.stats=stats;reason.clear();return true;
    }
    build_stamp.complete=false;
    std::vector<Entry> heroes;if(!Dictionary(hero_map,false,heroes,error))return false;
    std::unordered_map<std::uint32_t,bool> configs;owned.clear();owned_known=false;ManagedObject* template_hero{};std::uint64_t seed{};std::uint32_t best{};
    std::unordered_set<ManagedObject*> present;
    for(auto& item:heroes)if(item.value->Get())present.insert(item.value->Get());
    for(auto it=created.begin();it!=created.end();){
        if(!present.contains(it->second.object->Get()))it=created.erase(it);else ++it;
    }
    for(auto& item:heroes){auto* hero=item.value->Get();if(!hero)continue;const auto guid=Read64(hero,sb.hero_guid);
        if(created.contains(guid))continue;configs.emplace(Read32(hero,sb.hero_config),true);owned.push_back(guid);
        if(!seed||(seed>>56)!=1){if((guid>>56)==1||!seed)seed=guid;}
        const auto level=Read32(hero,sb.hero_stats[0]);if(Read(hero,v.borrowed[1])&&(!template_hero||level>best)){template_hero=hero;best=level;}}
    owned_known=true;
    if(!seed||!template_hero){waiting_for_attributes=true;error="Owned hero attributes are not loaded";return false;}
    ManagedRoot tr(*api,template_hero);
    auto* all=Call(v.all,nullptr,nullptr,error);if(!all||!error.empty())return false;
    std::uint32_t catalog_count{};
    if(!Integer(Call(Method(api->object_get_class(all),"get_Count",{},"System.Int32"),all,nullptr,error),catalog_count)||!error.empty())return false;
    if(!catalog_count){waiting_for_attributes=true;error="Hero configuration is not loaded";return false;}
    const bool complete=List(all,"System.Int32",[&](ManagedObject* entry,std::uint32_t){
        std::uint32_t config{};if(!Integer(entry,config))return false;
        if(!config||config==199998||config==199999||config==100001||config==100002||configs.contains(config))return true;
        const std::uint64_t guid=(seed&0xff000000ffffffffULL)|(static_cast<std::uint64_t>(config&0x00ffffffU)<<32);
        auto found=created.find(guid);
        if(found!=created.end()){
            return ApplyTrialStats(found->second.object->Get(),config,error);
        }
        void* ca[]{&config};auto* clothing=Call(v.clothing,nullptr,ca,error);if(!clothing||!error.empty())return false;ManagedRoot cr(*api,clothing);
        std::uint32_t clothing_id{},battle_id{};Integer(Call(v.clothing_id,clothing,nullptr,error),clothing_id);Integer(Call(v.battle_id,clothing,nullptr,error),battle_id);
        if(!error.empty())return false;if(!clothing_id)return true;if(!battle_id)battle_id=config;
        bool flag=false;void* ta[]{&config,&flag};auto* table=Call(v.table,nullptr,ta,error);if(!table||!error.empty())return false;ManagedRoot dr(*api,table);
        std::uint32_t usable{},collectible{};Integer(Call(v.usable,table,nullptr,error),usable);Integer(Call(v.collectible,table,nullptr,error),collectible);
        if(!error.empty())return false;if(!usable||!collectible)return true;
        auto* info=New(v.info,error);if(!info)return false;ManagedRoot info_root(*api,info);
        std::array<std::uint32_t,3> trial_stats{};if(!TrialStats(config,trial_stats,error))return false;
        auto local_guid=guid;std::array<std::uint32_t,5> values{config,trial_stats[0],trial_stats[1],trial_stats[2],clothing_id};
        if(!Put(info,"guid","System.UInt64",&local_guid,error))return false;
        // Populate copies heroGrade only when the protocol heroStar presence bit
        // is set. Keep that retired field at zero for newly allocated trial records.
        std::uint32_t protocol_star=0;if(!Put(info,"heroStar","System.UInt32",&protocol_star,error))return false;
        const std::array<std::string_view,5> names{"confId","heroLv","heroRank","heroGrade","heroSkin"};
        for(std::size_t i=0;i<names.size();++i)if(!Put(info,names[i],"System.UInt32",&values[i],error))return false;
        Registration registration{store,guid,config};
        void* ia[]{info};auto* hero=Call(v.sync_base,store,ia,error);if(!hero||!error.empty())return false;
        created.emplace(guid,Record{config,std::make_unique<ManagedRoot>(*api,hero),std::make_unique<ManagedRoot>(*api,template_hero)});
        api->field_set_value(hero,sb.hero_clothing,&clothing_id);
        auto* attr=New(v.attr,error);if(!attr)return false;ManagedRoot ar(*api,attr);std::uint32_t zero=0;
        if(!Put(attr,"heroGuid","System.UInt64",&local_guid,error)||!Put(attr,"heroConfId","System.UInt32",&config,error)||!Put(attr,"type","System.UInt32",&zero,error))return false;
        void* aa[]{attr};Call(v.sync_attr,store,aa,error);if(!error.empty())return false;
        auto soul=Read32(template_hero,v.soul);if(!Read32(hero,v.soul)&&soul)api->field_set_value(hero,v.soul,&soul);
        // IL2CPP's reference-field setter takes the managed object itself. An
        // address of this local pointer would be stored as an object reference
        // and crash the game's later systemSkillLevel/attribute clone.
        for(auto* field:v.borrowed)if(auto* value=local_tuning::Baseline(template_hero,field))api->field_set_value(hero,field,value);
        if(!Skills(hero,battle_id,error))return false;
        auto* battle=New(v.battle_info,error);if(!battle)return false;ManagedRoot br(*api,battle);std::uint32_t hp=5000,sp=100;
        if(!Put(battle,"uuid","System.UInt64",&local_guid,error)||!Put(battle,"hp","System.UInt32",&hp,error)||!Put(battle,"sp","System.UInt32",&sp,error)||!Put(battle,"reason","System.UInt32",&zero,error)||!Put(battle,"aliveState","System.UInt32",&zero,error))return false;
        void* ba[]{battle};Call(v.sync_battle,store,ba,error);registration.complete=error.empty();return registration.complete;
    },error);
    if(!complete)return false;
    if(!Integer(Call(build_stamp.count_method,hero_map,nullptr,error),build_stamp.count)||!error.empty())return false;
    if(build_stamp.version_field)api->field_get_value(hero_map,build_stamp.version_field,&build_stamp.version);
    build_stamp.stats=stats;build_stamp.complete=true;reason.clear();return true;
}

bool Refresh(std::string& error) {
    auto* manager=ReadStatic(v.formation_manager);if(!manager){error="Formation manager is not active";return false;}
    ManagedRoot root(*api,manager);reentry=true;
    struct Reset { ~Reset(){reentry=false;} } reset;
    Call(v.refresh_formation,manager,nullptr,error);if(!error.empty())return false;
    bool value=true;void* args[]{&value};Call(v.dispatch,manager,args,error);return error.empty();
}
bool ApplyFormation(const Formation& saved,std::string& error) {
    auto* manager=ReadStatic(v.formation_manager);if(!manager)return false;ManagedRoot root(*api,manager);
    auto type=saved.type,index=saved.index;void* args[]{&type,&index};auto* formation=Call(v.get_formation,manager,args,error);
    if(!formation||!error.empty())return false;ManagedRoot fr(*api,formation);
    auto* positions=Read(formation,v.positions);if(!positions)return false;ManagedRoot lr(*api,positions);
    auto* klass=api->object_get_class(positions);std::uint32_t count{};
    if(!Integer(Call(Method(klass,"get_Count",{},"System.Int32"),positions,nullptr,error),count)||!error.empty())return false;
    const auto* setter=Method(klass,"set_Item",{"System.Int32","System.UInt64"},"System.Void");
    for(std::uint32_t i=0;i<count&&i<saved.heroes.size();++i){auto guid=saved.heroes[i];void* items[]{&i,&guid};Call(setter,positions,items,error);if(!error.empty())return false;}
    if(saved.control){auto control=saved.control;api->field_set_value(formation,v.control,&control);}
    return true;
}
bool Reapply(std::string& error) {
    bool changed=false;
    for(auto& [key,saved]:formations){(void)key;if(!ApplyFormation(saved,error))return false;changed=true;}
    return !changed||Refresh(error);
}
void FormationHookImpl(ManagedObject* self,ManagedObject* data,const void* method) {
    CallbackLease lease;
    if(original_formation)original_formation(self,data,method);
    if(!api||!api->IsGameThread()||!options.enabled||reentry||created.empty()||!formation_hook.MatchesMethod(method))return;
    try{std::string error;if(!Reapply(error))reason=error;}catch(...){reason="Native exception restoring local trial formation";}
}
void FormationHook(ManagedObject* self,ManagedObject* data,const void* method) noexcept {
    try { if (api && api->RunHook(formation_hook, [&] { FormationHookImpl(self, data, method); }, [&] { try { if (original_formation) (original_formation)(self, data, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_formation) (original_formation)(self, data, method); } catch (...) {}
}

std::uint64_t Replacement(std::uint64_t guid,const std::vector<std::uint64_t>* used=nullptr) {
    if(!created.contains(guid))return guid;
    const auto allowed=[&](std::uint64_t id){return !used||std::find(used->begin(),used->end(),id)==used->end();};
    auto found=replacements.find(guid);if(found!=replacements.end()&&allowed(found->second))return found->second;
    for(auto id:owned)if(allowed(id)){replacements[guid]=id;return id;}
    if(!owned.empty()){replacements[guid]=owned.front();return owned.front();}
    return 0;
}
bool Map(ManagedObject* object,std::string_view property,std::string& error,std::vector<std::uint64_t>* used=nullptr) {
    if(!object)return true;
    const auto guid=Guid(object,property,error);if(!error.empty())return false;
    auto replacement=Replacement(guid,used);if(guid&&!replacement){error="No owned hero is available for this local trial request";return false;}
    if(used&&replacement)used->push_back(replacement);
    return replacement==guid||Put(object,property,"System.UInt64",&replacement,error);
}
bool Group(ManagedObject* proto,bool quick,std::string& error) {
    const auto type=Id(proto,"type",error);auto* group=quick?proto:Get(proto,"group","@ref",error);
    if(!group||!error.empty())return false;ManagedRoot gr(*api,group);
    const auto index=Id(group,"id",error);auto* list=Get(group,quick?"infos":"heros","@ref",error);
    if(!error.empty())return false;
    Formation saved;saved.type=type;saved.index=index;saved.control=quick?0:Guid(group,"control",error);
    std::vector<std::uint64_t> used;bool has_virtual=created.contains(saved.control);
    const std::string_view property=quick?"heroGuid":"heroId";
    if(!List(list,"@ref",[&](ManagedObject* item,std::uint32_t){auto guid=Guid(item,property,error);saved.heroes.push_back(guid);
        if(created.contains(guid))has_virtual=true;else if(guid)used.push_back(guid);return error.empty();},error))return false;
    const std::uint64_t key=(static_cast<std::uint64_t>(type)<<32)|index;
    if(!has_virtual){formations.erase(key);return true;}
    if(!List(list,"@ref",[&](ManagedObject* item,std::uint32_t){return Map(item,property,error,&used);},error))return false;
    if(!quick&&!Map(group,"control",error))return false;
    formations[key]=std::move(saved);return ApplyFormation(formations.at(key),error)&&Refresh(error);
}
// Returns true only for packets consumed by the original local-trial branch.
// Every nested payload accessed here is matched by its metadata property type.
bool Packet(ManagedObject* proto,std::string& error) {
    if(!options.enabled||created.empty()||!proto)return false;
    auto* klass=api->object_get_class(proto);
    if(std::string_view(api->class_get_namespace(klass))!="Protocal.Cs")return false;
    const std::string_view name=api->class_get_name(klass);
    if(name=="CSLvUpHero"||name=="CSWearPet"||name=="CSSkillStart"||name=="SkillTimelinePosInfo"){
        const auto property=name=="CSLvUpHero"?"heroId":name=="CSWearPet"?"heroGuid":name=="CSSkillStart"?"unitId":"uuid";
        return created.contains(Guid(proto,property,error))||!error.empty();
    }
    if(name=="CSQuickChangeGroup"||name=="CSChangeGroupIndex")return !Group(proto,name=="CSQuickChangeGroup",error);
    if(name=="CSSwitchGroupControl"){
        const auto type=Id(proto,"type",error);const auto control=Guid(proto,"control",error);
        for(auto& [key,saved]:formations){(void)key;if(saved.type==type)saved.control=created.contains(control)?control:0;}
        return !Map(proto,"control",error);
    }
    if(name=="SwitchGroupControlEnd")return !Map(proto,"uuid",error);
    if(name=="MoveMsg")return !List(Get(proto,"moves","@ref",error),"@ref",[&](ManagedObject* item,std::uint32_t){return Map(item,"uuid",error);},error)||!error.empty();
    if(name=="CSDamageText"){
        if(!Map(proto,"attackUid",error))return true;
        return !List(Get(proto,"damageTextInfos","@ref",error),"@ref",[&](ManagedObject* item,std::uint32_t){return Map(item,"attackUid",error)&&Map(item,"receiveUid",error);},error)||!error.empty();
    }
    if(name=="CSDamageDoge")return !Map(proto,"attackUid",error)||!Map(proto,"unitId",error);
    if(name=="CSBattleInfo"){
        auto* skill=Get(proto,"skillInfo","@ref",error);if(skill&&created.contains(Guid(skill,"tarId",error)))return true;
        auto* buff=Get(proto,"elementInfo","@ref",error);if(buff&&!Map(buff,"tarId",error))return true;
        auto* hurt=Get(proto,"hurtInfo","@ref",error);if(hurt&&(!Map(hurt,"fromId",error)||!Map(hurt,"tarId",error)))return true;
        auto* entity=Get(proto,"entityInfo","@ref",error);if(entity&&!Map(entity,"tarId",error))return true;
        return !error.empty();
    }
    if(name=="BattleInfoReduce"){
        auto* array=Get(proto,"uint64Dics","System.UInt64[]",error);
        if(!error.empty())return true;
        if(array){ManagedRoot root(*api,array);const auto count=api->ArrayLength(array);
            if(count>4096){error="Reduced battle GUID array exceeds 4096 entries";return true;}
            const auto* setter=Method(api->object_get_class(array),"SetValue",{"System.Object","System.Int32"},"System.Void");
            for(std::uint32_t i=0;i<count;++i){auto* value=api->ArrayElement(array,i,error);if(!value||!error.empty())return true;ManagedRoot vr(*api,value);
                std::uint64_t guid{};if(!UInt64(value,guid)){error="Reduced battle GUID array has an incompatible element";return true;}
                auto mapped=Replacement(guid);if(mapped!=guid){if(!mapped){error="No owned replacement for reduced battle GUID";return true;}
                    std::memcpy(api->object_unbox(value),&mapped,sizeof(mapped));void* args[]{value,&i};Call(setter,array,args,error);if(!error.empty())return true;}}
        }
        return !List(Get(proto,"battleInfoes","@ref",error),"@ref",[&](ManagedObject* item,std::uint32_t){
            auto* element=Get(item,"elementInfo","@ref",error);if(element&&!Map(element,"tarId",error))return false;
            auto* hurt=Get(item,"hurtInfo","@ref",error);return (!hurt||(Map(hurt,"fromId",error)&&Map(hurt,"tarId",error)))&&error.empty();},error)||!error.empty();
    }
    return false;
}
bool RestoreFormations(std::string& error) {
    auto* manager=ReadStatic(v.formation_manager);if(!manager)return true;ManagedRoot mr(*api,manager);
    bool changed=false;
    for(const auto& [key,saved]:formations){(void)key;auto type=saved.type,index=saved.index;void* args[]{&type,&index};
        auto* formation=Call(v.get_formation,manager,args,error);if(!error.empty())return false;
        if(!formation)continue; // A removed formation no longer holds our virtual records.
        ManagedRoot fr(*api,formation);
        Formation baseline;baseline.type=type;baseline.index=index;bool edited=false;
        if(!List(Read(formation,v.positions),"System.UInt64",[&](ManagedObject* boxed,std::uint32_t){std::uint64_t guid{};if(!UInt64(boxed,guid))return false;
            auto value=Replacement(guid);if(value!=guid)edited=true;baseline.heroes.push_back(value);return true;},error))return false;
        const auto current=Read64(formation,v.control);baseline.control=Replacement(current);if(current!=baseline.control)edited=true;
        if(edited){if(!ApplyFormation(baseline,error))return false;changed=true;}
    }
    // Additional lifecycle cleanup: remove only our virtual IDs from current
    // formations before deleting their records. Original 0x5D780 only removed
    // records/caches and did not perform this owned-ID restoration.
    return !changed||Refresh(error);
}
void Bind() {
    ready=false;reason.clear();
    auto* hero=Class("Azur.Gameplay.PlayerModule","HeroData");auto* store=Class("Azur.Gameplay.PlayerModule","HeroStore");
    auto* table=Class("Azur.Gameplay.Table","TDHeroTable");auto* row=Class("Azur.Gameplay.Table","TDHero");
    auto* clothing=Class("Azur.Gameplay.Table","TDHeroClothing");auto* battle=Class("Azur.Gameplay.Table","TDHeroBattleInfo");
    if(!v.all)v.all=Method(table,"GetAllHeroList",{},"@ref",true);if(!v.table)v.table=Method(table,"GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDHero",true);
    if(!v.max_rank)v.max_rank=Method(Class("Azur.Gameplay.Table","TDTalentRankTable"),"GetTalentRankMaxTpl",{"System.Int32"},"Azur.Gameplay.Table.TDTalentRank",true);
    if(!v.rank_value)v.rank_value=Method(Class("Azur.Gameplay.Table","TDTalentRank"),"get_rank",{},"System.Int32");
    if(!v.usable)v.usable=Method(row,"get_isUsable",{},"System.Int32");if(!v.collectible)v.collectible=Method(row,"get_isCollect",{},"System.Int32");
    if(!v.clothing)v.clothing=Method(Class("Azur.Gameplay.Table","TDHeroClothingTable"),"GetHeroClothingData",{"System.Int32"},"Azur.Gameplay.Table.TDHeroClothing",true);
    if(!v.clothing_id)v.clothing_id=Method(clothing,"get_clothingid",{},"System.Int32");if(!v.battle_id)v.battle_id=Method(clothing,"get_battleInfo",{},"System.Int32");
    if(!v.battle)v.battle=Method(Class("Azur.Gameplay.Table","TDHeroBattleInfoTable"),"GetData",{"System.Int32","System.Boolean"},"Azur.Gameplay.Table.TDHeroBattleInfo",true);
    if(!v.attack)v.attack=Method(battle,"get_attackSkill",{},"System.Int32");std::size_t i{};
    for(auto name:{"GetSkillList","GetAerialSkillList","GetPassiveSkillList","GetBackupSkillList","GetSkillSystem"}){
        auto& method=v.skill_lists[i++];if(!method)method=Method(battle,name,{},"@ref");
    }
    if(!v.refresh_skill)v.refresh_skill=Method(Class("Lens.Gameplay.UI.Util","GameUtil"),"RefreshSkill",{"System.Int32","System.Int32","@ref"},"System.Void",true);
    if(!v.info)v.info=Class("Protocal.Cs","HeroItemInfo");if(!v.attr)v.attr=Class("Protocal.Cs","HeroAttrInfo");if(!v.battle_info)v.battle_info=Class("Protocal.Cs","ObjBattleInfo");
    if(!v.sync_base)v.sync_base=Method(store,"SyncOneHeroBaseInfo",{"Protocal.Cs.HeroItemInfo"},"Azur.Gameplay.PlayerModule.HeroData");
    if(!v.sync_attr)v.sync_attr=Method(store,"SyncHeroAttrInfo",{"Protocal.Cs.HeroAttrInfo"},"System.Void");
    if(!v.sync_battle)v.sync_battle=Method(store,"SyncHeroBattleInfo",{"Protocal.Cs.ObjBattleInfo"},"System.Void");
    if(!v.config_map)v.config_map=Field(store,"<heroConfigId2Guid>k__BackingField");if(!v.soul)v.soul=api->FindField(hero,"soulEssenceGuid","System.Int32",false);
    i=0;for(auto name:{"systemSkillLevel","attrInfoCollection","displayAttrInfoCollection","attrModuleInfo"}){
        auto& field=v.borrowed[i++];if(!field)field=Field(hero,name);
    }
    if(!v.skills)v.skills=Field(hero,"skillDic");if(!v.skill_info)v.skill_info=Field(hero,"skillInfoDic");
    if(!v.formation_manager)v.formation_manager=Field(Class("Lens.Gameplay.Modules.Azur","AzurWorld"),"<formationMgr>k__BackingField",true);
    auto* manager=Class("Azur.Gameplay.PlayerModule","FormationManager");auto* formation=Class("Azur.Gameplay.PlayerModule","Formation");
    if(!v.sync_formation)v.sync_formation=Method(manager,"SyncMyPlayerFormationData",{"@ref"},"System.Void");
    if(!v.get_formation)v.get_formation=Method(manager,"GetFormation",{"System.UInt32","System.UInt32"},"Azur.Gameplay.PlayerModule.Formation");
    if(!v.refresh_formation)v.refresh_formation=Method(manager,"RefreshMyPlayerFormationData",{},"System.Void");if(!v.dispatch)v.dispatch=Method(manager,"TempDispatchSwitchToFormation",{"System.Boolean"},"System.Void");
    if(!v.positions)v.positions=Field(formation,"posData");if(!v.control)v.control=api->FindField(formation,"mainControl","System.UInt64",false);
    ready=TuningAvailable()&&sb.send&&sb.packet_data&&sb.hero_guid&&sb.hero_config&&sb.hero_clothing&&v.all&&v.table&&v.usable&&v.collectible&&v.max_rank&&v.rank_value&&v.clothing&&v.clothing_id&&v.battle_id&&v.battle&&v.attack&&v.refresh_skill&&v.info&&v.attr&&v.battle_info&&v.sync_base&&v.sync_attr&&v.sync_battle&&v.config_map&&v.soul&&v.skills&&v.skill_info&&v.formation_manager&&v.sync_formation&&v.get_formation&&v.refresh_formation&&v.dispatch&&v.positions&&v.control;
    for(auto* field:v.borrowed)ready=ready&&field;for(auto* method:v.skill_lists)ready=ready&&method;
    auto need=[&](void* klass,std::string_view name,std::initializer_list<std::string_view> params,std::string_view result){
        for(const auto& contract:validated_contracts)
            if(contract.owner==klass&&contract.name==name&&contract.result==result&&contract.parameters.size()==params.size()&&
               std::equal(contract.parameters.begin(),contract.parameters.end(),params.begin()))return;
        if(!Method(klass,name,params,result)){ready=false;if(reason.empty())reason="Trial hero metadata is unavailable: "+std::string(name);return;}
        MethodContract contract{klass,std::string(name),std::string(result),{}};
        for(auto parameter:params)contract.parameters.emplace_back(parameter);
        validated_contracts.push_back(std::move(contract));
    };
    for(auto* klass:{v.info,v.attr,v.battle_info})need(klass,".ctor",{},"System.Void");
    need(v.info,"set_guid",{"System.UInt64"},"System.Void");
    for(auto name:{"confId","heroLv","heroRank","heroStar","heroGrade","heroSkin"})need(v.info,std::string("set_")+name,{"System.UInt32"},"System.Void");
    need(v.attr,"set_heroGuid",{"System.UInt64"},"System.Void");
    for(auto name:{"heroConfId","type"})need(v.attr,std::string("set_")+name,{"System.UInt32"},"System.Void");
    need(v.battle_info,"set_uuid",{"System.UInt64"},"System.Void");
    for(auto name:{"hp","sp","reason","aliveState"})need(v.battle_info,std::string("set_")+name,{"System.UInt32"},"System.Void");
    struct Contract { const char* type; const char* property; const char* shape; bool write; };
    const Contract contracts[]{
        {"CSLvUpHero","heroId","System.UInt64",false},{"CSWearPet","heroGuid","System.UInt64",true},
        {"CSSkillStart","unitId","System.UInt64",false},{"SkillTimelinePosInfo","uuid","System.UInt64",false},
        {"CSQuickChangeGroup","type","System.UInt32",false},{"CSQuickChangeGroup","id","System.UInt32",false},{"CSQuickChangeGroup","infos","@ref",false},
        {"CSChangeGroupIndex","type","System.UInt32",false},{"CSChangeGroupIndex","group","Protocal.Cs.Group",false},
        {"Group","id","System.UInt32",false},{"Group","heros","@ref",false},{"Group","control","System.UInt64",true},{"GroupHeroPos","heroId","System.UInt64",true},
        {"CSSwitchGroupControl","type","System.UInt32",false},{"CSSwitchGroupControl","control","System.UInt64",true},
        {"SwitchGroupControlEnd","uuid","System.UInt64",true},{"MoveMsg","moves","@ref",false},{"MoveItem","uuid","System.UInt64",true},
        {"CSDamageText","attackUid","System.UInt64",true},{"CSDamageText","damageTextInfos","@ref",false},
        {"DamageTextInfo","attackUid","System.UInt64",true},{"DamageTextInfo","receiveUid","System.UInt64",true},
        {"CSDamageDoge","attackUid","System.UInt64",true},{"CSDamageDoge","unitId","System.UInt64",true},
        {"CSBattleInfo","elementInfo","Protocal.Cs.BufChgInfo",false},{"CSBattleInfo","hurtInfo","Protocal.Cs.HurtInfo",false},
        {"CSBattleInfo","entityInfo","Protocal.Cs.BattleEntityInfo",false},{"CSBattleInfo","skillInfo","Protocal.Cs.BattleSkillInfo",false},
        {"BufChgInfo","tarId","System.UInt64",true},{"HurtInfo","fromId","System.UInt64",true},{"HurtInfo","tarId","System.UInt64",true},
        {"BattleEntityInfo","tarId","System.UInt64",true},{"BattleSkillInfo","tarId","System.UInt64",false},
        {"BattleInfoReduce","uint64Dics","System.UInt64[]",false},{"BattleInfoReduce","battleInfoes","@ref",false},
        {"BattleInfoData","elementInfo","Protocal.Cs.BufChgInfo",false},{"BattleInfoData","hurtInfo","Protocal.Cs.HurtInfo",false}
    };
    for(const auto& contract:contracts){auto* klass=Class("Protocal.Cs",contract.type);
        need(klass,std::string("get_")+contract.property,{},contract.shape);
        if(contract.write)need(klass,std::string("set_")+contract.property,{contract.shape},"System.Void");}
    if(!ready&&reason.empty())reason="Required local trial hero metadata is unavailable";
}

} // namespace virtual_heroes

#include "world_tuning.hpp"
#include "world_tuning_visual.hpp"

std::uint32_t SelectedPetSkin(ManagedObject* pet) {
    const auto guid = Read64(pet, sb.pet_guid);
    const auto owner = Read64(pet, sb.pet_owner_hero);
    const auto config = Read32(pet, sb.pet_config);
    std::string error;
    std::uint32_t owner_config{};
    for (const auto& [selected_guid, skin] : chosen_pet_skins) {
        if (!skin) continue;
        if (selected_guid == guid || ((selected_guid & 0x00ffffffffffffffULL) == (guid & 0x00ffffffffffffffULL))) return skin;
        const auto found = pet_identities.find(selected_guid);
        if (found == pet_identities.end()) continue;
        const auto& identity = found->second;
        if (identity.guid == guid) return skin;
        // 0x180047370 also matches trial/formation pet copies by pet configuration
        // and their associated hero configuration, resolved from actual HeroData.
        if (!owner || !identity.hero || identity.config != config) continue;
        if (owner == identity.hero) return skin;
        if (!owner_config) owner_config = ResolveHeroConfigId(owner, error);
        if (owner_config && owner_config == ResolveHeroConfigId(identity.hero, error)) return skin;
    }
    return 0;
}
void ApplyPetSkinAfterSync(ManagedObject* pet, const MethodHook& hook, const void* method) {
    if (!pet || !api || !api->IsGameThread() || !pet_enabled.load(std::memory_order_acquire) ||
        !hook.MatchesMethod(method)) return;
    try {
        if (api->object_get_class(pet) != sb.pet_class) return;
        ManagedRoot root(*api, pet);
        if (const auto skin = SelectedPetSkin(pet)) {
            Change32(pet, sb.pet_skin, skin, true);

        }
    } catch (...) { skin_error = "Native exception in pet skin synchronization"; }
}
void PetPopulateHookImpl(ManagedObject* pet, ManagedObject* info, const void* method) {
    CallbackLease lease;
    if (original_pet_populate) original_pet_populate(pet, info, method);
    ApplyPetSkinAfterSync(pet, pet_sync_hook, method);
}
void PetPopulateHook(ManagedObject* pet, ManagedObject* info, const void* method) noexcept {
    try { if (api && api->RunHook(pet_sync_hook, [&] { PetPopulateHookImpl(pet, info, method); }, [&] { try { if (original_pet_populate) (original_pet_populate)(pet, info, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_pet_populate) (original_pet_populate)(pet, info, method); } catch (...) {}
}

void PetNormalHookImpl(ManagedObject* pet, ManagedObject* info, const void* method) {
    CallbackLease lease;
    if (original_pet_normal) original_pet_normal(pet, info, method);
    ApplyPetSkinAfterSync(pet, pet_normal_hook, method);
}
void PetNormalHook(ManagedObject* pet, ManagedObject* info, const void* method) noexcept {
    try { if (api && api->RunHook(pet_normal_hook, [&] { PetNormalHookImpl(pet, info, method); }, [&] { try { if (original_pet_normal) (original_pet_normal)(pet, info, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_pet_normal) (original_pet_normal)(pet, info, method); } catch (...) {}
}

void PetTrialHookImpl(ManagedObject* pet, ManagedObject* info, const void* method) {
    CallbackLease lease;
    if (original_pet_trial) original_pet_trial(pet, info, method);
    ApplyPetSkinAfterSync(pet, pet_trial_hook, method);
}
void PetTrialHook(ManagedObject* pet, ManagedObject* info, const void* method) noexcept {
    try { if (api && api->RunHook(pet_trial_hook, [&] { PetTrialHookImpl(pet, info, method); }, [&] { try { if (original_pet_trial) (original_pet_trial)(pet, info, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_pet_trial) (original_pet_trial)(pet, info, method); } catch (...) {}
}

bool InstallPetHooks(std::string& error) {
    struct Entry { MethodHook* hook; const void* method; void* detour; void** original; const char* proof; };
    const Entry entries[]{
        {&pet_sync_hook, sb.pet_populate, reinterpret_cast<void*>(&PetPopulateHook), reinterpret_cast<void**>(&original_pet_populate), nullptr},
        {&pet_normal_hook, sb.pet_sync_normal, reinterpret_cast<void*>(&PetNormalHook), reinterpret_cast<void**>(&original_pet_normal), "petSyncNormal"},
        {&pet_trial_hook, sb.pet_sync_trial, reinterpret_cast<void*>(&PetTrialHook), reinterpret_cast<void**>(&original_pet_trial), "petSyncTrial"}};
    for (const auto& entry : entries) {
        if (entry.hook->Installed()) continue;
        if (entry.proof) api->Evidence(entry.method, entry.proof);
        if (!entry.hook->Install(*api, entry.method, entry.detour, entry.original, error)) return false;
    }
    return true;
}
bool HasHeroHookImpl(ManagedObject* store, std::int32_t id, const void* method) {
    CallbackLease lease;
    if (hero_hook.MatchesMethod(method) && hero_enabled.load(std::memory_order_acquire) && id > 0) return true;
    return original_has_hero ? original_has_hero(store, id, method) : false;
}
bool HasHeroHook(ManagedObject* store, std::int32_t id, const void* method) noexcept {
    bool result{};
    try { if (api && api->RunHook(hero_hook, [&] { result = HasHeroHookImpl(store, id, method); }, [&] { try { result = original_has_hero ? (original_has_hero)(store, id, method) : false; } catch (...) { result = false; } })) return result; } catch (...) {}
    try { return original_has_hero ? (original_has_hero)(store, id, method) : false; } catch (...) { return false; }
}

void SendHookImpl(ManagedObject* packet, std::uint32_t channel, const void* method) {
    CallbackLease lease;
    bool handled{};
    try {
        if (api && api->IsGameThread() && packet && send_hook.MatchesMethod(method)) {
            ManagedRoot packet_root(*api, packet);
            auto* proto = Read(packet, sb.packet_data);
            std::string dorm_error;
            handled = world_dorm::HandlePacket(packet, proto, dorm_error);
            if (handled) { if (!dorm_error.empty()) skin_error = dorm_error; return; }
            std::string wardrobe_error;
            handled = world_wardrobe::HandlePacket(packet, proto, wardrobe_error);
            if (handled) { if (!wardrobe_error.empty()) skin_error = wardrobe_error; return; }
            if (proto && virtual_heroes::options.enabled && !virtual_heroes::created.empty()) {
                std::string detail;
                handled = true; // A failed decode must not forward a partly rewritten payload.
                handled = virtual_heroes::Packet(proto, detail);
                if (handled) { if (!detail.empty()) { virtual_heroes::reason = detail; std::string callback_error; CompletePacket(packet, nullptr, 1, callback_error); } return; }
            }
            if (proto) {
                ManagedRoot proto_root(*api, proto);
                std::string error;
                auto* klass = api->object_get_class(proto);
                if (hero_enabled.load(std::memory_order_acquire) && klass == sb.hero_request) {
                    handled = true;
                    std::uint64_t guid{}; std::uint32_t skin{};
                    const bool decoded = UInt64(Call(sb.hero_request_guid, proto, nullptr, error), guid) &&
                        Integer(Call(sb.hero_request_skin, proto, nullptr, error), skin);
                    const bool applied = decoded && guid && (skin ? ApplyHero(guid, skin, error) : ResetHero(guid, error));
                    if (applied && skin) chosen_hero_skins[guid] = skin;
                    std::string callback_error;
                    CompletePacket(packet, nullptr, applied ? 0 : 1, callback_error);
                    if (error.empty()) error = callback_error;
                } else if (pet_enabled.load(std::memory_order_acquire) && klass == sb.pet_request) {
                    handled = true;
                    std::uint64_t guid{}; std::uint32_t skin{};
                    const bool decoded = UInt64(Call(sb.pet_request_guid, proto, nullptr, error), guid) &&
                        Integer(Call(sb.pet_request_skin, proto, nullptr, error), skin);
                    const bool applied = decoded && ApplyPet(guid, skin, error);
                    ManagedObject* response{};
                    std::unique_ptr<ManagedRoot> response_root;
                    if (applied) {
                        if (skin) chosen_pet_skins[guid] = skin;
                        else for (auto it = chosen_pet_skins.begin(); it != chosen_pet_skins.end();) {
                            if ((it->first & 0x00ffffffffffffffULL) == (guid & 0x00ffffffffffffffULL)) it = chosen_pet_skins.erase(it);
                            else ++it;
                        }
                        response = api->object_new(sb.pet_response);
                        response_root = std::make_unique<ManagedRoot>(*api, response);
                        Call(sb.pet_response_ctor, response, nullptr, error);
                        void* guid_args[]{&guid}; void* skin_args[]{&skin};
                        if (error.empty()) Call(sb.pet_response_guid, response, guid_args, error);
                        if (error.empty()) Call(sb.pet_response_skin, response, skin_args, error);
                    }
                    std::string callback_error;
                    CompletePacket(packet, response, applied && error.empty() ? 0 : 1, callback_error);
                    if (error.empty()) error = callback_error;
                }
                if (handled && !error.empty()) skin_error = error;
            }
        }
    } catch (...) { if (api && api->IsGameThread()) skin_error = "Native exception in local appearance callback"; }
    if (!handled && original_send) original_send(packet, channel, method);
}
void SendHook(ManagedObject* packet, std::uint32_t channel, const void* method) noexcept {
    try { if (api && api->RunHook(send_hook, [&] { SendHookImpl(packet, channel, method); }, [&] { try { if (original_send) (original_send)(packet, channel, method); } catch (...) {} })) return; } catch (...) {}
    try { if (original_send) (original_send)(packet, channel, method); } catch (...) {}
}

bool EnsureSendHook(std::string& error) {
    if (!send_hook.Healthy()) {
        error = send_hook.CoverageError();
        if (error.empty()) error = "Appearance packet hot-update dispatch coverage was lost";
        return false;
    }
    if (send_hook.Installed()) return true;
    if (!sb.send || !sb.packet_data) { error = "Local appearance packet metadata is unavailable"; return false; }
    return send_hook.Install(*api, sb.send, reinterpret_cast<void*>(&SendHook), reinterpret_cast<void**>(&original_send), error);
}
std::string SkinHookCoverage(bool pet) {
    const std::array<const MethodHook*, 4> hooks{&send_hook, pet ? &pet_sync_hook : &hero_hook,
        pet ? &pet_normal_hook : nullptr, pet ? &pet_trial_hook : nullptr};
    for (const auto* hook : hooks) {
        if (hook && !hook->Healthy()) { auto error = hook->CoverageError(); return error.empty() ? "Local appearance hot-update dispatch coverage was lost" : error; }
    }
    if (!pet) for (const auto& hook : skill_hooks) if (!hook.Healthy()) {
        auto error = hook.CoverageError(); return error.empty() ? "Hero skill hot-update dispatch coverage was lost" : error;
    }
    return {};
}
std::string TrialHookCoverage() {
    for (const auto* hook : {&send_hook, &virtual_heroes::formation_hook}) {
        if (!hook->Healthy()) {
            auto error = hook->CoverageError();
            return error.empty() ? "Trial packet or formation hot-update dispatch coverage was lost" : error;
        }
    }
    return {};
}
std::string RefreshHookCoverage() {
    if (virtual_heroes::options.enabled) if (auto error = TrialHookCoverage(); !error.empty()) return error;
    if (hero_enabled.load()) if (auto error = SkinHookCoverage(false); !error.empty()) return error;
    if (pet_enabled.load()) if (auto error = SkinHookCoverage(true); !error.empty()) return error;
    return {};
}
bool SkinMetadataAvailable(bool pet) {
    const bool common = sb.player_manager_field && sb.player_data && sb.adapter && sb.refresh && sb.mount_control &&
        sb.formations && sb.creation_dictionary && sb.formation_creation && sb.formation_hero_status && sb.formation_pet_status &&
        sb.send && sb.packet_data;
    if (!common) return false;
    if (pet) return sb.pet_populate && sb.pet_sync_normal && sb.pet_sync_trial && sb.pet_class && sb.pet_owner_hero && sb.pet_entity && sb.handle_entity && sb.entity_data && sb.kibo_class && sb.kibo_skin && sb.alive_guid && sb.pet_store && sb.pet_skin && sb.pet_guid && sb.pet_config && sb.creation_pet_guid && sb.creation_pet_skin &&
        sb.pet_skin_ids && sb.pet_table_instance && sb.pet_table_data && sb.pet_table_id && sb.pet_table_kibo &&
        sb.pet_request && sb.pet_request_guid && sb.pet_request_skin && sb.pet_response && sb.pet_response_ctor && sb.pet_response_guid && sb.pet_response_skin;
    return sb.hero_store && sb.hero_dictionary && sb.hero_guid && sb.hero_config && sb.hero_owner && sb.hero_clothing &&
        sb.creation_hero_guid && sb.creation_hero_config && sb.creation_clothing && sb.hero_clothing_ids && sb.has_hero &&
        sb.player_id && sb.dispatch_refresh && SkillBindingsReady() && sb.hero_request && sb.hero_request_guid && sb.hero_request_skin;
}
bool SkinAvailable(bool pet) {
    return SkinHookCoverage(pet).empty() && SkinMetadataAvailable(pet);
}
void BindSkinMetadata(SkinBindings& skin_bindings, HeroSkillBindings& skill_bindings) {
    auto* world_class = Class("Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!skin_bindings.player_manager_field) skin_bindings.player_manager_field = Field(world_class, "<playerMgr>k__BackingField", true);
    if (!skin_bindings.hero_manager_field) skin_bindings.hero_manager_field = Field(world_class, "<heroMgr>k__BackingField", true);
    auto* manager = Class("Azur.Gameplay.PlayerModule", "PlayerManager");
    auto* player = Class("Azur.Gameplay.PlayerModule", "MyPlayerData");
    auto* adapter = Class("Azur.Gameplay.PlayerModule", "PlayerUnitAdapter");
    auto* hero = Class("Azur.Gameplay.PlayerModule", "HeroData");
    auto* heroes = Class("Azur.Gameplay.PlayerModule", "HeroStore");
    auto* pet = Class("Lens.Gameplay.UI", "PetData");
    if (!skin_bindings.pet_class) skin_bindings.pet_class = pet;
    // Both independent sync methods use a shared interpreter thunk on CN. Their
    // per-method dispatch slots allow isolated hooks alongside the outer Populate.
    if (!skin_bindings.pet_populate) skin_bindings.pet_populate = Method(pet, "Populate", {"Protocal.Cs.PetbaseInfo"}, "System.Void");
    if (!skin_bindings.pet_sync_normal) skin_bindings.pet_sync_normal = Method(pet, "SyncNormalPetInfo", {"Protocal.Cs.PetbaseInfo"}, "System.Void");
    if (!skin_bindings.pet_sync_trial) skin_bindings.pet_sync_trial = Method(pet, "SyncTrialPetInfo", {"Protocal.Cs.PetbaseInfo"}, "System.Void");
    if (!skin_bindings.pet_owner_hero) skin_bindings.pet_owner_hero = api->FindField(pet, "heroId", "System.UInt64", false);
    auto* pets = Class("Lens.Gameplay.UI", "PetStore");
    auto* creation = Class("Azur.Gameplay.PlayerModule", "HeroCreateData");
    auto* formation = Class("Azur.Gameplay.PlayerModule", "FormationHero");
    if (!skin_bindings.player_data) skin_bindings.player_data = Method(manager, "get_myPlayerData", {}, "Azur.Gameplay.PlayerModule.MyPlayerData");
    if (!skin_bindings.player_id) skin_bindings.player_id = Method(manager, "get_myPlayerId", {}, "System.UInt32");
    if (!skin_bindings.adapter) skin_bindings.adapter = Method(manager, "get_myPlayerUnitAdapter", {}, "Azur.Gameplay.PlayerModule.PlayerUnitAdapter");
    if (!skin_bindings.refresh) skin_bindings.refresh = Method(adapter, "RefreshFormation", {"System.Action", "System.Boolean"}, "System.Void");
    if (!skin_bindings.mount_control) skin_bindings.mount_control = Method(player, "get_isMountMainControl", {}, "System.Boolean");
    if (!skin_bindings.dispatch_refresh) skin_bindings.dispatch_refresh = Method(Class("Azur.Gameplay.PlayerModule", "HeroManager"), "DispatchRefreshMainPlayer", {}, "System.Void");
    if (!skin_bindings.hero_store) skin_bindings.hero_store = Field(player, "heroData");
    if (!skin_bindings.hero_dictionary) skin_bindings.hero_dictionary = Field(heroes, "<heroDic>k__BackingField");
    if (!skin_bindings.pet_store) skin_bindings.pet_store = Method(player, "get_petData", {}, "Lens.Gameplay.UI.PetStore");
    if (!skin_bindings.pet_entity) skin_bindings.pet_entity = Method(player, "GetPetEntity", {}, "Lens.Gameplay.Modules.BigWorld.EntityHandle");
    if (!skin_bindings.handle_entity) skin_bindings.handle_entity = Method(Class("Lens.Gameplay.Modules.BigWorld", "EntityHandle"), "get_entity", {}, "Lens.Gameplay.Modules.BigWorld.Entity");
    if (!skin_bindings.entity_data) skin_bindings.entity_data = Field(Class("Lens.Gameplay.Modules.BigWorld", "Entity"), "data");
    if (!skin_bindings.kibo_class) skin_bindings.kibo_class = Class("Lens.Gameplay.Modules.BigWorld", "KiBoData");
    if (!skin_bindings.kibo_skin) skin_bindings.kibo_skin = api->FindField(skin_bindings.kibo_class, "<skinId>k__BackingField", "System.Int32", false);
    if (!skin_bindings.alive_guid) skin_bindings.alive_guid = api->FindField(Class("Lens.Gameplay.Modules.BigWorld", "AliveData"), "UUID", "System.UInt64", false);
    if (!skin_bindings.pet_dictionary) skin_bindings.pet_dictionary = Field(pets, "petDic");
    if (!skin_bindings.formations) skin_bindings.formations = Field(player, "formationHeroes");
    if (!skin_bindings.creation_dictionary) skin_bindings.creation_dictionary = Field(adapter, "m_FormationCreateDataDic");
    if (!skin_bindings.formation_creation) skin_bindings.formation_creation = Field(formation, "createData");
    auto numeric = [&](void* klass, std::string_view name, std::string_view type) { return api->FindField(klass, name, type, false); };
    if (!skin_bindings.formation_hero_status) skin_bindings.formation_hero_status = numeric(formation, "heroEntityCreateStatus", "@enum32");
    if (!skin_bindings.formation_pet_status) skin_bindings.formation_pet_status = numeric(formation, "petEntityCreateStatus", "@enum32");
    if (!skin_bindings.hero_guid) skin_bindings.hero_guid = numeric(hero, "guid", "System.UInt64");
    if (!skin_bindings.hero_config) skin_bindings.hero_config = numeric(hero, "configId", "System.Int32");
    if (!skin_bindings.hero_owner) skin_bindings.hero_owner = numeric(hero, "playerId", "System.UInt32");
    if (!skin_bindings.hero_clothing) skin_bindings.hero_clothing = numeric(hero, "clothingId", "System.Int32");
    std::size_t stat_index{};
    for (auto name : {"lv", "heroRank", "heroStar", "heroGrade"}) {
        auto& field = skin_bindings.hero_stats[stat_index++];
        if (!field) field = numeric(hero, name, "System.Int32");
    }
    if (!skin_bindings.pet_guid) skin_bindings.pet_guid = numeric(pet, "guid", "System.UInt64");
    if (!skin_bindings.pet_config) skin_bindings.pet_config = numeric(pet, "configId", "System.Int32");
    if (!skin_bindings.pet_skin) skin_bindings.pet_skin = numeric(pet, "wearSkinId", "System.UInt32");
    if (!skin_bindings.creation_hero_guid) skin_bindings.creation_hero_guid = numeric(creation, "heroGuid", "System.UInt64");
    if (!skin_bindings.creation_hero_config) skin_bindings.creation_hero_config = numeric(creation, "heroConfigId", "System.Int32");
    if (!skin_bindings.creation_pet_guid) skin_bindings.creation_pet_guid = numeric(creation, "petGuid", "System.UInt64");
    if (!skin_bindings.creation_clothing) skin_bindings.creation_clothing = numeric(creation, "clothingId", "System.Int32");
    if (!skin_bindings.creation_pet_skin) skin_bindings.creation_pet_skin = numeric(creation, "petSkinId", "System.Int32");
    if (!skin_bindings.pet_skin_ids) skin_bindings.pet_skin_ids = Field(pets, "m_petSkinIds");
    auto* pet_table = Class("Azur.Gameplay.Table", "TDPetSkinTable");
    auto* pet_config = Class("Azur.Gameplay.Table", "TDPetSkin");
    if (!skin_bindings.pet_table_instance) skin_bindings.pet_table_instance = Method(pet_table, "GetInstance", {"System.Boolean"}, "@ref", true);
    if (!skin_bindings.pet_table_data) skin_bindings.pet_table_data = Method(pet_table, "GetData", {"System.Int32", "System.Boolean"}, "Azur.Gameplay.Table.TDPetSkin", true);
    if (!skin_bindings.pet_table_id) skin_bindings.pet_table_id = Method(pet_config, "get_id", {}, "System.Int32");
    if (!skin_bindings.pet_table_kibo) skin_bindings.pet_table_kibo = Method(pet_config, "get_kiboId", {}, "System.Int32");
    if (!skin_bindings.hero_clothing_ids) skin_bindings.hero_clothing_ids = Method(Class("Azur.Gameplay.Table", "TDHeroClothingTable"), "GetClothingIdsByHeroId", {"System.Int32"}, "@ref", true);
    if (!skin_bindings.send) skin_bindings.send = Method(Class("Azur.Gameplay.Core.Net", "NetManager"), "SendMsg", {"NetMsgData", "Lens.Framework.Managers.NetChannel"}, "System.Void", true);
    if (!skin_bindings.packet_data) skin_bindings.packet_data = Field(Class("", "NetMsgData"), "protoData");
    if (!skin_bindings.has_hero) skin_bindings.has_hero = Method(heroes, "HasHeroClothing", {"System.Int32"}, "System.Boolean");
    if (!skill_bindings.using_clothing) skill_bindings.using_clothing = Method(heroes, "GetUsingClothingId", {"System.UInt64", "System.Int32"}, "System.Int32");
    if (!skill_bindings.sync_hero) skill_bindings.sync_hero = Method(heroes, "SyncOneHeroBaseInfo", {"Protocal.Cs.HeroItemInfo"}, "Azur.Gameplay.PlayerModule.HeroData");
    auto* skills = Class("Lens.Gameplay.Modules.BigWorld", "SkillProperty");
    if (!skill_bindings.get_skill_two) skill_bindings.get_skill_two = Method(skills, "GetSkill", {"System.Int32", "System.Boolean"}, "@ref");
    if (!skill_bindings.priority) skill_bindings.priority = Method(skills, "GetSkillPriority", {"System.Int32"}, "System.Int32");
    if (!skill_bindings.slot) skill_bindings.slot = Method(skills, "GetSlotBySkillID", {"System.Int32", "System.Boolean"}, "System.Int32");
    if (!skill_bindings.no_slot) skill_bindings.no_slot = Method(skills, "GetNoSlotSkill", {"System.Int32"}, "@ref");
    if (!skill_bindings.add_mapping) skill_bindings.add_mapping = Method(skills, "AddSkinSkillIdMapping", {"System.Int32", "System.Int32"}, "System.Void");
    if (!skill_bindings.is_skinned) skill_bindings.is_skinned = Method(Class("Lens.Gameplay.Modules.BigWorld", "HeroSkinHelper"), "IsSkinnedSkill",
        {"System.Int32", "System.Int32", "System.Int32&"}, "System.Boolean", true);
    if (!skill_bindings.skills) skill_bindings.skills = Field(skills, "<skills>k__BackingField");
    if (!skill_bindings.no_slot_skills) skill_bindings.no_slot_skills = Field(skills, "<m_noSlotSkillMapBySkillId>k__BackingField");
    if (!skill_bindings.skin_forward) skill_bindings.skin_forward = Field(skills, "m_skinSkillIdMap");
    if (!skill_bindings.skin_reverse) skill_bindings.skin_reverse = Field(skills, "m_skinSkillIdReverseMap");
    if (!skill_bindings.grade_reverse) skill_bindings.grade_reverse = Field(skills, "m_gradeSkillReverseMap");
    const auto* get_skill = skill_bindings.get_skill_two;
    auto* skill = get_skill ? api->class_from_type(api->method_get_return_type(get_skill)) : nullptr;
    if (skill && std::string_view(api->class_get_name(skill)) == "Skill") {
        if (!skill_bindings.skill_id) skill_bindings.skill_id = numeric(skill, "<id>k__BackingField", "System.Int32");
        if (!skill_bindings.skill_priority) skill_bindings.skill_priority = numeric(skill, "<priority>k__BackingField", "System.Int32");
    }

    if (!skin_bindings.hero_request) skin_bindings.hero_request = Class("Protocal.Cs", "CSUpdateSkin");
    if (!skin_bindings.pet_request) skin_bindings.pet_request = Class("Protocal.Cs", "CSWearPetSkinReq");
    if (!skin_bindings.pet_response) skin_bindings.pet_response = Class("Protocal.Cs", "SCPetWearPetSkinRsp");
    if (!skin_bindings.hero_request_guid) skin_bindings.hero_request_guid = Method(skin_bindings.hero_request, "get_heroGuid", {}, "System.UInt64");
    if (!skin_bindings.hero_request_skin) skin_bindings.hero_request_skin = Method(skin_bindings.hero_request, "get_skinId", {}, "System.UInt32");
    if (!skin_bindings.pet_request_guid) skin_bindings.pet_request_guid = Method(skin_bindings.pet_request, "get_petGuid", {}, "System.UInt64");
    if (!skin_bindings.pet_request_skin) skin_bindings.pet_request_skin = Method(skin_bindings.pet_request, "get_skinId", {}, "System.UInt32");
    if (!skin_bindings.pet_response_ctor) skin_bindings.pet_response_ctor = Method(skin_bindings.pet_response, ".ctor", {}, "System.Void");
    if (!skin_bindings.pet_response_guid) skin_bindings.pet_response_guid = Method(skin_bindings.pet_response, "set_petGuid", {"System.UInt64"}, "System.Void");
    if (!skin_bindings.pet_response_skin) skin_bindings.pet_response_skin = Method(skin_bindings.pet_response, "set_skinId", {"System.UInt32"}, "System.Void");
}
void InitializeSkins() {
    SkinBindings skin = sb; HeroSkillBindings skills = kb;
    BindSkinMetadata(skin, skills);
    MergeResolved(sb, skin,
        &SkinBindings::player_manager_field, &SkinBindings::hero_manager_field, &SkinBindings::player_data, &SkinBindings::adapter,
        &SkinBindings::player_id, &SkinBindings::refresh, &SkinBindings::mount_control, &SkinBindings::dispatch_refresh,
        &SkinBindings::hero_store, &SkinBindings::hero_dictionary, &SkinBindings::pet_store_field, &SkinBindings::pet_entity,
        &SkinBindings::handle_entity, &SkinBindings::entity_data, &SkinBindings::kibo_class, &SkinBindings::kibo_skin,
        &SkinBindings::alive_guid, &SkinBindings::pet_store, &SkinBindings::pet_dictionary, &SkinBindings::formations,
        &SkinBindings::creation_dictionary, &SkinBindings::formation_creation, &SkinBindings::formation_hero_status, &SkinBindings::formation_pet_status,
        &SkinBindings::hero_guid, &SkinBindings::hero_config, &SkinBindings::hero_owner, &SkinBindings::hero_clothing,
        &SkinBindings::hero_stats, &SkinBindings::pet_guid, &SkinBindings::pet_config, &SkinBindings::pet_skin,
        &SkinBindings::creation_hero_guid, &SkinBindings::creation_hero_config, &SkinBindings::creation_pet_guid, &SkinBindings::creation_clothing,
        &SkinBindings::creation_pet_skin, &SkinBindings::pet_skin_ids, &SkinBindings::pet_table_instance, &SkinBindings::hero_clothing_ids,
        &SkinBindings::pet_table_data, &SkinBindings::pet_table_id, &SkinBindings::pet_table_kibo, &SkinBindings::send,
        &SkinBindings::has_hero, &SkinBindings::packet_data, &SkinBindings::hero_request, &SkinBindings::pet_populate,
        &SkinBindings::pet_sync_normal, &SkinBindings::pet_sync_trial, &SkinBindings::pet_class, &SkinBindings::pet_owner_hero,
        &SkinBindings::pet_request, &SkinBindings::pet_response, &SkinBindings::hero_request_guid, &SkinBindings::hero_request_skin,
        &SkinBindings::pet_request_guid, &SkinBindings::pet_request_skin, &SkinBindings::pet_response_ctor, &SkinBindings::pet_response_guid,
        &SkinBindings::pet_response_skin);
    MergeResolved(kb, skills,
        &HeroSkillBindings::using_clothing, &HeroSkillBindings::sync_hero, &HeroSkillBindings::get_skill_two, &HeroSkillBindings::priority,
        &HeroSkillBindings::slot, &HeroSkillBindings::no_slot, &HeroSkillBindings::add_mapping, &HeroSkillBindings::is_skinned,
        &HeroSkillBindings::skills, &HeroSkillBindings::no_slot_skills, &HeroSkillBindings::skin_forward, &HeroSkillBindings::skin_reverse,
        &HeroSkillBindings::grade_reverse, &HeroSkillBindings::skill_id, &HeroSkillBindings::skill_priority);
    local_tuning::Bind();
    visual_tuning::Bind();
}
bool Game(std::string& error) {
    if (!api || !api->IsGameThread()) { error = "Appearance access requires the Game domain"; return false; }
    return true;
}
} // namespace
std::string SkinSnapshot() {
    nlohmann::json snapshot{{"countsKnown", false}};
    std::string error;
    if (!Game(error)) { snapshot["error"] = error; return snapshot.dump(); }
    if (GetTickCount64() >= next_pet_catalog) {
        next_pet_catalog = GetTickCount64() + 1000;
        try {
            std::set<std::int32_t> ids;
            if (!PetCatalog(ids, error)) { pet_skin_catalog_known = false; pet_catalog_error = error; }
        } catch (const std::exception& exception) { pet_skin_catalog_known = false; pet_catalog_error = exception.what(); }
    }
    snapshot["countsKnown"] = pet_skin_catalog_known;
    if (pet_skin_catalog_known) snapshot["petSkinCount"] = pet_skin_catalog_count;
    if (!pet_catalog_error.empty()) snapshot["error"] = pet_catalog_error;
    return snapshot.dump();
}
std::string HeroSnapshot() {
    nlohmann::json snapshot{{"enabled", virtual_heroes::options.enabled}, {"countsKnown", false}};
    std::string error;
    if (!Game(error)) { snapshot["error"] = error; return snapshot.dump(); }
    try {
        if (!sb.player_manager_field || !sb.player_data || !sb.hero_store || !sb.hero_dictionary) {
            snapshot["error"] = "Hero store snapshot metadata is unavailable"; return snapshot.dump();
        }
        auto* player = Player(error);
        if (!player || !error.empty()) { snapshot["error"] = error; return snapshot.dump(); }
        ManagedRoot player_root(*api, player);
        auto* store = Read(player, sb.hero_store);
        if (!store) { snapshot["error"] = "Hero store is not active"; return snapshot.dump(); }
        ManagedRoot store_root(*api, store);
        std::vector<Entry> heroes;
        if (!Dictionary(Read(store, sb.hero_dictionary), false, heroes, error)) { snapshot["error"] = error; return snapshot.dump(); }
        auto* hero_class = Class("Azur.Gameplay.PlayerModule", "HeroData");
        if (!hero_class) { snapshot["error"] = "HeroData snapshot metadata is unavailable"; return snapshot.dump(); }
        std::uint32_t total{};
        for (auto& entry : heroes) {
            auto* hero = entry.value->Get();
            if (!hero) continue;
            for (auto* klass = api->object_get_class(hero); klass; klass = api->class_get_parent(klass)) {
                if (klass == hero_class) { ++total; break; }
            }
        }
        snapshot["total"] = total;
        if (!virtual_heroes::owned_known) return snapshot.dump();
        snapshot["owned"] = virtual_heroes::owned.size();
        snapshot["unlocked"] = virtual_heroes::created.size();
        snapshot["countsKnown"] = true;
    } catch (const std::exception& exception) { snapshot["error"] = exception.what(); }
    return snapshot.dump();
}

bool Initialize(Il2cpp& runtime, std::string& error) {
    error.clear();
    if (initialized) return api == &runtime && Game(error);
    api = &runtime;
    if (!Game(error)) return false;
    b.loading = Method(Class("Azur.Gameplay.Flows", "GameFlow"), "get_inLoading", {}, "System.Boolean", true);
    InitializeSkins();
    virtual_heroes::Bind();
    std::string dorm_error, wardrobe_error;
    const bool dorm_ready = world_dorm::Initialize(runtime, dorm_error);
    const bool wardrobe_ready = world_wardrobe::Initialize(runtime, wardrobe_error);
    if (!TuningAvailable() && !virtual_heroes::ready && !SkinMetadataAvailable(false) && !SkinMetadataAvailable(true) && !dorm_ready && !wardrobe_ready) {
        error = "Appearance metadata is unavailable";
        if (!dorm_error.empty()) error += "; dorm: " + dorm_error;
        if (!wardrobe_error.empty()) error += "; wardrobe: " + wardrobe_error;
        if (!virtual_heroes::reason.empty()) error += "; trial heroes: " + virtual_heroes::reason;
        return false;
    }
    initialized = true;
    next_binding_retry = GetTickCount64() + 1000;
    return true;
}
bool CompletePacket(ManagedObject* packet, ManagedObject* response, int code, std::string& error) {
    if (!Game(error) || !packet) return false;
    const auto* getter = Method(api->object_get_class(packet), "get_callback", {}, "Azur.Gameplay.Core.Net.OnNetMsgCallback");
    auto* callback = Call(getter, packet, nullptr, error);
    if (!error.empty()) return false;
    if (!callback) return true;
    ManagedRoot root(*api, callback);
    const auto* invoke = Method(api->object_get_class(callback), "Invoke", {"System.Int32", "System.Object"}, "System.Void");
    void* args[]{&code, response};
    Call(invoke, callback, args, error);
    return error.empty();
}
std::uint32_t ResolveHeroConfigId(std::uint64_t guid, std::string& error) {
    error.clear();
    if (!Game(error) || !guid) return 0;
    const auto fallback = static_cast<std::uint32_t>((guid >> 32) & 0x00ffffffULL);
    const auto fallback_config = [&] { if (fallback) error.clear(); return fallback; };
    auto* world_class = Class("Lens.Gameplay.Modules.Azur", "AzurWorld");
    auto* manager = ReadStatic(Field(world_class, "<playerMgr>k__BackingField", true));
    if (!manager) { error = "Player manager is not active"; return fallback_config(); }
    ManagedRoot manager_root(*api, manager);
    auto* player = Call(Method(api->object_get_class(manager), "get_myPlayerData", {}, "Azur.Gameplay.PlayerModule.MyPlayerData"), manager, nullptr, error);
    if (!player || !error.empty()) return fallback_config();
    ManagedRoot player_root(*api, player);
    auto* heroes = Read(player, Field(api->object_get_class(player), "heroData"));
    if (!heroes) { error = "Hero store is not active"; return fallback_config(); }
    ManagedRoot heroes_root(*api, heroes);
    std::vector<Entry> records;
    if (!Dictionary(Read(heroes, Field(api->object_get_class(heroes), "<heroDic>k__BackingField")), false, records, error)) return fallback_config();
    for (auto& entry : records) {
        auto* hero = entry.value->Get();
        if (!hero) continue;
        auto* klass = api->object_get_class(hero);
        auto* guid_field = api->FindField(klass, "guid", "System.UInt64", false);
        auto* config_field = api->FindField(klass, "configId", "System.Int32", false);
        if (!guid_field || !config_field || Read64(hero, guid_field) != guid) continue;
        const auto config = Read32(hero, config_field);
        if (config && config <= INT32_MAX) { error.clear(); return config; }
    }
    return fallback_config();
}
std::string SaveSelections() {
    if (!api || !api->IsGameThread()) return {};
    nlohmann::json saved{{"schemaVersion", 2}, {"heroes", nlohmann::json::object()}, {"heroConfigs", nlohmann::json::object()}, {"pets", nlohmann::json::object()}};
    for (const auto& [guid, skin] : chosen_hero_skins) saved["heroes"][std::to_string(guid)] = skin;
    for (const auto& [guid, skin] : chosen_pet_skins) saved["pets"][std::to_string(guid)] = skin;
    for (const auto& [config, skin] : chosen_hero_configs) if (config && skin) saved["heroConfigs"][std::to_string(config)] = skin;
    saved["dorm"] = world_dorm::SaveSelections();
    saved["wardrobe"] = world_wardrobe::SaveSelections();
    return saved.dump();
}
bool LoadSelections(std::string_view source, std::string& error) {
    error.clear();
    if (!Game(error)) return false;
    if (hero_enabled.load() || pet_enabled.load()) { error = "Load appearance selections before enabling local skins"; return false; }
    if (source.empty()) return true;
    try {
        const auto saved = nlohmann::json::parse(source);
        if (saved.is_object() && saved.empty()) return true;
        const auto version = saved.is_object() ? saved.value("schemaVersion", 0) : 0;
        if (version != 1 && version != 2) { error = "Unsupported appearance settings schema"; return false; }
        std::unordered_map<std::uint64_t, std::uint32_t> heroes, pets;
        std::unordered_map<std::uint32_t, std::uint32_t> configs;
        auto read = [&](std::string_view name, auto& output, std::uint64_t max_key, std::uint64_t max_skin, bool allow_zero) {
            const auto it = saved.find(std::string(name));
            if (it == saved.end()) return true;
            if (!it->is_object() || it->size() > 4096) return false;
            for (const auto& [text, skin] : it->items()) {
                std::uint64_t guid{};
                const auto parsed = std::from_chars(text.data(), text.data() + text.size(), guid);
                if (!guid || guid > max_key || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !skin.is_number_integer()) return false;
                if (!skin.is_number_unsigned() && skin.get<std::int64_t>() < 0) return false;
                const auto value = skin.get<std::uint64_t>();
                if (value > max_skin || (!allow_zero && !value)) return false;
                using Key = typename std::decay_t<decltype(output)>::key_type;
                output.emplace(static_cast<Key>(guid), static_cast<std::uint32_t>(value));
            }
            return true;
        };
        if (!read("heroes", heroes, UINT64_MAX, INT32_MAX, true) || !read("pets", pets, UINT64_MAX, UINT32_MAX, true) ||
            !read("heroConfigs", configs, INT32_MAX, INT32_MAX, false)) { error = "Invalid local skin selection mapping"; return false; }
        for (const auto& [guid, skin] : heroes) if (skin) {
            std::string detail;
            if (const auto config = ResolveHeroConfigId(guid, detail); config && config <= INT32_MAX) configs.try_emplace(config, skin);
        }
        if (saved.contains("dorm") && (!saved["dorm"].is_string() || !world_dorm::LoadSelections(saved["dorm"].get<std::string>(), error))) return false;
        if (saved.contains("wardrobe") && (!saved["wardrobe"].is_string() || !world_wardrobe::LoadSelections(saved["wardrobe"].get<std::string>(), error))) return false;
        chosen_hero_skins.swap(heroes); chosen_pet_skins.swap(pets); chosen_hero_configs.swap(configs); pet_identities.clear();
        ResetHeroRefreshes();
        return true;
    } catch (const std::exception& ex) { error = ex.what(); return false; }
}
bool ExportSkinRecords(std::string& document, std::string& error) {
    document.clear(); error.clear();
    if (!Game(error)) return false;
    try {
        std::string wardrobe_source, dorm_source;
        if (!world_wardrobe::ExportSkinRecords(wardrobe_source, error) || !world_dorm::ExportSkinRecords(dorm_source, error)) return false;
        const auto wardrobe = nlohmann::json::parse(wardrobe_source), dorm = nlohmann::json::parse(dorm_source);
        if (!wardrobe.is_object() || !wardrobe.contains("player") || !dorm.is_object() || !dorm.contains("dorm")) {
            error = "Appearance module did not provide a complete legacy record snapshot"; return false;
        }
        nlohmann::json saved{{"schemaVersion", 1}, {"format", "kibo.skins.cfg"},
            {"unlocks", {{"heroSkins", hero_enabled.load()}, {"playerDress", world_wardrobe::NeedsPacketHook()},
                {"petSkins", pet_enabled.load()}, {"dormSkins", world_dorm::NeedsPacketHook()}}},
            {"heroes", nlohmann::json::object()}, {"pets", nlohmann::json::object()},
            {"dorm", dorm["dorm"]}, {"player", wardrobe["player"]}};
        for (const auto& [config, skin] : chosen_hero_configs) if (config && config <= INT32_MAX && skin && skin <= INT32_MAX)
            saved["heroes"][std::to_string(config)] = skin;
        for (const auto& [guid, skin] : chosen_pet_skins) if (guid && skin) saved["pets"][std::to_string(guid)] = skin;
        document = saved.dump(); return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}
bool ImportSkinRecords(std::string_view document, std::string& error) {
    error.clear();
    if (!Game(error)) return false;
    try {
        const auto saved = nlohmann::json::parse(document);
        if (!saved.is_object() || saved.value("schemaVersion", 0) != 1 || saved.value("format", std::string{}) != "kibo.skins.cfg" ||
            !saved.contains("unlocks") || !saved["unlocks"].is_object()) { error = "Unsupported legacy appearance document"; return false; }
        for (auto key : {"heroSkins", "playerDress", "petSkins", "dormSkins"})
            if (!saved["unlocks"].contains(key) || !saved["unlocks"][key].is_boolean()) { error = "Invalid legacy appearance unlock flags"; return false; }
        std::unordered_map<std::uint32_t, std::uint32_t> heroes;
        std::unordered_map<std::uint64_t, std::uint32_t> pets;
        const auto read = [&](std::string_view key, auto& output, std::uint64_t key_limit, std::uint64_t skin_limit) {
            const auto item = saved.find(std::string(key));
            if (item == saved.end() || !item->is_object() || item->size() > 4096) return false;
            for (const auto& [text, skin] : item->items()) {
                std::uint64_t id{};
                const auto conversion = std::from_chars(text.data(), text.data()+text.size(), id);
                if (!id || id > key_limit || conversion.ec != std::errc{} || conversion.ptr != text.data()+text.size() || !skin.is_number_integer()) return false;
                if (!skin.is_number_unsigned() && skin.get<std::int64_t>() <= 0) return false;
                const auto value = skin.get<std::uint64_t>();
                if (!value || value > skin_limit) return false;
                using Key = typename std::decay_t<decltype(output)>::key_type;
                output.emplace(static_cast<Key>(id), static_cast<std::uint32_t>(value));
            }
            return true;
        };
        if (!read("heroes", heroes, INT32_MAX, INT32_MAX) || !read("pets", pets, UINT64_MAX, UINT32_MAX)) {
            error = "Invalid legacy hero or pet record mapping"; return false;
        }
        // Validate both native pending documents before changing any selection.
        if (!world_dorm::ValidateSkinRecords(document, error) || !world_wardrobe::ValidateSkinRecords(document, error)) return false;
        if (!world_dorm::ImportSkinRecords(document, error) || !world_wardrobe::ImportSkinRecords(document, error)) return false;
        RestoreChanges(false); RestoreChanges(true);
        chosen_hero_skins.clear(); chosen_hero_configs.swap(heroes); chosen_pet_skins.swap(pets); pet_identities.clear();
        next_skin_tick = next_refresh = 0;
        // Unlock flags are consumed by Application's normal settings path.
        return true;
    } catch (const std::exception& exception) { error = exception.what(); return false; }
}
bool Available(std::string_view key) {
    if (!api) return false;
    if ((key == "unlockDormSkins" || key == "unlockWardrobe") && !send_hook.Healthy()) return false;
    if (key == "clearLocalSkins") return true;
    if (key == "refreshHeroes") return RefreshHookCoverage().empty() && sb.player_manager_field && sb.player_data &&
        sb.adapter && sb.refresh && sb.mount_control && sb.formations && sb.formation_hero_status && sb.formation_pet_status;
    if (world_dorm::Owns(key)) return world_dorm::Available(key);
    if (world_wardrobe::Owns(key)) return world_wardrobe::Available(key);
    if (key == "unlockAllHeroes" || key == "heroLevel" || key == "heroRank" || key == "heroGrade") return virtual_heroes::ready && TrialHookCoverage().empty();
    if (key == "heroMaxLevel") return TuningAvailable() && local_tuning::Ready();
    if (key == "heroMaxRank") return TuningAvailable() && local_tuning::RankReady();
    if (key == "heroMaxTuning") return visual_tuning::Ready();
    if (key == "unlockHeroSkins") return SkinAvailable(false);
    if (key == "unlockPetSkins") return SkinAvailable(true);

    return false;
}
std::string Reason(std::string_view key) {
    if ((key == "unlockDormSkins" || key == "unlockWardrobe") && !send_hook.Healthy()) {
        auto error = send_hook.CoverageError(); return error.empty() ? "Appearance packet hot-update dispatch coverage was lost" : error;
    }
    if (key == "unlockHeroSkins" || key == "unlockPetSkins") {
        auto coverage = SkinHookCoverage(key == "unlockPetSkins"); if (!coverage.empty()) return coverage;
    }
    if (key == "unlockAllHeroes" || key == "heroLevel" || key == "heroRank" || key == "heroGrade")
        if (auto coverage = TrialHookCoverage(); !coverage.empty()) return coverage;
    if (key == "refreshHeroes") if (auto coverage = RefreshHookCoverage(); !coverage.empty()) return coverage;
    if (key == "refreshHeroes" || key == "clearLocalSkins")
        return Available(key) ? skin_error : "Player formation refresh metadata is unavailable";
    if (world_dorm::Owns(key)) return world_dorm::Reason(key);
    if (world_wardrobe::Owns(key)) return world_wardrobe::Reason(key);
    if (key == "unlockAllHeroes" || key == "heroLevel" || key == "heroRank" || key == "heroGrade") return virtual_heroes::reason;
    if (key == "heroMaxLevel" || key == "heroMaxRank") return Available(key) ? tuning_error : "Hero growth metadata is unavailable";
    if (key == "heroMaxTuning") return Available(key) ? visual_tuning::last_error : "Grade UI Lua metadata is unavailable";
    if (key == "unlockHeroSkins" && hero_enabled.load()) {
        if (auto detail = local_cutin::Reason(); !detail.empty()) return detail;
    }
    if (key == "unlockHeroSkins" || key == "unlockPetSkins")
        return Available(key) ? skin_error : "Required local appearance metadata is unavailable";
    return "Required appearance metadata is unavailable";
}
bool Set(std::string_view key, double value, std::string& error) {
    error.clear();
    if (!Game(error)) return false;
    if (world_dorm::Owns(key)) {
        if (value != 0 && !EnsureSendHook(error)) return false;
        return world_dorm::Set(key, value, error);
    }
    if (world_wardrobe::Owns(key)) {
        if (value != 0 && !EnsureSendHook(error)) return false;
        if (key != "unlockWardrobe") return world_wardrobe::Set(key, value, error);
        const bool requested = value != 0;
        const bool hero_skins_enabled = hero_enabled.load(std::memory_order_acquire);
        if (!requested && hero_skins_enabled) {
            wardrobe_unlock_requested = false;
            return true;
        }
        const bool previous = wardrobe_unlock_requested;
        wardrobe_unlock_requested = requested;
        const bool unlock_player = policy::ShouldUnlockPlayerWardrobe(hero_skins_enabled, wardrobe_unlock_requested);
        if (!world_wardrobe::Set(key, unlock_player ? 1.0 : 0.0, error)) {
            wardrobe_unlock_requested = previous;
            return false;
        }
        return true;
    }
    const bool restoring = value == 0 && (key == "unlockHeroSkins" || key == "unlockPetSkins" || key == "unlockAllHeroes" ||
        key == "heroMaxLevel" || key == "heroMaxRank" || key == "heroMaxTuning");
    if (!restoring && !Available(key)) { error = Reason(key);  return false; }

    if (key == "heroLevel" || key == "heroRank" || key == "heroGrade") {
        const auto maximum=key=="heroLevel"?settings::kMaxLevel:key=="heroRank"?settings::kMaxRank:settings::kMaxGrade;
        const auto minimum=key=="heroGrade"?0u:1u;
        if(!std::isfinite(value)||value<minimum||value>maximum||std::floor(value)!=value){error="Trial hero setting is outside its integer range";return false;}
        auto& o=virtual_heroes::options;auto* target=key=="heroLevel"?&o.level:key=="heroRank"?&o.rank:&o.grade;
        *target=static_cast<std::uint32_t>(value);next_tuning_tick=0;
        return true;
    }
    if (value != 0.0 && value != 1.0) { error = "Home toggle value must be zero or one"; return false; }
    if(key=="unlockAllHeroes"){
        if(value!=0){
            if(!EnsureSendHook(error))return HookFailure(key, "SendMsg", error);
            if(!virtual_heroes::formation_hook.Installed()){
                if(!virtual_heroes::formation_hook.Install(*api,virtual_heroes::v.sync_formation,reinterpret_cast<void*>(&virtual_heroes::FormationHook),reinterpret_cast<void**>(&virtual_heroes::original_formation),error))return HookFailure(key, "SyncMyPlayerFormationData", error);
            }
            virtual_heroes::options.enabled=true;next_tuning_tick=0;
        }else{
            virtual_heroes::options.enabled=false;
            if(!virtual_heroes::RestoreFormations(error)||!virtual_heroes::Restore(error))return false;
        }
        virtual_heroes::reason.clear();return true;
    }
    if (key == "heroMaxTuning") return visual_tuning::Set(value != 0, error);
    if (key == "heroMaxLevel" || key == "heroMaxRank") {
        if (value != 0 && !local_tuning::Install(error)) return false;
        auto& flag = key == "heroMaxLevel" ? hero_max_level : hero_max_rank;
        const bool previous = flag;
        flag = value != 0;
        next_tuning_tick = 0;
        if (!ApplyTuning(error)) {
            flag = previous;
            const auto failure = error;
            std::string restore_error;
            ApplyTuning(restore_error); // Undo any records committed before another record failed.
            error = failure;
            if (!restore_error.empty()) error += "; restore: " + restore_error;
            tuning_error = error; return false;
        }
        tuning_error.clear(); return true;
    }
    if (key == "unlockHeroSkins" || key == "unlockPetSkins") {
        const bool pet = key == "unlockPetSkins";
        const bool enabled = value != 0;
        if (enabled) {
            if (!EnsureSendHook(error)) return HookFailure(key, "SendMsg", error);
            if (!pet && !hero_hook.Installed()) {
                if (!hero_hook.Install(*api, sb.has_hero, reinterpret_cast<void*>(&HasHeroHook), reinterpret_cast<void**>(&original_has_hero), error)) return HookFailure(key, "HasHeroClothing", error);
            }
            if (!pet && !InstallSkillHooks(error)) return HookFailure(key, "Hero clothing/skill", error);
            if (!pet) local_cutin::Install();
            if (pet && !InstallPetHooks(error)) return HookFailure(key, "Pet synchronization", error);
            if (pet && !ExpandPetSet(error)) {
                std::string rollback; RestorePetSet(rollback);
                if (!rollback.empty()) error += "; rollback: " + rollback;
                 return false;
            }
        } else {
            if (pet) { pet_enabled.store(false); RestoreChanges(true); if (!RestorePetSet(error)) return false; }
            else { hero_enabled.store(false); RestoreChanges(false); local_cutin::Clear(); }
        }
        skin_error.clear();
        if (pet) {
            pet_enabled.store(enabled, std::memory_order_release);
        } else {
            hero_enabled.store(enabled, std::memory_order_release);
            const bool unlock_player = policy::ShouldUnlockPlayerWardrobe(enabled, wardrobe_unlock_requested);
            std::string wardrobe_error;
            if (!world_wardrobe::Set("unlockWardrobe", unlock_player ? 1.0 : 0.0, wardrobe_error)) {
                skin_error = "Player wardrobe: " + wardrobe_error;
                if (!enabled) { error = skin_error; return false; }
            }
        }
        return true;
    }
    error = "Unknown appearance setting";
    return false;
}

bool Action(std::string_view key, std::string& error) {
    error.clear();
    if (!Game(error)) return false;
    if (world_dorm::Owns(key)) return world_dorm::Action(key, error);
    if (world_wardrobe::Owns(key)) return world_wardrobe::Action(key, error);
    if (!Available(key)) { error = Reason(key); return false; }
    if (key == "clearLocalSkins" || key == "refreshHeroes") {
        try {
            if (key == "clearLocalSkins") {
                if (!world_wardrobe::ClearSelections(error) || !world_dorm::ClearSelections(error)) return false;
                RestoreChanges(false); RestoreChanges(true);
                chosen_hero_skins.clear(); chosen_pet_skins.clear(); chosen_hero_configs.clear(); pet_identities.clear();
            } else if (virtual_heroes::options.enabled && !virtual_heroes::Refresh(error)) return false;
            if (!Available("refreshHeroes")) { error.clear(); return true; }
            refresh_pending = true; next_refresh = 0;
            RefreshModels(error);
            skin_error = error;
            if (!error.empty()) return false;
            if (refresh_pending) error = "Local appearance refresh is queued until the unmounted formation is idle";
            return true;
        } catch (const std::exception& exception) { skin_error = error = exception.what(); return false; }
    }
    error = "Unknown appearance action";
    return false;
}

void Tick() {
    if (!api || !api->IsGameThread()) return;
    if (initialized && GetTickCount64() >= next_binding_retry) {
        next_binding_retry = GetTickCount64() + 1000;
        // Metadata may appear after the initial frame. Fill only missing
        // pointers, preserving active hooks, selections and restoration journals.
        if (!TuningAvailable() || !local_tuning::Ready() || !local_tuning::RankReady() || !visual_tuning::Ready() || !SkinMetadataAvailable(false) || !SkinMetadataAvailable(true)) InitializeSkins();
        if (!virtual_heroes::ready) virtual_heroes::Bind();
        std::string dependency_error;
        world_dorm::Initialize(*api, dependency_error);
        world_wardrobe::Initialize(*api, dependency_error);
    }
    world_dorm::Tick();
    world_wardrobe::Tick();
    visual_tuning::Tick();
    if ((hero_max_level || hero_max_rank || virtual_heroes::options.enabled || local_tuning::HasChanges()) && GetTickCount64() >= next_tuning_tick) {
        next_tuning_tick = GetTickCount64() + 250;
        try {
            std::string detail;
            if (!True(b.loading, nullptr, detail) && detail.empty() && virtual_heroes::options.enabled) {
                if (!virtual_heroes::Build(detail)) {
                    virtual_heroes::reason = detail;
                    if(virtual_heroes::waiting_for_attributes)next_tuning_tick=GetTickCount64()+1000;
                }
            }
            detail.clear(); if (!ApplyTuning(detail)) tuning_error = detail; else tuning_error.clear();
        }
        catch (...) { tuning_error = "Native exception during local hero tuning"; }
    }
    try {
        std::string error;
        if (GetTickCount64() >= next_skin_tick) {
            next_skin_tick = GetTickCount64() + 900;
            if (pet_enabled.load() && !ExpandPetSet(error)) skin_error = error;
            if (hero_enabled.load() && !ApplySavedHeroes(error)) skin_error = error;
            if (pet_enabled.load()) for (const auto& [guid, skin] : chosen_pet_skins) {
                if (!ApplyPet(guid, skin, error)) { skin_error = error; break; }
            }
        }
        RefreshModels(error);
        if (!error.empty()) skin_error = error;
    } catch (...) { skin_error = "Native exception during local appearance update"; }
}

bool Stop(std::string& error) {
    error.clear();
    if (!api) return true;
    if (!Game(error)) return false;
    hero_max_level = hero_max_rank = hero_max_tuning = false;
    std::string growth_error, detail;
    if (!visual_tuning::Stop(detail)) growth_error = detail;
    detail.clear();
    if (!local_tuning::Stop(detail) && growth_error.empty()) growth_error = detail;
    virtual_heroes::options.enabled = false;
    if ((virtual_heroes::store_root || !virtual_heroes::created.empty()) && (!virtual_heroes::RestoreFormations(error) || !virtual_heroes::Restore(error))) return false;
    hero_enabled.store(false, std::memory_order_release);
    pet_enabled.store(false, std::memory_order_release);
    if (!local_cutin::Stop(error)) return false;
    if (!send_hook.Disable(error) || !hero_hook.Disable(error) || !pet_sync_hook.Disable(error) ||
        !pet_normal_hook.Disable(error) || !pet_trial_hook.Disable(error)) return false;
    for (auto& hook : skill_hooks) if (!hook.Disable(error)) return false;
    if (!virtual_heroes::formation_hook.Disable(error)) return false;
    if (skin_callbacks.load(std::memory_order_acquire)) { error = "Local appearance callbacks are still draining"; return false; }
    if (!world_dorm::Stop(error) || !world_wardrobe::Stop(error)) return false;
    RestoreChanges(false); RestoreChanges(true);
    if (!RestorePetSet(error)) return false;
    if (refresh_pending && ReadStatic(sb.player_manager_field)) {
        RefreshModels(error, true);
        if (!error.empty()) return false;
    }
    if (!send_hook.Remove(error) || !hero_hook.Remove(error) || !pet_sync_hook.Remove(error) ||
        !pet_normal_hook.Remove(error) || !pet_trial_hook.Remove(error)) return false;
    for (auto& hook : skill_hooks) if (!hook.Remove(error)) return false;
    if (!virtual_heroes::formation_hook.Remove(error)) return false;
    if (!growth_error.empty()) { error = growth_error; return false; }
    // All owned records are restored and callbacks drained above. A busy or
    // mounted formation may retain its game-owned model until its next normal
    // rebuild; that cosmetic redraw intent must not retain a plugin generation.
    refresh_pending = false;
    virtual_heroes::v = {}; virtual_heroes::validated_contracts.clear(); virtual_heroes::ready = false; virtual_heroes::original_formation = nullptr; virtual_heroes::reason.clear();
    next_binding_retry = 0;
    next_skin_tick = next_refresh = next_tuning_tick = 0; tuning_error.clear();
    next_pet_catalog = 0; pet_skin_catalog_known = false; pet_skin_catalog_count = 0; pet_catalog_error.clear();
    pet_identities.clear();
    sb = {}; kb = {}; b = {};
    binding_classes.clear();
    original_send = nullptr; original_has_hero = nullptr; original_pet_populate = nullptr;
    original_pet_normal = original_pet_trial = nullptr;
    original_using = nullptr; original_sync = nullptr; original_skill_two = nullptr;
    original_priority = nullptr; original_slot = nullptr; original_no_slot = nullptr; original_mapping = nullptr; original_skinned = nullptr;
    wardrobe_unlock_requested = false;
    initialized = false;
    api = nullptr;
    // Requests already accepted by the game are not local state and cannot be undone.
    return true;
}
}
