#include "world_dorm.hpp"
#include "world.hpp"
#include "runtime.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <initializer_list>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
namespace cabbird::plugins::appearance::world_dorm {
namespace {
using Obj = ManagedObject;
struct Vec3 {
    float x{}, y{}, z{};
};
struct Quat {
    float x{}, y{}, z{}, w{1};
};
static_assert(sizeof(Vec3) == 12 && sizeof(Quat) == 16);
struct Spawn {
    Vec3 position;
    Quat rotation;
};
struct Scene {
    int hero{};
    bool night{};
};
struct Selection {
    std::uint64_t guid{};
    std::uint32_t item{};
};
struct SetEdit {
    std::unique_ptr<ManagedRoot> root;
    std::vector<std::uint32_t> added;
};
struct DictEdit {
    std::unique_ptr<ManagedRoot> root;
    std::uint64_t key{};
    std::uint32_t old{};
    bool existed{};
};
struct Bindings {
    void *hero_manager{}, *hero_guid{};
    const void *hero_by_config{}, *hero_name{}, *scene_name{};
    void *world{}, *manager{}, *proxy{}, *service{}, *area{}, *position{}, *player{}, *process{};
    void *notify_class{}, *change_class{}, *enter_class{}, *old_items{}, *items{}, *selected{},
        *initialized{}, *interaction{}, *day{}, *night{}, *map_data{}, *change_hero{};
    const void *current_world{}, *in_dorm{}, *current_hero{}, *store{}, *background{}, *clear_role{},
        *create_role{};
    const void *table_instance{}, *table_data{}, *table_count{}, *table_keys{}, *scene_info{}, *hero_id{},
        *unlock_items{}, *default_scene{}, *default_night{}, *default_spawner{};
    void *table_manager{}, *table_cache{}, *table_stream{}, *table_reader_class{};
    const void *table_ready{}, *table_offset{}, *table_reader_ctor{};
    const void *cut_world{}, *area_switch{}, *change_table{}, *clear_multiple{}, *time_enter{},
        *process_stop{}, *birth{}, *position_set{}, *player_data{}, *populate{};
    const void *notify_get{}, *notify_set{}, *notify_cmd{}, *notify_info{}, *map_get{}, *map_set{},
        *packet_hero{}, *packet_item{}, *enter_hero{}, *packet_id{}, *packet_callback{}, *delegate_target{};
    std::array<const void *, 8> methods{};
    std::array<int, 3> sources{};
} b;
Il2cpp *api{};
std::array<MethodHook, 8> hooks;
std::array<void *, 8> originals{};
std::atomic_bool enabled{}, restoring{};
std::atomic_uint callbacks{};
bool bound{}, applying{};
std::string failure;
std::unordered_map<int, Selection> selections;
std::unordered_map<int,std::int32_t> legacy_records,legacy_pending;
bool legacy_known{},legacy_replace_pending{},clear_pending{};
ULONGLONG next_legacy_retry{};
std::unordered_map<int, std::vector<Scene>> scenes;
std::vector<std::uint32_t> all_items;
struct Option {
    std::uint32_t item{};
    std::string label;
};
struct HeroRow {
    int hero{};
    std::string label;
    std::vector<Option> options;
};
struct UiRow {
    std::shared_ptr<const HeroRow> catalog;
    std::uint32_t selected{};
};
struct UiSnapshot {
    bool active{};
    std::vector<UiRow> rows;
    std::string error;
};
struct NamedRow {
    std::uint64_t guid{};
    std::shared_ptr<const HeroRow> catalog;
};
std::vector<HeroRow> catalog_rows;
std::unordered_map<int, NamedRow> named_rows;
std::mutex ui_mutex;
std::shared_ptr<const UiSnapshot> ui_snapshot;
std::unordered_map<int, std::uint32_t> ui_intents;
ULONGLONG next_ui_refresh{};
bool refresh_saved_selection{};
bool Deactivate(std::string &error);
std::vector<SetEdit> set_edits;
std::vector<DictEdit> dict_edits;
std::unique_ptr<ManagedRoot> background_root;
Spawn spawn;
int original_scene{}, redirected_scene{}, entering_hero{};
ULONGLONG entering_until{}, suppress_scene_ack_until{};
struct Lease {
    Lease() {
        callbacks.fetch_add(1, std::memory_order_acq_rel);
    }
    ~Lease() {
        callbacks.fetch_sub(1, std::memory_order_acq_rel);
    }
};
struct SpawnScope {
    explicit SpawnScope(const Spawn &s) : old(spawn), was(applying) {
        spawn = s;
        applying = true;
    }
    ~SpawnScope() {
        spawn = old;
        applying = was;
    }
    Spawn old;
    bool was;
};
[[noreturn]] void Fail(std::string s) {
    throw std::runtime_error(std::move(s));
}
bool Game() noexcept {
    return api && api->IsGameThread();
}
bool Active(const void *method, std::size_t index) noexcept {
    return enabled.load(std::memory_order_acquire) && Game() && hooks[index].MatchesMethod(method);
}
bool PositionActive(const void *method, std::size_t index) noexcept {
    return (enabled.load() || restoring.load()) && Game() && applying &&
           hooks[index].MatchesMethod(method);
}
void RecordFailure(const char *fallback) noexcept {
    try {
        throw;
    } catch (const std::exception &e) {
        try {
            failure = e.what();
        } catch (...) {
        }
    } catch (...) {
        try {
            failure = fallback;
        } catch (...) {
        }
    }
}
bool Match(const void *type, std::string_view expected) {
    const bool byref = !expected.empty() && expected.back() == '&';
    if (byref != api->type_is_byref(type))
        return false;
    if (byref) {
        expected.remove_suffix(1);
        auto *k = api->class_from_type(type);
        return k && api->TypeMatches(api->class_get_type(k), expected);
    }
    return api->TypeMatches(type, expected);
}
const void *Method(void *klass, std::string_view name, std::initializer_list<std::string_view> parameters,
                   std::string_view result, bool is_static = false) {
    for (auto *k = klass; k; k = api->class_get_parent(k)) {
        const void *found{};
        void *iterator{};
        while (auto *m = api->class_get_methods(k, &iterator)) {
            unsigned impl{};
            if (name != api->method_get_name(m) || parameters.size() != api->method_get_param_count(m) ||
                bool(api->method_get_flags(m, &impl) & 0x10) != is_static ||
                !Match(api->method_get_return_type(m), result))
                continue;
            bool match = true;
            unsigned i{};
            for (auto p : parameters)
                if (!Match(api->method_get_param(m, i++), p))
                    match = false;
            if (!match)
                continue;
            if (found)
                return nullptr;
            found = m;
        }
        if (found)
            return found;
    }
    return nullptr;
}
const void *Required(void *k, std::string_view n, std::initializer_list<std::string_view> p,
                     std::string_view r, bool st = false) {
    auto *m = Method(k, n, p, r, st);
    if (!m)
        Fail("Dorm method shape unavailable: " + std::string(n));
    return m;
}
void *Class(std::string_view ns, std::string_view n) {
    auto *k = api->FindClass(ns, n);
    if (!k)
        Fail("Dorm class unavailable: " + std::string(ns) + "." + std::string(n));
    return k;
}
void *Field(void *k, std::string_view n, std::string_view t, bool st = false) {
    auto *f = api->FindField(k, n, t, st);
    if (!f)
        Fail("Dorm field shape unavailable: " + std::string(n));
    return f;
}
void *WorldField(std::string_view n) {
    const auto backing = "<" + std::string(n) + ">k__BackingField";
    if (auto *f = api->FindField(b.world, backing, "@ref", true))
        return f;
    return Field(b.world, n, "@ref", true);
}
Obj *CallRaw(const void *m, void *self, std::initializer_list<const void *> values = {}) {
    if (!m)
        Fail("Dorm method is not bound");
    std::vector<void *> args;
    for (auto *v : values)
        args.push_back(const_cast<void *>(v));
    std::string error;
    auto *result = api->Invoke(m, self, args.empty() ? nullptr : args.data(), error);
    if (!error.empty())
        Fail(error);
    return result;
}
Obj *Call(const void *m, Obj *self, std::initializer_list<const void *> values = {}) {
    return CallRaw(
        m, self && api->class_is_valuetype(api->object_get_class(self)) ? api->object_unbox(self) : self,
        values);
}
template <class T> T Unbox(Obj *value, std::string_view type) {
    if (!value || !api->TypeMatches(api->class_get_type(api->object_get_class(value)), type))
        Fail("Dorm managed result has incompatible type");
    T result{};
    std::memcpy(&result, api->object_unbox(value), sizeof(result));
    return result;
}
int Int(Obj *o) {
    return Unbox<int>(o, "System.Int32");
}
std::uint32_t UInt(Obj *o) {
    return Unbox<std::uint32_t>(o, "System.UInt32");
}
bool Bool(Obj *o) {
    return Unbox<bool>(o, "System.Boolean");
}
template <class T> T Read(Obj *o, void *f) {
    if (!o || !f)
        Fail("Dorm managed object unavailable");
    T result{};
    api->field_get_value(o, f, &result);
    return result;
}
Obj *Static(void *f) {
    Obj *o{};
    api->field_static_get_value(f, &o);
    return o;
}
Obj *Manager() {
    auto *o = Static(b.manager);
    if (!o)
        Fail("HomeDormManager is not active");
    return o;
}
Obj *Background() {
    auto *m = Manager();
    ManagedRoot mr(*api, m);
    auto *s = Call(b.store, m);
    if (!s)
        Fail("HomeDormStore is not active");
    ManagedRoot sr(*api, s);
    auto *result = Call(b.background, s);
    if (!result)
        Fail("Dorm background data is not active");
    return result;
}
int CurrentWorld() {
    auto *w = Static(b.proxy);
    if (!w)
        return 0;
    ManagedRoot root(*api, w);
    return Int(Call(b.current_world, w));
}
int CurrentHero() {
    auto *m = Static(b.manager);
    if (!m || !Bool(Call(b.in_dorm, m)))
        return 0;
    return Int(Call(b.current_hero, m));
}
Obj *Config(int hero) {
    const bool log = false;
    return Call(b.table_data, nullptr, {&hero, &log});
}
std::pair<int, int> SceneIds(Obj *config, std::uint32_t item) {
    auto *o = Call(b.scene_info, config, {&item});
    ManagedRoot root(*api, o);
    return {Read<int>(o, b.day), Read<int>(o, b.night)};
}
std::vector<std::uint32_t> Items(Obj *list) {
    if (!list)
        return {};
    ManagedRoot root(*api, list);
    auto *k = api->object_get_class(list);
    const auto *count = Required(k, "get_Count", {}, "System.Int32");
    const auto *get = Required(k, "get_Item", {"System.Int32"}, "System.Int32");
    const int n = Int(Call(count, list));
    if (n < 0)
        Fail("Dorm item list has negative size");
    std::vector<std::uint32_t> result;
    for (int i = 0; i < n; ++i) {
        const int value = Int(Call(get, list, {&i}));
        if (value > 0)
            result.push_back(static_cast<std::uint32_t>(value));
    }
    return result;
}
void IndexScene(int id, int hero, bool night) {
    if (id <= 0)
        return;
    auto &rows = scenes[id];
    for (const auto &r : rows)
        if (r.hero == hero && r.night == night)
            return;
    rows.push_back({hero, night});
}
bool DormMemoryStream(Obj *stream) {
    if (!stream || api->TypeName(api->class_get_type(api->object_get_class(stream))) !=
                       "Azur.Core.MMap.LittleEndianStream")
        return false;
    auto *klass = api->object_get_class(stream);
    if (Bool(Call(Required(klass, "get_readFromMemory", {}, "System.Boolean"), stream)))
        return true;
    auto *view = Read<Obj *>(stream, Field(klass, "m_Stream", "System.IO.Stream"));
    if (!view || api->TypeName(api->class_get_type(api->object_get_class(view))) !=
                     "System.IO.MemoryMappedFiles.MemoryMappedViewStream")
        return false;
    return Read<bool>(view, Field(api->object_get_class(view), "_isOpen", "System.Boolean"));
}
void PrepareSceneReader() {
    // A cold TableMgr lookup caches null permanently, including before its index is ready.
    if (!Bool(Call(b.table_ready, nullptr)))
        Fail("Dorm table manager is not ready");
    auto *cache = Static(b.table_cache);
    if (!cache)
        Fail("Dorm table reader cache is unavailable");
    ManagedRoot cache_root(*api, cache);
    constexpr std::string_view table_name = "home_dorm_scene"; // Game data key.
    auto *key = api->string_new_len(table_name.data(), static_cast<unsigned>(table_name.size()));
    if (!key)
        Fail("Dorm table key allocation failed");
    ManagedRoot key_root(*api, key);
    Obj *reader{};
    auto *cache_class = api->object_get_class(cache);
    const auto *lookup = Required(cache_class, "TryGetValue",
        {"System.String", "Azur.Gameplay.Core.Table.IDataStreamReader&"}, "System.Boolean");
    if (Bool(Call(lookup, cache, {key, &reader})) && reader)
        return;
    auto *manager = Static(b.table_manager);
    if (!manager)
        Fail("Dorm table manager is unavailable");
    ManagedRoot manager_root(*api, manager);
    auto *stream = Read<Obj *>(manager, b.table_stream);
    ManagedRoot stream_root(*api, stream);
    if (!DormMemoryStream(stream))
        Fail("Dorm table memory stream is unavailable");
    const int offset = Int(Call(b.table_offset, nullptr, {key, nullptr}));
    if (offset <= 0)
        Fail("Dorm scene table is absent from the loaded table index");
    // Use the game's existing memory stream; never enter its cold file-loading fallback.
    reader = api->object_new(b.table_reader_class);
    if (!reader)
        Fail("Dorm table reader allocation failed");
    ManagedRoot reader_root(*api, reader);
    Call(b.table_reader_ctor, reader, {stream, &offset});
    const auto *store = Required(cache_class, "set_Item",
        {"System.String", "Azur.Gameplay.Core.Table.IDataStreamReader"}, "System.Void");
    Call(store, cache, {key, reader});
}
void LoadScenes() {
    PrepareSceneReader();
    scenes.clear();
    all_items.clear();
    catalog_rows.clear();
    named_rows.clear();
    const bool log = false;
    auto *table = Call(b.table_instance, nullptr, {&log});
    if (!table)
        Fail("Dorm scene table is not active");
    ManagedRoot tr(*api, table);
    const int count = Int(Call(b.table_count, table));
    if (count <= 0)
        Fail("Dorm scene table has no loaded rows");
    auto *iterator = Call(b.table_keys, table);
    if (!iterator)
        Fail("Dorm table key enumerator unavailable");
    ManagedRoot ir(*api, iterator);
    auto *k = api->object_get_class(iterator);
    const auto *move = Required(k, "MoveNext", {}, "System.Boolean");
    const auto *current = Required(k, "get_Current", {}, "System.Int32");
    const auto *dispose = Method(k, "Dispose", {}, "System.Void");
    int seen{};
    try {
        while (Bool(Call(move, iterator))) {
            if (++seen > count)
                Fail("Dorm table changed during enumeration");
            const int hero = Int(Call(current, iterator));
            auto *c = Config(hero);
            if (!c)
                Fail("Dorm configuration missing");
            ManagedRoot cr(*api, c);
            if (Int(Call(b.hero_id, c)) != hero)
                Fail("Dorm table key does not match heroId");
            HeroRow row;
            row.hero = hero;
            row.options.push_back({0, {}});
            row.options.push_back({UINT32_MAX, {}});
            IndexScene(Int(Call(b.default_scene, c)), hero, false);
            IndexScene(Int(Call(b.default_night, c)), hero, true);
            for (auto item : Items(Call(b.unlock_items, c))) {
                all_items.push_back(item);
                auto label = api->String(Call(b.scene_name, c, {&item}));
                if (label.empty())
                    label = std::to_string(item);
                row.options.push_back({item, std::move(label)});
                auto [day, night] = SceneIds(c, item);
                IndexScene(day, hero, false);
                IndexScene(night, hero, true);
            }
            catalog_rows.push_back(std::move(row));
        }
    } catch (...) {
        if (dispose) {
            try {
                Call(dispose, iterator);
            } catch (...) {
            }
        }
        throw;
    }
    if (dispose)
        Call(dispose, iterator);
    std::sort(all_items.begin(), all_items.end());
    all_items.erase(std::unique(all_items.begin(), all_items.end()), all_items.end());
    std::sort(catalog_rows.begin(), catalog_rows.end(),
              [](const auto& a, const auto& c) { return a.hero < c.hero; });
}
SetEdit &SetJournal(Obj *set) {
    for (auto &e : set_edits)
        if (e.root->Get() == set)
            return e;
    set_edits.push_back({std::make_unique<ManagedRoot>(*api, set), {}});
    return set_edits.back();
}
void UnlockSet(Obj *set) {
    if (!set)
        Fail("Dorm ownership set unavailable");
    const auto *add = Required(api->object_get_class(set), "Add", {"System.UInt32"}, "System.Boolean");
    auto &edit = SetJournal(set);
    edit.added.reserve(edit.added.size() + all_items.size());
    for (auto item : all_items)
        if (Bool(Call(add, set, {&item})))
            edit.added.push_back(item);
}
void OverrideItem(Obj *dict, std::uint64_t hero, std::uint32_t item) {
    if (!dict)
        Fail("Dorm selected-scene dictionary unavailable");
    auto *k = api->object_get_class(dict);
    const auto *contains = Required(k, "ContainsKey", {"System.UInt64"}, "System.Boolean");
    const auto *get = Required(k, "get_Item", {"System.UInt64"}, "System.UInt32");
    const auto *set = Required(k, "set_Item", {"System.UInt64", "System.UInt32"}, "System.Void");
    bool saved{};
    for (const auto &e : dict_edits)
        if (e.root->Get() == dict && e.key == hero)
            saved = true;
    if (!saved) {
        const bool exists = Bool(Call(contains, dict, {&hero}));
        const auto old = exists ? UInt(Call(get, dict, {&hero})) : 0;
        dict_edits.push_back({std::make_unique<ManagedRoot>(*api, dict), hero, old, exists});
    }
    if (!item || item == UINT32_MAX)
        Call(Required(k, "Remove", {"System.UInt64"}, "System.Boolean"), dict, {&hero});
    else
        Call(set, dict, {&hero, &item});
}
void RestoreData() {
    // Restore local changes before OnHomeSync applies new authoritative data.
    for (auto &e : dict_edits) {
        auto *d = e.root->Get();
        if (!d)
            continue;
        auto *k = api->object_get_class(d);
        if (e.existed)
            Call(Required(k, "set_Item", {"System.UInt64", "System.UInt32"}, "System.Void"), d,
                 {&e.key, &e.old});
        else
            Call(Required(k, "Remove", {"System.UInt64"}, "System.Boolean"), d, {&e.key});
    }
    dict_edits.clear();
    for (auto &e : set_edits) {
        auto *s = e.root->Get();
        if (!s)
            continue;
        const auto *remove =
            Required(api->object_get_class(s), "Remove", {"System.UInt32"}, "System.Boolean");
        for (auto item : e.added)
            Call(remove, s, {&item});
    }
    set_edits.clear();
    background_root.reset();
}
void ApplyData(Obj *data) {
    if (background_root && background_root->Get() != data)
        RestoreData();
    if (!background_root)
        background_root = std::make_unique<ManagedRoot>(*api, data);
    UnlockSet(Read<Obj *>(data, b.old_items));
    UnlockSet(Read<Obj *>(data, b.items));
    auto *dict = Read<Obj *>(data, b.selected);
    for (const auto &[hero, s] : selections) {
        std::string error;
        if (s.guid && world::ResolveHeroConfigId(s.guid, error) == static_cast<std::uint32_t>(hero) &&
            error.empty())
            OverrideItem(dict, s.guid, s.item);
    }
}
Spawn ResolveBirth(int scene) {
    Spawn s;
    if (!Bool(Call(b.birth, nullptr, {&scene, &s.position, &s.rotation})))
        Fail("Target dorm scene has no validated spawn point");
    if (!std::isfinite(s.position.x) || !std::isfinite(s.position.y) || !std::isfinite(s.position.z) ||
        !std::isfinite(s.rotation.x) || !std::isfinite(s.rotation.y) || !std::isfinite(s.rotation.z) ||
        !std::isfinite(s.rotation.w))
        Fail("Target dorm spawn is not finite");
    return s;
}
void ApplySpawn() {
    auto *manager = Static(b.position);
    if (!manager)
        Fail("PositionManager is not active");
    ManagedRoot mr(*api, manager);
    for (auto source : b.sources)
        Call(b.position_set, manager, {&source, &spawn.position, &spawn.rotation});
    auto *player = Static(b.player);
    if (!player)
        return;
    ManagedRoot pr(*api, player);
    auto *data = Call(b.player_data, player);
    if (!data)
        return;
    ManagedRoot dr(*api, data);
    auto *map = Read<Obj *>(data, b.map_data);
    if (!map)
        return;
    const auto &q = spawn.rotation;
    const float yaw =
        std::atan2(2.0F * (q.w * q.y + q.x * q.z), 1.0F - 2.0F * (q.y * q.y + q.z * q.z)) * 57.295779513F;
    Call(b.populate, map, {&spawn.position, &yaw});
}
void StopProcess() {
    if (auto *p = Static(b.process))
        Call(b.process_stop, p);
}
void RefreshRole(int hero) {
    auto *manager = Manager();
    ManagedRoot root(*api, manager);
    if (!Bool(Call(b.in_dorm, manager)) || Int(Call(b.current_hero, manager)) != hero)
        return;
    StopProcess();
    if (Read<int>(manager, b.interaction) <= 0) {
        bool value = false;
        api->field_set_value(manager, b.initialized, &value);
    }
    const bool recycle = false;
    Call(b.clear_role, manager, {&recycle});
    Call(b.create_role, manager, {&hero});
}
void SwitchScene(int destination, const Spawn &s) {
    auto *proxy = Static(b.proxy);
    if (!proxy)
        Fail("ProxyManager is not active");
    ManagedRoot root(*api, proxy);
    StopProcess();
    if (auto *area = Static(b.area))
        Call(b.area_switch, area, {&destination});
    const bool no = false;
    Call(b.change_table, nullptr, {&destination, &no});
    SpawnScope scope(s);
    ApplySpawn();
    const int loading = api->Compatibility("dormDefaultLoading"); // Default loading enum supplied by original 0x18004FB50.
    if (enabled.load())
        suppress_scene_ack_until = GetTickCount64() + 15000;
    Call(b.cut_world, proxy, {&destination, &loading, &no});
    if (auto *service = Static(b.service))
        Call(b.clear_multiple, service);
    Call(b.time_enter, nullptr);
}
bool LookupScene(int id, int preferred, Scene &out) {
    const auto f = scenes.find(id);
    if (f == scenes.end())
        return false;
    for (const auto &r : f->second)
        if (r.hero == preferred) {
            out = r;
            return true;
        }
    if (f->second.size() == 1) {
        out = f->second.front();
        return true;
    }
    return false;
}
int SelectedScene(int hero, std::uint32_t item, bool night) {
    auto *c = Config(hero);
    if (!c)
        Fail("Selected dorm hero has no configuration");
    ManagedRoot root(*api, c);
    const auto [day, n] = SceneIds(c, item == UINT32_MAX ? 0 : item);
    const int target = night ? (n > 0 ? n : day) : (day > 0 ? day : n);
    if (target <= 0)
        Fail("Selected dorm item has no scene");
    return target;
}
void RefreshSelection(int hero, std::uint32_t item) {
    if (CurrentHero() != hero)
        return;
    const int current = CurrentWorld();
    Scene location;
    if (!LookupScene(current, hero, location))
        Fail("Current world is not a validated dorm scene");
    const int destination = SelectedScene(hero, item, location.night);
    if (destination == current) {
        RefreshRole(hero);
        return;
    }
    const auto s = ResolveBirth(destination);
    if (redirected_scene != current || !original_scene)
        original_scene = current;
    redirected_scene = destination;
    SwitchScene(destination, s);
}
std::uint64_t OwnedGuid(int hero) {
    auto *manager = Static(b.hero_manager);
    if (!manager)
        Fail("HeroManager is not active");
    ManagedRoot root(*api, manager);
    auto *data = Call(b.hero_by_config, manager, {&hero});
    return data ? Read<std::uint64_t>(data, b.hero_guid) : 0;
}
void ValidateSelection(int hero, std::uint32_t item) {
    auto *config = Config(hero);
    if (!config)
        Fail("Dorm hero has no configuration");
    ManagedRoot root(*api, config);
    const auto valid = Items(Call(b.unlock_items, config));
    if (item && item != UINT32_MAX && std::find(valid.begin(), valid.end(), item) == valid.end())
        Fail("Dorm background item does not belong to this hero");
    // Resolve a changed scene's birth before mutating the local selection.
    if (CurrentHero() == hero) {
        const int current = CurrentWorld();
        Scene location;
        if (!LookupScene(current, hero, location))
            Fail("Current world is not a validated dorm scene");
        const int destination = SelectedScene(hero, item, location.night);
        if (destination != current)
            ResolveBirth(destination);
    }
}
void SelectLocal(int hero, std::uint32_t item) {
    const auto guid = OwnedGuid(hero);
    if (!guid)
        Fail("The selected dorm hero is not owned by the current player");
    ValidateSelection(hero, item);
    selections[hero] = {guid, item};
    if(!item)legacy_records.erase(hero);
    else legacy_records[hero]=item==UINT32_MAX?-1:static_cast<std::int32_t>(item);
    legacy_pending.erase(hero);legacy_known=true;
    ApplyData(Background());
    RefreshSelection(hero, item);
    failure.clear();
}
void PublishUi() {
    UiSnapshot next;
    next.active = enabled.load(std::memory_order_acquire);
    next.error = failure;
    if (next.active) {
        auto *manager = Static(b.hero_manager);
        if (!manager)
            Fail("HeroManager is not active");
        ManagedRoot root(*api, manager);
        auto *data = Background();
        ManagedRoot data_root(*api, data);
        next.rows.reserve(catalog_rows.size());
        for (const auto& row : catalog_rows) {
            auto *hero_data = Call(b.hero_by_config, manager, {&row.hero});
            if (!hero_data)
                continue;
            const auto guid = Read<std::uint64_t>(hero_data, b.hero_guid);
            if (!guid)
                continue;
            auto& named = named_rows[row.hero];
            if (!named.catalog || named.guid != guid) {
                auto catalog = std::make_shared<HeroRow>(row);
                catalog->label = api->String(Call(b.hero_name, manager, {&guid, &row.hero}));
                if (catalog->label.empty())
                    catalog->label = std::to_string(row.hero);
                named = {guid, std::move(catalog)};
            }
            const auto selected = selections.find(row.hero);
            const auto item = selected == selections.end() ? UInt(Call(b.methods[3], data, {&guid}))
                                                          : selected->second.item;
            next.rows.push_back({named.catalog, item});
        }
    }
    std::lock_guard lock(ui_mutex);
    if (ui_snapshot && ui_snapshot->active == next.active && ui_snapshot->error == next.error &&
        ui_snapshot->rows.size() == next.rows.size() &&
        std::equal(next.rows.begin(), next.rows.end(), ui_snapshot->rows.begin(),
                   [](const auto& a, const auto& c) {
                       return a.catalog == c.catalog && a.selected == c.selected;
                   })) return;
    // The render thread retains immutable native rows. Stable directory options
    // and localized names are shared rather than copied every tick or frame.
    ui_snapshot = std::make_shared<const UiSnapshot>(std::move(next));
}
using LegacyDorm=std::unordered_map<int,std::int32_t>;
LegacyDorm NativeDorm(const nlohmann::json& value){
    if(!value.is_object()||value.size()>65536)Fail("Invalid legacy dorm records");
    LegacyDorm result;
    for(const auto& [key,item]:value.items()){
        int hero{};const auto parsed=std::from_chars(key.data(),key.data()+key.size(),hero);
        if(parsed.ec!=std::errc{}||parsed.ptr!=key.data()+key.size()||hero<=0||(!item.is_number_integer()&&!item.is_number_unsigned()))Fail("Invalid legacy dorm identifier");
        if(item.is_number_unsigned()&&item.get<std::uint64_t>()>INT32_MAX)Fail("Legacy dorm item exceeds Int32");
        const auto number=item.get<std::int64_t>();if(number<INT32_MIN||number>INT32_MAX)Fail("Legacy dorm item exceeds Int32");
        if(number&&!result.emplace(hero,static_cast<std::int32_t>(number)).second)Fail("Legacy dorm hero is duplicated");
    }
    return result;
}
nlohmann::json DormJson(const LegacyDorm& records){
    auto result=nlohmann::json::object();for(const auto& [hero,item]:records)if(item)result[std::to_string(hero)]=item;return result;
}
LegacyDorm NativeDormSelections(){
    auto result=legacy_known?legacy_records:LegacyDorm{};if(legacy_replace_pending)return result;
    for(const auto& [hero,s]:selections){
        if(!s.item){result.erase(hero);continue;}
        if(s.item==UINT32_MAX){if(!result.contains(hero)||result[hero]>=0)result[hero]=-1;}
        else{if(s.item>INT32_MAX)Fail("Dorm item cannot be represented in the original signed record");result[hero]=static_cast<std::int32_t>(s.item);}
    }
    return result;
}
void ApplyPendingClear(){
    if(!clear_pending)return;
    RestoreData();
    if(original_scene>0&&redirected_scene>0&&CurrentWorld()==redirected_scene)SwitchScene(original_scene,ResolveBirth(original_scene));
    else if(const int hero=CurrentHero();hero>0)RefreshRole(hero);
    original_scene=redirected_scene=entering_hero=0;suppress_scene_ack_until=0;
    if(enabled.load())ApplyData(Background());
    refresh_saved_selection=false;next_ui_refresh=0;clear_pending=false;
}
void ResolveLegacyAt(ULONGLONG now){
    if(!bound||now<next_legacy_retry)return;next_legacy_retry=now+1000;
    ApplyPendingClear();
    if(!legacy_replace_pending&&legacy_pending.empty())return;
    if(legacy_replace_pending&&legacy_records.empty()){std::string error;if(!ClearSelections(error))Fail(error);return;}
    if(legacy_replace_pending){RestoreData();selections.clear();legacy_replace_pending=false;}
    if(catalog_rows.empty())LoadScenes();
    bool changed{};
    for(auto it=legacy_pending.begin();it!=legacy_pending.end();){
        try{
            const auto guid=OwnedGuid(it->first);if(!guid){++it;continue;}
            // Every signed remove intent uses the existing Remove-only sentinel;
            // its original signed value remains in legacy_records for export.
            const auto item=it->second>0?static_cast<std::uint32_t>(it->second):UINT32_MAX;
            ValidateSelection(it->first,item);selections[it->first]={guid,item};it=legacy_pending.erase(it);changed=true;
        }catch(const std::exception&){++it;}
    }
    if(changed&&enabled.load()){ApplyData(Background());refresh_saved_selection=true;next_ui_refresh=0;}
}
using SpawnerFn = int (*)(void *, std::uint32_t, const void *);
using SyncFn = void (*)(Obj *, Obj *, const void *);
using HasFn = bool (*)(Obj *, std::uint32_t, const void *);
using ItemFn = std::uint32_t (*)(Obj *, std::uint64_t, const void *);
using MapSyncFn = void (*)(Obj *, int, Obj *, const void *);
int SpawnerHookImpl(void *self, std::uint32_t item, const void *method) noexcept {
    Lease lease;
    try {
        if (Active(method, 0) && self) {
            const int hero = Int(CallRaw(b.hero_id, self));
            if (const auto f = selections.find(hero); f != selections.end()) {
                if (f->second.item == UINT32_MAX) {
                    const int ordinary = Int(CallRaw(b.default_spawner, self));
                    if (ordinary > 0)
                        return ordinary;
                } else
                    item = f->second.item;
            }
        }
    } catch (...) {
        RecordFailure("Dorm spawner selection failed");
    }
    try {
        return reinterpret_cast<SpawnerFn>(originals[0])(self, item, method);
    } catch (...) {
        return 0;
    }
}
int SpawnerHook(void *self, std::uint32_t item, const void *method) noexcept {
    int result{};
    try { if (api && api->RunHook(hooks[0], [&] { result = SpawnerHookImpl(self, item, method); }, [&] { try { result = reinterpret_cast<SpawnerFn>(originals[0]) ? (reinterpret_cast<SpawnerFn>(originals[0]))(self, item, method) : 0; } catch (...) { result = 0; } })) return result; } catch (...) {}
    try { return reinterpret_cast<SpawnerFn>(originals[0]) ? (reinterpret_cast<SpawnerFn>(originals[0]))(self, item, method) : 0; } catch (...) { return 0; }
}

void HomeSyncHookImpl(Obj *self, Obj *data, const void *method) noexcept {
    Lease lease;
    try {
        if (Active(method, 1))
            RestoreData();
    } catch (...) {
        RecordFailure("Dorm data restoration failed");
    }
    try {
        reinterpret_cast<SyncFn>(originals[1])(self, data, method);
    } catch (...) {
        return;
    }
    try {
        if (Active(method, 1))
            ApplyData(self);
    } catch (...) {
        RecordFailure("Dorm ownership refresh failed");
    }
}
void HomeSyncHook(Obj *self, Obj *data, const void *method) noexcept {
    try { if (api && api->RunHook(hooks[1], [&] { HomeSyncHookImpl(self, data, method); }, [&] { try { if (reinterpret_cast<SyncFn>(originals[1])) (reinterpret_cast<SyncFn>(originals[1]))(self, data, method); } catch (...) {} })) return; } catch (...) {}
    try { if (reinterpret_cast<SyncFn>(originals[1])) (reinterpret_cast<SyncFn>(originals[1]))(self, data, method); } catch (...) {}
}

bool HasItemHookImpl(Obj *self, std::uint32_t item, const void *method) noexcept {
    Lease lease;
    if (Active(method, 2) && item)
        return true;
    try {
        return reinterpret_cast<HasFn>(originals[2])(self, item, method);
    } catch (...) {
        return false;
    }
}
bool HasItemHook(Obj *self, std::uint32_t item, const void *method) noexcept {
    bool result{};
    try { if (api && api->RunHook(hooks[2], [&] { result = HasItemHookImpl(self, item, method); }, [&] { try { result = reinterpret_cast<HasFn>(originals[2]) ? (reinterpret_cast<HasFn>(originals[2]))(self, item, method) : false; } catch (...) { result = false; } })) return result; } catch (...) {}
    try { return reinterpret_cast<HasFn>(originals[2]) ? (reinterpret_cast<HasFn>(originals[2]))(self, item, method) : false; } catch (...) { return false; }
}

std::uint32_t ItemHookImpl(Obj *self, std::uint64_t guid, const void *method) noexcept {
    Lease lease;
    try {
        if (Active(method, 3) && guid) {
            std::string e;
            const auto hero = world::ResolveHeroConfigId(guid, e);
            if (e.empty())
                if (const auto f = selections.find(static_cast<int>(hero)); f != selections.end())
                    // Original 0x1800464F0 exposes zero for the internal -1 outfit sentinel.
                    return f->second.item == UINT32_MAX ? 0 : f->second.item;
        }
    } catch (...) {
        RecordFailure("Dorm selected item resolution failed");
    }
    try {
        return reinterpret_cast<ItemFn>(originals[3])(self, guid, method);
    } catch (...) {
        return 0;
    }
}
std::uint32_t ItemHook(Obj *self, std::uint64_t guid, const void *method) noexcept {
    std::uint32_t result{};
    try { if (api && api->RunHook(hooks[3], [&] { result = ItemHookImpl(self, guid, method); }, [&] { try { result = reinterpret_cast<ItemFn>(originals[3]) ? (reinterpret_cast<ItemFn>(originals[3]))(self, guid, method) : 0; } catch (...) { result = 0; } })) return result; } catch (...) {}
    try { return reinterpret_cast<ItemFn>(originals[3]) ? (reinterpret_cast<ItemFn>(originals[3]))(self, guid, method) : 0; } catch (...) { return 0; }
}

void EnterSceneHookImpl(Obj *self, Obj *notify, const void *method) noexcept {
    Lease lease;
    bool use_spawn{};
    Spawn replacement;
    try {
        if (Active(method, 4) && notify) {
            const int incoming = static_cast<int>(UInt(Call(b.notify_get, notify)));
            const int preferred =
                entering_hero && GetTickCount64() <= entering_until ? entering_hero : CurrentHero();
            Scene location;
            if (LookupScene(incoming, preferred, location)) {
                const auto f = selections.find(location.hero);
                if (f != selections.end()) {
                    const int destination = SelectedScene(location.hero, f->second.item, location.night);
                    if (destination != incoming) {
                        replacement = ResolveBirth(destination);
                        const auto v = static_cast<std::uint32_t>(destination);
                        Call(b.notify_set, notify, {&v});
                        if (auto *map = Call(b.notify_info, notify))
                            Call(b.map_set, map, {&v});
                        original_scene = incoming;
                        redirected_scene = destination;
                        use_spawn = true;
                    }
                }
            } else {
                original_scene = redirected_scene = 0;
            }
            entering_hero = 0;
        }
    } catch (...) {
        RecordFailure("Dorm scene redirect failed");
    }
    // Always forward the original entry, even if preparing the spawn failed.
    if (use_spawn) {
        SpawnScope scope(replacement);
        try {
            ApplySpawn();
        } catch (...) {
            RecordFailure("Dorm spawn preparation failed");
        }
        try {
            reinterpret_cast<SyncFn>(originals[4])(self, notify, method);
        } catch (...) {
        }
    } else {
        try {
            reinterpret_cast<SyncFn>(originals[4])(self, notify, method);
        } catch (...) {
        }
    }
}
void EnterSceneHook(Obj *self, Obj *notify, const void *method) noexcept {
    try { if (api && api->RunHook(hooks[4], [&] { EnterSceneHookImpl(self, notify, method); }, [&] { try { if (reinterpret_cast<SyncFn>(originals[4])) (reinterpret_cast<SyncFn>(originals[4]))(self, notify, method); } catch (...) {} })) return; } catch (...) {}
    try { if (reinterpret_cast<SyncFn>(originals[4])) (reinterpret_cast<SyncFn>(originals[4]))(self, notify, method); } catch (...) {}
}

void MapSyncHookImpl(Obj *self, int code, Obj *notify, const void *method) noexcept {
    Lease lease;
    try {
        if (Active(method, 5) && notify && api->object_get_class(notify) == b.notify_class &&
            original_scene > 0 && redirected_scene > 0) {
            const auto cmd = UInt(Call(b.notify_cmd, notify));
            // Protocol exclusions are explicit in the recovered 0x180047080 handler.
            if (cmd != static_cast<unsigned>(api->Compatibility("dormExcludeCommand1")) && cmd != static_cast<unsigned>(api->Compatibility("dormExcludeCommand2")) && CurrentWorld() == redirected_scene)
                if (auto *map = Call(b.notify_info, notify))
                    if (static_cast<int>(UInt(Call(b.map_get, map))) == original_scene) {
                        const auto v = static_cast<std::uint32_t>(redirected_scene);
                        Call(b.map_set, map, {&v});
                    }
        }
    } catch (...) {
        RecordFailure("Dorm map synchronization failed");
    }
    try {
        reinterpret_cast<MapSyncFn>(originals[5])(self, code, notify, method);
    } catch (...) {
    }
}
void MapSyncHook(Obj *self, int code, Obj *notify, const void *method) noexcept {
    try { if (api && api->RunHook(hooks[5], [&] { MapSyncHookImpl(self, code, notify, method); }, [&] { try { if (reinterpret_cast<MapSyncFn>(originals[5])) (reinterpret_cast<MapSyncFn>(originals[5]))(self, code, notify, method); } catch (...) {} })) return; } catch (...) {}
    try { if (reinterpret_cast<MapSyncFn>(originals[5])) (reinterpret_cast<MapSyncFn>(originals[5]))(self, code, notify, method); } catch (...) {}
}

void PositionEnterHookImpl(Obj *self, Obj *notify, const void *method) noexcept {
    Lease lease;
    try {
        reinterpret_cast<SyncFn>(originals[6])(self, notify, method);
    } catch (...) {
        return;
    }
    try {
        if (PositionActive(method, 6))
            ApplySpawn();
        else if (Active(method, 6) && notify && original_scene > 0 && redirected_scene > 0 &&
                 CurrentWorld() == redirected_scene &&
                 static_cast<int>(UInt(Call(b.notify_get, notify))) == redirected_scene) {
            // The entry event invokes this subscriber again after EnterSceneInternal returns.
            SpawnScope scope(ResolveBirth(redirected_scene));
            ApplySpawn();
        }
    } catch (...) {
        RecordFailure("Dorm entry position adjustment failed");
    }
}
void PositionEnterHook(Obj *self, Obj *notify, const void *method) noexcept {
    try { if (api && api->RunHook(hooks[6], [&] { PositionEnterHookImpl(self, notify, method); }, [&] { try { if (reinterpret_cast<SyncFn>(originals[6])) (reinterpret_cast<SyncFn>(originals[6]))(self, notify, method); } catch (...) {} })) return; } catch (...) {}
    try { if (reinterpret_cast<SyncFn>(originals[6])) (reinterpret_cast<SyncFn>(originals[6]))(self, notify, method); } catch (...) {}
}

void PositionSyncHookImpl(Obj *self, Obj *notify, const void *method) noexcept {
    Lease lease;
    try {
        reinterpret_cast<SyncFn>(originals[7])(self, notify, method);
    } catch (...) {
        return;
    }
    try {
        if (PositionActive(method, 7))
            ApplySpawn();
    } catch (...) {
        RecordFailure("Dorm position synchronization failed");
    }
}
void PositionSyncHook(Obj *self, Obj *notify, const void *method) noexcept {
    try { if (api && api->RunHook(hooks[7], [&] { PositionSyncHookImpl(self, notify, method); }, [&] { try { if (reinterpret_cast<SyncFn>(originals[7])) (reinterpret_cast<SyncFn>(originals[7]))(self, notify, method); } catch (...) {} })) return; } catch (...) {}
    try { if (reinterpret_cast<SyncFn>(originals[7])) (reinterpret_cast<SyncFn>(originals[7]))(self, notify, method); } catch (...) {}
}

void ValidateVector(std::string_view name, std::initializer_list<std::string_view> fields, int size) {
    auto *k = Class("UnityEngine", name);
    std::uint32_t alignment{};
    if (!api->class_is_valuetype(k) || api->class_value_size(k, &alignment) != size)
        Fail("Unity vector ABI size is incompatible");
    std::size_t first{}, index{};
    for (auto name2 : fields) {
        const auto offset = api->field_get_offset(Field(k, name2, "System.Single"));
        if (!index)
            first = offset;
        if (offset != first + index * sizeof(float))
            Fail("Unity vector component order is incompatible");
        ++index;
    }
}
void Bind() {
    b = {};
    b.world = Class("Lens.Gameplay.Modules.Azur", "AzurWorld");
    b.manager = WorldField("HomeDormMgr");
    b.hero_manager = WorldField("heroMgr");
    b.hero_guid = Field(Class("Azur.Gameplay.PlayerModule", "HeroData"), "guid", "System.UInt64");
    b.hero_by_config = Required(Class("Azur.Gameplay.PlayerModule", "HeroManager"), "GetHeroByConfigId",
                                {"System.Int32"}, "Azur.Gameplay.PlayerModule.HeroData");
    b.hero_name = Required(Class("Azur.Gameplay.PlayerModule", "HeroManager"), "GetHeroNameWithDefault",
                           {"System.UInt64", "System.Int32"}, "System.String");
    b.proxy = WorldField("proxyCenter");
    b.service = WorldField("service");
    b.area = WorldField("areaManager");
    b.position = WorldField("positionMgr");
    b.player = WorldField("playerMgr");
    b.process = WorldField("DormProcessMgr");
    b.current_world =
        Required(Class("Azur.Gameplay.World.Proxy", "ProxyManager"), "get_curWorldId", {}, "System.Int32");
    auto *manager = Class("Gameplay.Modules.HomeDorm", "HomeDormManager");
    b.in_dorm = Required(manager, "get_IsInDorm", {}, "System.Boolean");
    b.current_hero = Required(manager, "OnGetCurRoleId", {}, "System.Int32");
    b.store = Required(manager, "GetHomeDormStore", {}, "Lens.Gameplay.UI.Home.HomeDormStore");
    b.clear_role = Required(manager, "OnClearDormRole", {"System.Boolean"}, "System.Void");
    b.create_role = Required(manager, "OnCreateDormRole", {"System.Int32"}, "System.Void");
    b.change_hero = Field(manager, "changeDormSceneHeroId", "System.Int32");
    b.initialized = Field(manager, "m_hasInitRoleFurnitureInteraction", "System.Boolean");
    b.interaction = Field(manager, "<CurInteractionFurnitureId>k__BackingField", "System.Int32");
    auto *bg = Class("Lens.Gameplay.UI.Home", "HomeDormHeroBackGroundData");
    b.background = Required(Class("Lens.Gameplay.UI.Home", "HomeDormStore"), "get_homeDormHeroBackGroundData",
                            {}, "Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData");
    b.old_items = Field(bg, "m_oldSceneItemIdSet", "@ref");
    b.items = Field(bg, "m_sceneItemIdSet", "@ref");
    b.selected = Field(bg, "m_heroGuid2DormSceneItemIdDic", "@ref");
    auto *config = Class("Azur.Gameplay.Table", "TDHomeDormScene");
    auto *table = Class("Azur.Gameplay.Table", "TDHomeDormSceneTable");
    auto *table_manager = Class("Azur.Gameplay.Core.Table", "TableMgr");
    b.table_manager = Field(table_manager, "p_instance", "Azur.Gameplay.Core.Table.TableMgr", true);
    b.table_cache = Field(table_manager, "m_TableCacheDict",
        "System.Collections.Generic.Dictionary<System.String,Azur.Gameplay.Core.Table.IDataStreamReader>", true);
    b.table_stream = Field(table_manager, "m_MMaptream", "Azur.Core.MMap.IMMapViewStream");
    b.table_ready = Required(table_manager, "TableLoadReady", {}, "System.Boolean", true);
    b.table_offset = Required(table_manager, "GetTableOffset", {"System.String", "System.String"},
                              "System.Int32", true);
    b.table_reader_class = Class("Azur.Gameplay.Core.Table", "DataStreamReaderXCMMap");
    b.table_reader_ctor = Required(b.table_reader_class, ".ctor",
        {"Azur.Core.MMap.IMMapViewStream", "System.Int32"}, "System.Void");
    b.table_instance =
        Required(table, "GetInstance", {"System.Boolean"}, "Azur.Gameplay.Table.TDHomeDormSceneTable", true);
    b.table_data = Required(table, "GetData", {"System.Int32", "System.Boolean"},
                            "Azur.Gameplay.Table.TDHomeDormScene", true);
    b.table_count = Required(table, "get_count", {}, "System.Int32");
    b.table_keys = Required(table, "GetKeysEnumerator", {}, "@value");
    b.scene_info = Required(config, "GetDormSceneIdInfoByItemId", {"System.UInt32"}, "@value");
    auto *info = api->class_from_type(api->method_get_return_type(b.scene_info));
    b.day = Field(info, "daySceneId", "System.Int32");
    b.night = Field(info, "nightSceneId", "System.Int32");
    b.hero_id = Required(config, "get_heroId", {}, "System.Int32");
    b.unlock_items = Required(config, "get_unlockItem", {}, "@ref");
    b.default_scene = Required(config, "get_sceneId", {}, "System.Int32");
    b.default_night = Required(config, "get_sceneIdNight", {}, "System.Int32");
    b.default_spawner = Required(config, "get_heroSpawnerId", {}, "System.Int32");
    b.scene_name = Required(config, "GetDormSceneNameByItemId", {"System.UInt32"}, "System.String");
    auto *service = Class("Azur.Gameplay.World.Service", "SceneService");
    auto *position = Class("Azur.Gameplay.PlayerModule", "PositionManager");
    b.methods = {
        Required(config, "GetHeroSpawnerIdByItemId", {"System.UInt32"}, "System.Int32"),
        Required(bg, "OnHomeSync", {"Protocal.Cs.SCHomeSync"}, "System.Void"),
        Required(bg, "GetIsHasSceneItem", {"System.UInt32"}, "System.Boolean"),
        Required(bg, "GetHeroDormSceneItemId", {"System.UInt64"}, "System.UInt32"),
        Required(service, "EnterSceneInternal", {"Protocal.Cs.WorldMapNotify"}, "System.Void"),
        Required(service, "OnSyncWorldMapData", {"System.Int32", "System.Object"}, "System.Void"),
        Required(position, "SyncMyPlayerMoveOnEnterScene", {"Protocal.Cs.WorldMapNotify"}, "System.Void"),
        Required(position, "SyncPlayerState", {"Protocal.Cs.WorldMapNotify"}, "System.Void")};
    b.cut_world = Required(
        Class("Azur.Gameplay.World.Proxy", "ProxyManager"), "CutWorld",
        {"System.Int32", "Azur.Gameplay.World.Proxy.ETranslateLoadingType", "System.Boolean"}, "System.Void");
    b.area_switch = Required(Class("Lens.Gameplay.Modules.Azur", "AreaManager"), "RspSwicthScene",
                             {"System.Int32"}, "System.Void");
    b.change_table = Required(Class("Azur.Gameplay.Table", "TDWorldmapTable"), "ChangeLoadedWorldMapTable",
                              {"System.Int32", "System.Boolean"}, "System.Void", true);
    b.clear_multiple = Required(service, "ClearMultipleData", {}, "System.Void");
    b.time_enter =
        Required(Class("Lens.Gameplay.Modules.Azur", "GameTime"), "OnEnterScene", {}, "System.Void", true);
    b.process_stop =
        Required(Class("Lens.Gameplay.DormProcess", "DormProcessManager"), "Stop", {}, "System.Boolean");
    ValidateVector("Vector3", {"x", "y", "z"}, sizeof(Vec3));
    ValidateVector("Quaternion", {"x", "y", "z", "w"}, sizeof(Quat));
    b.birth = Required(
        Class("Azur.Gameplay.PlayerModule", "MyPlayerPositionComponent"), "TryResolveTableBirthByWorldId",
        {"System.Int32", "UnityEngine.Vector3&", "UnityEngine.Quaternion&"}, "System.Boolean", true);
    b.position_set = Required(
        position, "Set",
        {"Azur.Gameplay.PlayerModule.EPosLedgerSource", "UnityEngine.Vector3", "UnityEngine.Quaternion"},
        "System.Void");
    auto *sources = Class("Azur.Gameplay.PlayerModule", "EPosLedgerSource");
    constexpr std::array<std::string_view, 3> names{"ServerSceneBirth", "ServerSync", "ClientPostTransfer"};
    for (std::size_t i = 0; i < names.size(); ++i)
        api->field_static_get_value(Field(sources, names[i], "@enum32", true), &b.sources[i]);
    b.player_data = Required(Class("Azur.Gameplay.PlayerModule", "PlayerManager"), "get_myPlayerData", {},
                             "Azur.Gameplay.PlayerModule.MyPlayerData");
    b.map_data = Field(Class("Azur.Gameplay.PlayerModule", "MyPlayerData"), "mapData",
                       "Azur.Gameplay.PlayerModule.PlayerMapInfo");
    b.populate = Required(Class("Azur.Gameplay.PlayerModule", "PlayerMapInfo"), "PopulatePos",
                          {"UnityEngine.Vector3", "System.Single"}, "System.Void");
    b.notify_class = Class("Protocal.Cs", "WorldMapNotify");
    b.notify_get = Required(b.notify_class, "get_mapId", {}, "System.UInt32");
    b.notify_set = Required(b.notify_class, "set_mapId", {"System.UInt32"}, "System.Void");
    b.notify_cmd = Required(b.notify_class, "get_cmd", {}, "System.UInt32");
    b.notify_info = Required(b.notify_class, "get_mapInfo", {}, "Protocal.Cs.WorldMap");
    auto *map = Class("Protocal.Cs", "WorldMap");
    b.map_get = Required(map, "get_mapId", {}, "System.UInt32");
    b.map_set = Required(map, "set_mapId", {"System.UInt32"}, "System.Void");
    b.change_class = Class("Protocal.Cs", "CSChangeHeroBackGround");
    b.enter_class = Class("Protocal.Cs", "CSHomeDormEnter");
    b.packet_hero = Required(b.change_class, "get_heroId", {}, "System.UInt64");
    b.packet_item = Required(b.change_class, "get_itemid", {}, "System.UInt32");
    b.enter_hero = Required(b.enter_class, "get_heroId", {}, "System.UInt64");
    auto *packet = Class("", "NetMsgData");
    b.packet_id = Required(packet, "get_msgId", {}, "System.UInt16");
    b.packet_callback = Required(packet, "get_callback", {}, "Azur.Gameplay.Core.Net.OnNetMsgCallback");
    b.delegate_target = Required(Class("System", "Delegate"), "get_Target", {}, "System.Object");

}
// Original 0x180045B70 suppresses a redundant scene-load completion exactly once
// after a local cut-world. The protocol identifier is read as UInt16 metadata.
void PrepareRoleCallback(Obj *packet) {
    auto *manager = Manager();
    ManagedRoot mr(*api, manager);
    auto *callback = Call(b.packet_callback, packet);
    if (callback) {
        ManagedRoot cr(*api, callback);
        auto *target = Call(b.delegate_target, callback);
        if (target) {
            ManagedRoot tr(*api, target);
            auto *klass = api->object_get_class(target);
            auto *owner =
                api->FindField(klass, "<>4__this", "Gameplay.Modules.HomeDorm.HomeDormManager", false);
            auto *inside = api->FindField(klass, "isInDorm", "System.Boolean", false);
            if (owner && inside && Read<Obj *>(target, owner) == manager &&
                Method(klass, "<RequestChangeHeroDormScene>b__0", {"System.Int32", "System.Object"},
                       "System.Void")) {
                bool value = false;
                api->field_set_value(target, inside, &value);
                return;
            }
        }
    }
    int no_hero{};
    api->field_set_value(manager, b.change_hero, &no_hero);
}
bool local_active{};
bool RemoveHooks(std::string &error) {
    bool disabled = true;
    for (auto &h : hooks) {
        std::string e;
        if (!h.Disable(e)) {
            disabled = false;
            if (error.empty())
                error = e;
        }
    }
    if (!disabled)
        return false;
    if (callbacks.load(std::memory_order_acquire)) {
        error = "Dorm hooks are draining active callbacks";
        return false;
    }
    bool removed = true;
    for (std::size_t i = 0; i < hooks.size(); ++i) {
        std::string e;
        if (!hooks[i].Remove(e)) {
            removed = false;
            if (error.empty())
                error = e;
        } else
            originals[i] = nullptr;
    }
    return removed;
}
void InstallHooks() {
    const std::array<void *, 8> detours{
        reinterpret_cast<void *>(&SpawnerHook),       reinterpret_cast<void *>(&HomeSyncHook),
        reinterpret_cast<void *>(&HasItemHook),       reinterpret_cast<void *>(&ItemHook),
        reinterpret_cast<void *>(&EnterSceneHook),    reinterpret_cast<void *>(&MapSyncHook),
        reinterpret_cast<void *>(&PositionEnterHook), reinterpret_cast<void *>(&PositionSyncHook)};
    for (std::size_t i = 0; i < hooks.size(); ++i) {
        std::string e;
        if (!hooks[i].Install(*api, b.methods[i], detours[i], &originals[i], e)) {
            std::string cleanup;
            RemoveHooks(cleanup);
            Fail("Could not install dorm hook: " + e);
        }
    }
}
} // namespace
bool Initialize(Il2cpp &runtime, std::string &error) {
    error.clear();
    if (!runtime.IsGameThread()) {
        error = "Dorm initialization requires the Game thread";
        return false;
    }
    if (api && api != &runtime) {
        error = "Stop dorm before replacing its IL2CPP runtime";
        return false;
    }
    if (bound && api == &runtime)
        return true;
    api = &runtime;
    try {
        Bind();
        bound = true;
        if(!selections.empty()&&!legacy_replace_pending){legacy_records=NativeDormSelections();legacy_known=true;legacy_pending=legacy_records;legacy_replace_pending=true;next_legacy_retry=0;}
        failure.clear();
        return true;
    } catch (const std::exception &e) {
        failure = e.what();
    } catch (...) {
        failure = "Dorm metadata initialization failed";
    }
    bound = false;
    error = failure;
    return false;
}
bool Owns(std::string_view key) {
    return key == "unlockDormSkins";
}
StatusSnapshot ReadSnapshot() {
    StatusSnapshot result;
    if(!api){result.error="Dorm is not initialized";return result;}
    if(!api->IsGameThread()){result.error="Dorm snapshots require the Game thread";return result;}
    result.available=Available("unlockDormSkins");result.active=enabled.load(std::memory_order_acquire);
    result.selection_count=static_cast<unsigned>(selections.size());result.error=Reason("unlockDormSkins");
    result.counts_known=bound&&!catalog_rows.empty();
    if(result.counts_known){result.hero_count=static_cast<unsigned>(catalog_rows.size());result.background_count=static_cast<unsigned>(all_items.size());}
    return result;
}
bool Available(std::string_view key) {
    if(!Owns(key)||!bound)return false;
    for(const auto& hook:hooks)if(hook.Installed()&&!hook.Healthy())return false;
    return true;
}
std::string Reason(std::string_view key) {
    if(Owns(key))for(const auto& hook:hooks)if(hook.Installed()&&!hook.Healthy()){auto error=hook.CoverageError();return error.empty()?"Dorm method dispatch changed":error;}
    return Owns(key) ? failure : "Unknown dorm feature";
}
bool NeedsPacketHook() {
    return enabled.load(std::memory_order_acquire);
}
bool Set(std::string_view key, double value, std::string &error) {
    error.clear();
    if (!Owns(key)) {
        error = "Unknown dorm setting";
        ;return false;
    }
    if (!Game()) {
        error = "Dorm settings require the Game thread";
        ;return false;
    }
    if(value==0){const bool result=Deactivate(error);return result;}
    if (!bound) {
        error = failure.empty()?"Dorm metadata is not initialized":failure;
        ;return false;
    }
    if(!Available(key)){error=Reason(key);return false;}
    if(enabled.load()){;return true;}
    try {
        for (const auto &h : hooks)
            if (h.Installed())
                Fail("Previous dorm hooks must finish stopping before reactivation");
        LoadScenes();
        ResolveLegacyAt(GetTickCount64());
        for (const auto &[hero, choice] : selections)
            ValidateSelection(hero, choice.item);
        InstallHooks();
        local_active = true;
        enabled.store(true, std::memory_order_release);
        ApplyData(Background());
        refresh_saved_selection = true;
        next_ui_refresh = 0;
        failure.clear();
        ;return true;
    } catch (const std::exception &e) {
        error = e.what();
    } catch (...) {
        error = "Dorm activation failed";
    }
    const std::string activation = error;
    std::string cleanup;
    Deactivate(cleanup);
    failure = activation;
    error = activation;
    if (!cleanup.empty())
        error += "; " + cleanup;
    ;return false;
}
bool Action(std::string_view, std::string &error) {
    error = "Unknown dorm action";
    ;return false;
}
void Tick() {
    if (!Game())
        return;
    try{ResolveLegacyAt(GetTickCount64());}catch(const std::exception& e){failure=e.what();}
    if(!enabled.load()||clear_pending)return;
    try {
        auto *bg = Background();
        if (!background_root || background_root->Get() != bg)
            ApplyData(bg);
        if (refresh_saved_selection) {
            refresh_saved_selection = false;
            if (const auto selected = selections.find(CurrentHero()); selected != selections.end())
                RefreshSelection(selected->first, selected->second.item);
        }
        std::unordered_map<int, std::uint32_t> requests;
        {
            std::lock_guard lock(ui_mutex);
            requests.swap(ui_intents);
        }
        for (const auto &[hero, item] : requests) {
            try {
                SelectLocal(hero, item);
            } catch (...) {
                RecordFailure("Dorm selection failed");
            }
        }
        const auto now = GetTickCount64();
        if (!requests.empty() || now >= next_ui_refresh) {
            PublishUi();
            next_ui_refresh = now + 1000;
        }
    } catch (...) {
        RecordFailure("Dorm data refresh failed");
        std::lock_guard lock(ui_mutex);
        if (!ui_snapshot || ui_snapshot->error != failure) {
            auto next = ui_snapshot ? std::make_shared<UiSnapshot>(*ui_snapshot) : std::make_shared<UiSnapshot>();
            next->error = failure;
            ui_snapshot = std::move(next);
        }
    }
}
std::vector<ChoiceRow> ReadOptions() {
    std::lock_guard lock(ui_mutex);
    std::vector<ChoiceRow> rows;
    if (!ui_snapshot || !ui_snapshot->active) return rows;
    for (const auto& view : ui_snapshot->rows) {
        ChoiceRow row{view.catalog->hero, view.catalog->label, view.selected};
        for (const auto& option : view.catalog->options) row.options.push_back({option.item, option.item && option.item != UINT32_MAX ? option.label : std::string{}});
        rows.push_back(std::move(row));
    }
    return rows;
}
void Select(int hero, std::uint32_t item) {
    std::lock_guard lock(ui_mutex);
    if (ui_snapshot && ui_snapshot->active) ui_intents[hero] = item;
}

bool HandlePacket(Obj *packet, Obj *proto, std::string &error) {
    error.clear();
    if (!enabled.load() || !Game() || !packet)
        return false;
    try {
        if (suppress_scene_ack_until &&
            Unbox<std::uint16_t>(Call(b.packet_id, packet), "System.UInt16") == api->Compatibility("dormSceneAck")) {
            const auto deadline = suppress_scene_ack_until;
            suppress_scene_ack_until = 0;
            if (GetTickCount64() <= deadline)
                return true;
        }
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    } catch (...) {
        error = "Dorm packet identifier could not be read";
        return false;
    }
    if (!proto)
        return false;
    auto *klass = api->object_get_class(proto);
    if (klass == b.enter_class) {
        try {
            const auto guid = Unbox<std::uint64_t>(Call(b.enter_hero, proto), "System.UInt64");
            const auto hero = world::ResolveHeroConfigId(guid, error);
            if (hero) {
                entering_hero = static_cast<int>(hero);
                entering_until = GetTickCount64() + 15000;
            }
        } catch (const std::exception &e) {
            error = e.what();
        } catch (...) {
            error = "Dorm entry context could not be read";
        }
        return false;
    }
    if (klass != b.change_class)
        return false;
    bool completed{};
    try {
        const auto guid = Unbox<std::uint64_t>(Call(b.packet_hero, proto), "System.UInt64");
        const auto item = UInt(Call(b.packet_item, proto));
        const auto hero = world::ResolveHeroConfigId(guid, error);
        if (!hero || !error.empty())
            Fail(error.empty() ? "Dorm hero could not be resolved" : error);
        ValidateSelection(static_cast<int>(hero), item);
        selections[static_cast<int>(hero)] = {guid, item};
        ApplyData(Background());
        bool switch_scene = false;
        if (CurrentHero() == static_cast<int>(hero)) {
            const int current = CurrentWorld();
            Scene location;
            if (LookupScene(current, static_cast<int>(hero), location))
                switch_scene = SelectedScene(static_cast<int>(hero), item, location.night) != current;
        }
        if (!switch_scene)
            PrepareRoleCallback(packet);
        // Mark invocation before calling: a throwing callback must never be invoked twice.
        completed = true;
        if (!world::CompletePacket(packet, nullptr, 0, error))
            Fail(error.empty() ? "Dorm local callback failed" : error);
        RefreshSelection(static_cast<int>(hero), item);
        next_ui_refresh = 0;
        failure.clear();
    } catch (const std::exception &e) {
        error = e.what();
    } catch (...) {
        error = "Dorm local background change failed";
    }
    if (!error.empty()) {
        failure = error;
        if (!completed) {
            std::string ignored;
            world::CompletePacket(packet, nullptr, -1, ignored);
        }
    }
    return true; // Never send a failed local appearance request to the server.
}
namespace {
bool Deactivate(std::string &error) {
    error.clear();
    if (!api)
        return true;
    if (!Game()) {
        error = "Dorm restoration requires the Game thread";
        return false;
    }
    enabled.store(false, std::memory_order_release);
    refresh_saved_selection = false;
    {
        std::lock_guard lock(ui_mutex);
        ui_snapshot = {};
        ui_intents.clear();
    }
    named_rows.clear();
    if (local_active) {
        restoring.store(true, std::memory_order_release);
        try {
            RestoreData();
            if (original_scene > 0 && redirected_scene > 0 && CurrentWorld() == redirected_scene)
                SwitchScene(original_scene, ResolveBirth(original_scene));
            else if (const int hero = CurrentHero(); hero && selections.contains(hero))
                RefreshRole(hero);
            original_scene = redirected_scene = entering_hero = 0;
            suppress_scene_ack_until = 0;
            all_items.clear();
            scenes.clear();
            local_active = false;
        } catch (const std::exception &e) {
            error = e.what();
        } catch (...) {
            error = "Dorm restoration failed";
        }
        restoring.store(false, std::memory_order_release);
        if (!error.empty()) {
            failure = error;
            return false;
        }
    }
    if (!RemoveHooks(error)) {
        failure = error;
        return false;
    }
    failure.clear();
    catalog_rows.clear();
    return true;
}
} // namespace
bool Stop(std::string &error) {
    if (!Deactivate(error))
        return false;
    bound = false;
    api = nullptr;
    b = {};
    clear_pending=false;next_legacy_retry=0;
    return true;
}
std::string SaveSelections() {
    nlohmann::json rows = nlohmann::json::object();
    for (const auto &[hero, s] : selections)
        rows[std::to_string(hero)] = {{"guid", std::to_string(s.guid)}, {"item", s.item}};
    nlohmann::json document={{"schemaVersion",1},{"selections",std::move(rows)}};
    if(legacy_known)document["legacyDorm"]=DormJson(NativeDormSelections());
    return document.dump();
}
bool LoadSelections(std::string_view input, std::string &error) {
    error.clear();
    if (enabled.load() || local_active) {
        error = "Dorm selections must be loaded before activation";
        return false;
    }
    try {
        const auto document = nlohmann::json::parse(input);
        if (!document.at("schemaVersion").is_number_integer() || document.at("schemaVersion") != 1 ||
            !document.at("selections").is_object())
            Fail("Dorm selections schema is invalid");
        std::unordered_map<int, Selection> loaded;
        for (const auto &[key, value] : document.at("selections").items()) {
            int hero{};
            const auto parsed = std::from_chars(key.data(), key.data() + key.size(), hero);
            if (parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size() || hero <= 0)
                Fail("Dorm selection hero identifier is invalid");
            const auto guid_text = value.at("guid").get<std::string>();
            std::uint64_t guid{};
            const auto parsed_guid =
                std::from_chars(guid_text.data(), guid_text.data() + guid_text.size(), guid);
            if (parsed_guid.ec != std::errc{} || parsed_guid.ptr != guid_text.data() + guid_text.size() ||
                !guid)
                Fail("Dorm selection GUID must be a positive decimal string");
            if (!value.at("item").is_number_unsigned() && !value.at("item").is_number_integer())
                Fail("Dorm item identifier must be an integer");
            const auto item = value.at("item").get<std::int64_t>();
            if (item < 0 || item > UINT32_MAX)
                Fail("Dorm item identifier is out of range");
            if (!loaded.emplace(hero, Selection{guid, static_cast<std::uint32_t>(item)}).second)
                Fail("Dorm hero selection is duplicated");
        }
        LegacyDorm native;if(document.contains("legacyDorm"))native=NativeDorm(document.at("legacyDorm"));
        selections = std::move(loaded);legacy_known=document.contains("legacyDorm");legacy_records=std::move(native);legacy_pending=legacy_records;legacy_replace_pending=legacy_known;next_legacy_retry=0;
        return true;
    } catch (const std::exception &e) {
        error = e.what();
    } catch (...) {
        error = "Dorm selections could not be parsed";
    }
    return false;
}
bool ValidateSkinRecords(std::string_view source,std::string& error){
    error.clear();try{NativeDorm(nlohmann::json::parse(source).at("dorm"));return true;}catch(const std::exception& e){error=e.what();return false;}
}
bool ImportSkinRecords(std::string_view source,std::string& error){
    error.clear();try{
        if(api&&!Game())Fail("Dorm record import requires the Game thread");
        auto records=NativeDorm(nlohmann::json::parse(source).at("dorm"));
        legacy_records=std::move(records);legacy_pending=legacy_records;legacy_known=true;legacy_replace_pending=true;next_legacy_retry=0;return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool ExportSkinRecords(std::string& document,std::string& error){
    error.clear();document.clear();try{
        if(api&&!Game())Fail("Dorm record export requires the Game thread");
        document=nlohmann::json{{"dorm",DormJson(NativeDormSelections())}}.dump();return true;
    }catch(const std::exception& e){error=e.what();return false;}
}
bool ClearSelections(std::string& error){
    error.clear();try{
        if(api&&!Game())Fail("Dorm record cleanup requires the Game thread");
        selections.clear();legacy_records.clear();legacy_pending.clear();legacy_known=true;legacy_replace_pending=false;next_legacy_retry=0;
        {std::lock_guard lock(ui_mutex);ui_intents.clear();}
        clear_pending=local_active||!dict_edits.empty()||!set_edits.empty();
        if(clear_pending){if(!bound||!Game())Fail("Dorm restoration is pending its Game context");ApplyPendingClear();}
        failure.clear();return true;
    }catch(const std::exception& e){failure=error=e.what();return false;}
}
} // namespace cabbird::plugins::appearance::world_dorm
