// Plugin origin: NEKONIKO.
// Source: https://github.com/CarolBcsi/Cabbird/tree/7185b27
// plugin.cpp -- No Skill Cooldown for Azur Promilia (Cabbird built-in).
//
// Clears skill cooldowns and charge for the controlled character (E/R), the pet
// (Q), and the ridden mount. Feature controls persist through cabbird.config.
//
// The targets are the data objects of the character, the heroes, the pets and the mounts,
// and they are found in the game's own list of the entities.  The host publishes a list of
// them too, but it refuses to publish it once the game's list has grown past a bound that
// has nothing to do with the entities, so the game is asked directly and the plugin works
// with any host.  Classes, methods and fields are looked up by name and checked by type;
// no RVA and no offset is hard-coded.
//
// DOMAIN: every IL2CPP call below runs inside on_update's with_runtime callback
// (Game domain). Render edits settings and hotkey bindings only.

#include "cabbird/sdk/cabbird_sdk.h"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using cabbird::sdk::StringView;
using cabbird::sdk::Ok;
using cabbird::sdk::Succeeded;
namespace controls = cabbird::plugins;

// Verified symbols, namespace Lens.Gameplay.Modules.BigWorld (AzurPromilia dump.cs):
//   SkillCDManager.ClearAllSkillCoolDown(AliveData)   static, argc=1   dump.cs:361631
//   SkillProperty.get_skills()                        argc=0           dump.cs:271695
//   Skill.get_coolDown()                              argc=0           dump.cs:271241
//   CoolDown.set_currentChargeCount(Int32)            argc=1           dump.cs:271024
//   CoolDown.chargeMaxCount (field)                                    dump.cs:270999
constexpr const char* kNs = "Lens.Gameplay.Modules.BigWorld";
constexpr const char* kClsSkillCDManager = "SkillCDManager";
constexpr const char* kClsSkillProperty  = "SkillProperty";
constexpr const char* kClsCoolDown       = "CoolDown";
constexpr const char* kMClearAll         = "ClearAllSkillCoolDown"; // static (AliveData)
constexpr const char* kMGetSkillProperty = "get_skillProperty";
constexpr const char* kMGetSkills        = "get_skills";
constexpr const char* kMGetCoolDown      = "get_coolDown";
constexpr const char* kMSetCurrentCharge = "set_currentChargeCount"; // (Int32)
constexpr const char* kFChargeMax        = "chargeMaxCount";
constexpr const char* kClsAliveProperty  = "AliveProperty";
constexpr const char* kMGetAliveProperty = "get_aliveProperty";
constexpr const char* kMGetMaxSp         = "get_maxSp";
constexpr const char* kMSetSp            = "SetSp"; // (Single, Boolean)
constexpr const char* kMSetJointStrikeCd = "set_jointStrikeCoolDownTime"; // (Single)

// The entities, namespace Lens.Gameplay.Modules.BigWorld (AzurPromilia dump.cs):
//   EntityManager.m_entityList          List<EntityHandle>              dump.cs:331382
//   Singleton<T>.p_instance            static, on the base of the manager
//   Entity.data                         BaseData                        dump.cs:230248
//   EntityHandle.IsValid()              Boolean, argc=0                 dump.cs:338593
//   EntityHandle.get_entity()           Entity, argc=0                  dump.cs:338586
constexpr const char* kTypeList        = "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kTypeEntity      = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kTypeEntityData  = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kTypeHandle      = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
// The bit of the flags of a field that says that the field is static.
constexpr std::uint32_t kFieldStatic = 0x10;

// How often the entities are filled, in milliseconds.  The fill walks the whole entity set
// of the game, and a cooldown is measured in seconds, so ten times a second is far more
// than a player can notice and every frame is a waste.
constexpr std::uint32_t kFillIntervalMilliseconds = 100;
// How often the fill says what it saw, in seconds.
constexpr std::uint32_t kReportIntervalSeconds = 30;
// The number of the living entities of the game that are read at most.  The list of the
// game holds a few hundred of them, and the number is a bound on the work of one fill and
// not on the game.
constexpr std::int32_t kMaximumLiving = 4096;

