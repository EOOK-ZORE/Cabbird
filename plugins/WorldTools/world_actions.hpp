#pragma once
#include "world_runtime.hpp"

namespace cabbird::plugins::world {
enum class Action { None, Heal, Fog, Weather, Outline, Shop, EntrustShop, Cook, Mail,
    Formation, PetBox, HomeCenter, HomeScience, QuickProduct };

inline void NextWeather(Runtime& r) {
    constexpr auto type = "UnityEngine.Rendering.Azur.RealWeather";
    auto* values = r.Invoke(r.Method(type, "GetWeatherList", "System.Collections.Generic.List<System.String>", {}, true));
    const auto names = r.Items(values);
    Require(!names.empty(), "no_weather");
    const auto current = r.View().ReadString(r.Invoke(r.Method(type, "GetCurWeatherName", "System.String", {}, true)));
    std::size_t next{};
    for (std::size_t i{}; i < names.size(); ++i) {
        const auto value = r.View().ReadString(names[i]);
        Require(value.has_value(), "Weather name is not a string");
        if (current && *value == *current) { next = (i + 1) % names.size(); break; }
    }
    float transition = 1.0f;
    r.Invoke(r.Method(type, "SetWeather", "System.Void", {"System.String", "System.Single"}, true), nullptr, {names[next], &transition});
    // The stock weather picker cache is optional in the original Kibo action.
    try {
        xlua::Values v(r);
        auto* manager = v.GetGlobal("L_WeatherManager");
        if (manager && v.IsFunction(v.Get(manager, "refreshWeatherList"))) v.CallMethod(manager, "refreshWeatherList");
    } catch (...) {}
}
inline void StarHeal(Runtime& r, xlua::Values& v) {
    auto* store = v.GetGlobal("L_StarHealingStore");
    Require(v.IsTable(store) && v.IsFunction(v.Get(store, "req_CSProtoWorldMapActiveBehavior")), "Star healing is unavailable");
    for (auto pair : {std::pair{"L_BattleStore", "getIsInBattle"}, std::pair{"L_BattleDataManager", "checkPlayerBattle"}}) {
        auto* owner = v.GetGlobal(pair.first);
        if (owner && v.IsFunction(v.Get(owner, pair.second)) && v.Boolean(First(v.CallMethod(owner, pair.second))))
            throw std::runtime_error("in_battle");
    }
    auto* charge = v.Path(store, {"data", "charge", "cur_value"});
    if (charge && v.Number(charge) <= 0) throw std::runtime_error("no_healing_charge");

    constexpr auto entity_manager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
    constexpr auto handle_type = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    constexpr auto alive_type = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
    std::size_t checked{};
    bool needs_healing{};
    auto* heroes = r.Invoke(r.Method(entity_manager, "GetAllHeroes", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true));
    for (auto* handle : r.Items(heroes)) {
        if (!handle || !r.Value<bool>(r.Invoke(r.Method(handle_type, "IsValid", "System.Boolean"), handle))) continue;
        auto* entity = r.Invoke(r.Method(handle_type, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity"), handle);
        if (!entity) continue;
        // HeroEntity hides Entity.data with a HeroData reference. Validate the
        // actual declaration and then its assignability to the common base.
        auto* data = r.Ref(entity, "data");
        if (!data) continue;
        Require(r.Is(data, r.Class("Lens.Gameplay.Modules.BigWorld.BaseData")), "Hero data is not compatible with BaseData");
        auto id = r.Value<std::int32_t>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.BaseData", "get_entityId", "System.Int32"), data));
        if (id > 0 && r.Value<bool>(r.Invoke(r.Method(entity_manager, "IsEntityDead", "System.Boolean", {"System.Int32"}, true), nullptr, {&id}))) {
            ++checked; needs_healing = true; continue;
        }
        const auto* property = r.TryMethod(r.Api().v1.il2cpp_object_get_class(data), "get_aliveProperty", "Lens.Gameplay.Modules.BigWorld.AliveProperty");
        if (!property) continue;
        auto* alive = r.Invoke(property, data);
        if (!alive) continue;
        const auto maximum = r.Value<float>(r.Invoke(r.Method(alive_type, "get_TotalHp", "System.Single"), alive));
        const auto hp = r.Value<float>(r.Invoke(r.Method(alive_type, "get_hp", "System.Single"), alive));
        if (maximum > 0) { ++checked; needs_healing |= hp < maximum - 0.5f; }
    }
    auto* manager = v.GetGlobal("L_StarHealingManager");
    if (manager && v.IsFunction(v.Get(manager, "checkHealingValid")) &&
        !v.Boolean(First(v.CallMethod(manager, "checkHealingValid")))) needs_healing = true;
    if (checked && !needs_healing) return;
    // The stock request supports an omitted callback (Kibo exploration.lua uses
    // this exact form). No native function pointer or plugin Lua closure escapes.
    v.CallMethod(store, "req_CSProtoWorldMapActiveBehavior");
}

struct CookRecord { Handle record{}, original{}; };
struct PortablePages;
inline std::atomic<PortablePages*> active_pages{};
inline bool __fastcall FormationCheck(Object*, Object*, Object*, const CabbirdMethodInfoV1*) noexcept;

struct PortablePages {
    std::vector<CookRecord> cooking;
    const CabbirdUnityMethodHookServiceV1* hooks{};
    native::Cache* cache{};
    CabbirdUnityMethodHookInfoV1 formation{sizeof(formation)};
    std::uintptr_t original_check{};
    const CabbirdMethodInfoV1* check_method{};
    bool formation_enabled{};

    void PrepareFormation(Runtime& r) {
        Require(hooks && hooks->create && hooks->begin_callback && hooks->end_callback && hooks->with_runtime,
            "Formation method hooks are unavailable");
        if (formation.handle.id) {
            Require(sdk::Succeeded(hooks->refresh(hooks->user, formation.handle)), "Formation hook dispatch coverage was lost");
            formation_enabled = true; return;
        }
        check_method = r.Method("Azur.Gameplay.UI.LuaMiddleware", "CheckUIOpen", "System.Boolean", {"System.String", "XLua.LuaTable"});
        const CabbirdStringViewV1 parameters[]{sdk::StringView("System.String"), sdk::StringView("XLua.LuaTable")};
        CabbirdUnityMethodHookRequestV1 request{};
        request.struct_size = sizeof(request);
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE, sdk::StringView("GameAssembly.dll"),
            sdk::StringView("Azur.Gameplay.UI.LuaMiddleware"), sdk::StringView("CheckUIOpen"), sdk::StringView("System.Boolean"), parameters, 2};
        request.detour = reinterpret_cast<void*>(&FormationCheck); request.passthrough = &original_check;
        request.label = sdk::StringView("world-tools-formation-check");
        active_pages.store(this);
        Require(sdk::Succeeded(hooks->create(hooks->user, &request, &formation)), "Formation check hook is unavailable");
        formation_enabled = true;
    }
    bool RefreshHook() {
        if (!formation.handle.id) return true;
        if (sdk::Succeeded(hooks->refresh(hooks->user, formation.handle))) return true;
        formation_enabled = false;
        return false;
    }
    void PrepareCooking(Runtime& r, xlua::Values& v) {
        auto* tpl = First(v.CallMethod(v.GetGlobal("L_GameTpl"), "getFoodCookTpl"));
        auto* data = v.Get(tpl, "data");
        Require(v.IsTable(data), "Cooking template data is unavailable");
        const auto keys = v.Keys(data);
        Require(!keys.empty(), "Cooking template data is empty");
        for (auto* id : keys) {
            auto* record = First(v.CallMethod(tpl, "getTplById", {id}));
            Require(v.IsTable(record), "Cooking template record is unavailable");
            if (std::any_of(cooking.begin(), cooking.end(), [&](auto& saved) { return Same(r, record, Target(r, saved.record)); })) continue;
            auto* requirement = First(v.CallMethod(tpl, "getProficiency", {record}));
            auto* raw = RawGet(v, record, "proficiency");
            Require(raw && requirement && v.Number(raw) == v.Number(requirement), "Cooking proficiency accessor has an unsupported shape");
            if (v.Number(requirement) <= 0) continue;
            CookRecord saved;
            Retain(r, saved.record, record); Retain(r, saved.original, raw);
            try { cooking.push_back(saved); }
            catch (...) { Retain(r, saved.record); Retain(r, saved.original); throw; }
            RawSet(v, record, "proficiency", v.Box<std::int32_t>(0));
            Require(v.Number(First(v.CallMethod(tpl, "getProficiency", {record}))) == 0,
                "Cooking proficiency accessor did not read the validated record field");
        }
    }
    void RestoreCooking(Runtime& r, xlua::Values& v) {
        std::exception_ptr failure;
        for (auto it = cooking.begin(); it != cooking.end();) {
            try {
                auto* record = Target(r, it->record);
                Require(record != nullptr, "Owned cooking record is unavailable");
                auto* current = RawGet(v, record, "proficiency");
                if (current && v.Number(current) == 0) RawSet(v, record, "proficiency", Target(r, it->original));
                Retain(r, it->record); Retain(r, it->original);
                it = cooking.erase(it);
            } catch (...) { if (!failure) failure = std::current_exception(); ++it; }
        }
        if (failure) std::rethrow_exception(failure);
    }
    bool ReleaseHook() noexcept {
        formation_enabled = false;
        if (!formation.handle.id) { if (active_pages.load() == this) active_pages.store(nullptr); return true; }
        try {
            const auto status = hooks->release(hooks->user, formation.handle);
            if (!sdk::Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
            formation = {sizeof(formation)};
            if (active_pages.load() == this) active_pages.store(nullptr);
            return true;
        } catch (...) { return false; }
    }
    void Open(Runtime& r, xlua::Values& v, Action action) {
        auto* options = v.NewTable();
        std::string_view name;
        switch (action) {
        case Action::Shop: name = "PageShopUI"; break;
        case Action::EntrustShop: {
            name = "pageShop";
            auto* value_type = v.Path(v.GetGlobal("L_Const"), {"GameTplType", "int"});
            Require(value_type != nullptr, "Entrust shop configuration is unavailable");
            auto* id = First(v.CallMethod(v.GetGlobal("L_GameConstTpl"), "getData", {v.String("DUNGEON_SHOPGROUPID"), value_type}));
            Require(id != nullptr, "Entrust shop identity is unavailable");
            v.Set(options, "shopId", id); v.Set(options, "isEntrustShop", v.Box(true)); break;
        }
        case Action::Cook: PrepareCooking(r, v); name = "pageCook"; break;
        case Action::Mail: name = "pageMail"; break;
        case Action::Formation:
            PrepareFormation(r); name = "pageFormationMain";
            v.Set(options, "ignoreProxyType", v.Box(true)); v.Set(options, "failure_jump", v.Box(true)); break;
        case Action::PetBox: name = "pagePetBox"; break;
        case Action::HomeCenter: name = "pageHomeCenterNew"; break;
        case Action::HomeScience: name = "pageHomeScienceEnter"; v.Set(options, "isTopLayer", v.Box(true)); break;
        case Action::QuickProduct: name = "pageProduct_Quick"; break;
        default: throw std::runtime_error("Unknown portable page");
        }
        auto* native_options = r.New("Azur.Gameplay.UI.LuaUIOptions");
        r.Invoke(r.Method("Azur.Gameplay.UI.LuaUIOptions", "SetTable", "Azur.Gameplay.UI.LuaUIOptions", {"XLua.LuaTable"}), native_options, {options});
        bool immediate{};
        r.Invoke(r.Method(UiManager, "Open", "System.Void", {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action<System.Boolean>", "System.Boolean"}, true),
            nullptr, {r.String(name), native_options, nullptr, &immediate});
    }
};

inline bool __fastcall FormationCheck(Object* self, Object* name, Object* options, const CabbirdMethodInfoV1* method) noexcept {
    using Original = bool(__fastcall*)(Object*, Object*, Object*, const CabbirdMethodInfoV1*);
    auto* owner = active_pages.load();
    if (!owner) return false; // Owner is published before installation and cleared after draining.
    const auto original = reinterpret_cast<Original>(owner->original_check);
    if (!original) return false;
    const auto passthrough = [&] { return original(self, name, options, method); };
    CabbirdGenerationHandleV1 lease{};
    if (!sdk::Succeeded(owner->hooks->begin_callback(owner->hooks->user, owner->formation.handle, &lease))) return passthrough();
    struct End { PortablePages* owner; CabbirdGenerationHandleV1 lease; ~End() { owner->hooks->end_callback(owner->hooks->user, lease); } } end{owner, lease};
    struct Call { PortablePages* owner; Object *self, *name, *options; const CabbirdMethodInfoV1* method; Original original; bool executed{}, result{}; } call{owner, self, name, options, method, original};
    const auto work = [](void* raw, const CabbirdIl2CppApiV2* api) noexcept -> CabbirdStatusV1 {
        auto& call = *static_cast<Call*>(raw);
        try {
            Runtime r(*api, call.owner->cache);
            const bool identity = !(call.owner->formation.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) ||
                (call.method && call.method == call.owner->check_method);
            const auto page = r.View().ReadString(call.name);
            call.executed = true;
            call.result = identity && call.owner->formation_enabled && page && *page == "pageFormationMain"
                ? true : call.original(call.self, call.name, call.options, call.method);
            return sdk::Ok();
        } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
    };
    try {
        static_cast<void>(owner->hooks->with_runtime(owner->hooks->user, lease, work, &call));
        return call.executed ? call.result : passthrough();
    } catch (...) { return passthrough(); }
}
} // namespace cabbird::plugins::world
