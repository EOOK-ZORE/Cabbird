// Dorm outfit: heroes wear the look their dorm shows them in (TDHomeDormScene.PajamasItemId2SpawnerIdDic
// for the hero's current dorm item) outside the dorm too. TDUnit.get_model is detoured so the world unit
// of a chosen hero loads the dorm unit's prefab; the unit id, and with it the world animation timeline,
// stays the game's own. Nothing is sent to the server, other players keep seeing the real outfit.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_method_hook.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using cabbird::plugins::native::Object;
using cabbird::sdk::Localizer;
using cabbird::sdk::Ok;
using Clock = std::chrono::steady_clock;
using UnitMap = std::map<std::int32_t, std::int32_t>;  // world unit -> dorm unit

constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kTable = "Azur.Gameplay.Table.";
constexpr auto kRefreshEvery = std::chrono::seconds(2);

struct Settings {
    bool enabled{};
    std::vector<int> heroes;  // hero config ids that wear their dorm look
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, heroes)

struct HeroRow {
    int hero{}, worldUnit{}, dormUnit{};
    std::string name;
};

// Model arrays a world unit row (by rowOffset) loads instead of its own. Strong handles keep the
// arrays alive until no detour can still be reading this snapshot.
// The last owner may be a detour on another game thread, outside any with_runtime callback, so the
// handles go back through the service's release_handles, which attaches the calling thread itself.
struct Swap {
    explicit Swap(const CabbirdIl2CppServiceV2* service) : service(service) {}
    Swap(const Swap&) = delete;
    Swap& operator=(const Swap&) = delete;
    ~Swap() {
        if (!handles.empty()) static_cast<void>(service->release_handles(service->user, handles.data(), handles.size()));
    }
    void Add(std::int32_t row, Object* model, CabbirdIl2CppGCHandleV1 handle) {
        handles.push_back(handle);
        models[row] = model;
    }
    const CabbirdIl2CppServiceV2* service;
    std::vector<CabbirdIl2CppGCHandleV1> handles;
    std::unordered_map<std::int32_t, Object*> models;
};