// The name of the class of an object.
//
// The read of the metadata is the one read that can fault on an object that is not the one
// it was meant for, so it is done in a function of its own: a function that needs no
// unwinding can be guarded.
const char* RawClassName(const CabbirdIl2CppApiV1* api, CabbirdIl2CppObjectV1* object) noexcept {
    if (!api || !object) return nullptr;
    CabbirdIl2CppClassV1* klass = nullptr;
    __try {
        klass = api->il2cpp_object_get_class(object);
        if (!klass) return nullptr;
        const auto* type = api->il2cpp_class_get_type(klass);
        if (!type) return nullptr;
        return api->il2cpp_type_get_name(type);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The name of the class of an object, without the namespace.
//
// The name the runtime gives has the namespace in front of it, and the namespace is the
// same for every class of the game, so the tail is what says which class it is.
//
// The name is a string of the runtime's own, and it has to be given back to it, so it is
// copied here and the original is released.  Leaving it behind would leak a string for
// every entity of the world, ten times a second.
std::string ClassNameOf(const CabbirdIl2CppApiV1* api, CabbirdIl2CppObjectV1* object) {
    if (!api || !api->il2cpp_free) return {};
    const char* name = RawClassName(api, object);
    if (!name) return {};
    std::string owned(name);
    api->il2cpp_free(const_cast<char*>(name));
    const char* dot = std::strrchr(owned.c_str(), '.');
    return dot ? std::string(dot + 1) : owned;
}

// Never trust a pointer: only dereference values in a sane user-mode range.
inline bool ptr_ok(uintptr_t p) {
    return p > 0x10000 && p < 0x00007FFFFFFFFFFFull;
}

// A method that gives a value back.
bool InvokeBool(const CabbirdIl2CppApiV1* api, const CabbirdMethodInfoV1* method, void* instance,
                bool& value) {
    if (!api || !api->il2cpp_runtime_invoke || !api->il2cpp_object_unbox || !method ||
        !ptr_ok(reinterpret_cast<uintptr_t>(instance))) return false;
    CabbirdIl2CppObjectV1* boxed = nullptr;
    if (!cabbird::sdk::il2cpp::Context(*api).Invoke(method,
            static_cast<CabbirdIl2CppObjectV1*>(instance), nullptr, &boxed) || !boxed) return false;
    const auto* storage = static_cast<const bool*>(api->il2cpp_object_unbox(boxed));
    if (!storage) return false;
    value = *storage;
    return true;
}

// A method without parameters whose value is of the type named.
const CabbirdMethodInfoV1* MethodReturning(const cabbird::sdk::il2cpp::Context& runtime,
                                          CabbirdIl2CppClassV1* klass, const char* name,
                                          const char* result) {
    const auto& api = runtime.Functions();
    const auto* method = runtime.FindMethodBySignature(klass, name, {});
    if (!method) return nullptr;
    return runtime.TypeName(api.il2cpp_method_get_return_type(method)) == result ? method : nullptr;
}

// An instance field that holds a reference to the type named.  The value is read at the
// size of a pointer, so the type is what says that it is a reference and not a number or a
// struct that is shorter.
CabbirdFieldInfoV1* ReferenceField(const cabbird::sdk::il2cpp::Context& runtime,
                                   CabbirdIl2CppClassV1* klass, const char* name,
                                   const char* type) {
    const auto& api = runtime.Functions();
    auto* field = runtime.FindField(klass, name);
    if (!field || (api.il2cpp_field_get_flags(field) & kFieldStatic)) return nullptr;
    return runtime.TypeName(api.il2cpp_field_get_type(field)) == type ? field : nullptr;
}

struct Ctx {
    explicit Ctx(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    controls::ConfigStore config;
    controls::FeatureHotkeys hotkeys;
    const CabbirdUiServiceV1* ui{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    std::mutex settingsMutex;
    int desired{1};
    float width{360}, height{240};
    bool windowInitialized{};
    const CabbirdCoreServiceV1* core = nullptr;
    const CabbirdIl2CppServiceV1* il2cpp = nullptr;

    std::atomic<bool> running{}, enabled{true};

    // Game-domain cached metadata (runtime-owned; safe across frames).
    CabbirdIl2CppClassV1* cls_skill_cd_mgr = nullptr;
    CabbirdIl2CppClassV1* cls_alive_property = nullptr;
    CabbirdIl2CppClassV1* cls_skill_property = nullptr;
    CabbirdIl2CppClassV1* cls_cool_down = nullptr;
    CabbirdIl2CppClassV1* cls_pet_data = nullptr;
    CabbirdIl2CppClassV1* cls_mount_data = nullptr;
    const CabbirdMethodInfoV1* m_clear_all = nullptr;
    const CabbirdMethodInfoV1* m_get_alive_property = nullptr;
    const CabbirdMethodInfoV1* m_get_max_sp = nullptr;
    const CabbirdMethodInfoV1* m_set_sp = nullptr;
    const CabbirdMethodInfoV1* m_get_skill_property = nullptr;
    const CabbirdMethodInfoV1* m_get_skills = nullptr;
    const CabbirdMethodInfoV1* m_set_current_charge = nullptr;
    const CabbirdMethodInfoV1* m_get_cool_down = nullptr; // resolved on first skill
    CabbirdIl2CppClassV1* cls_skill_list = nullptr;
    const CabbirdMethodInfoV1* m_skill_list_count = nullptr;
    const CabbirdMethodInfoV1* m_skill_list_item = nullptr;
    const CabbirdMethodInfoV1* m_set_joint_strike_cd = nullptr;
    const CabbirdMethodInfoV1* m_get_dodge_cool_down = nullptr;
    const CabbirdMethodInfoV1* m_set_cool_time = nullptr;
    const CabbirdMethodInfoV1* m_float_to_my_float = nullptr;
    CabbirdFieldInfoV1* f_charge_max = nullptr;
    std::atomic<bool> metadata_ok{false};

    int32_t logged_error = -1;

    // When the entities were filled the last time.
    std::chrono::steady_clock::time_point last_fill{};
    // When the last report about the fill was said.
    std::chrono::steady_clock::time_point last_report{};
    // What the last fill saw, so that the report can say it.
    std::uint32_t living = 0;
    std::uint32_t filled = 0;
    std::uint32_t cleared = 0;

    // The methods and fields of the game's own list of the living entities.  They are
    // resolved apart from the rest, for the classes of the world are not loaded when the
    // plugin starts, and a long time in the menu is enough for that.
    const CabbirdMethodInfoV1* m_handle_valid = nullptr;
    const CabbirdMethodInfoV1* m_handle_entity = nullptr;
    CabbirdIl2CppClassV1* cls_entity_manager = nullptr;
    CabbirdIl2CppClassV1* cls_entity_list = nullptr;
    const CabbirdMethodInfoV1* m_entity_list_count = nullptr;
    const CabbirdMethodInfoV1* m_entity_list_item = nullptr;
    CabbirdIl2CppClassV1* cls_player_data = nullptr;
    CabbirdIl2CppClassV1* cls_hero_data = nullptr;
    CabbirdIl2CppClassV1* cls_kibo_data = nullptr;
    CabbirdFieldInfoV1* f_manager_instance = nullptr;
    CabbirdFieldInfoV1* f_entity_list = nullptr;
    CabbirdFieldInfoV1* f_entity_data = nullptr;
    bool entities_ok = false;
    // What the last lookup of the entities did not find, so that the log says it once and
    // not ten times a second.
    const char* entities_missing = nullptr;
    // The data objects of the character, the heroes, the pets and the mounts.
    std::vector<std::uint64_t> targets;
};

void Log(Ctx& ctx, uint32_t level, std::string_view key, std::string_view fallback,
         std::span<const std::string_view> arguments = {}) noexcept {
    try {
        if (ctx.core && ctx.core->log)
            ctx.core->log(ctx.core->user, level, StringView(ctx.text.Format(key, fallback, arguments)));
    } catch (...) {}
}

controls::Json SettingsDocument(const Ctx& c) {
    return {{"enabled",c.desired},{"width",c.width},{"height",c.height}};
}
void SaveSettingsLocked(Ctx& c) {
    if (!c.config.Queue(SettingsDocument(c)))
        Log(c,CABBIRD_CORE_LOG_LEVEL_V1_ERROR,"log.save","No Skill Cooldown settings could not be saved");
}
bool ControlsAvailable(const CabbirdUiServiceV1* ui) {
    return ui && ui->begin_window && ui->end_window && ui->set_next_window_size && ui->get_window_size &&
        ui->text && ui->checkbox && ui->button && ui->same_line && ui->open_popup &&
        ui->begin_popup_modal && ui->end_popup && ui->close_current_popup;
}
CabbirdStatusV1 BindControls(Ctx& c,const CabbirdHostApiV1* host) {
    const auto status = c.config.Bind(host,"no-skill-cd-settings",controls::ObjectSchema({
        {"enabled",controls::ToggleSchema()},{"width",controls::NumberSchema(100,8192)},
        {"height",controls::NumberSchema(100,8192)}}));
    if (!Succeeded(status)) return status;
    try {
        if (const auto document = c.config.Read()) {
            const auto enabled = document->at("enabled").get<int>();
            const auto width = document->at("width").get<float>(), height = document->at("height").get<float>();
            if (controls::Toggle(enabled) && controls::Range(width,100,8192) && controls::Range(height,100,8192)) {
                c.desired = enabled; c.width = width; c.height = height;
            }
        }
    } catch (...) {}
    c.enabled.store(c.desired != 0);
    return c.hotkeys.Bind(host,c.text,{{"enabled","settings.enabled","Enable no skill cooldown",
        [&c]{ std::scoped_lock lock(c.settingsMutex); return c.desired != 0; },
        [&c](bool value,bool transient){
            std::scoped_lock lock(c.settingsMutex); c.enabled.store(value);
            if (!transient && c.desired != (value ? 1 : 0)) { c.desired = value ? 1 : 0; SaveSettingsLocked(c); }
        },{}}});
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Ctx*>(raw);
        const bool released = c.hotkeys.ReleaseHolds();
        // Cooldown clears are one-shot native operations, with no installed effect to undo.
        c.running.store(false); c.enabled.store(false);
        return released ? Ok() : controls::Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return controls::Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdIl2CppClassV1* find_class(const CabbirdIl2CppApiV1* api, const char* ns, const char* name) {
    if (!api || !api->il2cpp_domain_get || !api->il2cpp_domain_get_assemblies ||
        !api->il2cpp_assembly_get_image || !api->il2cpp_class_from_name) {
        return nullptr;
    }
    CabbirdIl2CppDomainV1* domain = api->il2cpp_domain_get();
    if (!domain) return nullptr;
    size_t count = 0;
    const CabbirdIl2CppAssemblyV1** assemblies = api->il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count == 0) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (!assemblies[i]) continue;
        CabbirdIl2CppImageV1* image = api->il2cpp_assembly_get_image(assemblies[i]);
        if (!image) continue;
        CabbirdIl2CppClassV1* klass = api->il2cpp_class_from_name(image, ns, name);
        if (klass) return klass;
    }
    return nullptr;
}

bool resolve_metadata(const CabbirdIl2CppApiV1* api, Ctx* ctx) {
    if (!api || !api->il2cpp_class_get_method_from_name || !api->il2cpp_runtime_invoke ||
        !api->il2cpp_class_get_type || !api->il2cpp_object_get_class ||
        !api->il2cpp_field_get_value || !api->il2cpp_class_get_field_from_name) {
        if (ctx->logged_error != 1) { Log(*ctx, 2, "log.api_missing", "No Skill Cooldown: IL2CPP metadata APIs unavailable"); ctx->logged_error = 1; }
        return false;
    }
    ctx->cls_skill_cd_mgr = find_class(api, kNs, kClsSkillCDManager);
    ctx->m_clear_all = ctx->cls_skill_cd_mgr
        ? api->il2cpp_class_get_method_from_name(ctx->cls_skill_cd_mgr, kMClearAll, 1)
        : nullptr;
    if (!ctx->m_clear_all) {
        if (ctx->logged_error != 3) { Log(*ctx, 2, "log.method_missing", "No Skill Cooldown: cooldown reset method not found"); ctx->logged_error = 3; }
        return false;
    }
    // SP fill (AliveProperty) and charge fill (SkillProperty -> Skill -> CoolDown).
    ctx->cls_alive_property = find_class(api, kNs, kClsAliveProperty);
    ctx->cls_skill_property = find_class(api, kNs, kClsSkillProperty);
    ctx->cls_cool_down = find_class(api, kNs, kClsCoolDown);
    if (ctx->cls_alive_property) {
        ctx->m_get_max_sp = api->il2cpp_class_get_method_from_name(ctx->cls_alive_property, kMGetMaxSp, 0);
        ctx->m_set_sp = api->il2cpp_class_get_method_from_name(ctx->cls_alive_property, kMSetSp, 2);
    }
    if (ctx->cls_skill_property) {
        ctx->m_get_skill_property = nullptr; // resolved lazily on the entity's runtime class
        ctx->m_get_skills = api->il2cpp_class_get_method_from_name(ctx->cls_skill_property, kMGetSkills, 0);
    }
    if (ctx->cls_cool_down) {
        ctx->f_charge_max = api->il2cpp_class_get_field_from_name(ctx->cls_cool_down, kFChargeMax);
        if (ctx->f_charge_max && cabbird::sdk::il2cpp::Context(*api).TypeName(
                api->il2cpp_field_get_type(ctx->f_charge_max)) != "System.Int32")
            ctx->f_charge_max = nullptr;
    }
    // Pet Q's joint-strike timer is separate from SkillProperty's CoolDown list.
    // Resolve the full shape: it is a float setter, not the game's MyFloat type.
    cabbird::sdk::il2cpp::Context runtime(*api);
    ctx->cls_pet_data = runtime.FindClass("Assembly-CSharp.dll", kNs, "PetData");
    if (ctx->cls_pet_data) {
        const auto* setter = runtime.FindMethodBySignature(ctx->cls_pet_data, kMSetJointStrikeCd, {"System.Single"});
        uint32_t implementation{};
        if (setter && runtime.TypeName(api->il2cpp_method_get_return_type(setter)) == "System.Void" &&
            (api->il2cpp_method_get_flags(setter, &implementation) & 0x10u) == 0) {
            ctx->m_set_joint_strike_cd = setter;
        }
    }
    // Mount dodge is not part of SkillProperty.skills. Resolve its independent
    // CoolDown and use the same SetCoolTime/charge reset as ClearAllSkillCoolDown.
    const auto verified_method = [&](CabbirdIl2CppClassV1* klass, const char* name,
            std::initializer_list<const char*> parameters, const char* result, bool is_static) {
        const auto* method = runtime.FindMethodBySignature(klass, name, parameters);
        uint32_t implementation{};
        return method && runtime.TypeName(api->il2cpp_method_get_return_type(method)) == result &&
            ((api->il2cpp_method_get_flags(method, &implementation) & 0x10u) != 0) == is_static
            ? method : nullptr;
    };
    ctx->cls_mount_data = runtime.FindClass("Assembly-CSharp.dll", kNs, "MountData");
    ctx->m_get_dodge_cool_down = verified_method(ctx->cls_mount_data, "get_dodgeCoolDown", {},
        "Lens.Gameplay.Modules.BigWorld.CoolDown", false);
    ctx->m_set_cool_time = verified_method(ctx->cls_cool_down, "SetCoolTime",
        {"Lens.Gameplay.Modules.BigWorld.MyFloat"}, "System.Void", false);
    ctx->m_float_to_my_float = verified_method(runtime.FindClass("Assembly-CSharp.dll", kNs, "MyFloat"),
        "op_Implicit", {"System.Single"}, "Lens.Gameplay.Modules.BigWorld.MyFloat", true);
    ctx->m_set_current_charge = verified_method(ctx->cls_cool_down, kMSetCurrentCharge,
        {"System.Int32"}, "System.Void", false);
    ctx->metadata_ok.store(true, std::memory_order_relaxed);
    if (ctx->logged_error != 0) { Log(*ctx, 1, "log.ready", "No Skill Cooldown: metadata ready"); ctx->logged_error = 0; }
    if (!ctx->m_set_joint_strike_cd) {
        Log(*ctx, 2, "log.pet_method_missing", "No Skill Cooldown: pet joint-strike cooldown metadata is unavailable");
    }
    if (!ctx->m_get_dodge_cool_down || !ctx->m_set_cool_time || !ctx->m_float_to_my_float ||
        !ctx->m_set_current_charge || !ctx->f_charge_max) {
        Log(*ctx, 2, "log.mount_method_missing", "No Skill Cooldown: mount dodge cooldown metadata is unavailable");
    }
    return true;
}

// Resolve an instance method on the object's own runtime class.
const CabbirdMethodInfoV1* resolve_instance_method(
    const CabbirdIl2CppApiV1* api, uint64_t obj, const char* name) {
    if (!api || !obj || !api->il2cpp_object_get_class || !api->il2cpp_class_get_method_from_name) return nullptr;
    CabbirdIl2CppClassV1* klass = api->il2cpp_object_get_class(reinterpret_cast<CabbirdIl2CppObjectV1*>(obj));
    if (!klass) return nullptr;
    return api->il2cpp_class_get_method_from_name(klass, name, 0);
}

// Fill SP on the entity's AliveProperty (R needs it in addition to the charge fill).
void fill_energy(const CabbirdIl2CppApiV1* api, Ctx* ctx, uint64_t aliveData) {
    if (!ctx->m_get_max_sp || !ctx->m_set_sp) return;
    if (!ctx->m_get_alive_property) {
        ctx->m_get_alive_property = resolve_instance_method(api, aliveData, kMGetAliveProperty);
    }
    if (!ctx->m_get_alive_property) return;
    CabbirdIl2CppObjectV1* exc = nullptr;
    CabbirdIl2CppObjectV1* prop = api->il2cpp_runtime_invoke(
        ctx->m_get_alive_property, reinterpret_cast<CabbirdIl2CppObjectV1*>(aliveData), nullptr, &exc);
    if (exc || !prop) return;
    float max_sp = 0.0f;
    CabbirdIl2CppObjectV1* boxed = api->il2cpp_runtime_invoke(ctx->m_get_max_sp, prop, nullptr, &exc);
    if (!exc && boxed) {
        void* unboxed = api->il2cpp_object_unbox(boxed);
        if (unboxed) max_sp = *reinterpret_cast<float*>(unboxed);
    }
    float sp = max_sp;
    uint8_t flag = 1;
    void* args[2] = {&sp, &flag};
    api->il2cpp_runtime_invoke(ctx->m_set_sp, prop, args, &exc);
}

// Clear one entity's skill cooldown via the game's own static helper.
bool clear_one(const CabbirdIl2CppApiV1* api, Ctx* ctx, uint64_t data) {
    if (!ptr_ok(data)) return false;
    void* args[1] = {reinterpret_cast<void*>(data)};
    CabbirdIl2CppObjectV1* exception = nullptr;
    api->il2cpp_runtime_invoke(ctx->m_clear_all, nullptr, args, &exception);
    fill_energy(api, ctx, data);
    return exception == nullptr;
}

// Fill the entity's skill charge (set_currentChargeCount = chargeMaxCount per skill).
void fill_charge(const CabbirdIl2CppApiV1* api, Ctx* ctx, uint64_t aliveData) {
    if (!ctx->m_get_skills || !ctx->m_set_current_charge || !ctx->f_charge_max) return;
    if (!ctx->m_get_skill_property) {
        ctx->m_get_skill_property = resolve_instance_method(api, aliveData, kMGetSkillProperty);
    }
    if (!ctx->m_get_skill_property) return;
    CabbirdIl2CppObjectV1* exc = nullptr;
    CabbirdIl2CppObjectV1* skillProp = api->il2cpp_runtime_invoke(
        ctx->m_get_skill_property, reinterpret_cast<CabbirdIl2CppObjectV1*>(aliveData), nullptr, &exc);
    if (exc || !skillProp) return;
    CabbirdIl2CppObjectV1* skills = api->il2cpp_runtime_invoke(ctx->m_get_skills, skillProp, nullptr, &exc);
    if (exc || !skills) return;
    // Use the managed collection contract instead of assuming List<T>/array offsets.
    cabbird::sdk::il2cpp::Context runtime(*api);
    auto* listClass = api->il2cpp_object_get_class(skills);
    if (!listClass) return;
    if (ctx->cls_skill_list != listClass) {
        const auto* get_count = runtime.FindMethodBySignature(listClass, "get_Count", {});
        const auto* get_item = runtime.FindMethodBySignature(listClass, "get_Item", {"System.Int32"});
        auto item_type = get_item ? runtime.TypeName(api->il2cpp_method_get_return_type(get_item)) : std::string{};
        std::replace(item_type.begin(), item_type.end(), '/', '.');
        if (!get_count || !get_item ||
            runtime.TypeName(api->il2cpp_method_get_return_type(get_count)) != "System.Int32" ||
            item_type != "Lens.Gameplay.Modules.BigWorld.SkillProperty.Skill") {
            ctx->cls_skill_list = nullptr;
            ctx->m_skill_list_count = nullptr;
            ctx->m_skill_list_item = nullptr;
            return;
        }
        ctx->cls_skill_list = listClass;
        ctx->m_skill_list_count = get_count;
        ctx->m_skill_list_item = get_item;
    }
    const auto* getCount = ctx->m_skill_list_count;
    const auto* getItem = ctx->m_skill_list_item;
    CabbirdIl2CppObjectV1* boxedCount = nullptr;
    if (!runtime.Invoke(getCount, skills, nullptr, &boxedCount) || !boxedCount) return;
    const auto* count = static_cast<const int32_t*>(api->il2cpp_object_unbox(boxedCount));
    if (!count || *count <= 0 || *count > 64) return;
    const int32_t size = *count;
    for (int32_t i = 0; i < size; ++i) {
        CabbirdIl2CppObjectV1* skill = nullptr;
        void* itemArgs[]{&i};
        if (!runtime.Invoke(getItem, skills, itemArgs, &skill) ||
            !ptr_ok(reinterpret_cast<uintptr_t>(skill))) continue;
        if (!ctx->m_get_cool_down) {
            CabbirdIl2CppClassV1* skill_klass = api->il2cpp_object_get_class(
                skill);
            if (skill_klass) {
                ctx->m_get_cool_down = api->il2cpp_class_get_method_from_name(skill_klass, kMGetCoolDown, 0);
            }
        }
        if (!ctx->m_get_cool_down) continue;
        CabbirdIl2CppObjectV1* coolDown = api->il2cpp_runtime_invoke(
            ctx->m_get_cool_down, skill, nullptr, &exc);
        if (exc || !coolDown) { exc = nullptr; continue; }
        int32_t cmax = 0;
        api->il2cpp_field_get_value(coolDown, ctx->f_charge_max, &cmax);
        int32_t value = cmax;
        void* args[1] = {&value};
        api->il2cpp_runtime_invoke(ctx->m_set_current_charge, coolDown, args, &exc);
        exc = nullptr;
    }
}

void clear_pet_joint_strike(const CabbirdIl2CppApiV1* api, Ctx* ctx, uint64_t data) {
    if (!ctx->m_set_joint_strike_cd) return;
    auto* object = reinterpret_cast<CabbirdIl2CppObjectV1*>(data);
    if (!api->il2cpp_class_is_assignable_from(ctx->cls_pet_data, api->il2cpp_object_get_class(object))) return;
    float zero{};
    void* args[]{&zero};
    CabbirdIl2CppObjectV1* result{};
    static_cast<void>(cabbird::sdk::il2cpp::Context(*api).Invoke(ctx->m_set_joint_strike_cd, object, args, &result));
}

void clear_mount_dodge(const CabbirdIl2CppApiV1* api, Ctx* ctx, uint64_t data) {
    if (!ctx->m_get_dodge_cool_down || !ctx->m_set_cool_time || !ctx->m_float_to_my_float ||
        !ctx->m_set_current_charge || !ctx->f_charge_max) return;
    auto* object = reinterpret_cast<CabbirdIl2CppObjectV1*>(data);
    if (!api->il2cpp_class_is_assignable_from(ctx->cls_mount_data, api->il2cpp_object_get_class(object))) return;
    cabbird::sdk::il2cpp::Context runtime(*api);
    CabbirdIl2CppObjectV1* cooldown{};
    if (!runtime.Invoke(ctx->m_get_dodge_cool_down, object, nullptr, &cooldown) || !cooldown) return;
    float zero{};
    void* convert_args[]{&zero};
    CabbirdIl2CppObjectV1* boxed_zero{};
    if (!runtime.Invoke(ctx->m_float_to_my_float, nullptr, convert_args, &boxed_zero) || !boxed_zero) return;
    // MyFloat has its own representation; never pass a raw float as that struct.
    void* encoded_zero = api->il2cpp_object_unbox(boxed_zero);
    if (!encoded_zero) return;
    void* time_args[]{encoded_zero};
    CabbirdIl2CppObjectV1* result{};
    if (!runtime.Invoke(ctx->m_set_cool_time, cooldown, time_args, &result)) return;
    int32_t charges{};
    api->il2cpp_field_get_value(cooldown, ctx->f_charge_max, &charges);
    void* charge_args[]{&charges};
    static_cast<void>(runtime.Invoke(ctx->m_set_current_charge, cooldown, charge_args, &result));
}

// The entities the plugin works on.
//
// THE GAME'S OWN LIST OF THE LIVING CREATURES, NOT THE HOST'S LIST.
//
// The host publishes a list of the entities of the world, and it refuses to publish it
// once the game's own list has grown past a bound that has nothing to do with the
// entities: a List<T> keeps the array it grew to and never gives the space back, so a long
// session passes the bound and never comes back from it.  The game keeps a list of the
// living entities of its own, and it is read here, so the plugin works with any host.
//
// The methods are resolved apart from the rest of the metadata, for the classes of the
// world are not loaded when the plugin starts.
bool ResolveEntities(const CabbirdIl2CppApiV1* api, Ctx* ctx) {
    cabbird::sdk::il2cpp::Context runtime(*api);
    // The first thing that is not there or is of another type is what the log names, for
    // a lookup that says nothing is a plugin that silently clears nothing.
    const char* missing = nullptr;
    const auto found = [&missing](bool ok, const char* what) {
        if (!ok) missing = what;
        return ok;
    };
    auto* manager = runtime.FindClassAnyImage(kNs, "EntityManager");
    auto* handle = runtime.FindClassAnyImage(kNs, "EntityHandle");
    auto* entity = runtime.FindClassAnyImage(kNs, "Entity");
    ctx->cls_player_data = runtime.FindClassAnyImage(kNs, "PlayerData");
    ctx->cls_hero_data = runtime.FindClassAnyImage(kNs, "HeroData");
    ctx->cls_pet_data = runtime.FindClassAnyImage(kNs, "PetData");
    ctx->cls_kibo_data = runtime.FindClassAnyImage(kNs, "KiBoData");
    ctx->cls_mount_data = runtime.FindClassAnyImage(kNs, "MountData");
    if (found(manager && handle && entity, "EntityManager, EntityHandle or Entity")) {
        ctx->cls_entity_manager = manager;
        ctx->m_handle_valid = MethodReturning(runtime, handle, "IsValid", "System.Boolean");
        ctx->m_handle_entity = MethodReturning(runtime, handle, "get_entity", kTypeEntity);
        // The manager is a singleton and keeps itself in a static field of its base.  The
        // field is declared on the generic base, where its type is the parameter of the
        // base and not the manager, so what is checked here is that the field is static;
        // the value is checked against the class of the manager when it is read.  The list
        // of the entities is a field of the manager itself.
        auto* instance = runtime.FindField(manager, "p_instance");
        ctx->f_manager_instance = instance && (api->il2cpp_field_get_flags(instance) & kFieldStatic)
            ? instance : nullptr;
        ctx->f_entity_list = ReferenceField(runtime, manager, "m_entityList", kTypeList);
        ctx->f_entity_data = ReferenceField(runtime, entity, "data", kTypeEntityData);
        found(ctx->m_handle_valid, "EntityHandle.IsValid");
        found(ctx->m_handle_entity, "EntityHandle.get_entity");
        found(ctx->f_manager_instance, "EntityManager.p_instance");
        found(ctx->f_entity_list, "EntityManager.m_entityList");
        found(ctx->f_entity_data, "Entity.data");
    }
    // Entity type classes are cached while metadata is first resolved; a missing optional
    // target class simply means that target is not considered in this runtime.
    if (missing != ctx->entities_missing) {
        ctx->entities_missing = missing;
        if (missing) {
            const std::string_view arguments[]{missing};
            Log(*ctx, 2, "log.entities_missing",
                "No Skill Cooldown: the entity list of the game is not usable, {0} is missing or of another type",
                arguments);
        }
    }
    // The lookup walks every loaded image of the game, and it is done on the thread of the
    // game, so it is done once and not on every fill.  The classes of the world are not
    // loaded when the plugin starts, so the lookup is done again until it has found them.
    if (missing) return false;
    ctx->entities_ok = true;
    return true;
}

// The data objects of the character, the heroes, the pets and the mounts.
//
// The list of the manager holds every entity of the world, and the classes that are the
// player's own are the ones the plugin works on.
void FindTargets(const CabbirdIl2CppApiV1* api, Ctx& ctx) {
    ctx.targets.clear();
    ctx.living = 0;
    if (!ctx.f_manager_instance || !ctx.f_entity_list) return;
    // The manager is torn down and made again on a change of the scene, so the value of
    // the slot is read every time and never kept.
    std::uintptr_t instance = 0;
    api->il2cpp_field_static_get_value(ctx.f_manager_instance, &instance);
    if (!ptr_ok(instance)) return;
    // The field is checked for what the lookup could not check: the value is an object of
    // the manager.  A value of another class would be read as if its list of entities were
    // at the place of the manager's.
    auto* instance_object = reinterpret_cast<CabbirdIl2CppObjectV1*>(instance);
    auto* instance_class = api->il2cpp_object_get_class(instance_object);
    if (!instance_class || !ctx.cls_entity_manager ||
        !api->il2cpp_class_is_assignable_from(ctx.cls_entity_manager, instance_class)) return;
    void* list = nullptr;
    api->il2cpp_field_get_value(instance_object, ctx.f_entity_list, &list);
    if (!ptr_ok(reinterpret_cast<uintptr_t>(list))) return;
    cabbird::sdk::il2cpp::Context runtime(*api);
    auto* list_class = api->il2cpp_object_get_class(static_cast<CabbirdIl2CppObjectV1*>(list));
    if (!list_class) return;
    if (ctx.cls_entity_list != list_class) {
        const auto* count_method = runtime.FindMethodBySignature(list_class, "get_Count", {});
        const auto* item_method = runtime.FindMethodBySignature(list_class, "get_Item", {"System.Int32"});
        if (!count_method || !item_method ||
            runtime.TypeName(api->il2cpp_method_get_return_type(count_method)) != "System.Int32" ||
            runtime.TypeName(api->il2cpp_method_get_return_type(item_method)) != kTypeHandle) {
            ctx.cls_entity_list = nullptr;
            ctx.m_entity_list_count = nullptr;
            ctx.m_entity_list_item = nullptr;
        } else {
            ctx.cls_entity_list = list_class;
            ctx.m_entity_list_count = count_method;
            ctx.m_entity_list_item = item_method;
        }
    }
    const auto* get_count = ctx.m_entity_list_count;
    const auto* get_item = ctx.m_entity_list_item;
    if (!get_count || !get_item) return;
    CabbirdIl2CppObjectV1* boxed_count = nullptr;
    if (!runtime.Invoke(get_count, static_cast<CabbirdIl2CppObjectV1*>(list), nullptr, &boxed_count) ||
        !boxed_count) return;
    const auto* count = static_cast<const std::int32_t*>(api->il2cpp_object_unbox(boxed_count));
    if (!count || *count <= 0) return;
    ctx.living = static_cast<std::uint32_t>(*count);
    const std::int32_t size = *count > kMaximumLiving ? kMaximumLiving : *count;
    for (std::int32_t index = 0; index < size; ++index) {
        std::int32_t item_index = index;
        void* item_args[]{&item_index};
        CabbirdIl2CppObjectV1* handle = nullptr;
        if (!runtime.Invoke(get_item, static_cast<CabbirdIl2CppObjectV1*>(list), item_args, &handle) ||
            !ptr_ok(reinterpret_cast<uintptr_t>(handle))) continue;
        // A handle that is not valid any more stands for a thing that is gone, and its
        // data is not there any more.
        bool valid{};
        if (!InvokeBool(api, ctx.m_handle_valid, handle, valid) || !valid) continue;
        CabbirdIl2CppObjectV1* entity = nullptr;
        if (!runtime.Invoke(ctx.m_handle_entity, handle, nullptr, &entity) || !entity) continue;
        void* data = nullptr;
        api->il2cpp_field_get_value(entity, ctx.f_entity_data, &data);
        if (!data) continue;
        if (!ptr_ok(reinterpret_cast<uintptr_t>(data))) continue;
        auto* data_class = api->il2cpp_object_get_class(static_cast<CabbirdIl2CppObjectV1*>(data));
        // Riding skills belong to MountData (also AliveData), not the following PetData.
        // Use the same reset and charge path for that separate entity.
        if (!data_class || (data_class != ctx.cls_player_data && data_class != ctx.cls_hero_data &&
            data_class != ctx.cls_pet_data && data_class != ctx.cls_kibo_data &&
            data_class != ctx.cls_mount_data)) continue;
        ctx.targets.push_back(reinterpret_cast<std::uint64_t>(data));
    }
}

// What the fill saw, said every half minute.  The window of the plugin is a switch, so this
// line is what says whether it is doing anything at all, and what it saw when it did not.
void Report(Ctx& ctx) {
    const auto now = std::chrono::steady_clock::now();
    if (now - ctx.last_report < std::chrono::seconds(kReportIntervalSeconds)) return;
    ctx.last_report = now;
    const std::string counts[]{std::to_string(ctx.living), std::to_string(ctx.filled),
                               std::to_string(ctx.cleared)};
    const std::string_view arguments[]{counts[0], counts[1], counts[2]};
    Log(ctx, 1, "log.filled",
        "No Skill Cooldown: {0} living things, {1} of them the player's, {2} cleared",
        arguments);
}

// Enumerate the entity source and fill the character, heroes, pets and mounts.
void fill_all_entities(const CabbirdIl2CppApiV1* api, Ctx* ctx) {
    ctx->filled = 0;
    ctx->cleared = 0;
    if (!ctx->entities_ok && !ResolveEntities(api, ctx)) {
        Report(*ctx);
        return;
    }
    FindTargets(api, *ctx);
    for (const auto data : ctx->targets) {
        if (!ptr_ok(data)) continue;
        ++ctx->filled;
        if (clear_one(api, ctx, data)) ++ctx->cleared;
        fill_charge(api, ctx, data);
        clear_pet_joint_strike(api, ctx, data);
        clear_mount_dodge(api, ctx, data);
    }
    Report(*ctx);
}

CabbirdStatusV1 CABBIRD_CALL runtime_tick(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        Ctx* ctx = static_cast<Ctx*>(user);
        if (!ctx || !api) return Ok();
        if (api->struct_size < sizeof(*api) || api->api_version != 1 ||
            !api->il2cpp_class_get_methods || !api->il2cpp_method_get_name ||
            !api->il2cpp_method_get_param_count || !api->il2cpp_method_get_param ||
            !api->il2cpp_method_get_return_type || !api->il2cpp_class_get_parent ||
            !api->il2cpp_type_get_name || !api->il2cpp_free || !api->il2cpp_object_unbox ||
            !api->il2cpp_field_get_type || !api->il2cpp_method_get_flags ||
            !api->il2cpp_image_get_name || !api->il2cpp_class_is_assignable_from ||
            !api->il2cpp_field_get_flags || !api->il2cpp_field_static_get_value ||
            !api->il2cpp_class_get_type || !api->il2cpp_object_get_class ||
            !api->il2cpp_field_get_value || !api->il2cpp_class_get_field_from_name ||
            !api->il2cpp_runtime_invoke)
            return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};

        if (!ctx->metadata_ok.load(std::memory_order_relaxed)) {
            if (!resolve_metadata(api, ctx)) return Ok();
        }
        if (ctx->enabled.load(std::memory_order_relaxed)) {
            // The fill walks every entity of the game, so it is done on an interval and
            // not on every frame.
            const auto now = std::chrono::steady_clock::now();
            if (now - ctx->last_fill >= std::chrono::milliseconds(kFillIntervalMilliseconds)) {
                ctx->last_fill = now;
                fill_all_entities(api, ctx);
            }
        }
        return Ok();
    } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) noexcept {
    if (!host || !context) return controls::Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *context = nullptr;
    try {
        auto c = std::make_unique<Ctx>(host);
        c->core = controls::Query<CabbirdCoreServiceV1>(host,CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = controls::Query<CabbirdIl2CppServiceV1>(host,CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->ui = controls::Query<CabbirdUiServiceV1>(host,CABBIRD_UI_SERVICE_V1_ID);
        c->lifecycle = controls::Query<CabbirdGameLifecycleServiceV1>(host,CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !ControlsAvailable(c->ui)) return controls::Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto controlsStatus = BindControls(*c,host);
        if (!Succeeded(controlsStatus)) return controlsStatus;
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user,Cleanup,c.get(),&c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *context = c.release();
        return Ok();
    } catch (...) { return controls::Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* context) noexcept {
    try { static_cast<Ctx*>(context)->running.store(true); return Ok(); }
    catch (...) { return controls::Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* context, uint32_t) noexcept {
    try {
        auto& c = *static_cast<Ctx*>(context);
        c.running.store(false); c.enabled.store(false);
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool settingsSaved = c.config.Stop();
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        return hotkeysSaved && settingsSaved ? Ok() : controls::Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return controls::Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* context) noexcept { try { delete static_cast<Ctx*>(context); } catch (...) {} }
void CABBIRD_CALL Update(void* context, double) noexcept {
    try {
        auto& c = *static_cast<Ctx*>(context);
        if (!c.running.load()) return;
        { std::scoped_lock lock(c.settingsMutex); c.enabled.store(c.desired != 0); }
        c.hotkeys.Update();
        if (!c.enabled.load()) return;
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user,runtime_tick,&c);
        if (!Succeeded(status) && c.logged_error != 100 + static_cast<int>(status.code)) {
            const auto code = std::to_string(status.code);
            const std::string_view arguments[]{code};
            Log(c,2,"log.runtime_failed","No Skill Cooldown: runtime access failed ({0})",arguments);
            c.logged_error = 100 + static_cast<int>(status.code);
        }
    } catch (...) {}
}
void CABBIRD_CALL Draw(void* context, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Ctx*>(context);
        std::scoped_lock lock(c.settingsMutex);
        const auto before = SettingsDocument(c);
        {
            cabbird::sdk::PluginWindow window(c.ui,c.text.Label("window.title","No Skill Cooldown","no-skill-cd"),
                c.width,c.height,c.windowInitialized);
            if (window) {
                int enabled = c.desired;
                if (c.ui->checkbox(c.ui->user,StringView(c.text.Text("settings.enabled","Enable no skill cooldown")),&enabled)) {
                    c.desired = enabled; c.enabled.store(enabled != 0);
                }
                c.hotkeys.Draw(c.ui);
            } else c.hotkeys.CancelCapture();
        }
        if (before != SettingsDocument(c)) SaveSettingsLocked(c);
    } catch (...) {}
}

}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) {
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    }
    *descriptor = {
        sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("nekohiko.no-skill-cd"),
        StringView("No Skill Cooldown"),
        StringView("NEKONIKO"),
        StringView("1.0.1"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
