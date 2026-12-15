// Plugin origin: CarolBicsi.
// Source: https://github.com/CarolBcsi/Cabbird/tree/8f31e29
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <chrono>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cmath>
#include <cstdlib>

namespace {
using namespace cabbird::sdk;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Class = CabbirdIl2CppClassV1;
using Runtime = cabbird::sdk::il2cpp::Context;
using cabbird::plugins::Json;
using cabbird::plugins::ConfigStore;
constexpr auto kNamespace = "Lens.Gameplay.Modules.BigWorld";
constexpr auto kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr auto kAlive = "Lens.Gameplay.Modules.BigWorld.AliveData";
constexpr auto kElements = "Lens.Gameplay.Modules.BigWorld.AliveElementSystem";
constexpr auto kAdd = "Lens.Gameplay.Modules.BigWorld.AddElementStruct";
constexpr auto kConfigNamespace = "Azur.Core.MMap";
constexpr auto kBuffConfig = "Azur.Core.MMap.ConfigTBuffElementParams";
constexpr std::int32_t kMaxElementRead = 1024;
constexpr auto kElementReadBudget = std::chrono::milliseconds(4);
CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }
template<class T> const T* Query(const CabbirdHostApiV1* host, std::string_view id) {
    const auto service = Host(host).Query<T>(id);
    return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
}
struct Identity {
    std::uintptr_t data{};
    std::int32_t id{}, version{};
    std::uint32_t index{};
    std::uint64_t scene{};
    bool operator==(const Identity&) const = default;
};
struct OwnedElement { Identity owner; std::uint64_t unique{}; std::int32_t config{}; };
bool SameOwner(const Identity& a, const Identity& b) {
    // The host's snapshot generation also changes on hero switches. Ownership
    // follows the entity identity validated by ResolveOwner, not that epoch.
    return a.data == b.data && a.id == b.id && a.index == b.index && a.version == b.version;
}
struct NativeBuff {
    std::uint64_t unique{};
    std::int32_t config{};
    std::string name;
    bool pending{};
    std::int32_t layers{};
    bool paused{}, forever{};
    float elapsed{}, totalTime{};
};
bool Owns(const OwnedElement& owned, const Identity& owner, const NativeBuff& row) {
    return owned.unique != 0 && SameOwner(owned.owner, owner) && owned.unique == row.unique && owned.config == row.config;
}
enum class Result { None, Added, Pending, Removed, Exists, Rejected, InvalidId, Unavailable, Failed, WrongTarget };
struct Application { Result state{Result::Rejected}; std::uint64_t unique{}; };
Application ObserveApplication(const std::vector<NativeBuff>& rows, std::int32_t id) {
    for (const auto& row : rows)
        if (row.config == id && row.unique) return {row.pending ? Result::Pending : Result::Added, row.unique};
    return {};
}
struct Entry {
    std::int32_t id{};
    std::string name, description;
    std::string nativeName, nativeDescription;
    std::int32_t displayType{-1};
    std::int64_t targetMask{}, editorMask{};
    bool heroAllowed{}, petAllowed{}, kiboAllowed{}, mountAllowed{}, monsterAllowed{};
    bool lasting{}, exitBattleClear{}, inherit{}, pauseWhenAway{}, snapshot{};
    std::int32_t time{}, maxCount{}, combineNumber{}, mutuallyExclusive{}, frequency{};
    std::int32_t conditions{}, children{}, baseEffects{}, visuals{}, chanceFormula{}, function1{}, function2{};
    std::string combine, clear, inheritType, frequencyType, executeTarget, kiboApply;
};
struct ConfigProperty { const char *name, *type; const Method* method{}; };
struct EffectState {
    std::int32_t id{};
    Result result{Result::None};
    std::chrono::steady_clock::time_point nextApply{};
};
struct Reading {
    Identity player;
    bool ready{};
    Result result{Result::None};
    std::vector<NativeBuff> rows;
    std::vector<OwnedElement> owned;
    std::vector<EffectState> effects;
};
struct BuffDetails {
    std::int32_t id{};
    bool complete{}, partial{};
    std::vector<std::string> lines;
};
struct DetailTask { CabbirdIl2CppGCHandleV1 config{}; std::string condition; };
struct Settings {
    std::string search;
    std::uint32_t selected{};
    std::vector<std::int32_t> enabled, favorites;
    std::uint32_t view{};
    bool showUnnamed{}, manualId{}, showCurrent{}, otherTargets{}, showRules{};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, search, selected, enabled, favorites, view, showUnnamed, manualId, showCurrent, otherTargets, showRules)
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    Settings settings; // Render-owned after Load
    std::array<char, 128> search{};
    std::size_t page{};
    std::string filter;
    std::shared_ptr<const std::vector<Entry>> filteredCatalog;
    std::vector<std::size_t> matches;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    bool recordSizesValid{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdWindowServiceV1* windows{};
    CabbirdGenerationHandleV1 cleanup{}, window{};
    std::atomic_bool running{}, visible{true}, refresh{true}, catalogRequested{true}, retry{};
    std::atomic<std::uint32_t> reported{};
    std::atomic<std::shared_ptr<const std::vector<std::int32_t>>> desired;
    std::shared_ptr<const std::vector<std::int32_t>> selection; // Game-owned last selection
    std::atomic<std::shared_ptr<const Reading>> snapshot;
    std::atomic<std::shared_ptr<const std::vector<Entry>>> catalog;
    std::atomic<std::int32_t> detailRequested{};
    std::atomic<std::shared_ptr<const BuffDetails>> details;
    BuffDetails detailBuilding; // Game-owned; only scalar text is published
    std::vector<DetailTask> detailTasks;
    std::vector<std::pair<std::int32_t, std::string>> detailSeen;
    std::atomic<std::int32_t> scanned{}, total{};
    std::atomic_bool scanning{}, catalogFailed{};
    Profile profile;
    std::uint32_t idOffset{}, indexOffset{}, versionOffset{}, entityDataOffset{}, addSize{}, verifySize{};
    const Method *getEntity{}, *handleEntity{}, *entityValid{}, *getProperty{}, *getElement{},
        *hasElement{}, *inject{}, *freeElement{}, *elementConfig{}, *elementFree{},
        *existing{}, *injected{}, *elementUnique{}, *elementName{}, *elementLayers{},
        *configManager{}, *resolveType{}, *createInstance{}, *catalogItem{}, *getConfig{}, *configValid{},
        *readInterface{}, *disposeInterface{}, *buffName{}, *buffDescription{}, *buffId{},
        *controllingHero{}, *entityType{}, *checkTarget{}, *enumName{},
        *elementPaused{}, *elementForever{}, *elementElapsed{}, *elementTotal{},
        *displayData{}, *displayId{}, *displayName{}, *displayDescription{}, *displayType{}, *langValue{};
    std::array<std::int32_t, 5> targetTypes{};
    std::vector<ConfigProperty> rules;
    CabbirdFieldInfoV1 *nullVerify{}, *defaultAdd{};
    Class *heroClass{}, *buffClass{}, *buffConfigClass{};
    bool bound{}, extraBound{};
    std::uint32_t bindStatus{CABBIRD_STATUS_V1_UNAVAILABLE};
    std::uint64_t mismatchedRva{};
    std::string_view mismatchedEntry;
    std::vector<OwnedElement> owned; // Game-owned scalar identities, no managed objects
    Reading reading;
    std::size_t pruneIndex{}, effectIndex{};
    CabbirdUnityPlayerSnapshotV1 playerFrame{sizeof(playerFrame)};
    CabbirdIl2CppGCHandleV1 infos{};
    std::int32_t scanIndex{}, scanCount{};
    std::int32_t configReadId{};
    std::string_view configReadStage;
    std::vector<Entry> building;
    std::chrono::steady_clock::time_point nextBind{}, nextRead{};
};
void DetailsStep(Context& c, const Runtime& runtime);
void EndDetails(Context& c, const Runtime& runtime);

bool Contains(const std::vector<std::int32_t>& ids, std::int32_t id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}
void NormalizeIds(std::vector<std::int32_t>& ids) {
    std::erase_if(ids, [](std::int32_t id) { return id <= 0; });
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}
void PublishSelection(Context& c) {
    c.desired.store(std::make_shared<const std::vector<std::int32_t>>(c.settings.enabled));
    c.refresh.store(true);
}