// TDUnit.get_model detour. TDUnit is a struct, so the receiver is the unboxed row; the snapshot is
// replaced whole, so the detour only loads one pointer.
class ModelHook final {
    using Original = Object*(CABBIRD_CALL*)(void*, const CabbirdMethodInfoV1*);

public:
    void Bind(const CabbirdUnityMethodHookServiceV1* service) noexcept { service_ = service; }
    void Install(native::Runtime& r, Object* row) {
        if (info_.handle.id) {
            native::Require(cabbird::sdk::Succeeded(service_->refresh(service_->user, info_.handle)), "Outfit hook changed");
            return;
        }
        using cabbird::sdk::StringView;
        const std::string type = std::string(kTable) + "TDUnit";
        method_ = r.Method(type, "get_model", "System.String[]", {}, false);
        // rowOffset as seen from the unboxed receiver the detour gets.
        const auto boxed = r.Api().il2cpp_field_get_offset(r.Field(type, "rowOffset", "System.Int32"));
        const auto header = static_cast<std::size_t>(static_cast<const char*>(r.Api().v1.il2cpp_object_unbox(row)) -
            reinterpret_cast<const char*>(row));
        native::Require(boxed >= header, "TDUnit.rowOffset layout is unexpected");
        rowOffset_ = boxed - header;
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE, StringView("GameAssembly.dll"),
            StringView("Azur.Gameplay.Table.TDUnit"), StringView("get_model"), StringView("System.String[]"), nullptr, 0};
        request.detour = reinterpret_cast<void*>(Detour);
        request.passthrough = &passthrough_;
        request.label = StringView("cabbird.dorm-outfit.model");
        active_.store(this, std::memory_order_release);
        if (!cabbird::sdk::Succeeded(service_->create(service_->user, &request, &info_))) {
            if (!info_.handle.id) active_.store(nullptr, std::memory_order_release);
            throw std::runtime_error("Unit model hook is unavailable");
        }
    }
    bool Release() noexcept {
        swap_.store(nullptr);
        if (!info_.handle.id) return true;
        const auto status = service_->release(service_->user, info_.handle);
        if (!cabbird::sdk::Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
        info_ = {sizeof(info_)};
        active_.store(nullptr, std::memory_order_release);
        return true;
    }
    void Publish(std::shared_ptr<const Swap> swap) { swap_.store(std::move(swap)); }

private:
    static Object* CABBIRD_CALL Detour(void* self, const CabbirdMethodInfoV1* method) noexcept {
        const auto original = reinterpret_cast<Original>(passthrough_);
        try {
            auto* owner = active_.load(std::memory_order_acquire);
            if (!owner) return original ? original(self, method) : nullptr;
            CabbirdGenerationHandleV1 lease{};
            if (!cabbird::sdk::Succeeded(owner->service_->begin_callback(owner->service_->user, owner->info_.handle, &lease)))
                return original ? original(self, method) : nullptr;
            struct End {
                const CabbirdUnityMethodHookServiceV1* service; CabbirdGenerationHandleV1 lease;
                ~End() { try { static_cast<void>(service->end_callback(service->user, lease)); } catch (...) {} }
            } end{owner->service_, lease};
            if (self && !((owner->info_.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) && method != owner->method_)) {
                if (const auto swap = owner->swap_.load()) {
                    std::int32_t row{};
                    std::memcpy(&row, static_cast<const char*>(self) + owner->rowOffset_, sizeof(row));
                    if (const auto found = swap->models.find(row); found != swap->models.end()) return found->second;
                }
            }
            return original ? original(self, method) : nullptr;
        } catch (...) {
            return nullptr;
        }
    }
    inline static std::atomic<ModelHook*> active_{};
    inline static std::uintptr_t passthrough_{};
    const CabbirdUnityMethodHookServiceV1* service_{};
    CabbirdUnityMethodHookInfoV1 info_{sizeof(info_)};
    const CabbirdMethodInfoV1* method_{};
    std::size_t rowOffset_{};
    std::atomic<std::shared_ptr<const Swap>> swap_;
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    // Hero config id -> default dorm pajama unit, from the shipped table snapshot; the live
    // TDHomeDormScene table is only parsed while the home is loaded.
    std::unordered_map<int, int> shipped;
    native::Cache metadata;
    ModelHook hook;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::atomic_bool running{}, dirty{true};
    std::mutex mutex;
    Settings settings;            // guarded by mutex
    std::vector<HeroRow> rows;    // guarded by mutex
    std::string error;            // guarded by mutex
    UnitMap applied;              // game thread
    bool reload{};                // game thread: the formation still has to reload
    Clock::time_point next;       // game thread
};