void LogOnce(Context& c, std::uint32_t bit, std::string_view key, std::string_view fallback) noexcept {
    try {
        if ((c.reported.fetch_or(bit) & bit) == 0 && c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(c.text.Text(key, fallback)));
    } catch (...) {}
}
template<class T> bool Read(Context& c, std::uintptr_t object, std::uint32_t offset, T& value) {
    return object && Succeeded(c.core->read_memory(c.core->user, object + offset,
        {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)}));
}
bool ReadIdentity(Context& c, std::uintptr_t data, Identity& result) {
    result.data = data;
    return Read(c, data, c.idOffset, result.id) && result.id != 0 &&
        Read(c, data, c.indexOffset, result.index) && Read(c, data, c.versionOffset, result.version);
}
template<class T> bool InvokeValue(const Runtime& runtime, const Method* method, Object* self,
                                  void** args, T& result) {
    Object* boxed{};
    if (!runtime.Invoke(method, self, args, &boxed) || !boxed) return false;
    const auto* value = static_cast<const T*>(runtime.Functions().il2cpp_object_unbox(boxed));
    if (!value) return false;
    result = *value;
    return true;
}
const Method* MethodShape(Context& c, const Runtime& runtime, const char* type, const char* ns,
                          const char* cls, const char* name, const char* result,
                          std::initializer_list<const char*> parameters, bool isStatic = false,
                          std::string_view entry = {}) {
    std::vector<CabbirdStringViewV1> arguments;
    for (auto* parameter : parameters) arguments.push_back(StringView(parameter));
    CabbirdUnityMethodRequestV1 request{sizeof(request)};
    request.method_kind = isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE;
    request.module_name = StringView(c.profile.module);
    request.type_name = StringView(type); request.method_name = StringView(name);
    request.return_type = StringView(result); request.parameter_types = arguments.data();
    request.parameter_count = arguments.size();
    CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
    const auto status = c.metadata->resolve_method(c.metadata->user, &request, &resolved);
    if (!Succeeded(status)) { c.bindStatus = status.code; return nullptr; }
    if (!entry.empty()) {
        const auto expected = ResolveProfileSymbolRva(c.core, c.profile, entry);
        if (!expected || expected.address != resolved.address) {
            c.bindStatus = CABBIRD_STATUS_V1_CONFLICT;
            c.mismatchedRva = resolved.rva; c.mismatchedEntry = entry;
            return nullptr;
        }
    }
    const auto* method = runtime.FindMethodBySignature(runtime.FindClassAnyImage(ns, cls), name, parameters);
    if (!method) c.bindStatus = CABBIRD_STATUS_V1_NOT_FOUND;
    return method; // The read-only service validated its unique complete shape.
}
bool FieldShape(Context& c, const char* type, const char* field, const char* valueType,
                 std::uint32_t size, const char* key) {
    CabbirdUnityFieldRequestV1 request{sizeof(request), size, StringView(type), StringView(field), StringView(valueType)};
    CabbirdUnityFieldResultV1 result{sizeof(result)};
    const auto status = c.metadata->resolve_instance_field(c.metadata->user, &request, &result);
    if (!Succeeded(status)) { c.bindStatus = status.code; return false; }
    if (result.offset != c.profile.Value(key, 4096) || result.storage_size != size) {
        c.bindStatus = CABBIRD_STATUS_V1_CONFLICT;
        return false;
    }
    return true;
}
bool RecordSizes(Context& c, const Runtime& runtime, const CabbirdIl2CppApiV2& api) {
    if (c.recordSizesValid) return true;
    auto* addClass = runtime.FindClassAnyImage(kNamespace, "AddElementStruct");
    auto* verifyClass = runtime.FindClassAnyImage("", "CustomBattleVerifyInfo");
    std::uint32_t alignment{};
    if (!api.il2cpp_class_value_size || !api.il2cpp_class_is_valuetype || !addClass || !verifyClass ||
        !api.il2cpp_class_is_valuetype(addClass) || !api.il2cpp_class_is_valuetype(verifyClass) ||
        api.il2cpp_class_value_size(addClass, &alignment) != c.addSize ||
        api.il2cpp_class_value_size(verifyClass, &alignment) != c.verifySize) {
        c.bindStatus = CABBIRD_STATUS_V1_CONFLICT;
        return false;
    }
    c.recordSizesValid = true;
    return true;
}
bool BindBase(Context& c, const Runtime& runtime) {
    if (c.bound) return true;
    if (!c.recordSizesValid) return false;
    const auto& api = runtime.Functions();
    struct Field { const char *type, *name, *valueType, *key; std::uint32_t size; };
    const Field fields[]{
        {kData, "<entityId>k__BackingField", "System.Int32", "dataId", 4},
        {kData, "<objIndex>k__BackingField", "System.UInt32", "dataIndex", 4},
        {kData, "<version>k__BackingField", "System.Int32", "dataVersion", 4},
        {"Lens.Gameplay.Modules.BigWorld.Entity", "data", kData, "entityData", sizeof(void*)},
        {kAdd, "layer", "System.Int32", "addLayer", 4},
        {kAdd, "isRemote", "System.Boolean", "addRemote", 1},
        {kAdd, "removeOnSwitchClient", "System.Boolean", "addRemoveOnSwitch", 1},
        {kAdd, "uniqueID", "System.UInt64", "addUnique", 8},
        {kAdd, "parentUniqueID", "System.UInt64", "addParentUnique", 8},
        {kAdd, "collisionInfo", "Lens.Gameplay.Modules.BigWorld.CollisionInfo", "addCollision",
            c.profile.Value("collisionSize", 256, 8)},
        {kAdd, "attackPointInfo", "Lens.Gameplay.Modules.BigWorld.AttackPointInfo", "addAttackPoint",
            c.profile.Value("attackPointSize", 256, 8)},
        {kAdd, "duration", "System.Single", "addDuration", 4},
        {kAdd, "customReboundId", "System.UInt64", "addReboundId", 8},
        {kAdd, "customReboundType", "System.UInt32", "addReboundType", 4},
        {"CustomBattleVerifyInfo", "battleIndex", "System.UInt64", "verifyBattleIndex", 8},
        {"CustomBattleVerifyInfo", "relatedIndex", "System.UInt64", "verifyRelatedIndex", 8},
        {"CustomBattleVerifyInfo", "skillVerifyType", "Protocal.Cs.SkillVerifyType", "verifyKind", 4},
        {"CustomBattleVerifyInfo", "source_id", "System.Int64", "verifySource", 8},
        {"CustomBattleVerifyInfo", "opTime", "System.UInt64", "verifyTime", 8}};
    for (const auto& field : fields)
        if (!FieldShape(c, field.type, field.name, field.valueType, field.size, field.key)) return false;
    c.getEntity = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.EntityManager", kNamespace,
        "EntityManager", "GetEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", {"System.Int32"}, true);
    c.controllingHero = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.EntityManager", kNamespace,
        "EntityManager", "get_ControllingHeroEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", {}, true);
    c.entityType = MethodShape(c, runtime, kData, kNamespace, "BaseData", "get_entityType",
        "Lens.Gameplay.Modules.BigWorld.EEntityType", {});
    c.checkTarget = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.EntityUtility", kNamespace,
        "EntityUtility", "CheckAffectedEntityType", "System.Boolean",
        {"Lens.Gameplay.Modules.BigWorld.EEntityType", "Lens.Gameplay.Modules.BigWorld.EEntityTypeFilter"}, true);
    c.handleEntity = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.EntityHandle", kNamespace,
        "EntityHandle", "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity", {});
    c.entityValid = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.Entity", kNamespace,
        "Entity", "IsValid", "System.Boolean", {});
    c.getProperty = MethodShape(c, runtime, kAlive, kNamespace,
        "AliveData", "get_elementProperty", "Lens.Gameplay.Modules.BigWorld.ElementProperty", {});
    c.getElement = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.ElementProperty", kNamespace,
        "ElementProperty", "GetExistByUniqueId", "Lens.Gameplay.Modules.BigWorld.BaseElement", {"System.UInt64"});
    c.elementConfig = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.BaseElement", kNamespace,
        "BaseElement", "get_elementConfigId", "System.Int32", {});
    c.elementFree = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.BaseElement", kNamespace,
        "BaseElement", "get_free", "System.Boolean", {});
    c.hasElement = MethodShape(c, runtime, kElements, kNamespace, "AliveElementSystem", "HasElement",
        "System.Boolean", {"Lens.Gameplay.Modules.BigWorld.EntityHandle", "System.Int32", "System.UInt64&"}, true,
        "hasElement");
    c.inject = MethodShape(c, runtime, kElements, kNamespace, "AliveElementSystem", "InjectElement", "System.Void",
        {"System.Int32", "System.Int32", "System.Int32", "System.Int32", kAdd, "CustomBattleVerifyInfo",
         "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>", "System.Int32",
         "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>", "System.Int32", "System.UInt64", "System.Int32"},
        true, "injectElement");
    c.freeElement = MethodShape(c, runtime, kElements, kNamespace, "AliveElementSystem", "FreeElement",
        "System.Void", {"System.UInt64", "System.Int32"}, true, "freeElement");
    c.heroClass = runtime.FindClassAnyImage(kNamespace, "HeroData");
    c.buffClass = runtime.FindClassAnyImage(kNamespace, "BuffElement");
    c.nullVerify = runtime.FindField(runtime.FindClassAnyImage("", "CustomBattleVerifyInfo"), "s_null");
    const bool verify = c.nullVerify && (api.il2cpp_field_get_flags(c.nullVerify) & 0x10U) &&
        runtime.TypeName(api.il2cpp_field_get_type(c.nullVerify)) == "CustomBattleVerifyInfo";
    if (!verify || !c.heroClass || !c.buffClass) c.bindStatus = CABBIRD_STATUS_V1_NOT_FOUND;
    c.bound = c.getEntity && c.controllingHero && c.entityType && c.checkTarget && c.handleEntity && c.entityValid && c.getProperty && c.getElement &&
        c.hasElement && c.inject && c.freeElement && c.elementConfig && c.elementFree && c.heroClass && c.buffClass && verify;
    return c.bound;
}

enum class OwnerState { Missing, Ready, Failed };
// Resolving through EntityManager each time rejects vanished or recycled entities.
OwnerState ResolveOwner(Context& c, const Runtime& runtime, const Identity& identity, Object*& handle, Object*& data) {
    void* args[]{const_cast<std::int32_t*>(&identity.id)};
    Object* entity{};
    if (!runtime.Invoke(c.getEntity, nullptr, args, &handle)) return OwnerState::Failed;
    if (!handle) return OwnerState::Missing;
    if (!runtime.Invoke(c.handleEntity, handle, nullptr, &entity)) return OwnerState::Failed;
    if (!entity) return OwnerState::Missing;
    bool valid{};
    std::uintptr_t current{};
    Identity observed;
    if (!InvokeValue(runtime, c.entityValid, entity, nullptr, valid)) return OwnerState::Failed;
    if (!valid) return OwnerState::Missing;
    if (!Read(c, reinterpret_cast<std::uintptr_t>(entity), c.entityDataOffset, current)) return OwnerState::Failed;
    if (current != identity.data) return OwnerState::Missing;
    if (!ReadIdentity(c, current, observed)) return OwnerState::Failed;
    if (observed.id != identity.id || observed.index != identity.index || observed.version != identity.version)
        return OwnerState::Missing;
    data = reinterpret_cast<Object*>(current);
    return OwnerState::Ready;
}
bool ResolveCurrentHero(Context& c, const Runtime& runtime, Identity& identity, Object*& handle, Object*& data) {
    Object* entity{};
    bool valid{};
    std::uintptr_t address{};
    if (!runtime.Invoke(c.controllingHero, nullptr, nullptr, &handle) || !handle ||
        !runtime.Invoke(c.handleEntity, handle, nullptr, &entity) || !entity ||
        !InvokeValue(runtime, c.entityValid, entity, nullptr, valid) || !valid ||
        !Read(c, reinterpret_cast<std::uintptr_t>(entity), c.entityDataOffset, address) ||
        !ReadIdentity(c, address, identity)) return false;
    data = reinterpret_cast<Object*>(address);
    return runtime.Functions().il2cpp_class_is_assignable_from(c.heroClass,
        runtime.Functions().il2cpp_object_get_class(data));
}