Object* Call(native::Runtime& r, Object* object, const char* method, const char* result,
             std::initializer_list<std::string_view> parameters = {}, std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
Object* Row(native::Runtime& r, const std::string& table, std::int32_t id) {
    if (id <= 0) return nullptr;
    bool errors{};
    auto* row = r.Invoke(r.Method(kTable + table + "Table", "GetData", kTable + table, {"System.Int32", "System.Boolean"}, true),
        nullptr, {&id, &errors});
    return row && r.Read<std::int32_t>(row, "rowOffset", "System.Int32") > 0 ? row : nullptr;
}
int Int(native::Runtime& r, Object* object, const char* getter) {
    return object ? r.Value<std::int32_t>(Call(r, object, getter, "System.Int32")) : 0;
}

// The hero's dorm look: the pajama of the exclusive dorm item the hero uses, else the default pajama.
// Outside the home the dorm scene table has no rows; the shipped snapshot covers the default pajama.
// background may be null when the dorm manager is not set up yet: the default pajama is used then.
int DormUnit(native::Runtime& r, const std::unordered_map<int, int>& shipped, Object* background,
             std::uint64_t guid, int hero) {
    int unit{};
    if (auto* scene = Row(r, "TDHomeDormScene", hero)) {
        auto* spawners = Call(r, scene, "get_PajamasItemId2SpawnerIdDic",
            "System.Collections.ObjectModel.ReadOnlyDictionary<System.Int32,System.Int32>");
        std::map<int, int> byItem;
        for (auto* key : r.Keys(spawners, 64)) {
            auto item = r.Value<std::int32_t>(key);
            byItem[item] = r.Value<std::int32_t>(Call(r, spawners, "get_Item", "System.Int32", {"System.Int32"}, {&item}));
        }
        auto id = guid;
        const auto item = background ? static_cast<int>(r.Value<std::uint32_t>(
            Call(r, background, "GetHeroDormSceneItemId", "System.UInt32", {"System.UInt64"}, {&id}))) : 0;
        const auto found = item ? byItem.find(item) : byItem.end();
        const int spawner = found != byItem.end() ? found->second : Int(r, scene, "get_heroDefaultPajamaSpawnerId");
        unit = Int(r, Row(r, "TDWorldSpawner", spawner), "get_resourceId");
    }
    if (unit) return unit;
    const auto found = shipped.find(hero);
    return found != shipped.end() ? found->second : 0;
}

std::vector<HeroRow> ReadHeroes(native::Runtime& r, const std::unordered_map<int, int>& shipped) {
    auto* players = r.Invoke(r.Method(kWorld, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
    auto* mine = players ? Call(r, players, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData") : nullptr;
    native::Require(mine != nullptr, "Player data is not ready");
    auto* store = r.Read<Object*>(mine, "heroData", "Azur.Gameplay.PlayerModule.HeroStore");
    auto* dorm = r.Invoke(r.Method(kWorld, "get_HomeDormMgr", "Gameplay.Modules.HomeDorm.HomeDormManager", {}, true));
    auto* dormStore = dorm ? Call(r, dorm, "GetHomeDormStore", "Lens.Gameplay.UI.Home.HomeDormStore") : nullptr;
    auto* background = dormStore ? Call(r, dormStore, "get_homeDormHeroBackGroundData",
        "Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData") : nullptr;
    auto* heroes = r.Invoke(r.Method(kWorld, "get_heroMgr", "Azur.Gameplay.PlayerModule.HeroManager", {}, true));
    auto* all = Call(r, store, "GetAllHero",
        "System.Collections.Generic.Dictionary<System.UInt64,Azur.Gameplay.PlayerModule.HeroData>");
    std::vector<HeroRow> rows;
    std::set<int> seen;
    for (auto* hero : r.Items(Call(r, all, "get_Values", "@ref"), 256)) {
        HeroRow row;
        row.hero = r.Read<std::int32_t>(hero, "configId", "System.Int32");
        if (!seen.insert(row.hero).second) continue;
        auto guid = r.Read<std::uint64_t>(hero, "guid", "System.UInt64");
        row.dormUnit = DormUnit(r, shipped, background, guid, row.hero);
        if (!row.dormUnit) continue;
        auto clothing = r.Read<std::int32_t>(hero, "clothingId", "System.Int32");
        auto* data = r.Invoke(r.Method(std::string(kTable) + "TDHeroClothingTable", "GetHeroClothingData",
            std::string(kTable) + "TDHeroClothing", {"System.Int32"}, true), nullptr, {&clothing});
        row.worldUnit = Int(r, data, "get_unitId");
        if (!row.worldUnit || row.worldUnit == row.dormUnit) continue;
        auto config = row.hero;
        auto* name = Call(r, heroes, "GetHeroNameWithDefault", "System.String", {"System.UInt64", "System.Int32"}, {&guid, &config});
        row.name = name ? r.View().ReadString(name).value_or(std::string{}) : std::string{};
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(), [](const HeroRow& a, const HeroRow& b) { return a.hero < b.hero; });
    return rows;
}

// Rebuilds the formation's hero entities the way an outfit change does; waits while riding or while a
// formation entity is still being created, as the game itself refuses to rebuild then.
bool ReloadFormation(native::Runtime& r) {
    auto* players = r.Invoke(r.Method(kWorld, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
    auto* mine = Call(r, players, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData");
    if (r.Value<bool>(Call(r, mine, "get_isMountMainControl", "System.Boolean"))) return false;
    constexpr auto status = "Azur.Gameplay.PlayerModule.EntityCreateStatus";
    for (auto* formation : r.Items(r.Read<Object*>(mine, "formationHeroes",
             "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.FormationHero>"), 16))
        if (r.Read<std::int32_t>(formation, "heroEntityCreateStatus", status) ||
            r.Read<std::int32_t>(formation, "petEntityCreateStatus", status)) return false;
    bool force = true;
    Call(r, Call(r, players, "get_myPlayerUnitAdapter", "Azur.Gameplay.PlayerModule.PlayerUnitAdapter"),
        "RefreshFormation", "System.Void", {"System.Action", "System.Boolean"}, {nullptr, &force});
    return true;
}

std::shared_ptr<const Swap> BuildSwap(native::Runtime& r, const CabbirdIl2CppServiceV2* service, ModelHook& hook,
                                      const UnitMap& wanted) {
    if (wanted.empty()) return nullptr;
    auto swap = std::make_shared<Swap>(service);
    for (const auto& [world, dorm] : wanted) {
        auto* worldRow = Row(r, "TDUnit", world);
        auto* dormRow = Row(r, "TDUnit", dorm);
        if (!worldRow || !dormRow) continue;
        hook.Install(r, worldRow);
        auto* model = Call(r, dormRow, "get_model", "System.String[]");
        if (!model) continue;
        const auto handle = r.Api().v1.il2cpp_gchandle_new(model, false);
        native::Require(handle != nullptr, "GC handle for the dorm model is unavailable");
        swap->Add(r.Read<std::int32_t>(worldRow, "rowOffset", "System.Int32"), model, handle);
    }
    return swap;
}

void Log(Context& c, std::uint32_t level, const std::string& line) {
    c.core->log(c.core->user, level, cabbird::sdk::StringView(line));
}
void Fail(Context& c, std::string message) {
    {
        std::scoped_lock lock(c.mutex);
        if (message == c.error) return;
        c.error = message;
    }
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, message);
}

CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        native::Require(api != nullptr, "The IL2CPP invocation API is unavailable");
        native::Runtime r(*api, &c.metadata);
        Settings settings;
        { std::scoped_lock lock(c.mutex); settings = c.settings; }
        UnitMap wanted;
        if (settings.enabled) {
            auto rows = ReadHeroes(r, c.shipped);
            for (const auto& row : rows)
                if (std::find(settings.heroes.begin(), settings.heroes.end(), row.hero) != settings.heroes.end())
                    wanted[row.worldUnit] = row.dormUnit;
            const auto count = rows.size();
            bool changed{};
            {
                std::scoped_lock lock(c.mutex);
                changed = count != c.rows.size();
                c.rows = std::move(rows);
                c.error.clear();
            }
            if (changed) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "Dorm outfit: " + std::to_string(count) + " heroes have a dorm look");
        }
        if (wanted != c.applied) {
            c.hook.Publish(BuildSwap(r, c.il2cpp, c.hook, wanted));
            c.applied = std::move(wanted);
            c.reload = true;
        }
        if (c.reload && ReloadFormation(r)) c.reload = false;
        return Ok();
    } catch (const std::exception& e) {
        Fail(c, e.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        Fail(c, "Dorm outfit update failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        const auto now = Clock::now();
        if (!c.dirty.exchange(false) && now < c.next) return;
        c.next = now + kRefreshEvery;
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, Work, &c);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_UNAVAILABLE && status.code != CABBIRD_STATUS_V1_FAILED)
            Fail(c, "IL2CPP runtime is unavailable (" + std::to_string(status.code) + ")");
    } catch (...) {}
}

void Save(Context& c) {
    c.config.Queue(Json(c.settings));
    c.dirty.store(true);
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->text) return;
        const WindowFrame frame(c.windows, c.window);
        if (!frame) return;
        using cabbird::sdk::StringView;
        Settings settings;
        std::vector<HeroRow> rows;
        std::string error;
        {
            std::scoped_lock lock(c.mutex);
            settings = c.settings;
            rows = c.rows;
            error = c.error;
        }
        bool changed{};
        int enabled = settings.enabled;
        if (ui->checkbox(ui->user, StringView(c.text.Text("enabled", "Wear the dorm look outside the dorm")), &enabled)) {
            settings.enabled = enabled != 0;
            changed = true;
        }
        if (!error.empty()) {
            const std::string_view arguments[]{error};
            ui->text(ui->user, StringView(c.text.Format("error", "Error: {0}", arguments)));
        }
        if (settings.enabled) {
            auto& heroes = settings.heroes;
            for (const auto& row : rows) {
                const auto at = std::find(heroes.begin(), heroes.end(), row.hero);
                int on = at != heroes.end();
                if (ui->checkbox(ui->user, StringView(row.name + "##hero-" + std::to_string(row.hero)), &on)) {
                    if (on) heroes.push_back(row.hero);
                    else heroes.erase(at);
                    changed = true;
                }
            }
        }
        if (!changed) return;
        std::scoped_lock lock(c.mutex);
        c.settings = std::move(settings);
        Save(c);
    } catch (...) {}
}

// Best effort: puts the game's own outfit back on the field; a failure is logged and does not hold the stop.
CabbirdStatusV1 CABBIRD_CALL RestoreFormation(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        native::Require(api != nullptr, "The IL2CPP invocation API is unavailable");
        native::Runtime r(*api, &c.metadata);
        if (!ReloadFormation(r)) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "Dorm outfit: the formation reloads with the next outfit change");
    } catch (const std::exception& e) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("Dorm outfit: formation restore failed: ") + e.what());
    } catch (...) {}
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.hook.Publish(nullptr);
        const bool worn = !c.applied.empty();
        c.applied.clear();
        c.reload = false;
        if (!c.hook.Release()) return Status(CABBIRD_STATUS_V1_FAILED);
        if (worn) static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, RestoreFormation, &c));
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto invocation = cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = invocation && invocation.get()->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? invocation.get() : nullptr;
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        const auto* hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->plugin_directory || !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->il2cpp->release_handles || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup || !hooks || !hooks->create ||
            !hooks->refresh || !hooks->release || !hooks->begin_callback || !hooks->end_callback)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        c->hook.Bind(hooks);
        std::size_t size{};
        auto status = c->core->plugin_directory(c->core->user, nullptr, &size);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return status;
        std::string directory(size, '\0');
        status = c->core->plugin_directory(c->core->user, directory.data(), &size);
        if (!Succeeded(status)) return status;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        std::ifstream looks(std::filesystem::path(std::u8string_view(
            reinterpret_cast<const char8_t*>(directory.data()), directory.size())) / "assets" / "dorm-looks.json");
        if (!looks) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto shipped = Json::parse(looks);
        for (const auto& [hero, unit] : shipped.items()) c->shipped[std::stoi(hero)] = unit.get<int>();
        status = c->config.Bind(host, "dorm-outfit-settings", ObjectSchema({
            {"enabled", Json{{"type", "boolean"}}},
            {"heroes", Json{{"type", "array"}, {"maxItems", 256}, {"items", Json{{"type", "integer"}}}}}}));
        if (!Succeeded(status)) return status;
        try { if (const auto saved = c->config.Read()) c->settings = saved->get<Settings>(); } catch (...) {}
        status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Dorm Outfit");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = cabbird::sdk::StringView("dorm-outfit");
        spec.title = cabbird::sdk::StringView(title);
        spec.initial_width = 360; spec.initial_height = 420;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        const bool saved = c.config.Stop();
        if (!c.applied.empty() || !saved) return Status(CABBIRD_STATUS_V1_FAILED);
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.window = {};
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        cabbird::sdk::StringView("cabbird.dorm-outfit"), cabbird::sdk::StringView("Dorm Outfit"),
        cabbird::sdk::StringView("Sakuya"), cabbird::sdk::StringView("0.1.5"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