// Collection methods are resolved from the actual closed generic class, which
// class_from_name cannot resolve. Invoke uses metadata handles, never guessed addresses.
const Method* ObjectMethod(const Runtime& runtime, Object* object, const char* name,
                           const char* result, std::initializer_list<const char*> parameters = {}) {
    if (!object) return nullptr;
    const auto* method = runtime.FindMethodBySignature(runtime.Functions().il2cpp_object_get_class(object), name, parameters);
    std::uint32_t flags{};
    if (!method || runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != result ||
        (runtime.Functions().il2cpp_method_get_flags(method, &flags) & 0x10U)) return nullptr;
    return method;
}
bool ReadField(const Runtime& runtime, Object* object, const char* name, const char* type, void* output) {
    const auto& api = runtime.Functions();
    auto* field = runtime.FindField(api.il2cpp_object_get_class(object), name);
    if (!field || (api.il2cpp_field_get_flags(field) & 0x10U) || runtime.TypeName(api.il2cpp_field_get_type(field)) != type)
        return false;
    api.il2cpp_field_get_value(object, field, output);
    return true;
}
bool ListCount(const Runtime& runtime, Object* list, std::int32_t& count) {
    return InvokeValue(runtime, ObjectMethod(runtime, list, "get_Count", "System.Int32"), list, nullptr, count) &&
        count >= 0;
}
bool ListItem(const Runtime& runtime, Object* list, std::int32_t index, Object*& item) {
    if (!list) return false;
    const auto* method = runtime.FindMethodBySignature(runtime.Functions().il2cpp_object_get_class(list),
        "get_Item", {"System.Int32"});
    void* args[]{&index};
    return method && runtime.Invoke(method, list, args, &item) && item;
}
const Method* ConfigGetter(const Context& c, std::string_view name) {
    const auto found = std::find_if(c.rules.begin(), c.rules.end(), [&](const ConfigProperty& property) {
        return property.name == name;
    });
    return found == c.rules.end() ? nullptr : found->method;
}
bool TargetAllowed(Context& c, const Runtime& runtime, std::int32_t type, std::int64_t mask, bool& allowed) {
    // Entity.Execute bypasses type filtering when the effective mask is zero.
    if (!mask) { allowed = true; return true; }
    void* args[]{&type, &mask};
    return InvokeValue(runtime, c.checkTarget, nullptr, args, allowed);
}
bool ConfigArrayCount(const Runtime& runtime, Object* boxed, std::int32_t& count) {
    const auto* method = ObjectMethod(runtime, boxed, "get_Count", "System.Int32");
    auto* value = boxed ? static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(boxed)) : nullptr;
    return value && InvokeValue(runtime, method, value, nullptr, count) && count >= 0;
}
bool ConfigCount(Context& c, const Runtime& runtime, Object* value, const char* name, std::int32_t& count) {
    c.configReadStage = name;
    Object* boxed{};
    return runtime.Invoke(ConfigGetter(c, name), value, nullptr, &boxed) && ConfigArrayCount(runtime, boxed, count);
}
bool EnumProperty(Context& c, const Runtime& runtime, Object* value, const char* name, std::string& text) {
    c.configReadStage = name;
    Object *boxed{}, *result{};
    if (!runtime.Invoke(ConfigGetter(c, name), value, nullptr, &boxed) || !boxed) return false;
    auto* type = runtime.Functions().il2cpp_type_get_object(runtime.Functions().il2cpp_class_get_type(
        runtime.Functions().il2cpp_object_get_class(boxed)));
    auto* format = runtime.Functions().il2cpp_string_new("G");
    void* args[]{type, boxed, format};
    if (!type || !runtime.Invoke(c.enumName, nullptr, args, &result)) return false;
    text = runtime.ReadString(result).value_or("");
    if (text.empty()) {
        const auto* raw = static_cast<const std::int32_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
        if (!raw) return false;
        text = std::to_string(*raw);
    }
    return true;
}
bool Bind(Context& c, const Runtime& runtime) {
    if (c.extraBound) return true;
    if (!BindBase(c, runtime)) return false;
    auto method = [&](const char* cls, const char* name, const char* result) {
        const auto full = std::string(kNamespace) + "." + cls;
        return MethodShape(c, runtime, full.c_str(), kNamespace, cls, name, result, {});
    };
    c.existing = method("ElementProperty", "get_existElements", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.BaseElement>");
    c.injected = method("ElementProperty", "get_injectedElements", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.BaseElement>");
    c.elementUnique = method("BaseElement", "get_uniqueId", "System.UInt64");
    c.elementName = method("BaseElement", "get_elementName", "System.String");
    c.elementLayers = method("BuffElement", "get_numberLayers", "System.Int32");
    c.elementPaused = method("BaseElement", "get_isPause", "System.Boolean");
    c.elementForever = method("BaseElement", "get_forever", "System.Boolean");
    c.elementElapsed = method("BaseElement", "get_duration", "System.Single");
    c.elementTotal = method("BaseElement", "get_totalTime", "System.Single");
    c.configManager = MethodShape(c, runtime, "Azur.Core.MMap.AzurConfigManager", kConfigNamespace,
        "AzurConfigManager", "get_Instance", "Azur.Core.MMap.AzurConfigManager", {}, true);
    c.resolveType = MethodShape(c, runtime, "System.Type", "System", "Type", "GetType", "System.Type", {"System.String"}, true);
    c.createInstance = MethodShape(c, runtime, "System.Activator", "System", "Activator", "CreateInstance", "System.Object", {"System.Type"}, true);
    c.getConfig = MethodShape(c, runtime, "Lens.Gameplay.Modules.BigWorld.SkillConfigManager", kNamespace,
        "SkillConfigManager", "GetElement", "Azur.Core.MMap.ConfigObject", {"System.Int32"}, true);
    c.configValid = MethodShape(c, runtime, "Azur.Core.MMap.ConfigObject", kConfigNamespace,
        "ConfigObject", "get_isValid", "System.Boolean", {});
    c.readInterface = MethodShape(c, runtime, "Azur.Core.MMap.ConfigInterfaceHelper", kConfigNamespace,
        "ConfigInterfaceHelper", "ReadAsInterface", "Azur.Core.MMap.ConfigInterfaceHandle", {"Azur.Core.MMap.ConfigObject"}, true);
    c.disposeInterface = MethodShape(c, runtime, "Azur.Core.MMap.ConfigInterfaceHandle", kConfigNamespace,
        "ConfigInterfaceHandle", "Dispose", "System.Void", {});
    c.buffName = MethodShape(c, runtime, kBuffConfig, kConfigNamespace, "ConfigTBuffElementParams", "get_elementName", "System.String", {});
    c.buffDescription = MethodShape(c, runtime, kBuffConfig, kConfigNamespace, "ConfigTBuffElementParams", "get_describe", "System.String", {});
    c.buffId = MethodShape(c, runtime, kBuffConfig, kConfigNamespace, "ConfigTBuffElementParams", "get_elementConfigId", "System.Int32", {});
    c.buffConfigClass = runtime.FindClassAnyImage(kConfigNamespace, "ConfigTBuffElementParams");
    c.enumName = MethodShape(c, runtime, "System.Enum", "System", "Enum", "Format", "System.String",
        {"System.Type", "System.Object", "System.String"}, true);
    const char* targetNames[]{"Hero", "Pet", "KiBo", "Mount", "Monster"};
    auto* targetClass = runtime.FindClassAnyImage(kNamespace, "EEntityType");
    for (std::size_t i = 0; i < c.targetTypes.size(); ++i) {
        auto* field = runtime.FindField(targetClass, targetNames[i]);
        if (!field || !(runtime.Functions().il2cpp_field_get_flags(field) & 0x10U) ||
            runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "Lens.Gameplay.Modules.BigWorld.EEntityType") return false;
        runtime.Functions().il2cpp_field_static_get_value(field, &c.targetTypes[i]);
    }
    c.rules = {
        {"affectedEntityTypeData", "System.Int64"},
        {"affectedEntityType", "Lens.Gameplay.Modules.BigWorld.EEntityTypeFilter"},
        {"combineType", "Lens.Gameplay.Modules.BigWorld.ECombineType"}, {"combineNumber", "System.Int32"},
        {"clearType", "Lens.Gameplay.Modules.BigWorld.EElementClearType"},
        {"inheritType", "Lens.Gameplay.Modules.BigWorld.EElementInheritType"},
        {"frequencyType", "Lens.Gameplay.Modules.BigWorld.EElementCountChangedEvent"},
        {"executeTargetType", "Lens.Gameplay.Modules.BigWorld.Config.EExecuteTargetType"},
        {"kiBoApplyType", "Lens.Gameplay.Modules.BigWorld.Config.TElementParams/EKiBoApplyType"},
        {"time", "System.Int32"}, {"maxCount", "System.Int32"}, {"frequency", "System.Int32"},
        {"mutuallyExclusiveId", "System.Int32"}, {"isLasting", "System.Boolean"},
        {"exitBattleClear", "System.Boolean"}, {"inherit", "System.Boolean"},
        {"snapshot", "System.Boolean"}, {"pauseWhenExecutorLeave", "System.Boolean"},
        {"conditionElements", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigConditionElement>"},
        {"injectElementList", "Azur.Core.Collection.ConfigArray<System.Int32>"},
        {"notDelElementList", "Azur.Core.Collection.ConfigArray<System.Int32>"},
        {"injectElementDataList", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.UObjectId>"},
        {"notDelElementDataList", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.UObjectId>"},
        {"baseEffectParams", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigElementEffect>"},
        {"elementEffectsList", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigBuffElementEffect>"},
        {"baseIntParams", "Azur.Core.Collection.ConfigArray<System.Int32>"},
        {"formulaParams", "Azur.Core.MMap.ConfigFormulaParams"}
    };
    for (auto& property : c.rules) {
        const auto getter = "get_" + std::string(property.name);
        // IL2CPP uses a nested-type separator in its reflection names. Validate
        // the complete observed name, without assuming which separator it emits.
        std::string observed;
        if (std::string_view(property.name) == "kiBoApplyType") {
            const auto* candidate = runtime.FindMethodBySignature(c.buffConfigClass, getter.c_str(), {});
            observed = candidate ? runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(candidate)) : "";
            auto normalized = observed;
            for (auto& ch : normalized) if (ch == '/' || ch == '+') ch = '.';
            if (normalized != "Lens.Gameplay.Modules.BigWorld.Config.TElementParams.EKiBoApplyType") return false;
        }
        property.method = MethodShape(c, runtime, kBuffConfig, kConfigNamespace,
            "ConfigTBuffElementParams", getter.c_str(), observed.empty() ? property.type : observed.c_str(), {});
        if (!property.method) return false;
    }
    // Localized display metadata is optional. It never determines native IDs or completeness.
    auto* displayTable = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDBuffInfoTable");
    const auto* display = runtime.FindMethodBySignature(displayTable, "GetData", {"System.Int32", "System.Boolean"});
    std::uint32_t displayFlags{};
    if (display && (runtime.Functions().il2cpp_method_get_flags(display, &displayFlags) & 0x10U) &&
        runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(display)) == "Azur.Gameplay.Table.TDBuffInfo") {
        c.displayData = display;
        c.displayId = MethodShape(c, runtime, "Azur.Gameplay.Table.TDBuffInfo", "Azur.Gameplay.Table", "TDBuffInfo", "get_id", "System.Int32", {});
        constexpr auto lang = "Lens.Gameplay.Modules.BigWorld.Config.LangString";
        c.displayName = MethodShape(c, runtime, "Azur.Gameplay.Table.TDBuffInfo", "Azur.Gameplay.Table", "TDBuffInfo", "get_name", lang, {});
        c.displayDescription = MethodShape(c, runtime, "Azur.Gameplay.Table.TDBuffInfo", "Azur.Gameplay.Table", "TDBuffInfo", "get_desc", lang, {});
        c.displayType = MethodShape(c, runtime, "Azur.Gameplay.Table.TDBuffInfo", "Azur.Gameplay.Table", "TDBuffInfo", "get_type", "System.Int32", {});
        c.langValue = MethodShape(c, runtime, lang, "Lens.Gameplay.Modules.BigWorld.Config", "LangString", "get_value", "System.String", {});
    }
    c.defaultAdd = runtime.FindField(runtime.FindClassAnyImage(kNamespace, "AddElementStruct"), "DEFAULT");
    if (!c.defaultAdd || !(runtime.Functions().il2cpp_field_get_flags(c.defaultAdd) & 0x10U) ||
        runtime.TypeName(runtime.Functions().il2cpp_field_get_type(c.defaultAdd)) != kAdd) return false;
    c.extraBound = c.existing && c.injected && c.elementUnique && c.elementName && c.elementLayers && c.configManager && c.resolveType && c.createInstance &&
        c.getConfig && c.configValid && c.readInterface && c.disposeInterface &&
        c.buffName && c.buffDescription && c.buffId && c.buffConfigClass && c.enumName &&
        c.elementPaused && c.elementForever && c.elementElapsed && c.elementTotal;
    if (c.extraBound) { c.bindStatus = CABBIRD_STATUS_V1_OK; c.mismatchedRva = 0; c.mismatchedEntry = {}; }
    return c.extraBound;
}

enum class ConfigState { Buff, Other, Failed };
bool ReadRules(Context& c, const Runtime& runtime, Object* buff, Entry& entry) {
    const auto scalar = [&](const char* name, auto& value) {
        c.configReadStage = name;
        return InvokeValue(runtime, ConfigGetter(c, name), buff, nullptr, value);
    };
    if (!scalar("affectedEntityTypeData", entry.targetMask) || !scalar("affectedEntityType", entry.editorMask) ||
        !scalar("time", entry.time) || !scalar("maxCount", entry.maxCount) ||
        !scalar("combineNumber", entry.combineNumber) || !scalar("mutuallyExclusiveId", entry.mutuallyExclusive) ||
        !scalar("frequency", entry.frequency) || !scalar("isLasting", entry.lasting) ||
        !scalar("exitBattleClear", entry.exitBattleClear) || !scalar("inherit", entry.inherit) ||
        !scalar("snapshot", entry.snapshot) || !scalar("pauseWhenExecutorLeave", entry.pauseWhenAway)) return false;
    // ParseBase copies affectedEntityTypeData into the effective runtime mask.
    // The editor enum is retained for inspection, not used to guess recipients.
    bool* allowed[]{&entry.heroAllowed, &entry.petAllowed, &entry.kiboAllowed, &entry.mountAllowed, &entry.monsterAllowed};
    c.configReadStage = "CheckAffectedEntityType";
    for (std::size_t i = 0; i < c.targetTypes.size(); ++i)
        if (!TargetAllowed(c, runtime, c.targetTypes[i], entry.targetMask, *allowed[i])) return false;
    if (!EnumProperty(c, runtime, buff, "combineType", entry.combine) ||
        !EnumProperty(c, runtime, buff, "clearType", entry.clear) ||
        !EnumProperty(c, runtime, buff, "inheritType", entry.inheritType) ||
        !EnumProperty(c, runtime, buff, "frequencyType", entry.frequencyType) ||
        !EnumProperty(c, runtime, buff, "executeTargetType", entry.executeTarget) ||
        !EnumProperty(c, runtime, buff, "kiBoApplyType", entry.kiboApply) ||
        !ConfigCount(c, runtime, buff, "conditionElements", entry.conditions) ||
        !ConfigCount(c, runtime, buff, "baseEffectParams", entry.baseEffects) ||
        !ConfigCount(c, runtime, buff, "elementEffectsList", entry.visuals)) return false;
    for (auto name : {"injectElementList", "notDelElementList", "injectElementDataList", "notDelElementDataList"}) {
        std::int32_t count{};
        if (!ConfigCount(c, runtime, buff, name, count)) return false;
        entry.children += count;
    }
    Object* integers{};
    std::int32_t count{};
    c.configReadStage = "baseIntParams";
    if (!runtime.Invoke(ConfigGetter(c, "baseIntParams"), buff, nullptr, &integers) ||
        !ConfigArrayCount(runtime, integers, count)) return false;
    if (count) {
        const auto* item = ObjectMethod(runtime, integers, "get_Item", "System.Int32", {"System.Int32"});
        std::int32_t index{};
        void* args[]{&index};
        if (!InvokeValue(runtime, item, static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(integers)),
            args, entry.chanceFormula)) return false;
    }
    Object* formula{};
    c.configReadStage = "formulaParams";
    if (!runtime.Invoke(ConfigGetter(c, "formulaParams"), buff, nullptr, &formula) || !formula) return false;
    auto* formulaValue = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(formula));
    bool valid{};
    c.configReadStage = "formulaParams.isValidConfig";
    if (!formulaValue || !InvokeValue(runtime, ObjectMethod(runtime, formula, "get_isValidConfig", "System.Boolean"),
        formulaValue, nullptr, valid)) return false;
    if (!valid) return true;
    c.configReadStage = "formulaParams.functions";
    return
        InvokeValue(runtime, ObjectMethod(runtime, formula, "get_function_1", "System.Int32"), formulaValue, nullptr, entry.function1) &&
        InvokeValue(runtime, ObjectMethod(runtime, formula, "get_function_2", "System.Int32"), formulaValue, nullptr, entry.function2);
}
void ReadDisplay(Context& c, const Runtime& runtime, Entry& entry) {
    if (!c.displayData || !c.displayId || !c.displayName || !c.displayDescription || !c.langValue) return;
    bool showErrors = false;
    void* args[]{&entry.id, &showErrors};
    Object* boxed{};
    if (!runtime.Invoke(c.displayData, nullptr, args, &boxed) || !boxed) return;
    auto* value = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(boxed));
    std::int32_t id{};
    if (!value || !InvokeValue(runtime, c.displayId, value, nullptr, id) || id != entry.id) return;
    const auto localized = [&](const Method* getter, std::string& output) {
        Object *lang{}, *text{};
        if (runtime.Invoke(getter, value, nullptr, &lang) && lang && runtime.Invoke(c.langValue, lang, nullptr, &text)) {
            const auto string = runtime.ReadString(text);
            if (string && !string->empty()) output = *string;
        }
    };
    localized(c.displayName, entry.name);
    localized(c.displayDescription, entry.description);
    if (c.displayType) static_cast<void>(InvokeValue(runtime, c.displayType, value, nullptr, entry.displayType));
}
ConfigState ReadBuffObject(Context& c, const Runtime& runtime, Object* config, std::int32_t id, Entry& entry) {
    c.configReadId = id;
    Object* name{};
    auto* value = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(config));
    bool valid{};
    c.configReadStage = "ConfigObject.isValid";
    if (!value || !InvokeValue(runtime, c.configValid, value, nullptr, valid)) return ConfigState::Failed;
    if (!valid) return ConfigState::Other;
    Object* handle{};
    c.configReadStage = "ReadAsInterface";
    void* interfaceArgs[]{value};
    if (!runtime.Invoke(c.readInterface, nullptr, interfaceArgs, &handle) || !handle) return ConfigState::Failed;
    auto* handleValue = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(handle));
    if (!handleValue) return ConfigState::Failed;
    struct Release {
        const Runtime& runtime; const Method* method; Object* value;
        ~Release() { Object* ignored{}; static_cast<void>(runtime.Invoke(method, value, nullptr, &ignored)); }
    } release{runtime, c.disposeInterface, handleValue};
    Object* boxed{};
    c.configReadStage = "ConfigInterfaceHandle._value";
    if (!ReadField(runtime, handle, "_value", "System.Object", &boxed) || !boxed) return ConfigState::Failed;
    if (runtime.Functions().il2cpp_object_get_class(boxed) != c.buffConfigClass) return ConfigState::Other;
    auto* buff = static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(boxed));
    std::int32_t actual{};
    Object* description{};
    c.configReadStage = "Buff.id/name/description";
    if (!buff || !InvokeValue(runtime, c.buffId, buff, nullptr, actual) || actual <= 0 || (id && actual != id) ||
        !runtime.Invoke(c.buffName, buff, nullptr, &name) ||
        !runtime.Invoke(c.buffDescription, buff, nullptr, &description)) return ConfigState::Failed;
    c.configReadId = actual;
    entry = {actual, runtime.ReadString(name).value_or(""), runtime.ReadString(description).value_or("")};
    entry.nativeName = entry.name; entry.nativeDescription = entry.description;
    if (!ReadRules(c, runtime, buff, entry)) return ConfigState::Failed;
    ReadDisplay(c, runtime, entry);
    return ConfigState::Buff;
}
ConfigState ReadBuffConfig(Context& c, const Runtime& runtime, std::int32_t id, Entry& entry) {
    c.configReadId = id; c.configReadStage = "GetElement";
    Object* config{};
    void* args[]{&id};
    if (!runtime.Invoke(c.getConfig, nullptr, args, &config) || !config) return ConfigState::Failed;
    return ReadBuffObject(c, runtime, config, id, entry);
}
bool NativeCatalog(Context& c, const Runtime& runtime, Object*& values) {
    // GetElementInfos is an empty editor catalog in the released JP client.
    // Follow the same UObject index used by ConfigUObjectTable.GetConfigObject.
    const auto& api = runtime.Functions();
    c.configReadStage = "AzurConfigManager.index";
    Object *manager{}, *native{}, *map{}, *title{};
    if (!runtime.Invoke(c.configManager, nullptr, nullptr, &manager) || !manager ||
        !ReadField(runtime, manager, "_azurConfigManagerInRuntime", "Azur.Core.MMap.AzurConfigManagerInRuntime", &native) || !native ||
        !ReadField(runtime, native, "_typeMap", "System.Collections.Generic.Dictionary<System.Type,Azur.Core.MMap.AzurConfigTitleItem>", &map) || !map) return false;
    auto* configClass = runtime.FindClassAnyImage(kConfigNamespace, "ConfigObject");
    auto* uidClass = runtime.FindClassAnyImage(kConfigNamespace, "UObjectId");
    auto* dictionaryClass = runtime.FindClassAnyImage("Azur.Core.Collection", "ConfigDictionary`2");
    if (!configClass || !uidClass || !dictionaryClass) return false;
    auto* configType = api.il2cpp_type_get_object(api.il2cpp_class_get_type(c.buffConfigClass));
    void* titleArgs[]{configType};
    c.configReadStage = "ConfigTBuffElementParams.title";
    if (!runtime.Invoke(ObjectMethod(runtime, map, "get_Item", "Azur.Core.MMap.AzurConfigTitleItem", {"System.Type"}),
        map, titleArgs, &title) || !title) return false;
    std::int32_t pointer{};
    c.configReadStage = "ConfigTBuffElementParams.title.pointer";
    if (!ReadField(runtime, title, "dicPointer", "System.Int32", &pointer) || pointer <= 0) return false;
    // Public reflection supplies the actual closed generic type; no internal
    // IL2CPP layouts, guessed field offsets or hardcoded assembly names.
    const auto qualified = [&](Class* cls) {
        Object* name{};
        auto* type = api.il2cpp_type_get_object(api.il2cpp_class_get_type(cls));
        if (!runtime.Invoke(ObjectMethod(runtime, type, "get_AssemblyQualifiedName", "System.String"), type, nullptr, &name))
            return std::string{};
        return runtime.ReadString(name).value_or("");
    };
    c.configReadStage = "ConfigDictionary.type";
    const auto dictionaryName = qualified(dictionaryClass), uidName = qualified(uidClass), configName = qualified(configClass);
    const auto comma = dictionaryName.find(',');
    if (comma == std::string::npos || uidName.empty() || configName.empty()) return false;
    const auto closedName = dictionaryName.substr(0, comma) + "[[" + uidName + "],[" + configName + "]]" + dictionaryName.substr(comma);
    Object *type{}, *dictionary{}, *ignored{};
    void* typeArgs[]{api.il2cpp_string_new(closedName.c_str())};
    if (!runtime.Invoke(c.resolveType, nullptr, typeArgs, &type) || !type) return false;
    void* createArgs[]{type};
    if (!runtime.Invoke(c.createInstance, nullptr, createArgs, &dictionary) || !dictionary) return false;
    c.configReadStage = "ConfigDictionary.values";
    auto* data = static_cast<Object*>(api.il2cpp_object_unbox(dictionary));
    void* constructorArgs[]{&pointer};
    if (!data || !runtime.Invoke(ObjectMethod(runtime, dictionary, ".ctor", "System.Void", {"System.Int32"}), data, constructorArgs, &ignored) ||
        !runtime.Invoke(ObjectMethod(runtime, dictionary, "get_Values", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigObject>"),
            data, nullptr, &values) || !values) return false;
    c.catalogItem = ObjectMethod(runtime, values, "get_Item", "Azur.Core.MMap.ConfigObject", {"System.Int32"});
    return c.catalogItem && ConfigArrayCount(runtime, values, c.scanCount) && c.scanCount > 0;
}
void EndCatalog(Context& c, const Runtime& runtime) {
    if (c.infos) runtime.Functions().il2cpp_gchandle_free(c.infos);
    c.infos = {};
    c.scanning.store(false);
}
bool CatalogStep(Context& c, const Runtime& runtime) {
    if (c.catalogRequested.exchange(false)) {
        EndCatalog(c, runtime);
        c.catalogFailed.store(false);
        c.building.clear(); c.scanIndex = 0; c.scanCount = 0;
        c.scanned.store(0); c.total.store(0);
        c.configReadId = 0;
        Object* list{};
        if (!NativeCatalog(c, runtime, list)) return false;
        c.infos = runtime.Functions().il2cpp_gchandle_new(list, false);
        c.configReadStage = "ConfigDictionary.GCHandle";
        if (!c.infos) return false;
        c.scanning.store(true); c.total.store(c.scanCount);
    }
    if (!c.infos) return true;
    auto* list = runtime.Functions().il2cpp_gchandle_get_target(c.infos);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
    for (int batch = 0; c.scanIndex < c.scanCount && batch < 32; ++batch) {
        Object* config{};
        c.configReadId = 0; c.configReadStage = "ConfigDictionary.item";
        void* args[]{&c.scanIndex};
        if (!list || !runtime.Invoke(c.catalogItem, static_cast<Object*>(runtime.Functions().il2cpp_object_unbox(list)), args, &config) || !config) return false;
        Entry entry;
        const auto state = ReadBuffObject(c, runtime, config, 0, entry);
        if (state == ConfigState::Failed) return false; // Do not publish a silently incomplete catalog
        if (state == ConfigState::Buff && std::none_of(c.building.begin(), c.building.end(),
            [&](const Entry& old) { return old.id == entry.id; })) {
            // Injection resolves integer IDs through GetElement. Embedded UObject
            // variants must not supply different labels or target rules for that ID.
            Entry canonical;
            const auto resolved = ReadBuffConfig(c, runtime, entry.id, canonical);
            if (resolved == ConfigState::Failed) return false;
            if (resolved == ConfigState::Buff) c.building.push_back(std::move(canonical));
        }
        ++c.scanIndex;
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    c.scanned.store(c.scanIndex);
    if (c.scanIndex == c.scanCount) {
        std::sort(c.building.begin(), c.building.end(), [](const Entry& a, const Entry& b) { return a.id < b.id; });
        c.building.erase(std::unique(c.building.begin(), c.building.end(),
            [](const Entry& a, const Entry& b) { return a.id == b.id; }), c.building.end());
        c.catalog.store(std::make_shared<const std::vector<Entry>>(std::move(c.building)));
        const auto count = std::to_string(c.catalog.load()->size()), total = std::to_string(c.scanCount);
        const std::string_view args[]{count, total};
        const auto message = c.text.Format("log.catalog-ready", "Buff Tools: catalog ready; buffs={0}; elements={1}", args);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
        EndCatalog(c, runtime);
    }
    return true;
}
void LogCatalogFailure(Context& c) {
    const auto id = std::to_string(c.configReadId), index = std::to_string(c.scanIndex), total = std::to_string(c.scanCount);
    const std::string_view args[]{c.configReadStage, id, index, total};
    const auto message = c.text.Format("log.catalog", "Buff Tools: catalog read failed; stage={0}; id={1}; index={2}/{3}", args);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
}
bool ReadBuffs(Context& c, const Runtime& runtime, Object* data, std::vector<NativeBuff>& result) {
    result.clear();
    std::int32_t remaining = kMaxElementRead;
    const auto deadline = std::chrono::steady_clock::now() + kElementReadBudget;
    Object* property{};
    if (!runtime.Invoke(c.getProperty, data, nullptr, &property) || !property) return false;
    for (int pending = 0; pending < 2; ++pending) {
        Object* list{};
        if (!runtime.Invoke(pending ? c.injected : c.existing, property, nullptr, &list)) return false;
        if (!list) continue;
        std::int32_t count{};
        if (!ListCount(runtime, list, count) || count > remaining) return false;
        remaining -= count;
        for (std::int32_t i = 0; i < count; ++i) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            Object* element{};
            if (!ListItem(runtime, list, i, element)) return false;
            if (runtime.Functions().il2cpp_object_get_class(element) != c.buffClass) continue;
            bool free{};
            if (!InvokeValue(runtime, c.elementFree, element, nullptr, free)) return false;
            if (free) continue;
            NativeBuff row;
            Object* name{};
            if (!InvokeValue(runtime, c.elementUnique, element, nullptr, row.unique) ||
                !InvokeValue(runtime, c.elementConfig, element, nullptr, row.config) ||
                !InvokeValue(runtime, c.elementLayers, element, nullptr, row.layers) ||
                !InvokeValue(runtime, c.elementPaused, element, nullptr, row.paused) ||
                !InvokeValue(runtime, c.elementForever, element, nullptr, row.forever) ||
                !InvokeValue(runtime, c.elementElapsed, element, nullptr, row.elapsed) ||
                !InvokeValue(runtime, c.elementTotal, element, nullptr, row.totalTime) ||
                !runtime.Invoke(c.elementName, element, nullptr, &name)) return false;
            if (!row.unique) continue;
            row.name = runtime.ReadString(name).value_or("");
            row.pending = pending != 0;
            if (std::none_of(result.begin(), result.end(), [&](const NativeBuff& old) { return old.unique == row.unique; }))
                result.push_back(std::move(row));
        }
    }
    return true;
}
bool MatchesOwned(Context& c, const Runtime& runtime, Object* element, const OwnedElement& owned, bool& present) {
    present = false;
    if (!element || runtime.Functions().il2cpp_object_get_class(element) != c.buffClass) return true;
    std::uint64_t unique{};
    std::int32_t config{};
    bool free{};
    if (!InvokeValue(runtime, c.elementUnique, element, nullptr, unique) ||
        !InvokeValue(runtime, c.elementConfig, element, nullptr, config) ||
        !InvokeValue(runtime, c.elementFree, element, nullptr, free)) return false;
    present = !free && unique == owned.unique && config == owned.config;
    return true;
}
bool HasOwnedElement(Context& c, const Runtime& runtime, Object* data, const OwnedElement& owned, bool& present) {
    Object *property{}, *element{};
    void* args[]{const_cast<std::uint64_t*>(&owned.unique)};
    if (!runtime.Invoke(c.getProperty, data, nullptr, &property) || !property ||
        !runtime.Invoke(c.getElement, property, args, &element) ||
        !MatchesOwned(c, runtime, element, owned, present)) return false;
    if (present) return true;
    // GetExistByUniqueId covers active instances. Pending instances still need
    // their own check so failed removal never silently drops ownership.
    Object* list{};
    if (!runtime.Invoke(c.injected, property, nullptr, &list)) return false;
    if (!list) return true;
    std::int32_t count{};
    if (!ListCount(runtime, list, count) || count > kMaxElementRead) return false;
    const auto deadline = std::chrono::steady_clock::now() + kElementReadBudget;
    for (std::int32_t i = 0; i < count; ++i) {
        if (std::chrono::steady_clock::now() >= deadline ||
            !ListItem(runtime, list, i, element) || !MatchesOwned(c, runtime, element, owned, present)) return false;
        if (present) return true;
    }
    return true;
}
bool RemoveOwned(Context& c, const Runtime& runtime, const OwnedElement& owned) {
    Object *handle{}, *data{};
    const auto owner = ResolveOwner(c, runtime, owned.owner, handle, data);
    if (owner == OwnerState::Missing) return true;
    if (owner == OwnerState::Failed) return false;
    bool present{};
    if (!HasOwnedElement(c, runtime, data, owned, present)) return false;
    if (!present) return true;
    void* args[]{const_cast<std::uint64_t*>(&owned.unique), const_cast<std::int32_t*>(&owned.owner.id)};
    Object* ignored{};
    return runtime.Invoke(c.freeElement, nullptr, args, &ignored) &&
        HasOwnedElement(c, runtime, data, owned, present) && !present;
}
Result Apply(Context& c, const Runtime& runtime, const Identity& identity, std::int32_t id,
             Object* handle, Object* data, std::vector<NativeBuff>& rows) {
    if (id <= 0) return Result::InvalidId;
    Entry entry;
    const auto config = ReadBuffConfig(c, runtime, id, entry);
    if (config != ConfigState::Buff) return config == ConfigState::Other ? Result::InvalidId : Result::Failed;
    std::int32_t targetType{};
    bool allowed{};
    if (!InvokeValue(runtime, c.entityType, data, nullptr, targetType) ||
        !TargetAllowed(c, runtime, targetType, entry.targetMask, allowed)) return Result::Failed;
    if (!allowed) return Result::WrongTarget;
    std::uint64_t unique{};
    bool present{};
    void* hasArgs[]{handle, &id, &unique};
    if (!InvokeValue(runtime, c.hasElement, nullptr, hasArgs, present)) return Result::Failed;
    if (present || ObserveApplication(rows, id).unique) return Result::Exists;
    // DEFAULT carries layer=1 and duration=-1. duration is initial elapsed time,
    // not an override of the Buff's configured lifetime.
    std::vector<std::uint8_t> add(c.addSize), verify(c.verifySize);
    const auto& api = runtime.Functions();
    api.il2cpp_field_static_get_value(c.defaultAdd, add.data());
    api.il2cpp_field_static_get_value(c.nullVerify, verify.data());
    std::int32_t zero{};
    std::uint64_t zero64{};
    void* args[]{&id, &zero, const_cast<std::int32_t*>(&identity.id), const_cast<std::int32_t*>(&identity.id),
        add.data(), verify.data(), nullptr, &zero, nullptr, &zero, &zero64, &zero};
    Object* ignored{};
    const bool invoked = runtime.Invoke(c.inject, nullptr, args, &ignored);
    // Capture the ID even if a subsequent snapshot fails, so cleanup retains
    // ownership of the native element instead of leaving it behind.
    unique = 0; present = false;
    const bool found = InvokeValue(runtime, c.hasElement, nullptr, hasArgs, present) && present && unique;
    if (found) c.owned.push_back({identity, unique, id});
    if (!ReadBuffs(c, runtime, data, rows)) return Result::Failed;
    const auto observed = ObserveApplication(rows, id);
    if (!observed.unique) return invoked ? Result::Rejected : Result::Failed;
    const OwnedElement owned{identity, observed.unique, id};
    if (!found || unique != observed.unique) c.owned.push_back(owned);
    if (!invoked) {
        if (RemoveOwned(c, runtime, owned)) std::erase_if(c.owned, [&](const OwnedElement& item) {
            return SameOwner(item.owner, owned.owner) && item.unique == owned.unique;
        });
        return Result::Failed;
    }
    return observed.state;
}
void Report(Context& c, Result result) {
    const bool changed = c.reading.result != result;
    c.reading.result = result;
    if (changed && (result == Result::Failed || result == Result::Unavailable || result == Result::Rejected)) {
        const auto resultCode = std::to_string(static_cast<int>(result)), binding = std::to_string(c.bindStatus),
            rva = std::to_string(c.mismatchedRva);
        const std::string_view args[]{resultCode, binding, c.mismatchedEntry, rva};
        const auto detail = c.text.Format("log.detail", "Buff Tools: result={0}; binding={1}; entry={2}; rva={3}", args);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    }
}
CabbirdStatusV1 CABBIRD_CALL GameWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(api->v1);
        if (!RecordSizes(c, runtime, *api) || !Bind(c, runtime)) {
            Report(c, Result::Unavailable);
            c.reading.ready = false;
            c.snapshot.store(std::make_shared<const Reading>(c.reading));
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        Result pollResult{Result::None};
        const auto& player = c.playerFrame;
        Identity identity;
        Object *handle{}, *data{};
        c.reading.ready = (player.flags & CABBIRD_UNITY_PLAYER_V1_VALID) &&
            !(player.flags & CABBIRD_UNITY_PLAYER_V1_IDENTITY_PROXIMITY) &&
            ResolveCurrentHero(c, runtime, identity, handle, data);
        identity.scene = player.generation;
        const Identity current = c.reading.ready ? identity : Identity{};
        if (!SameOwner(current, c.reading.player)) {
            c.reading.effects.clear();
            c.effectIndex = 0;
        }
        c.reading.player = current;
        const auto selected = c.desired.load();
        const std::vector<std::int32_t> empty;
        const auto& ids = selected ? *selected : empty;
        if (selected != c.selection) {
            std::erase_if(c.reading.effects, [&](const EffectState& effect) { return !Contains(ids, effect.id); });
            c.selection = selected;
        }
        for (auto id : ids)
            if (std::none_of(c.reading.effects.begin(), c.reading.effects.end(),
                [&](const EffectState& effect) { return effect.id == id; })) c.reading.effects.push_back({id});
        if (c.retry.exchange(false)) for (auto& effect : c.reading.effects) effect = {effect.id};
        // A hero switch never removes an enabled Buff. Disabled selections are
        // removed across every tracked hero, one instance per poll to bound work.
        const auto disabled = std::find_if(c.owned.begin(), c.owned.end(),
            [&](const OwnedElement& owned) { return !Contains(ids, owned.config); });
        if (disabled != c.owned.end()) {
            if (RemoveOwned(c, runtime, *disabled)) {
                c.owned.erase(disabled);
                if (std::none_of(c.owned.begin(), c.owned.end(),
                    [&](const OwnedElement& owned) { return !Contains(ids, owned.config); })) pollResult = Result::Removed;
            } else {
                std::rotate(disabled, disabled + 1, c.owned.end());
                pollResult = Result::Failed;
            }
        }
        // Forget vanished/recycled old heroes without modifying their effects.
        if (!c.owned.empty()) {
            c.pruneIndex %= c.owned.size();
            const auto& owned = c.owned[c.pruneIndex];
            if (!SameOwner(owned.owner, current)) {
                Object *oldHandle{}, *oldData{};
                if (ResolveOwner(c, runtime, owned.owner, oldHandle, oldData) == OwnerState::Missing)
                    c.owned.erase(c.owned.begin() + c.pruneIndex);
            }
            ++c.pruneIndex;
        }
        c.reading.rows.clear();
        if (c.reading.ready) {
            if (!ReadBuffs(c, runtime, data, c.reading.rows)) {
                c.reading.ready = false;
                pollResult = Result::Failed;
            } else {
                std::erase_if(c.owned, [&](const OwnedElement& owned) {
                    return SameOwner(owned.owner, identity) && std::none_of(c.reading.rows.begin(), c.reading.rows.end(),
                        [&](const NativeBuff& row) { return Owns(owned, identity, row); });
                });
                const auto now = std::chrono::steady_clock::now();
                bool appliedThisPoll = false;
                const auto first = c.effectIndex;
                for (std::size_t step = 0; step < c.reading.effects.size(); ++step) {
                    const auto index = (first + step) % c.reading.effects.size();
                    auto& effect = c.reading.effects[index];
                    const auto observed = ObserveApplication(c.reading.rows, effect.id);
                    if (observed.unique) {
                        const bool owned = std::any_of(c.owned.begin(), c.owned.end(), [&](const OwnedElement& item) {
                            return SameOwner(item.owner, identity) && item.unique == observed.unique && item.config == effect.id;
                        });
                        effect.result = observed.state == Result::Pending ? Result::Pending : (owned ? Result::Added : Result::Exists);
                        continue;
                    }
                    if (effect.result == Result::Pending) effect.result = Result::Rejected;
                    if (effect.result == Result::Rejected || effect.result == Result::InvalidId || effect.result == Result::Failed ||
                        effect.result == Result::WrongTarget ||
                        now < effect.nextApply || appliedThisPoll) continue;
                    effect.result = Apply(c, runtime, identity, effect.id, handle, data, c.reading.rows);
                    effect.nextApply = now + std::chrono::seconds(2);
                    appliedThisPoll = true;
                    c.effectIndex = index + 1;
                    if (pollResult != Result::Failed) pollResult = effect.result;
                }
            }
            if (!CatalogStep(c, runtime)) {
                EndCatalog(c, runtime); c.building.clear(); c.catalogFailed.store(true);
                LogCatalogFailure(c);
            }
            DetailsStep(c, runtime);
        }
        Report(c, pollResult);
        c.reading.owned = c.owned;
        c.snapshot.store(std::make_shared<const Reading>(c.reading));
        return Ok();
    } catch (...) {
        auto& c = *static_cast<Context*>(raw);
        LogOnce(c, 16, "log.update", "Buff Tools: game update failed.");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL CatalogWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    Runtime runtime(api->v1);
    try {
        if (!RecordSizes(c, runtime, *api)) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        if (!CatalogStep(c, runtime)) {
            EndCatalog(c, runtime); c.building.clear(); c.catalogFailed.store(true);
            LogCatalogFailure(c);
            return Status(CABBIRD_STATUS_V1_FAILED);
        }
        DetailsStep(c, runtime);
        return Ok();
    } catch (...) {
        EndCatalog(c, runtime); c.building.clear(); c.catalogFailed.store(true);
        LogCatalogFailure(c);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        // Player demand expires after 250 ms, independently of our Buff polling.
        c.playerFrame = cabbird::plugins::ReadPlayer(c.player);
        const auto now = std::chrono::steady_clock::now();
        const bool requested = c.refresh.exchange(false) || c.retry.load();
        const bool catalogRequested = c.catalogRequested.load();
        const bool detailsRequested = c.detailRequested.load() != 0;
        const auto desired = c.desired.load();
        if (!requested && !catalogRequested && !detailsRequested && !c.visible.load() && c.owned.empty() &&
            (!desired || desired->empty()) && !c.scanning.load() && c.detailTasks.empty()) return;
        if (!requested && (c.scanning.load() || detailsRequested || !c.detailTasks.empty()) && now < c.nextRead) {
            static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, CatalogWork, &c));
            return;
        }
        if (!requested && !c.scanning.load() && now < c.nextRead) return;
        if (!c.extraBound && now < c.nextBind) return;
        c.nextBind = now + std::chrono::seconds(1);
        c.nextRead = now + std::chrono::milliseconds(250);
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, GameWork, &c));
    } catch (...) { LogOnce(c, 16, "log.update", "Buff Tools: game update failed."); }
}
CabbirdStatusV1 CABBIRD_CALL RestoreWork(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime runtime(*api);
        EndCatalog(c, runtime);
        EndDetails(c, runtime);
        for (auto it = c.owned.begin(); it != c.owned.end();) {
            if (!RemoveOwned(c, runtime, *it)) return Status(CABBIRD_STATUS_V1_FAILED);
            it = c.owned.erase(it);
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.running.store(false);
    if (!c.infos && c.detailTasks.empty() && c.owned.empty()) return Ok();
    return c.il2cpp->with_runtime(c.il2cpp->user, RestoreWork, &c);
}

std::string ResultText(Context& c, Result result) {
    switch (result) {
    case Result::Added: return c.text.Text("result.added", "Instance registered; effects follow game conditions");
    case Result::Pending: return c.text.Text("result.pending", "Instance queued; awaiting game processing");
    case Result::Removed: return c.text.Text("result.removed", "Owned Buff removed");
    case Result::Exists: return c.text.Text("result.exists", "This Buff already exists; no duplicate added");
    case Result::Rejected: return c.text.Text("result.rejected", "The game did not retain this Buff; check its source and trigger requirements");
    case Result::InvalidId: return c.text.Text("result.invalid", "Enter a valid Buff element ID");
    case Result::Unavailable: return c.text.Text("result.unavailable", "Buff interface is unavailable for this game build");
    case Result::Failed: return c.text.Text("result.failed", "Buff operation failed; see the runtime log");
    case Result::WrongTarget: return c.text.Text("result.target", "This Buff excludes the hero target type");
    default: return {};
    }
}
std::string Fold(std::string text) {
    for (auto& ch : text) if (static_cast<unsigned char>(ch) < 128) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}
bool Matches(const Entry& entry, std::string query) {
    query = Fold(std::move(query));
    return query.empty() || Fold(entry.name).find(query) != std::string::npos ||
        Fold(entry.description).find(query) != std::string::npos || Fold(entry.nativeName).find(query) != std::string::npos ||
        Fold(entry.nativeDescription).find(query) != std::string::npos || std::to_string(entry.id).find(query) != std::string::npos;
}
const Entry* FindEntry(const std::vector<Entry>* catalog, std::int32_t id) {
    if (!catalog) return nullptr;
    const auto entry = std::lower_bound(catalog->begin(), catalog->end(), id,
        [](const Entry& row, std::int32_t value) { return row.id < value; });
    return entry != catalog->end() && entry->id == id ? &*entry : nullptr;
}
std::string BuffName(Context& c, const std::vector<Entry>* catalog, std::int32_t id) {
    const auto* entry = FindEntry(catalog, id);
    if (entry && !entry->name.empty()) return entry->name;
    const auto value = std::to_string(id);
    return cabbird::plugins::Format(c.text, "buff.unnamed", "Unnamed Buff #{0}", {value});
}
void ToggleId(std::vector<std::int32_t>& ids, std::int32_t id) {
    if (Contains(ids, id)) std::erase(ids, id);
    else if (id > 0) { ids.push_back(id); NormalizeIds(ids); }
}
std::string RuleText(Context& c, std::string_view native) {
    struct Label { std::string_view value; const char *key, *english; };
    const Label labels[]{
        {"None", "rule.none", "None"}, {"0", "rule.none", "None"}, {"All", "rule.all", "All"},
        {"Coexist", "rule.coexist", "Coexist"}, {"MutuallyExclusive", "rule.exclusive", "Mutually exclusive"},
        {"Cover", "rule.cover", "Replace"}, {"Overlying", "rule.stack", "Stack"}, {"Block", "rule.block", "Block"},
        {"Self", "rule.self", "Self as source"}, {"Source", "rule.source", "Original source"},
        {"Rider", "rule.rider", "Rider"}, {"Mount", "rule.mount", "Mount"},
        {"ApplyForToBattle", "rule.battle", "Deployed"}, {"ApplyForKiBoCard", "rule.card", "In hand"},
        {"CauseDmgCount", "rule.cause_damage", "Damage dealt"}, {"AttackCount", "rule.attack", "Attacks"},
        {"ReceiveDmgCount", "rule.receive_damage", "Damage received"}, {"SkillUseCount", "rule.skill", "Skill uses"},
        {"sourceDeadClear", "clear.source_dead", "Source dies"},
        {"sourceExitRiderClear", "clear.rider", "Carrier leaves rider"},
        {"sourceExitBattleFieldClear", "clear.source_leaves", "Source leaves field"},
        {"executorExitBattleFieldClear", "clear.target_leaves", "Target leaves field"},
        {"EnterBattleClear", "clear.enter_battle", "Enter battle"}, {"ExitBattleClear", "clear.exit_battle", "Leave battle"},
        {"BreakClear", "clear.break", "Break"}, {"HitClear", "clear.hit", "Hit"},
        {"ControlClear", "clear.control", "Control"}, {"executorToBattleClear", "clear.deployed", "Target deploys"}
    };
    std::string result;
    while (!native.empty()) {
        const auto end = native.find(", ");
        const auto part = native.substr(0, end);
        const auto label = std::find_if(std::begin(labels), std::end(labels), [&](const Label& row) { return row.value == part; });
        if (!result.empty()) result += " / ";
        result += label == std::end(labels) ? std::string(part) : c.text.Text(label->key, label->english);
        if (end == std::string_view::npos) break;
        native.remove_prefix(end + 2);
    }
    return result;
}
std::string Seconds(float value) {
    char text[48]{};
    std::snprintf(text, sizeof(text), "%.1f", static_cast<double>(value));
    return text;
}
void DrawRules(Context& c, const CabbirdUiServiceV1* ui, const Entry& entry) {
    const auto line = [&](const char* key, const char* english, std::initializer_list<std::string_view> args) {
        ui->text_wrapped(ui->user, StringView(cabbird::plugins::Format(c.text, key, english, args)));
    };
    std::string targets;
    const auto target = [&](bool allowed, const char* key, const char* english) {
        if (!allowed) return;
        if (!targets.empty()) targets += " / ";
        targets += c.text.Text(key, english);
    };
    if (!entry.targetMask) targets = c.text.Text("target.unrestricted", "Unrestricted entity types");
    else {
        target(entry.heroAllowed, "target.hero", "Hero"); target(entry.petAllowed, "target.pet", "Companion");
        target(entry.kiboAllowed, "target.kibo", "Kibo battle entity"); target(entry.mountAllowed, "target.mount", "Mount");
        target(entry.monsterAllowed, "target.monster", "Monster");
        if (targets.empty()) targets = c.text.Text("target.other", "Other entity types");
    }
    line("details.targets", "Allowed type categories: {0}", {targets});
    if (entry.displayType >= 1 && entry.displayType <= 5) {
        const char* keys[]{"nature.buff", "nature.debuff", "nature.stack_buff", "nature.stack_debuff", "nature.property"};
        const char* english[]{"Buff", "Debuff", "Stacking Buff", "Stacking Debuff", "Attribute skill"};
        const auto nature = c.text.Text(keys[entry.displayType - 1], english[entry.displayType - 1]);
        line("details.nature", "Game display category: {0}", {nature});
    }
    if (!entry.heroAllowed) ui->text_wrapped(ui->user, StringView(ResultText(c, Result::WrongTarget)));
    const auto riding = RuleText(c, entry.executeTarget), combine = RuleText(c, entry.combine);
    line("details.riding", "Riding execution: {0}", {riding});
    if (entry.petAllowed || entry.kiboAllowed || entry.mountAllowed) {
        const auto kibo = RuleText(c, entry.kiboApply);
        line("details.kibo", "Kibo deployment / card rule: {0}", {kibo});
    }
    line("details.stack", "Combine: {0}", {combine});
    const auto clear = RuleText(c, entry.clear);
    line("details.clear", "Clear events: {0}", {clear});
    ui->text_wrapped(ui->user, StringView(c.text.Text("details.context",
        "Source: current hero; original skill, Kibo and team requirements still apply")));
    if (!c.settings.showRules) return;
    const auto layers = std::to_string(entry.combineNumber), limit = std::to_string(entry.maxCount);
    line("details.limits", "combineNumber: {0}; maxCount: {1}", {layers, limit});
    const auto time = std::to_string(entry.time), mutual = std::to_string(entry.mutuallyExclusive);
    line("details.time", "Configured time: {0} ms; exclusive group: {1}", {time, mutual});
    const auto conditions = std::to_string(entry.conditions), children = std::to_string(entry.children),
        base = std::to_string(entry.baseEffects), visuals = std::to_string(entry.visuals);
    line("details.branches", "Conditions: {0}; child elements: {1}; base effects: {2}; visuals: {3}",
        {conditions, children, base, visuals});
    const auto chance = std::to_string(entry.chanceFormula), first = std::to_string(entry.function1), second = std::to_string(entry.function2);
    line("details.formulas", "Chance formula reference: {0}; effect functions: {1} / {2}", {chance, first, second});
    const auto frequency = std::to_string(entry.frequency), frequencyType = RuleText(c, entry.frequencyType), inherit = RuleText(c, entry.inheritType);
    line("details.frequency", "Event counter: {0} / {1}; inheritance source: {2}", {frequencyType, frequency, inherit});
    const auto yes = c.text.Text("rule.yes", "Yes"), no = c.text.Text("rule.no", "No");
    line("details.flags", "Lasting: {0}; clear on leaving battle: {1}; pause when away: {2}",
        {entry.lasting ? yes : no, entry.exitBattleClear ? yes : no, entry.pauseWhenAway ? yes : no});
    line("details.inheritance", "Inheritance enabled: {0}; snapshot: {1}", {entry.inherit ? yes : no, entry.snapshot ? yes : no});
    const auto mask = std::to_string(entry.targetMask), editor = std::to_string(entry.editorMask);
    line("details.mask", "Effective type mask: {0}; editor type mask: {1}", {mask, editor});
    if (entry.nativeName != entry.name && !entry.nativeName.empty())
        line("details.native", "Native config name: {0}", {entry.nativeName});
    if (entry.nativeDescription != entry.description && !entry.nativeDescription.empty())
        ui->text_wrapped(ui->user, StringView(entry.nativeDescription));
}
#include "details.hpp"
void DrawContent(Context& c, const CabbirdUiServiceV1* ui) {
    const auto reading = c.snapshot.load();
    const auto catalog = c.catalog.load();
    const auto before = c.settings;
    // Keep localized strings alive through each ABI call; StringView itself is borrowed.
    const auto button = [&](const char* key, const char* english, bool enabled) {
        const auto text = c.text.Text(key, english);
        return ui->button_enabled(ui->user, StringView(text), 0, 0, enabled) != 0;
    };
    if (button("action.catalog", "Read Buff catalog", !c.scanning.load())) c.catalogRequested.store(true);
    ui->same_line(ui->user, 0, -1);
    if (button("action.refresh", "Refresh current Buffs", true)) c.refresh.store(true);
    if (c.scanning.load()) {
        const auto scanned = std::to_string(c.scanned.load()), total = std::to_string(c.total.load());
        ui->text(ui->user, StringView(cabbird::plugins::Format(c.text, "catalog.progress", "Reading: {0}/{1}", {scanned, total})));
    }
    if (c.catalogFailed.load()) ui->text(ui->user, StringView(c.text.Text("catalog.failed", "Buff catalog read failed; retry reading")));
    if (!reading || !reading->ready)
        ui->text(ui->user, StringView(c.text.Text("player.missing", "Enter the world and control a hero")));
    if (reading && (reading->result == Result::Failed || reading->result == Result::Unavailable))
        ui->text_wrapped(ui->user, StringView(ResultText(c, reading->result)));
    ui->text(ui->user, StringView(c.text.Text("enabled.title", "Enabled Buffs")));
    if (button("action.clear", "Disable all Buffs", !c.settings.enabled.empty())) c.settings.enabled.clear();
    ui->same_line(ui->user, 0, -1);
    if (button("action.retry", "Retry unapplied Buffs", !c.settings.enabled.empty())) c.retry.store(true);
    if (!c.settings.enabled.empty()) {
        std::int32_t disable{};
        if (ui->begin_child(ui->user, StringView("enabled-buffs"), 0, 130, 0)) {
            for (auto id : c.settings.enabled) {
                auto state = Result::None;
                if (reading && reading->ready) {
                    const auto effect = std::find_if(reading->effects.begin(), reading->effects.end(),
                        [&](const EffectState& row) { return row.id == id; });
                    if (effect != reading->effects.end()) state = effect->result;
                }
                const auto name = BuffName(c, catalog.get(), id);
                auto status = state == Result::None ? c.text.Text("state.waiting", "Awaiting application") : ResultText(c, state);
                if (reading) {
                    const auto observed = std::find_if(reading->rows.begin(), reading->rows.end(), [&](const NativeBuff& row) {
                        return row.config == id && row.paused;
                    });
                    if (observed != reading->rows.end()) status = c.text.Text("state.paused", "Paused by game rules");
                }
                ui->text_wrapped(ui->user, StringView(cabbird::plugins::Format(c.text, "enabled.row", "{0} - {1}", {name, status})));
                const auto label = c.text.Label("action.disable", "Disable", "disable-" + std::to_string(id));
                if (ui->button_enabled(ui->user, StringView(label), 0, 0, 1)) disable = id;
            }
        }
        ui->end_child(ui->user);
        if (disable) std::erase(c.settings.enabled, disable);
    }
    if (reading) {
        const auto remaining = std::count_if(reading->owned.begin(), reading->owned.end(),
            [&](const OwnedElement& owned) { return !Contains(c.settings.enabled, owned.config); });
        if (remaining) {
            const auto count = std::to_string(remaining);
            ui->text(ui->user, StringView(cabbird::plugins::Format(c.text, "enabled.removing", "Removing instances: {0}", {count})));
        }
    }
    ui->separator(ui->user);
    const auto view = [&](const char* key, const char* english, std::uint32_t value) {
        const auto label = c.text.Text(key, english);
        if (ui->button_selected(ui->user, StringView(label), 0, 0, c.settings.view == value, 1)) {
            c.settings.view = value; c.filteredCatalog.reset();
        }
    };
    view("view.all", "All Buffs", 0); ui->same_line(ui->user, 0, -1);
    view("view.favorites", "Favorites", 1); ui->same_line(ui->user, 0, -1);
    view("view.enabled", "Enabled", 2);
    const auto searchLabel = c.text.Label("settings.search", "Search name / description / ID", "buff-search");
    ui->input_text(ui->user, StringView(searchLabel), c.search.data(), c.search.size(), 0);
    c.settings.search = c.search.data();
    const auto checkbox = [&](const char* key, const char* english, bool& value) {
        int checked = value;
        const auto label = c.text.Text(key, english);
        if (ui->checkbox(ui->user, StringView(label), &checked)) {
            value = checked != 0; c.filteredCatalog.reset();
        }
    };
    checkbox("settings.unnamed", "Include unnamed configurations", c.settings.showUnnamed);
    checkbox("settings.targets", "Include other target types", c.settings.otherTargets);
    if (catalog != c.filteredCatalog || c.settings.search != c.filter) {
        c.filteredCatalog = catalog; c.filter = c.settings.search; c.page = 0; c.matches.clear();
        if (catalog) for (std::size_t i = 0; i < catalog->size(); ++i) {
            const auto& row = (*catalog)[i];
            if (c.settings.view == 1 && !Contains(c.settings.favorites, row.id)) continue;
            if (c.settings.view == 2 && !Contains(c.settings.enabled, row.id)) continue;
            if (c.settings.view == 0 && !c.settings.otherTargets && !row.heroAllowed) continue;
            if (!c.settings.showUnnamed && c.settings.view == 0 && row.name.empty()) continue;
            if (Matches(row, c.filter)) c.matches.push_back(i);
        }
        if (catalog) std::sort(c.matches.begin(), c.matches.end(), [&](std::size_t a, std::size_t b) {
            const auto& first = (*catalog)[a]; const auto& second = (*catalog)[b];
            return first.name != second.name ? first.name < second.name : first.id < second.id;
        });
    }
    if (catalog) {
        const auto found = std::to_string(c.matches.size()), all = std::to_string(catalog->size());
        ui->text(ui->user, StringView(cabbird::plugins::Format(c.text, "catalog.count", "Buffs: {0}/{1}", {found, all})));
        if (c.matches.empty()) ui->text(ui->user, StringView(c.text.Text("catalog.empty", "No matches; change the search or view")));
        constexpr std::size_t pageSize = 20;
        const auto pages = std::max<std::size_t>(1, (c.matches.size() + pageSize - 1) / pageSize);
        c.page = std::min(c.page, pages - 1);
        if (button("page.previous", "Previous", c.page > 0)) --c.page;
        ui->same_line(ui->user, 0, -1);
        if (button("page.next", "Next", c.page + 1 < pages)) ++c.page;
        ui->same_line(ui->user, 0, -1);
        const auto page = std::to_string(c.page + 1), totalPages = std::to_string(pages);
        ui->text(ui->user, StringView(cabbird::plugins::Format(c.text, "page.number", "Page {0}/{1}", {page, totalPages})));
        if (ui->begin_child(ui->user, StringView("buff-catalog"), 0, 200, 0)) {
            const auto end = std::min(c.matches.size(), (c.page + 1) * pageSize);
            for (auto i = c.page * pageSize; i < end; ++i) {
                const auto& row = (*catalog)[c.matches[i]];
                const auto id = std::to_string(row.id);
                // Config names are game data, not UI copy. Keep native text verbatim.
                const auto name = BuffName(c, catalog.get(), row.id) + "  [" + id + "]##buff-" + id;
                if (ui->button_selected(ui->user, StringView(name), -1, 0, c.settings.selected == static_cast<std::uint32_t>(row.id), 1))
                    c.settings.selected = row.id;
            }
        }
        ui->end_child(ui->user);
    }
    checkbox("settings.manual", "Enter an effect ID manually", c.settings.manualId);
    if (c.settings.manualId) {
        const auto label = c.text.Text("settings.id", "Buff element ID");
        ui->input_uint32(ui->user, StringView(label), &c.settings.selected, 1, 100);
        c.settings.selected = std::min(c.settings.selected, static_cast<std::uint32_t>(INT32_MAX));
    }
    if (c.settings.selected) {
        const auto id = static_cast<std::int32_t>(c.settings.selected);
        const auto* entry = FindEntry(catalog.get(), id);
        ui->text_wrapped(ui->user, StringView(BuffName(c, catalog.get(), id)));
        if (entry && !entry->description.empty()) ui->text_wrapped(ui->user, StringView(entry->description));
        else ui->text(ui->user, StringView(c.text.Text("buff.no_description", "No description in the game configuration")));
        ui->text_wrapped(ui->user, StringView(c.text.Text("details.recipient", "Applied to: current controlled hero")));
        const auto details = c.details.load();
        if ((!details || details->id != id) && c.detailRequested.load() != id) c.detailRequested.store(id);
        if (details && details->id == id) {
            for (const auto& line : details->lines) ui->text_wrapped(ui->user, StringView(line));
            if (details->partial) ui->text_wrapped(ui->user, StringView(c.text.Text("details.partial", "Some conditions or linked effects are not fully decoded; shown values do not imply unconditional effects")));
        }
        if (entry) {
            checkbox("settings.rules", "Show detailed native rules", c.settings.showRules);
            DrawRules(c, ui, *entry);
        }
        if (Contains(c.settings.enabled, id)) {
            if (button("action.disable_selected", "Disable selected Buff", true)) ToggleId(c.settings.enabled, id);
        } else if (button("action.enable", "Enable selected Buff", !entry || entry->heroAllowed)) ToggleId(c.settings.enabled, id);
        ui->same_line(ui->user, 0, -1);
        if (Contains(c.settings.favorites, id)) {
            if (button("action.unfavorite", "Remove from favorites", true)) ToggleId(c.settings.favorites, id);
        } else if (button("action.favorite", "Add to favorites", true)) ToggleId(c.settings.favorites, id);
    }
    ui->separator(ui->user);
    checkbox("settings.current", "Show actual hero Buffs", c.settings.showCurrent);
    if (c.settings.showCurrent && reading && reading->ready) {
        if (reading->rows.empty()) ui->text(ui->user, StringView(c.text.Text("current.empty", "No registered Buff instances")));
        if (ui->begin_child(ui->user, StringView("current-buffs"), 0, 180, 0)) {
            for (const auto& row : reading->rows) {
                const auto id = std::to_string(row.config), layers = std::to_string(row.layers);
                const auto state = row.pending ? c.text.Text("state.pending", "Queued") : row.paused ?
                    c.text.Text("state.paused", "Paused by game rules") : c.text.Text("state.active", "Registered");
                const auto* entry = FindEntry(catalog.get(), row.config);
                const auto name = entry && !entry->name.empty() ? entry->name : !row.name.empty() ? row.name : BuffName(c, catalog.get(), row.config);
                ui->text_wrapped(ui->user, StringView(cabbird::plugins::Format(c.text, "current.row", "{0}  {1}  x{2}  {3}", {id, name, layers, state})));
                if (!row.pending) {
                    const auto time = row.forever ? c.text.Text("current.forever", "No native time limit") :
                        cabbird::plugins::Format(c.text, "current.remaining", "Remaining: {0} s", {Seconds(std::max(0.f, row.totalTime - row.elapsed))});
                    ui->text(ui->user, StringView(time));
                }
            }
        }
        ui->end_child(ui->user);
    }
    if (c.settings.enabled != before.enabled) PublishSelection(c);
    if (c.settings != before) {
        c.filteredCatalog.reset();
        if (!c.config.Queue(Json(c.settings))) LogOnce(c, 32, "log.save", "Buff Tools: settings could not be queued for saving.");
    }
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        CabbirdWindowStateV1 state{sizeof(state)};
        const bool open = c.window.id && Succeeded(c.windows->state(c.windows->user, c.window, &state)) && state.open;
        c.visible.store(open);
        if (!open) return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End { Context& c; ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        c.visible.store(visible != 0);
        if (visible) DrawContent(c, ui);
    } catch (...) { LogOnce(c, 64, "log.draw", "Buff Tools: window update failed."); }
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        const auto invocation = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = invocation && invocation.get()->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? invocation.get() : nullptr;
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto* ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        if (!c->core || !c->core->read_memory || !c->core->module_base || !c->core->log ||
            !c->player || !c->player->snapshot || !c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->with_runtime_v2 ||
            !c->metadata || !c->metadata->resolve_method || !c->metadata->resolve_instance_field ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->state || !c->windows->begin || !c->windows->end || !ui ||
            !ui->text || !ui->text_wrapped || !ui->input_text || !ui->input_uint32 || !ui->same_line ||
            !ui->button_enabled || !ui->button_selected || !ui->checkbox || !ui->begin_child || !ui->end_child || !ui->separator)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto profile = LoadProfile(Host(host), "compatibility.profile.json", {"ap", "GameAssembly.dll", "il2cpp", "carolbicsi.buff-tools.v1"});
        if (!profile) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        c->profile = std::move(profile).value();
        c->idOffset = c->profile.Value("dataId", 4096, 4);
        c->indexOffset = c->profile.Value("dataIndex", 4096, 4);
        c->versionOffset = c->profile.Value("dataVersion", 4096, 4);
        c->entityDataOffset = c->profile.Value("entityData", 4096, sizeof(void*));
        c->addSize = c->profile.Value("addSize", 256, 8);
        c->verifySize = c->profile.Value("verifySize", 256, 8);
        if (!c->addSize || !c->verifySize) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto schema = cabbird::plugins::ObjectSchema({
            {"search", {{"type", "string"}, {"maxLength", 127}}},
            {"selected", {{"type", "integer"}, {"minimum", 0}, {"maximum", INT32_MAX}}},
            {"enabled", {{"type", "array"}, {"uniqueItems", true}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", INT32_MAX}}}}},
            {"favorites", {{"type", "array"}, {"uniqueItems", true}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", INT32_MAX}}}}},
            {"view", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
            {"showUnnamed", {{"type", "boolean"}}}, {"manualId", {{"type", "boolean"}}},
            {"showCurrent", {{"type", "boolean"}}}, {"otherTargets", {{"type", "boolean"}}}, {"showRules", {{"type", "boolean"}}}});
        const auto configured = c->config.Bind(host, "buff-tools-settings", schema);
        if (!Succeeded(configured)) return configured;
        try {
            if (const auto json = c->config.Read()) {
                auto settings = json->get<Settings>();
                NormalizeIds(settings.enabled); NormalizeIds(settings.favorites);
                if (settings.search.size() < c->search.size() && settings.selected <= INT32_MAX && settings.view <= 2)
                    c->settings = std::move(settings);
            }
        } catch (...) { LogOnce(*c, 128, "log.load", "Buff Tools: saved settings could not be read; using defaults."); }
        std::copy(c->settings.search.begin(), c->settings.search.end(), c->search.begin());
        PublishSelection(*c);
        const auto status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Buff Tools");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("buff-tools"); spec.title = StringView(title);
        spec.initial_width = 620; spec.initial_height = 780;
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
        if (c.infos || !c.detailTasks.empty() || !c.owned.empty() || !saved) return Status(CABBIRD_STATUS_V1_FAILED);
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

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("carolbicsi.buff-tools"), StringView("Buff Tools"), StringView("CarolBicsi"), StringView("1.0.0"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
