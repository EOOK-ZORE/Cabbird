#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/unity_metadata.h"
#include "cabbird/sdk/config_save_queue.hpp"
#include "player_selection.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {
using cabbird::sdk::Host;
using cabbird::sdk::Ok;
using cabbird::sdk::StringView;
constexpr std::uint32_t kDefaultCount = 10, kMaximumCount = 1024;
constexpr const char* kSettingsId = "damage-replay-settings";
constexpr const char* kSettingsSchema = R"({"type":"object","additionalProperties":false,"required":["enabled","replayCount"],"properties":{"enabled":{"type":"boolean"},"replayCount":{"type":"integer","minimum":1,"maximum":1024},"includeOtherPlayers":{"type":"boolean"},"selfEnabled":{"type":"boolean"},"playerSelections":{"type":"array","maxItems":2,"items":{"type":"object","additionalProperties":false,"required":["playerId","enabled"],"properties":{"playerId":{"type":"integer","minimum":1,"maximum":4294967295},"enabled":{"type":"boolean"}}}}}})";
// These are metadata identities, not version-specific addresses or layouts.
constexpr const char* kAssembly = "Assembly-CSharp.dll";
constexpr const char* kNamespace = "Lens.Gameplay.Modules.BigWorld";
constexpr const char* kOwnerType = "Lens.Gameplay.Modules.BigWorld.AliveElementSystem";
constexpr const char* kElementType = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr const char* kParameterType = "Lens.Gameplay.Modules.BigWorld.DamageElementBase";
constexpr const char* kMethodName = "OnExecuteDamageElement";
constexpr const char* kDamageType = "Lens.Gameplay.Modules.BigWorld.DamageElement";

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdHookServiceV1* g_hook{};
const CabbirdConfigServiceV1* g_config{};
const CabbirdJsonServiceV1* g_json{};
const CabbirdIl2CppServiceV1* g_il2cpp{};
const CabbirdUnityMetadataServiceV1* g_metadata{};
const CabbirdUnityPlayerServiceV1* g_player{};
cabbird::sdk::Localizer g_text;
cabbird::sdk::ConfigSaveQueue g_save;

constexpr std::uint64_t Settings(bool enabled, std::uint32_t count, bool include_other_players = true, bool self_enabled = true) noexcept {
    return count | (static_cast<std::uint64_t>(enabled) << 32U) |
        (static_cast<std::uint64_t>(include_other_players) << 33U) | (static_cast<std::uint64_t>(self_enabled) << 34U);
}
bool Enabled(std::uint64_t value) noexcept { return (value & (std::uint64_t{1} << 32U)) != 0; }
bool IncludeOtherPlayers(std::uint64_t value) noexcept { return (value & (std::uint64_t{1} << 33U)) != 0; }
bool SelfEnabled(std::uint64_t value) noexcept { return (value & (std::uint64_t{1} << 34U)) != 0; }
std::uint32_t Count(std::uint64_t value) noexcept { return static_cast<std::uint32_t>(value); }
std::atomic<std::uint64_t> g_settings{Settings(false, kDefaultCount)}; // Desired settings only.
std::atomic<std::uint64_t> g_effective_settings{Settings(false,kDefaultCount)};
std::mutex g_settings_mutex;
std::unique_ptr<cabbird::plugins::FeatureHotkeys> g_hotkeys;
const CabbirdGameLifecycleServiceV1* g_lifecycle{};
CabbirdGenerationHandleV1 g_cleanup{};
bool g_previous_enabled{}; // Game domain only.
std::atomic_bool g_running{};
std::atomic<int> g_intent{};
std::mutex g_status_mutex;
std::string g_status;
std::uint64_t g_reported_refusals{}; // Game only, once per category and phase/enable cycle.
std::uint32_t g_reported_other_player_reports{}; // Game only: first missing/present local report and remote request per enable cycle.
std::chrono::steady_clock::time_point g_next_bind{}, g_next_roster{};
std::mutex g_selection_mutex;
damage_replay::PlayerRosterReader g_roster_reader;
damage_replay::PlayerRoster g_roster;
std::array<damage_replay::PlayerSelection, 2> g_selections;
std::uint64_t g_roster_generation{};
std::int32_t g_roster_owner{};

struct Layout {
    std::uint32_t source_player{}, source_entity{}, attacker_entity{}, free{}, unique_id{}, element_version{};
    std::uint32_t receiver_entity{}, receiver_version{}, receiver_data{};
    std::uint32_t controlled_entity{}, controlled_player{}, controlled_index{}, controlled_version{};
    std::uint32_t object_class{}, pool_index{}, collision{}, critical{}, cache_enabled{}, cache_position{}, cache_forward{}, performance{};
};
struct Vector3 { float x{}, y{}, z{}; };
struct CollisionInfo { alignas(8) std::array<std::uint8_t, 48> bytes{}; };
// Opaque storage only. Engine SizeOf checks that the managed value needs the
// Windows x64 indirect aggregate ABI and fits this buffer before native calls.
// Marshal.SizeOf describes interop conversion, not this managed value ABI.
struct FightSetInfo { alignas(8) std::array<std::uint8_t, 24> bytes{}; };
struct VerifyInfo { alignas(8) std::array<std::uint8_t, 40> bytes{}; };
static_assert(sizeof(Vector3) == 12 && sizeof(CollisionInfo) == 48 && sizeof(FightSetInfo) == 24 && sizeof(VerifyInfo) == 40);
enum Native : std::size_t { Rent, Free, Copy, Collision, Critical, Cache, Performance, SetRemote, AddHurt, HurtUnique, HurtChange, FindEntity, FightInfo, EnterBattle, ValueSize, MainControl, RemoteAdd, RelatedVerify, SetVerify, AddBuff, BuffUnique, GetVerify, NativeCount };
struct NativeMethod {
    const char* assembly; const char* namespaze; const char* type; const char* name; const char* result;
    std::uint32_t flags; std::array<const char*, 2> parameters; std::size_t count;
};
const std::array<NativeMethod, NativeCount> kNativeMethods{{
    {"AzurFramework.dll", "Lens.Framework", "ClassManager", "Get", "Lens.Framework.IClass", CABBIRD_UNITY_METHOD_V1_STATIC, {"System.Type"}, 1},
    {"AzurFramework.dll", "Lens.Framework", "ClassManager", "Free", "System.Void", CABBIRD_UNITY_METHOD_V1_STATIC, {"Lens.Framework.IClass"}, 1},
    {kAssembly, kNamespace, "BaseElement", "CopyAllDataTo", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"Lens.Gameplay.Modules.BigWorld.IElement&"}, 1},
    {kAssembly, kNamespace, "DamageElementBase", "SetCurrentCollisionInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"Lens.Gameplay.Modules.BigWorld.CollisionInfo"}, 1},
    {kAssembly, kNamespace, "DamageElementBase", "set_criticalRandom", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"System.Int32"}, 1},
    {kAssembly, kNamespace, "DamageElement", "SetAttackerCacheInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"UnityEngine.Vector3", "UnityEngine.Vector3"}, 2},
    {kAssembly, kNamespace, "DamageElement", "SetPerformanceCollisionInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.CollisionInfo>"}, 1},
    {kAssembly, kNamespace, "BaseElement", "set_isRemote", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"System.Boolean"}, 1},
    {kAssembly, "", "BattleService", "AddHurtInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_STATIC, {"Protocal.Cs.HurtInfo"}, 1},
    {"AzurProto.dll", "Protocal.Cs", "HurtInfo", "get_elementuniqueId", "System.UInt64", CABBIRD_UNITY_METHOD_V1_INSTANCE, {}, 0},
    {"AzurProto.dll", "Protocal.Cs", "HurtInfo", "get_hpChange", "System.Int32", CABBIRD_UNITY_METHOD_V1_INSTANCE, {}, 0},
    {kAssembly, kNamespace, "EntityManager", "GetEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", CABBIRD_UNITY_METHOD_V1_STATIC, {"System.Int32"}, 1},
    {kAssembly, kNamespace, "BattleRelationUtil", "GetFightSetInfoByEntity", "Lens.Gameplay.Modules.BigWorld.FightSetInfo", CABBIRD_UNITY_METHOD_V1_STATIC, {"Lens.Gameplay.Modules.BigWorld.EntityHandle"}, 1},
    {kAssembly, "Lens.Gameplay.Modules.Azur", "WorldHelper", "RequestEnterBattle", "System.Boolean", CABBIRD_UNITY_METHOD_V1_STATIC, {"Lens.Gameplay.Modules.BigWorld.FightSetInfo", "Lens.Gameplay.Modules.BigWorld.FightSetInfo"}, 2},
    {"UnityEngine.CoreModule.dll", "Unity.Collections.LowLevel.Unsafe", "UnsafeUtility", "SizeOf", "System.Int32", CABBIRD_UNITY_METHOD_V1_STATIC, {"System.Type"}, 1},
    {kAssembly, kNamespace, "AliveData", "get_isMainControl", "System.Boolean", CABBIRD_UNITY_METHOD_V1_INSTANCE, {}, 0},
    {kAssembly, "", "BuffService", "AddRemoteElement", "System.Void", CABBIRD_UNITY_METHOD_V1_STATIC, {"Lens.Gameplay.Modules.BigWorld.IElement"}, 1},
    {kAssembly, kNamespace, "BaseElement", "CreateRelatedVerifyInfo", "CustomBattleVerifyInfo", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"System.Boolean"}, 1},
    {kAssembly, kNamespace, "BaseElement", "set_elementVerifyInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_INSTANCE, {"CustomBattleVerifyInfo"}, 1},
    {kAssembly, "", "BattleService", "AddBuffInfo", "System.Void", CABBIRD_UNITY_METHOD_V1_STATIC, {"Protocal.Cs.BufChgInfo"}, 1},
    {"AzurProto.dll", "Protocal.Cs", "BufChgInfo", "get_uniqueId", "System.UInt64", CABBIRD_UNITY_METHOD_V1_INSTANCE, {}, 0},
    {kAssembly, kNamespace, "BaseElement", "get_elementVerifyInfo", "CustomBattleVerifyInfo", CABBIRD_UNITY_METHOD_V1_INSTANCE, {}, 0}
}};
struct Compatibility {
    cabbird::sdk::Profile profile;
    Layout layout;
    std::uintptr_t address{};
    std::array<std::uintptr_t, NativeCount> native{};
    bool ready{};
} g_compatibility;
// Game-owned after with_runtime resolves it. Metadata identity is runtime-owned;
// it is compared with the hidden argument, never dereferenced or invoked here.
const CabbirdMethodInfoV1* g_method_identity{};
std::array<const CabbirdMethodInfoV1*, NativeCount> g_native_identity{};
CabbirdIl2CppClassV1* g_damage_class{};
CabbirdIl2CppClassV1* g_hurt_class{};
CabbirdIl2CppClassV1* g_buff_class{};
CabbirdIl2CppObjectV1* g_damage_runtime_type{};
CabbirdIl2CppGCHandleV1 g_type_handle{};
std::atomic<DWORD> g_game_thread{};
bool g_applying{}; // Only the admitted Game thread reads/writes this flag.
struct HookSlot {
    std::uintptr_t original{};
    CabbirdGenerationHandleV1 handle{};
} g_hook_slot, g_hurt_slot, g_buff_slot;
struct ReportObservation {
    std::uint64_t expected_unique{}, last_unique{};
    std::uint32_t reports{}, matched{}, remote_requests{}, remote_matched{};
    std::int64_t hp_change{};
    bool read_failed{}, remote_dispatch{};
};
ReportObservation* g_active_report{}; // Borrowed only during a synchronous Game call.
class ReportScope {
public:
    explicit ReportScope(ReportObservation* current) noexcept : previous_(std::exchange(g_active_report, current)) {}
    ~ReportScope() { g_active_report = previous_; }
private:
    ReportObservation* previous_{};
};

void Publish(const char* key, const char* fallback, std::string_view detail = {}) {
    const std::string_view values[]{detail};
    auto text = g_text.Format(key, fallback, values);
    std::scoped_lock lock(g_status_mutex);
    if (g_status == text) return;
    g_status = std::move(text);
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(g_status));
}
std::string StatusDetail(CabbirdStatusV1 status) {
    const auto code = std::to_string(status.code);
    const std::string message = status.message.data
        ? std::string(status.message.data, status.message.size) : std::string{};
    const std::string_view values[]{code, message};
    return g_text.Format("status.detail", "code {0}: {1}", values);
}
CabbirdByteSpanV1 Bytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}
struct JsonNode {
    CabbirdGenerationHandleV1 handle{};
    ~JsonNode() { if (handle.id) static_cast<void>(g_json->release(g_json->user, handle)); }
};

// Lifecycle only. The registered host schema validates the persisted document;
// parse checks also keep this boundary valid for an external host consumer.
void RestoreSettings() {
    std::size_t size{};
    std::uint32_t version{};
    auto status = g_config->read(g_config->user, StringView(kSettingsId), &version, {}, &size);
    if (status.code == CABBIRD_STATUS_V1_NOT_FOUND) return;
    if ((status.code != CABBIRD_STATUS_V1_OK && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) ||
        version != 1 || size == 0 || size > 4096)
        throw std::runtime_error(StatusDetail(status));
    std::vector<std::uint8_t> bytes(size);
    status = g_config->read(g_config->user, StringView(kSettingsId), &version,
        {bytes.data(), bytes.size()}, &size);
    if (status.code != CABBIRD_STATUS_V1_OK || version != 1 || size > bytes.size())
        throw std::runtime_error(StatusDetail(status));
    JsonNode document, enabled, count;
    status = g_json->parse(g_json->user, {reinterpret_cast<const char*>(bytes.data()), size}, &document.handle);
    if (status.code != CABBIRD_STATUS_V1_OK) throw std::runtime_error(StatusDetail(status));
    std::int32_t enabled_value{};
    double count_value{};
    if (g_json->object_find(g_json->user, document.handle, StringView("enabled"), &enabled.handle).code != CABBIRD_STATUS_V1_OK ||
        g_json->object_find(g_json->user, document.handle, StringView("replayCount"), &count.handle).code != CABBIRD_STATUS_V1_OK ||
        g_json->boolean_value(g_json->user, enabled.handle, &enabled_value).code != CABBIRD_STATUS_V1_OK ||
        g_json->number_value(g_json->user, count.handle, &count_value).code != CABBIRD_STATUS_V1_OK ||
        !std::isfinite(count_value) || std::floor(count_value) != count_value || count_value < 1 || count_value > kMaximumCount)
        throw std::runtime_error("enabled/replayCount failed the registered settings contract");
    // Schema 1 documents written before this option use the default player scope.
    JsonNode other_players;
    std::int32_t other_players_value{1};
    status = g_json->object_find(g_json->user, document.handle, StringView("includeOtherPlayers"), &other_players.handle);
    if (status.code != CABBIRD_STATUS_V1_NOT_FOUND &&
        (status.code != CABBIRD_STATUS_V1_OK ||
         g_json->boolean_value(g_json->user, other_players.handle, &other_players_value).code != CABBIRD_STATUS_V1_OK))
        throw std::runtime_error("includeOtherPlayers failed the registered settings contract");
    JsonNode self, selections;
    std::int32_t self_value{1};
    status = g_json->object_find(g_json->user, document.handle, StringView("selfEnabled"), &self.handle);
    if (status.code != CABBIRD_STATUS_V1_NOT_FOUND &&
        (status.code != CABBIRD_STATUS_V1_OK || g_json->boolean_value(g_json->user, self.handle, &self_value).code != CABBIRD_STATUS_V1_OK))
        throw std::runtime_error("selfEnabled failed the registered settings contract");
    std::array<damage_replay::PlayerSelection, 2> restored;
    status = g_json->object_find(g_json->user, document.handle, StringView("playerSelections"), &selections.handle);
    if (status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
        std::size_t selection_count{};
        if (status.code != CABBIRD_STATUS_V1_OK || g_json->array_size(g_json->user, selections.handle, &selection_count).code != CABBIRD_STATUS_V1_OK || selection_count > restored.size())
            throw std::runtime_error("playerSelections failed the registered settings contract");
        for (std::size_t i{}; i < selection_count; ++i) {
            JsonNode item, id, selected;
            double id_value{};
            std::int32_t selected_value{};
            if (g_json->array_item(g_json->user, selections.handle, i, &item.handle).code != CABBIRD_STATUS_V1_OK ||
                g_json->object_find(g_json->user, item.handle, StringView("playerId"), &id.handle).code != CABBIRD_STATUS_V1_OK ||
                g_json->object_find(g_json->user, item.handle, StringView("enabled"), &selected.handle).code != CABBIRD_STATUS_V1_OK ||
                g_json->number_value(g_json->user, id.handle, &id_value).code != CABBIRD_STATUS_V1_OK ||
                g_json->boolean_value(g_json->user, selected.handle, &selected_value).code != CABBIRD_STATUS_V1_OK ||
                !std::isfinite(id_value) || std::floor(id_value) != id_value || id_value < 1 || id_value > 4294967295.0)
                throw std::runtime_error("player selection failed the registered settings contract");
            restored[i] = {static_cast<std::uint32_t>(id_value), selected_value != 0};
            if (i && restored[0].id == restored[i].id) throw std::runtime_error("player selection identities must be distinct");
        }
    }
    { std::scoped_lock lock(g_selection_mutex); g_selections = restored; }
    g_settings.store(Settings(enabled_value != 0, static_cast<std::uint32_t>(count_value), other_players_value != 0, self_value != 0));
}
bool PeerEnabledLocked(std::uint32_t id, std::uint64_t settings) {
    for (const auto& choice : g_selections) if (choice.id == id) return choice.enabled;
    return IncludeOtherPlayers(settings); // Preserve the old scope for new peers.
}
bool SetPeerEnabled(std::uint32_t id, bool enabled) {
    std::scoped_lock lock(g_selection_mutex);
    const auto present = [&](std::uint32_t value) {
        return std::any_of(g_roster.peers.begin(), g_roster.peers.begin() + g_roster.count,
            [&](const auto& row) { return row.id == value; });
    };
    if (!present(id)) return false; // The row may have left since Render copied it.
    for (auto& choice : g_selections) {
        if (choice.id == id) { choice.enabled = enabled; return true; }
    }
    for (auto& choice : g_selections) {
        if (!choice.id || !present(choice.id)) { choice = {id, enabled}; return true; }
    }
    return false;
}
void Persist(std::uint64_t settings) {
    std::array<damage_replay::PlayerSelection, 2> choices;
    { std::scoped_lock lock(g_selection_mutex); choices = g_selections; }
    auto document = std::string("{\"enabled\":") + (Enabled(settings) ? "true" : "false") +
        ",\"replayCount\":" + std::to_string(Count(settings)) +
        ",\"includeOtherPlayers\":" + (IncludeOtherPlayers(settings) ? "true" : "false") +
        ",\"selfEnabled\":" + (SelfEnabled(settings) ? "true" : "false") + ",\"playerSelections\":[";
    bool separator{};
    for (const auto& choice : choices) {
        if (!choice.id) continue;
        if (separator) document += ',';
        document += "{\"playerId\":" + std::to_string(choice.id) + ",\"enabled\":" + (choice.enabled ? "true" : "false") + "}";
        separator = true;
    }
    document += "]}";
    if (!g_save.Queue(document)) Publish("settings.queue-failed", "Settings could not be queued for saving.");
}

// Lifecycle/Worker only: host-owned package parsing and RVA/entry validation.
void PrepareCompatibility(const Host& services) {
    auto loaded = cabbird::sdk::LoadProfile(services, "compatibility.profile.json",
        {"ap", "GameAssembly.dll", ".text", "damage-replay-v4"});
    if (!loaded) throw std::runtime_error(loaded.error());
    auto profile = std::move(loaded).value();
    // The native call ABI is fixed by CollisionInfo; compatibility data must
    // explicitly agree before this representation is read or passed to the game.
    if (profile.Value("collisionInfoSize", sizeof(CollisionInfo), alignof(CollisionInfo)) != sizeof(CollisionInfo))
        throw std::runtime_error("collisionInfoSize does not match the supported native ABI");
    const auto resolved = cabbird::sdk::ResolveProfileSymbolRva(g_core, profile, "damageEntry");
    if (!resolved) throw std::runtime_error(resolved.error);
    Layout layout;
    layout.source_player = profile.Value("sourcePlayerEntityIdOffset", 4096, alignof(std::int32_t));
    layout.source_entity = profile.Value("sourceEntityIdOffset", 4096, alignof(std::int32_t));
    layout.attacker_entity = profile.Value("attackerEntityIdOffset", 4096, alignof(std::int32_t));
    layout.free = profile.Value("elementFreeOffset", 4096);
    layout.unique_id = profile.Value("elementUniqueIdOffset", 4096, alignof(std::uint64_t));
    layout.element_version = profile.Value("elementVersionOffset", 4096, alignof(std::int32_t));
    layout.receiver_entity = profile.Value("receiverEntityIdOffset", 4096, alignof(std::int32_t));
    layout.receiver_version = profile.Value("receiverVersionOffset", 4096, alignof(std::int32_t));
    layout.controlled_entity = profile.Value("controlledEntityIdOffset", 4096, alignof(std::int32_t));
    layout.controlled_player = profile.Value("controlledPlayerIdOffset", 4096, alignof(std::int32_t));
    layout.controlled_index = profile.Value("controlledObjectIndexOffset", 4096, alignof(std::uint32_t));
    layout.controlled_version = profile.Value("controlledVersionOffset", 4096, alignof(std::int32_t));
    layout.object_class = profile.Value("objectClassOffset", 4096, alignof(std::uintptr_t));
    layout.pool_index = profile.Value("elementPoolIndexOffset", 4096, alignof(std::uint32_t));
    layout.collision = profile.Value("collisionInfoOffset", 4096, alignof(std::uintptr_t));
    layout.critical = profile.Value("criticalRandomOffset", 4096, alignof(std::int32_t));
    layout.cache_enabled = profile.Value("attackerCacheEnabledOffset", 4096);
    layout.cache_position = profile.Value("attackerPositionOffset", 4096, alignof(float));
    layout.cache_forward = profile.Value("attackerForwardOffset", 4096, alignof(float));
    layout.performance = profile.Value("performanceCollisionsOffset", 4096, alignof(std::uintptr_t));
    std::array<std::uintptr_t, NativeCount> native{};
    const char* symbols[]{"rent", "free", "copy", "collision", "critical", "cache", "performance"};
    for (std::size_t i{}; i < std::size(symbols); ++i) {
        const auto entry = cabbird::sdk::ResolveProfileSymbolRva(g_core, profile, symbols[i]);
        if (!entry) throw std::runtime_error(std::string(symbols[i]) + ": " + entry.error);
        native[i] = entry.address;
    }
    g_compatibility = {std::move(profile), layout, resolved.address, native, true};
}

struct IdentityResult {
    const CabbirdMethodInfoV1* method{};
    std::array<const CabbirdMethodInfoV1*, NativeCount> native{};
    CabbirdIl2CppClassV1* damage_class{};
    CabbirdIl2CppClassV1* hurt_class{};
    CabbirdIl2CppClassV1* buff_class{};
    CabbirdIl2CppObjectV1* runtime_type{};
    CabbirdIl2CppGCHandleV1 handle{};
    std::string error;
};
CabbirdStatusV1 Error(std::uint32_t code, std::string_view message) noexcept {
    return {code, 0, {message.data(), message.size()}};
}
CabbirdStatusV1 CABBIRD_CALL ResolveIdentity(void* user, const CabbirdIl2CppApiV1* api) {
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1 || !api->il2cpp_domain_get ||
            !api->il2cpp_domain_get_assemblies || !api->il2cpp_assembly_get_image ||
            !api->il2cpp_image_get_name || !api->il2cpp_class_from_name || !api->il2cpp_class_get_methods ||
            !api->il2cpp_method_get_name || !api->il2cpp_method_get_param_count ||
            !api->il2cpp_method_get_param || !api->il2cpp_type_get_name || !api->il2cpp_free ||
            !api->il2cpp_class_get_type || !api->il2cpp_type_get_object || !api->il2cpp_gchandle_new ||
            !api->il2cpp_runtime_invoke || !api->il2cpp_object_unbox)
            return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "IL2CPP identity query API is incomplete");
        auto* domain = api->il2cpp_domain_get();
        if (!domain) return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "IL2CPP domain is not ready");
        std::size_t count{};
        const auto* assemblies = api->il2cpp_domain_get_assemblies(domain, &count);
        if (!assemblies) return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "IL2CPP assembly enumeration is unavailable");
        CabbirdIl2CppImageV1* image{};
        for (std::size_t index{}; index < count; ++index) {
            if (!assemblies[index]) continue;
            auto* candidate = api->il2cpp_assembly_get_image(assemblies[index]);
            const auto* name = candidate ? api->il2cpp_image_get_name(candidate) : nullptr;
            if (!name || std::strcmp(name, kAssembly) != 0) continue;
            if (image && image != candidate)
                return Error(CABBIRD_STATUS_V1_CONFLICT, "Assembly-CSharp.dll image identity is ambiguous");
            image = candidate;
        }
        if (!image) return Error(CABBIRD_STATUS_V1_NOT_FOUND, "Assembly-CSharp.dll image was not found");
        auto* klass = api->il2cpp_class_from_name(image, kNamespace, "AliveElementSystem");
        if (!klass) return Error(CABBIRD_STATUS_V1_NOT_FOUND,
            "Assembly-CSharp.dll::Lens.Gameplay.Modules.BigWorld.AliveElementSystem was not found");
        const cabbird::sdk::il2cpp::Context runtime(*api);
        const CabbirdMethodInfoV1* selected{};
        void* iterator{};
        while (const auto* method = api->il2cpp_class_get_methods(klass, &iterator)) {
            const auto* name = api->il2cpp_method_get_name(method);
            if (!name || std::strcmp(name, kMethodName) != 0 ||
                api->il2cpp_method_get_param_count(method) != 1 ||
                runtime.TypeName(api->il2cpp_method_get_param(method, 0)) != kParameterType) continue;
            if (selected && selected != method)
                return Error(CABBIRD_STATUS_V1_CONFLICT, "AliveElementSystem.OnExecuteDamageElement method identity is ambiguous");
            selected = method;
        }
        if (!selected) return Error(CABBIRD_STATUS_V1_NOT_FOUND,
            "AliveElementSystem.OnExecuteDamageElement(DamageElementBase) identity was not found");
        auto& result = *static_cast<IdentityResult*>(user);
        result.method = selected;
        for (std::size_t i{}; i < NativeCount; ++i) {
            const auto& spec = kNativeMethods[i];
            auto* owner = runtime.FindClass(spec.assembly, spec.namespaze, spec.type);
            if (!owner) return Error(CABBIRD_STATUS_V1_NOT_FOUND, "fresh replay declaring type was not found in its assembly");
            if (i == HurtUnique) result.hurt_class = owner;
            if (i == BuffUnique) result.buff_class = owner;
            const CabbirdMethodInfoV1* found{};
            void* it{};
            while (const auto* method = api->il2cpp_class_get_methods(owner, &it)) {
                const auto* name = api->il2cpp_method_get_name(method);
                if (!name || std::strcmp(name, spec.name) || api->il2cpp_method_get_param_count(method) != spec.count) continue;
                bool matches = true;
                for (std::size_t p{}; p < spec.count; ++p)
                    matches = matches && runtime.TypeName(api->il2cpp_method_get_param(method, static_cast<std::uint32_t>(p))) == spec.parameters[p];
                if (!matches) continue;
                if (found && found != method) return Error(CABBIRD_STATUS_V1_CONFLICT, "fresh replay method identity is ambiguous");
                found = method;
            }
            if (!found) return Error(CABBIRD_STATUS_V1_NOT_FOUND, "fresh replay method identity was not found");
            result.native[i] = found;
        }
        struct Aggregate { const char* namespaze; const char* name; std::size_t capacity; };
        const Aggregate aggregates[]{{kNamespace, "FightSetInfo", sizeof(FightSetInfo)}, {"", "CustomBattleVerifyInfo", sizeof(VerifyInfo)}};
        for (const auto& aggregate : aggregates) {
            auto* aggregate_class = api->il2cpp_class_from_name(image, aggregate.namespaze, aggregate.name);
            const auto* type = aggregate_class ? api->il2cpp_class_get_type(aggregate_class) : nullptr;
            auto* runtime_type = type ? api->il2cpp_type_get_object(type) : nullptr;
            if (!runtime_type) return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "native aggregate runtime type is not ready");
            void* size_arguments[]{runtime_type};
            CabbirdIl2CppObjectV1* exception{};
            auto* boxed_size = api->il2cpp_runtime_invoke(result.native[ValueSize], nullptr, size_arguments, &exception);
            auto* size_data = boxed_size && !exception ? api->il2cpp_object_unbox(boxed_size) : nullptr;
            std::int32_t value_size{};
            if (size_data) std::memcpy(&value_size, size_data, sizeof(value_size));
            if (value_size <= static_cast<std::int32_t>(sizeof(std::uint64_t)) || value_size > static_cast<std::int32_t>(aggregate.capacity)) {
                result.error = std::string(aggregate.name) + " size validation failed: size=" + std::to_string(value_size) +
                    "; boxed=" + std::to_string(boxed_size != nullptr) + "; exception=" + std::to_string(exception != nullptr);
                return Error(CABBIRD_STATUS_V1_UNAVAILABLE, result.error);
            }
        }
        result.damage_class = api->il2cpp_class_from_name(image, kNamespace, "DamageElement");
        if (!result.damage_class) return Error(CABBIRD_STATUS_V1_NOT_FOUND, "DamageElement type was not found");
        if (g_type_handle) {
            result.runtime_type = g_damage_runtime_type;
            result.handle = g_type_handle;
            return Ok();
        }
        const auto* type = api->il2cpp_class_get_type(result.damage_class);
        result.runtime_type = type ? api->il2cpp_type_get_object(type) : nullptr;
        if (!result.runtime_type) return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "DamageElement runtime type is not ready");
        result.handle = api->il2cpp_gchandle_new(result.runtime_type, true);
        if (!result.handle) return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "DamageElement runtime type could not be retained");
        return Ok();
    } catch (...) { return Error(CABBIRD_STATUS_V1_FAILED, "IL2CPP method identity query failed"); }
}

bool ValidateLiveMetadata() {
    const CabbirdStringViewV1 parameters[]{StringView(kParameterType)};
    const CabbirdUnityMethodRequestV1 request{sizeof(request), CABBIRD_UNITY_METHOD_V1_INSTANCE,
        StringView(g_compatibility.profile.module), StringView(kOwnerType), StringView(kMethodName),
        StringView("System.Void"), parameters, 1};
    CabbirdUnityMethodResultV1 method{sizeof(method)};
    auto status = g_metadata->resolve_method(g_metadata->user, &request, &method);
    if (status.code != CABBIRD_STATUS_V1_OK) {
        Publish("status.method", "Damage method shape unavailable: {0}", StatusDetail(status));
        return false;
    }
    for (std::size_t i{}; i < NativeCount; ++i) {
        const auto& spec = kNativeMethods[i];
        const auto owner = spec.namespaze[0] ? std::string(spec.namespaze) + "." + spec.type : std::string(spec.type);
        const CabbirdStringViewV1 args[]{spec.count ? StringView(spec.parameters[0]) : CabbirdStringViewV1{},
            spec.count == 2 ? StringView(spec.parameters[1]) : CabbirdStringViewV1{}};
        const CabbirdUnityMethodRequestV1 native_request{sizeof(native_request), spec.flags,
            StringView(g_compatibility.profile.module), StringView(owner), StringView(spec.name),
            StringView(spec.result), args, spec.count};
        CabbirdUnityMethodResultV1 native_result{sizeof(native_result)};
        status = g_metadata->resolve_method(g_metadata->user, &native_request, &native_result);
        // Existing profile entries retain their byte/RVA checks. Added methods
        // use the unique, complete live metadata shape and executable address.
        if (status.code != CABBIRD_STATUS_V1_OK ||
            (i < SetRemote && native_result.address != g_compatibility.native[i])) {
            Publish("status.native", "Fresh damage replay method unavailable: {0}", owner + "." + spec.name + "; " + StatusDetail(status));
            return false;
        }
        g_compatibility.native[i] = native_result.address;
    }
    if (method.address != g_compatibility.address) {
        Publish("status.entry", "Damage method entry disagrees with the validated profile.");
        return false;
    }
    struct Field { const char* owner; const char* name; const char* type; std::uint32_t size, offset; };
    const auto& layout = g_compatibility.layout;
    const Field fields[]{
        {kElementType, "p_sourcePlayerEntityID", "System.Int32", sizeof(std::int32_t), layout.source_player},
        {kElementType, "p_sourceEntityID", "System.Int32", sizeof(std::int32_t), layout.source_entity},
        {kElementType, "p_attackerEntityID", "System.Int32", sizeof(std::int32_t), layout.attacker_entity},
        {kElementType, "m_free", "System.Boolean", sizeof(std::uint8_t), layout.free},
        {kElementType, "m_uniqueId", "System.UInt64", sizeof(std::uint64_t), layout.unique_id},
        {kElementType, "<version>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.element_version},
        {kOwnerType, "m_entityId", "System.Int32", sizeof(std::int32_t), layout.receiver_entity},
        {kOwnerType, "<version>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.receiver_version},
        {"Lens.Gameplay.Modules.BigWorld.BaseData", "<entityId>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.controlled_entity},
        {"Lens.Gameplay.Modules.BigWorld.BaseData", "<playerId>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.controlled_player},
        {"Lens.Gameplay.Modules.BigWorld.BaseData", "<objIndex>k__BackingField", "System.UInt32", sizeof(std::uint32_t), layout.controlled_index},
        {"Lens.Gameplay.Modules.BigWorld.BaseData", "<version>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.controlled_version},
        {kElementType, "<objIndex>k__BackingField", "System.UInt32", sizeof(std::uint32_t), layout.pool_index},
        {kParameterType, "<collisionInfo>k__BackingField", "Lens.Gameplay.Modules.BigWorld.CollisionInfo", sizeof(CollisionInfo), layout.collision},
        {kParameterType, "<criticalRandom>k__BackingField", "System.Int32", sizeof(std::int32_t), layout.critical},
        {kParameterType, "useAttackerCacheInfo", "System.Boolean", sizeof(std::uint8_t), layout.cache_enabled},
        {kParameterType, "m_attackerPosition", "UnityEngine.Vector3", sizeof(Vector3), layout.cache_position},
        {kParameterType, "m_attackerForward", "UnityEngine.Vector3", sizeof(Vector3), layout.cache_forward},
        {kParameterType, "performanceCollisionInfos", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.CollisionInfo>", sizeof(std::uintptr_t), layout.performance}};
    for (const auto& field : fields) {
        const CabbirdUnityFieldRequestV1 field_request{sizeof(field_request), field.size,
            StringView(field.owner), StringView(field.name), StringView(field.type)};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        status = g_metadata->resolve_instance_field(g_metadata->user, &field_request, &result);
        if (status.code != CABBIRD_STATUS_V1_OK || result.offset != field.offset) {
            const auto detail = std::string(field.owner) + "." + field.name + "; " + StatusDetail(status);
            Publish("status.field", "Damage identity field disagrees with the profile: {0}", detail);
            return false;
        }
    }
    // Read this field through its complete live metadata contract, with no
    // fixed offset. It is diagnostic evidence only, never an admission gate.
    const CabbirdUnityFieldRequestV1 receiver_data_request{sizeof(receiver_data_request), sizeof(std::uintptr_t),
        StringView(kOwnerType), StringView("m_aliveData"), StringView("Lens.Gameplay.Modules.BigWorld.AliveData")};
    CabbirdUnityFieldResultV1 receiver_data_result{sizeof(receiver_data_result)};
    status = g_metadata->resolve_instance_field(g_metadata->user, &receiver_data_request, &receiver_data_result);
    if (status.code != CABBIRD_STATUS_V1_OK) {
        Publish("status.receiver-data", "Damage receiver metadata unavailable: {0}", StatusDetail(status));
        return false;
    }
    g_compatibility.layout.receiver_data = receiver_data_result.offset;
    IdentityResult identity;
    status = g_il2cpp->with_runtime(g_il2cpp->user, ResolveIdentity, &identity);
    if (status.code != CABBIRD_STATUS_V1_OK) {
        Publish("status.identity", "Damage method identity unavailable: {0}", StatusDetail(status));
        return false;
    }
    g_method_identity = identity.method;
    g_native_identity = identity.native;
    g_damage_class = identity.damage_class; g_hurt_class = identity.hurt_class; g_buff_class = identity.buff_class;
    g_damage_runtime_type = identity.runtime_type;
    g_type_handle = identity.handle;
    g_game_thread.store(GetCurrentThreadId());
    return true;
}

class CallbackLease {
public:
    explicit CallbackLease(CabbirdGenerationHandleV1 hook) noexcept {
        held_ = g_hook->begin_callback(g_hook->user, hook, &lease_).code == CABBIRD_STATUS_V1_OK;
    }
    ~CallbackLease() { if (held_) static_cast<void>(g_hook->end_callback(g_hook->user, lease_)); }
    explicit operator bool() const noexcept { return held_; }
private:
    CabbirdGenerationHandleV1 lease_{};
    bool held_{};
};
template<class T> bool Read(std::uintptr_t object, std::uint32_t offset, T& value) noexcept {
    return object && g_core->read_memory(g_core->user, object + offset,
        {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)}).code == CABBIRD_STATUS_V1_OK;
}
struct Controlled {
    std::uint64_t generation{}, data{};
    std::uint32_t index{};
    std::int32_t version{}, entity{}, player{};
    bool operator==(const Controlled&) const = default;
};
bool ControlledNow(Controlled& controlled) noexcept {
    CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
    if (g_player->snapshot(g_player->user, &snapshot).code != CABBIRD_STATUS_V1_OK ||
        snapshot.struct_size < sizeof(snapshot) || !(snapshot.flags & CABBIRD_UNITY_PLAYER_V1_VALID) ||
        (snapshot.flags & CABBIRD_UNITY_PLAYER_V1_IDENTITY_PROXIMITY) || !snapshot.entity_id) return false;
    const auto& layout = g_compatibility.layout;
    controlled.generation = snapshot.generation;
    controlled.data = snapshot.entity_id;
    return Read(controlled.data, layout.controlled_entity, controlled.entity) && controlled.entity != 0 &&
        Read(controlled.data, layout.controlled_player, controlled.player) &&
        Read(controlled.data, layout.controlled_index, controlled.index) &&
        Read(controlled.data, layout.controlled_version, controlled.version);
}
struct Lifetime {
    std::uint64_t unique_id{};
    std::uint32_t pool_index{};
    std::int32_t element_version{}, receiver_entity{}, receiver_version{};
    bool operator==(const Lifetime&) const = default;
};
struct Source { std::int32_t entity{}, player{}, attacker{}; };
enum class Refusal : unsigned { SourceRead, ForeignSource, ElementRead, ElementFree, ReceiverRead, SelfTarget, Changed, PlayerChanged, CallbackFailed,
    Unsupported, PayloadRead, RentFailed, CopyFailed };
void Refuse(Refusal reason, const Source& source, const Lifetime& lifetime, const Controlled& controlled,
            const char* phase, std::uint32_t repeat) {
    const auto stage_index = std::strcmp(phase, "before_original") == 0 ? 0U :
        std::strcmp(phase, "before_repeat") == 0 ? 1U : std::strcmp(phase, "original") == 0 ? 2U : 3U;
    const auto bit = std::uint64_t{1} << (4U * static_cast<unsigned>(reason) + stage_index);
    if (g_reported_refusals & bit) return;
    g_reported_refusals |= bit;
    const char* key{}; const char* fallback{};
    switch (reason) {
    case Refusal::SourceRead: key = "refusal.source-read"; fallback = "source fields could not be read"; break;
    case Refusal::ForeignSource: key = "refusal.foreign"; fallback = "source is outside the selected player scope"; break;
    case Refusal::ElementRead: key = "refusal.element-read"; fallback = "element lifecycle fields could not be read"; break;
    case Refusal::ElementFree: key = "refusal.element-free"; fallback = "the damage element has finished execution"; break;
    case Refusal::ReceiverRead: key = "refusal.receiver"; fallback = "receiver identity could not be read"; break;
    case Refusal::SelfTarget: key = "refusal.self"; fallback = "the receiver is the controlled player"; break;
    case Refusal::Changed: key = "refusal.changed"; fallback = "the element or receiver lifecycle changed"; break;
    case Refusal::PlayerChanged: key = "refusal.player-changed"; fallback = "controlled player identity changed during the call"; break;
    case Refusal::CallbackFailed: key = "refusal.callback"; fallback = "the damage callback failed"; break;
    case Refusal::Unsupported: key = "refusal.unsupported"; fallback = "this damage element type has no validated replay contract"; break;
    case Refusal::PayloadRead: key = "refusal.payload"; fallback = "the current hit payload could not be read"; break;
    case Refusal::RentFailed: key = "refusal.rent"; fallback = "the game could not rent a fresh damage element"; break;
    case Refusal::CopyFailed: key = "refusal.copy"; fallback = "the game copy did not preserve a fresh active element identity"; break;
    }
    const auto explanation = g_text.Text(key, fallback);
    const std::array<std::string, 6> numbers{std::to_string(source.entity), std::to_string(source.player),
        std::to_string(source.attacker), std::to_string(lifetime.receiver_entity),
        std::to_string(controlled.entity), std::to_string(controlled.player)};
    // Phase identifiers and the loop index are diagnostic data.
    const auto stage = std::string("phase=") + phase + "; repeatIndex=" + std::to_string(repeat);
    const std::string_view values[]{explanation, numbers[0], numbers[1], numbers[2], numbers[3], numbers[4], numbers[5], stage};
    const auto message = g_text.Format("diagnostic.refused",
        "Damage multiplier refused: {0}; source={1}, sourcePlayer={2}, attacker={3}, receiver={4}, controlled={5}, controlledPlayer={6}; {7}", values);
    const auto level = reason == Refusal::ForeignSource || reason == Refusal::SelfTarget || reason == Refusal::PlayerChanged || reason == Refusal::Unsupported ?
        CABBIRD_CORE_LOG_LEVEL_V1_TRACE : CABBIRD_CORE_LOG_LEVEL_V1_WARNING;
    g_core->log(g_core->user, level, StringView(message));
}
bool Snapshot(std::uintptr_t receiver, std::uintptr_t element, Lifetime& lifetime, Refusal& reason) noexcept {
    const auto& layout = g_compatibility.layout;
    std::uint8_t free{};
    reason = Refusal::ElementRead;
    if (!Read(element, layout.free, free)) return false;
    if (free) { reason = Refusal::ElementFree; return false; }
    if (!Read(element, layout.unique_id, lifetime.unique_id) ||
        !Read(element, layout.pool_index, lifetime.pool_index) || !lifetime.pool_index ||
        !Read(element, layout.element_version, lifetime.element_version)) return false;
    reason = Refusal::ReceiverRead;
    return Read(receiver, layout.receiver_entity, lifetime.receiver_entity) && lifetime.receiver_entity != 0 &&
        Read(receiver, layout.receiver_version, lifetime.receiver_version);
}
bool OwnedSource(const Source& source, const Controlled& controlled) noexcept {
    if (source.player != 0)
        return source.player == controlled.entity ||
            (controlled.player != 0 && source.player == controlled.player);
    return source.entity == controlled.entity || source.attacker == controlled.entity;
}
struct RosterJob {
    damage_replay::PlayerRoster value;
    std::string error;
};
CabbirdStatusV1 CABBIRD_CALL ReadRoster(void* raw, const CabbirdIl2CppApiV1* api) {
    auto& job = *static_cast<RosterJob*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "player roster API version is unavailable");
        job.value = g_roster_reader.Read(*api);
        return Ok();
    } catch (const std::exception& error) {
        job.error = error.what();
        return Error(CABBIRD_STATUS_V1_FAILED, job.error);
    } catch (...) { return Error(CABBIRD_STATUS_V1_FAILED, "player roster query failed"); }
}
void RefreshRoster(std::chrono::steady_clock::time_point now) {
    if (now < g_next_roster) return;
    g_next_roster = now + std::chrono::milliseconds(500);
    Controlled controlled;
    RosterJob job;
    auto status = Ok();
    if (ControlledNow(controlled)) status = g_il2cpp->with_runtime(g_il2cpp->user, ReadRoster, &job);
    bool changed{};
    const auto peer_count = job.value.count;
    std::string entities;
    {
        std::scoped_lock lock(g_selection_mutex);
        changed = g_roster.count != job.value.count || g_roster_owner != controlled.player;
        for (std::size_t i{}; i < job.value.count; ++i) {
            const auto& row = job.value.peers[i];
            const auto& old = g_roster.peers[i];
            changed = changed || row.id != old.id || row.player_entity != old.player_entity || row.controlled_entity != old.controlled_entity;
            if (!entities.empty()) entities += ", ";
            entities += std::to_string(row.player_entity) + "/" + std::to_string(row.controlled_entity);
        }
        g_roster = std::move(job.value);
        g_roster_generation = controlled.generation;
        g_roster_owner = controlled.player;
    }
    if (changed && status.code == CABBIRD_STATUS_V1_OK) {
        const auto peers = std::to_string(peer_count);
        const std::string_view values[]{peers, entities};
        const auto message = g_text.Format("diagnostic.players", "Player selection roster: peers={0}; entities={1}", values);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
    }
    if (status.code == CABBIRD_STATUS_V1_FAILED)
        Publish("status.players", "Player selection unavailable: {0}", StatusDetail(status));
}
bool SelectedPeer(std::int32_t source_player, const Controlled& controlled, std::uint64_t settings) {
    std::scoped_lock lock(g_selection_mutex);
    if (g_roster_generation != controlled.generation || g_roster_owner != controlled.player) return false;
    for (std::size_t i{}; i < g_roster.count; ++i) {
        const auto& row = g_roster.peers[i];
        if (source_player == row.player_entity || source_player == row.controlled_entity)
            return PeerEnabledLocked(row.id, settings);
    }
    return false;
}
using DamageFunction = void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t, std::uintptr_t);
template<class Function> Function NativeCall(Native method) noexcept {
    return reinterpret_cast<Function>(g_compatibility.native[method]);
}
std::uintptr_t MethodIdentity(Native method) noexcept { return reinterpret_cast<std::uintptr_t>(g_native_identity[method]); }
// Observe existing local-settlement and remote-request queues without changing
// any report. Native non-generic callers may pass a null hidden MethodInfo.
void ObserveQueue(HookSlot& slot, Native entry, Native unique_getter, CabbirdIl2CppClassV1* expected_class,
                  std::uintptr_t report, std::uintptr_t method_info) {
    try {
        const CallbackLease lease(slot.handle);
        if (!lease) return;
        const auto original = reinterpret_cast<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(slot.original);
        if (!original) return;
        if (GetCurrentThreadId() == g_game_thread.load() && g_running.load() &&
            (!method_info || method_info == MethodIdentity(entry)) && g_active_report &&
            (entry == AddHurt || g_active_report->remote_dispatch)) {
            auto& observation = *g_active_report;
            const bool hurt = entry == AddHurt;
            if (hurt) ++observation.reports;
            else ++observation.remote_requests;
            try {
                CabbirdIl2CppClassV1* klass{};
                if (!Read(report, g_compatibility.layout.object_class, klass) || klass != expected_class)
                    observation.read_failed = true;
                else {
                    observation.last_unique = NativeCall<std::uint64_t(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(unique_getter)(report, MethodIdentity(unique_getter));
                    if (observation.last_unique == observation.expected_unique) {
                        if (hurt) {
                            observation.hp_change += NativeCall<std::int32_t(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(HurtChange)(report, MethodIdentity(HurtChange));
                            ++observation.matched;
                        } else ++observation.remote_matched;
                    }
                }
            } catch (...) { observation.read_failed = true; }
        }
        original(report, method_info);
    } catch (...) {}
}
void CABBIRD_CALL HurtDetour(std::uintptr_t report, std::uintptr_t method_info) {
    ObserveQueue(g_hurt_slot, AddHurt, HurtUnique, g_hurt_class, report, method_info);
}
void CABBIRD_CALL BuffDetour(std::uintptr_t report, std::uintptr_t method_info) {
    ObserveQueue(g_buff_slot, AddBuff, BuffUnique, g_buff_class, report, method_info);
}
// A received teammate hit has already passed the attacker's hit checks.
// OnExecuteDamageElement calls BeforeExecute for a remote receiver, which
// refuses a non-controlled attacker before AddRemoteElement can be reached.
// Queue the extra hit through that native serializer, preserving attribution.
void PrepareRemoteReplay(std::uintptr_t element, const VerifyInfo& parent) {
    // CopyAllDataTo does not copy elementVerifyInfo. Restore the received
    // hit's value before asking the game to allocate a related child record.
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, const VerifyInfo*, std::uintptr_t)>(SetVerify)(element, &parent, MethodIdentity(SetVerify));
    VerifyInfo verify;
    using Related = VerifyInfo*(CABBIRD_CALL*)(VerifyInfo*, std::uintptr_t, bool, std::uintptr_t);
    NativeCall<Related>(RelatedVerify)(&verify, element, true, MethodIdentity(RelatedVerify));
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, const VerifyInfo*, std::uintptr_t)>(SetVerify)(element, &verify, MethodIdentity(SetVerify));
}
// EnemyUnit.OnEntityTakenDmg registers the attacked fight set against the
// attacker's fight set. Register the local participant through that same helper
// before replaying a teammate's hit; never synthesize a local damage record.
// WorldHelper owns relation checks, enemy-camp checks and request cooldowns.
bool RequestLocalBattle(const Controlled& controlled, const Lifetime& lifetime) {
    using Find = std::uintptr_t(CABBIRD_CALL*)(std::int32_t, std::uintptr_t);
    const auto player = NativeCall<Find>(FindEntity)(controlled.entity, MethodIdentity(FindEntity));
    const auto receiver = NativeCall<Find>(FindEntity)(lifetime.receiver_entity, MethodIdentity(FindEntity));
    if (!player || !receiver) return false;
    FightSetInfo target_info, player_info;
    using Fight = FightSetInfo*(CABBIRD_CALL*)(FightSetInfo*, std::uintptr_t, std::uintptr_t);
    NativeCall<Fight>(FightInfo)(&target_info, receiver, MethodIdentity(FightInfo));
    NativeCall<Fight>(FightInfo)(&player_info, player, MethodIdentity(FightInfo));
    return NativeCall<bool(CABBIRD_CALL*)(const FightSetInfo*, const FightSetInfo*, std::uintptr_t)>(EnterBattle)(
        &target_info, &player_info, MethodIdentity(EnterBattle));
}
std::int32_t ReceiverMainControl(std::uintptr_t receiver) {
    std::uintptr_t data{};
    if (!Read(receiver, g_compatibility.layout.receiver_data, data) || !data) return -1;
    return NativeCall<bool(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(MainControl)(data, MethodIdentity(MainControl)) ? 1 : 0;
}
void ReportEvidence(const Source& source, const Lifetime& lifetime, std::uint32_t extra_calls, bool entry_requested, std::int32_t receiver_main_control,
                    const ReportObservation& original, const ReportObservation& extra) {
    const auto detail = std::string("originalUniqueId=") + std::to_string(original.expected_unique) +
        "; originalMatched=" + std::to_string(original.matched) + "; lastReportUniqueId=" + std::to_string(extra.last_unique) +
        "; readFailed=" + std::to_string(original.read_failed || extra.read_failed) +
        "; enterBattleRequested=" + std::to_string(entry_requested) +
        "; receiverMainControl=" + std::to_string(receiver_main_control) +
        "; remoteRequests=" + std::to_string(extra.remote_requests) + "; matchingRemoteRequests=" + std::to_string(extra.remote_matched);
    const std::array<std::string, 7> numbers{std::to_string(source.player), std::to_string(lifetime.receiver_entity),
        std::to_string(extra_calls), std::to_string(original.reports), std::to_string(extra.reports),
        std::to_string(extra.matched), std::to_string(extra.hp_change)};
    const std::string_view values[]{numbers[0], numbers[1], numbers[2], numbers[3], numbers[4], numbers[5], numbers[6], detail};
    const auto message = g_text.Format("diagnostic.other-player-reports",
        "Other-player replay evidence: sourcePlayer={0}, receiver={1}, extraCalls={2}, originalReports={3}, extraReports={4}, matchingReports={5}, extraHpChange={6}; {7}", values);
    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
}
// This owns only a new ClassManager.Get result which has not been submitted to
// AliveElementSystem. CopyTo may register its fresh ID with a parent; the game's
// pool reset and parent lifetime checks handle cancellation of that new child.
// Once submitted, the receiver can retain/free it and this owner is released.
class PendingElement {
public:
    PendingElement() = default;
    explicit PendingElement(std::uintptr_t value) : value_(value) {}
    PendingElement(const PendingElement&) = delete;
    PendingElement& operator=(const PendingElement&) = delete;
    PendingElement(PendingElement&& other) noexcept { Take(other); }
    PendingElement& operator=(PendingElement&& other) noexcept {
        Reset(); Take(other); return *this;
    }
    ~PendingElement() { Reset(); }
    std::uintptr_t Get() const noexcept { return value_; }
    std::uintptr_t Release() noexcept { return std::exchange(value_, 0); }
    void PoolIdentity(std::uint32_t index, std::int32_t version) noexcept { index_ = index; version_ = version; }
    void CopyStarted() noexcept { copied_ = true; }
    void ElementIdentity(std::uint64_t unique) noexcept { unique_ = unique; }
private:
    void Take(PendingElement& other) noexcept {
        value_ = std::exchange(other.value_, 0); index_ = other.index_; version_ = other.version_;
        unique_ = other.unique_; copied_ = other.copied_;
    }
    void Reset() noexcept {
        if (const auto value = Release()) {
            // Parent cleanup can end/recycle a pending child during the original
            // hit. Cancellation must never free that parent's replacement object.
            const auto& layout = g_compatibility.layout;
            std::uint32_t index{}; std::int32_t version{};
            if (!index_ || !Read(value, layout.pool_index, index) || index != index_ ||
                !Read(value, layout.element_version, version) || version != version_) return;
            if (copied_) {
                std::uint8_t free{}; std::uint64_t unique{};
                if (!unique_ || !Read(value, layout.free, free) || free ||
                    !Read(value, layout.unique_id, unique) || unique != unique_) return;
            }
            try { NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(Free)(value, MethodIdentity(Free)); }
            catch (...) {}
        }
    }
    std::uintptr_t value_{};
    std::uint32_t index_{};
    std::int32_t version_{};
    std::uint64_t unique_{};
    bool copied_{};
};
struct HitPayload {
    VerifyInfo verify;
    CollisionInfo collision;
    std::int32_t critical{};
    std::uint8_t cache{};
    Vector3 position, forward;
    std::uintptr_t performance{};
};
bool ReadPayload(std::uintptr_t element, HitPayload& payload) noexcept {
    const auto& layout = g_compatibility.layout;
    return Read(element, layout.collision, payload.collision) && Read(element, layout.critical, payload.critical) &&
        Read(element, layout.cache_enabled, payload.cache) && Read(element, layout.cache_position, payload.position) &&
        Read(element, layout.cache_forward, payload.forward) && Read(element, layout.performance, payload.performance);
}
PendingElement CopyFresh(std::uintptr_t receiver, std::uintptr_t source, const HitPayload& payload,
                         const Lifetime& source_lifetime, Lifetime& lifetime, Refusal& refusal, bool local_execution) {
    refusal = Refusal::RentFailed;
    auto rented = NativeCall<std::uintptr_t(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(Rent)(
        reinterpret_cast<std::uintptr_t>(g_damage_runtime_type), MethodIdentity(Rent));
    if (!rented || rented == source) return {};
    PendingElement pending(rented);
    const auto& layout = g_compatibility.layout;
    CabbirdIl2CppClassV1* klass{};
    std::uint32_t index{}; std::int32_t version{};
    if (!Read(rented, layout.object_class, klass) || klass != g_damage_class ||
        !Read(rented, layout.pool_index, index) || !index || !Read(rented, layout.element_version, version)) return {};
    pending.PoolIdentity(index, version);
    refusal = Refusal::CopyFailed;
    auto destination = rented;
    pending.CopyStarted();
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t*, std::uintptr_t)>(Copy)(source, &destination, MethodIdentity(Copy));
    if (destination != rented) return {};
    std::uint64_t unique{};
    if (!Read(rented, layout.unique_id, unique)) return {};
    pending.ElementIdentity(unique);
    // CopyAllDataTo preserves isRemote, which skips damage calculation. The
    // additional copy must enter local execution; leave the original network
    // element and its attribution untouched. Element-sync ownership is not a
    // precondition here: the game's damage path owns its reporting decisions.
    if (local_execution)
        NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, bool, std::uintptr_t)>(SetRemote)(rented, false, MethodIdentity(SetRemote));
    // Use game setters for value types containing managed references and for
    // hit inputs which the game's configuration-oriented CopyTo omits.
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, const CollisionInfo*, std::uintptr_t)>(Collision)(rented, &payload.collision, MethodIdentity(Collision));
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, std::int32_t, std::uintptr_t)>(Critical)(rented, payload.critical, MethodIdentity(Critical));
    if (payload.cache) NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, const Vector3*, const Vector3*, std::uintptr_t)>(Cache)(
        rented, &payload.position, &payload.forward, MethodIdentity(Cache));
    NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t, std::uintptr_t)>(Performance)(rented, payload.performance, MethodIdentity(Performance));
    Refusal ignored{};
    if (!Snapshot(receiver, rented, lifetime, ignored) || lifetime.unique_id == 0 ||
        lifetime.unique_id == source_lifetime.unique_id || lifetime.element_version != version ||
        lifetime.pool_index != index ||
        lifetime.receiver_entity != source_lifetime.receiver_entity || lifetime.receiver_version != source_lifetime.receiver_version) return {};
    return pending;
}
void CABBIRD_CALL DamageDetour(std::uintptr_t receiver, std::uintptr_t element, std::uintptr_t method_info) {
    try {
        const CallbackLease lease(g_hook_slot.handle);
        if (!lease) return;
        const auto original = reinterpret_cast<DamageFunction>(g_hook_slot.original);
        if (!original) return;
        const auto settings = g_effective_settings.load();
        if (!g_running.load() || !Enabled(settings) || GetCurrentThreadId() != g_game_thread.load() ||
            method_info != reinterpret_cast<std::uintptr_t>(g_method_identity) || g_applying || Count(settings) == 1) {
            original(receiver, element, method_info); return;
        }
        struct Guard { Guard() { g_applying = true; } ~Guard() { g_applying = false; } } guard;
        bool original_called{};
        Source source; Lifetime before; Controlled controlled;
        const char* phase = "before_original"; std::uint32_t repeat_index{};
        try {
            if (!ControlledNow(controlled)) { original_called = true; original(receiver, element, method_info); return; }
            Refusal refusal = Refusal::SourceRead;
            const auto& layout = g_compatibility.layout;
            bool replayable = Read(element, layout.source_entity, source.entity) &&
                Read(element, layout.source_player, source.player) && Read(element, layout.attacker_entity, source.attacker);
            const bool other_player = replayable && !OwnedSource(source, controlled);
            if (replayable && (other_player ? !source.player || !SelectedPeer(source.player, controlled, settings) : !SelfEnabled(settings))) {
                refusal = Refusal::ForeignSource; replayable = false;
            }
            if (replayable) replayable = Snapshot(receiver, element, before, refusal);
            if (replayable && before.receiver_entity == controlled.entity) { refusal = Refusal::SelfTarget; replayable = false; }
            CabbirdIl2CppClassV1* klass{};
            if (replayable && (!Read(element, layout.object_class, klass) || klass != g_damage_class)) {
                refusal = Refusal::Unsupported; replayable = false;
            }
            HitPayload payload;
            if (replayable && !ReadPayload(element, payload)) { refusal = Refusal::PayloadRead; replayable = false; }
            if (replayable && other_player) {
                using Get = VerifyInfo*(CABBIRD_CALL*)(VerifyInfo*, std::uintptr_t, std::uintptr_t);
                NativeCall<Get>(GetVerify)(&payload.verify, element, MethodIdentity(GetVerify));
            }
            Lifetime pending_lifetime;
            auto pending = replayable ? CopyFresh(receiver, element, payload, before, pending_lifetime, refusal, other_player) : PendingElement{};
            if (replayable && !pending.Get()) replayable = false;
            const auto receiver_main_control = replayable && other_player ? ReceiverMainControl(receiver) : -1;
            const auto complete_category = receiver_main_control == 0 ? 8U : 2U;
            const bool observe = replayable && other_player && !(g_reported_other_player_reports & complete_category);
            ReportObservation original_report, extra_report;
            original_report.expected_unique = before.unique_id;
            std::uint32_t extra_calls{};
            original_called = true; phase = "original";
            {
                const ReportScope report_scope(observe ? &original_report : nullptr);
                original(receiver, element, method_info);
            }
            if (!replayable) { Refuse(refusal, source, before, controlled, "before_original", 0); return; }
            bool entry_requested{};
            if (other_player) {
                Controlled current;
                Lifetime waiting;
                if (ControlledNow(current) && current == controlled &&
                    Snapshot(receiver, pending.Get(), waiting, refusal) && waiting == pending_lifetime)
                    entry_requested = RequestLocalBattle(controlled, before);
            }
            // Entering battle can run game story/lifecycle work. The loop reads
            // player and element identities again after that call before damage.
            for (std::uint32_t repeat = 1; repeat < Count(settings) && g_running.load() && Enabled(g_effective_settings.load()); ++repeat) {
                phase = "before_repeat"; repeat_index = repeat;
                Controlled current;
                if (!ControlledNow(current) || !(current == controlled)) { Refuse(Refusal::PlayerChanged, source, before, controlled, phase, repeat); break; }
                Lifetime after;
                if (!Snapshot(receiver, pending.Get(), after, refusal)) { Refuse(refusal, source, after, controlled, phase, repeat); break; }
                if (!(after == pending_lifetime)) { Refuse(Refusal::Changed, source, after, controlled, phase, repeat); break; }
                const auto settlement = other_player ? ReceiverMainControl(receiver) : 1;
                if (settlement < 0) { Refuse(Refusal::ReceiverRead, source, after, controlled, phase, repeat); break; }
                const bool forward = other_player && settlement == 0;
                // Remote serialization skips ExecuteDamageElement, so it does
                // not allocate that path's fresh battle index. Use the game's
                // related-record builder for every extra remote request.
                if (forward) PrepareRemoteReplay(pending.Get(), payload.verify);
                // Copy the next input while the current input is still active.
                // No damage call or copy consumes an element after ExecuteEnd.
                Lifetime next_lifetime;
                auto next = repeat + 1 < Count(settings) ? CopyFresh(receiver, pending.Get(), payload, after, next_lifetime, refusal, false) : PendingElement{};
                const bool copy_failed = repeat + 1 < Count(settings) && !next.Get();
                phase = "repeat";
                extra_report.expected_unique = after.unique_id;
                extra_report.remote_dispatch = forward;
                {
                    const ReportScope report_scope(observe ? &extra_report : nullptr);
                    if (forward)
                        NativeCall<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(RemoteAdd)(pending.Get(), MethodIdentity(RemoteAdd));
                    else original(receiver, pending.Release(), method_info);
                }
                // AddRemoteElement retains protocol objects, not this input.
                // pending recycles the serialized pool input when advancing.
                ++extra_calls;
                if (copy_failed) { Refuse(refusal, source, after, controlled, "before_repeat", repeat + 1); break; }
                pending = std::move(next); pending_lifetime = next_lifetime;
            }
            if (observe) {
                const auto category = extra_report.matched ? 2U : extra_report.remote_matched ? 8U : receiver_main_control == 0 ? 4U : 1U;
                if (!(g_reported_other_player_reports & category)) {
                    g_reported_other_player_reports |= category;
                    ReportEvidence(source, before, extra_calls, entry_requested, receiver_main_control, original_report, extra_report);
                }
            }
        } catch (...) {
            Refuse(Refusal::CallbackFailed, source, before, controlled, phase, repeat_index);
            if (!original_called) original(receiver, element, method_info);
        }
    } catch (...) {}
}
bool ReleaseHook(HookSlot& slot) {
    if (!slot.handle.id) return true;
    const auto status = g_hook->release(g_hook->user, slot.handle);
    if (status.code != CABBIRD_STATUS_V1_OK && status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
        Publish("status.hook", "Damage hook operation failed: {0}", StatusDetail(status));
        return false;
    }
    // release (or host PreStop) disables the hook and drains its generation.
    slot = {};
    return true;
}
bool InstallHook() {
    if (g_hook_slot.handle.id) return true;
    if (!g_compatibility.ready || !ValidateLiveMetadata()) return false;
    if (!g_hurt_slot.handle.id) {
        const CabbirdHookRequestV1 observation{sizeof(observation), CABBIRD_HOOK_V1_FUNCTION,
            g_compatibility.native[AddHurt], reinterpret_cast<void*>(&HurtDetour), StringView("cabbird.damage-replay.reports")};
        const auto status = g_hook->create(g_hook->user, &observation, &g_hurt_slot.original, &g_hurt_slot.handle);
        if (status.code != CABBIRD_STATUS_V1_OK) {
            Publish("status.hook", "Damage hook operation failed: {0}", StatusDetail(status));
            return false;
        }
    }
    if (!g_buff_slot.handle.id) {
        const CabbirdHookRequestV1 observation{sizeof(observation), CABBIRD_HOOK_V1_FUNCTION,
            g_compatibility.native[AddBuff], reinterpret_cast<void*>(&BuffDetour), StringView("cabbird.damage-replay.remote-requests")};
        const auto status = g_hook->create(g_hook->user, &observation, &g_buff_slot.original, &g_buff_slot.handle);
        if (status.code != CABBIRD_STATUS_V1_OK) {
            Publish("status.hook", "Damage hook operation failed: {0}", StatusDetail(status));
            static_cast<void>(ReleaseHook(g_hurt_slot));
            return false;
        }
    }
    const CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION, g_compatibility.address,
        reinterpret_cast<void*>(&DamageDetour), StringView("cabbird.damage-replay")};
    const auto status = g_hook->create(g_hook->user, &request, &g_hook_slot.original, &g_hook_slot.handle);
    if (status.code != CABBIRD_STATUS_V1_OK) {
        Publish("status.hook", "Damage hook operation failed: {0}", StatusDetail(status));
        static_cast<void>(ReleaseHook(g_buff_slot));
        static_cast<void>(ReleaseHook(g_hurt_slot));
        return false;
    }
    return true;
}
bool RemoveHook() {
    const bool damage_removed = ReleaseHook(g_hook_slot);
    const bool observation_removed = ReleaseHook(g_hurt_slot);
    const bool forwarding_removed = ReleaseHook(g_buff_slot);
    if (!damage_removed || !observation_removed || !forwarding_removed) return false;
    g_method_identity = nullptr;
    g_game_thread.store(0);
    return true;
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void*) noexcept {
    try {
        const bool holds=g_hotkeys->ReleaseHolds();
        g_effective_settings.store(Settings(false,Count(g_settings.load())));
        g_running.store(false);
        const bool removed=RemoveHook();
        return holds && removed ? Ok() : Error(CABBIRD_STATUS_V1_FAILED,"damage multiplier Game cleanup failed");
    } catch (...) {return {CABBIRD_STATUS_V1_FAILED,0,{}};}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) {
    if (!host || !context) return Error(CABBIRD_STATUS_V1_INVALID_ARGUMENT, "host/context is missing");
    *context = nullptr;
    try {
        const Host services(host);
        g_core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        g_hook = services.Query<CabbirdHookServiceV1>(CABBIRD_HOOK_SERVICE_V1_ID).get();
        g_config = services.Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        g_json = services.Query<CabbirdJsonServiceV1>(CABBIRD_JSON_SERVICE_V1_ID).get();
        g_il2cpp = services.Query<CabbirdIl2CppServiceV1>(CABBIRD_IL2CPP_SERVICE_V1_ID).get();
        g_metadata = services.Query<CabbirdUnityMetadataServiceV1>(CABBIRD_UNITY_METADATA_SERVICE_V1_ID).get();
        g_player = services.Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        if (!g_core || g_core->struct_size < sizeof(*g_core) || !g_core->log || !g_core->read_memory || !g_core->module_base ||
            !g_ui || g_ui->struct_size < sizeof(*g_ui) || !g_ui->begin_window || !g_ui->end_window ||
            !g_ui->checkbox || !g_ui->input_uint32 ||
            !g_hook || g_hook->struct_size < sizeof(*g_hook) || !g_hook->create || !g_hook->release ||
            !g_hook->begin_callback || !g_hook->end_callback ||
            !g_config || g_config->struct_size < sizeof(*g_config) || !g_config->register_schema || !g_config->read || !g_config->write_atomic ||
            !g_json || g_json->struct_size < sizeof(*g_json) || !g_json->parse || !g_json->release ||
            !g_json->object_find || !g_json->boolean_value || !g_json->number_value || !g_json->array_size || !g_json->array_item ||
            !g_il2cpp || g_il2cpp->struct_size < sizeof(*g_il2cpp) || !g_il2cpp->with_runtime || !g_il2cpp->release_handles ||
            !g_metadata || g_metadata->struct_size < sizeof(*g_metadata) || !g_metadata->resolve_method || !g_metadata->resolve_instance_field ||
            !g_player || g_player->struct_size < offsetof(CabbirdUnityPlayerServiceV1, snapshot) + sizeof(g_player->snapshot) || !g_player->snapshot)
            return Error(CABBIRD_STATUS_V1_UNAVAILABLE, "required damage multiplier service is unavailable");
        g_lifecycle=services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        if (!g_lifecycle || g_lifecycle->struct_size<sizeof(*g_lifecycle) || !g_lifecycle->register_stop_cleanup || !g_lifecycle->unregister_stop_cleanup)
            return Error(CABBIRD_STATUS_V1_UNAVAILABLE,"Game cleanup service is unavailable");
        g_hotkeys=std::make_unique<cabbird::plugins::FeatureHotkeys>();
        g_cleanup={};g_previous_enabled=false;
        g_text = cabbird::sdk::Localizer(host);
        g_save.Bind(host, g_config, kSettingsId, 1);
        g_settings.store(Settings(false, kDefaultCount));
        g_running.store(false); g_intent.store(0);
        g_hook_slot = {}; g_hurt_slot = {}; g_buff_slot = {}; g_active_report = nullptr;
        g_compatibility = {}; g_method_identity = nullptr; g_native_identity = {};
        g_damage_class = nullptr; g_hurt_class = nullptr; g_buff_class = nullptr; g_damage_runtime_type = nullptr; g_type_handle = nullptr;
        g_game_thread.store(0); g_applying = false; g_status.clear();
        g_reported_refusals = 0; g_reported_other_player_reports = 0; g_next_bind = {}; g_next_roster = {};
        g_roster_reader = {}; g_roster = {}; g_selections = {}; g_roster_generation = 0; g_roster_owner = 0;
        CabbirdGenerationHandleV1 registration{};
        auto status = g_config->register_schema(g_config->user, StringView(kSettingsId), 1,
            Bytes(kSettingsSchema), &registration);
        if (status.code != CABBIRD_STATUS_V1_OK) return status;
        try { RestoreSettings(); }
        catch (const std::exception& error) {
            Publish("settings.restore-failed", "Saved settings could not be restored: {0}", error.what());
        }
        try { PrepareCompatibility(services); }
        catch (const std::exception& error) { Publish("status.profile", "Compatibility profile unavailable: {0}", error.what()); }
        g_effective_settings.store(g_settings.load());
        status=g_hotkeys->Bind(host,g_text,{{
            "enabled", "settings.enabled", "Enabled",
            [] {return Enabled(g_settings.load());},
            [](bool value,bool transient) {
                constexpr auto mask=std::uint64_t{1}<<32U;
                if (!transient) {
                    std::scoped_lock lock(g_settings_mutex);
                    const auto desired=(g_settings.load()&~mask)|(value?mask:0);
                    g_settings.store(desired);Persist(desired);
                }
                auto effective=g_effective_settings.load();
                g_effective_settings.store((effective&~mask)|(value?mask:0));
            }, {}, {}
        }});
        if (!cabbird::sdk::Succeeded(status)) return status;
        status=g_lifecycle->register_stop_cleanup(g_lifecycle->user,Cleanup,nullptr,&g_cleanup);
        if (!cabbird::sdk::Succeeded(status)) return status;
        *context = &g_settings;
        return Ok();
    } catch (...) { return Error(CABBIRD_STATUS_V1_FAILED, "damage multiplier load failed"); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) {
    g_running.store(true);
    if (Enabled(g_settings.load())) g_intent.store(1);
    return Ok();
}
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    try {
        g_running.store(false); g_intent.store(0);
        const bool removed = RemoveHook();
        const bool hotkeys_saved=g_hotkeys->Stop();
        const bool settings_saved=g_save.Flush(); // Lifecycle, after the host drains Worker callbacks.
        const bool saved=hotkeys_saved && settings_saved;
        if (!removed) return Error(CABBIRD_STATUS_V1_FAILED, "damage multiplier hook did not drain");
        if (g_type_handle) {
            const auto status = g_il2cpp->release_handles(g_il2cpp->user, &g_type_handle, 1);
            if (status.code != CABBIRD_STATUS_V1_OK) return status;
            g_type_handle = nullptr; g_damage_class = nullptr; g_hurt_class = nullptr; g_buff_class = nullptr; g_damage_runtime_type = nullptr;
        }
        if(g_cleanup.id) {
            const auto status=g_lifecycle->unregister_stop_cleanup(g_lifecycle->user,g_cleanup);
            if(status.code!=CABBIRD_STATUS_V1_OK && status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;
            g_cleanup={};
        }
        return saved ? Ok() : Error(CABBIRD_STATUS_V1_FAILED, "damage multiplier settings did not save");
    } catch (...) { return Error(CABBIRD_STATUS_V1_FAILED, "damage multiplier stop failed"); }
}
void CABBIRD_CALL Unload(void*) {
    try {
        g_save.Reset();
        g_hotkeys.reset();g_lifecycle=nullptr;g_cleanup={};
        g_core = nullptr; g_ui = nullptr; g_hook = nullptr; g_config = nullptr;
        g_json = nullptr; g_il2cpp = nullptr; g_metadata = nullptr; g_player = nullptr;
        g_compatibility = {}; g_text = {}; g_status.clear();
    } catch (...) {}
}
void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        g_effective_settings.store(g_settings.load());
        static_cast<void>(g_hotkeys->Update());
        const bool enabled=Enabled(g_effective_settings.load());
        if (enabled!=g_previous_enabled) {g_previous_enabled=enabled;g_intent.store(enabled?1:2);}
        if (g_compatibility.ready) RefreshRoster(std::chrono::steady_clock::now());
        const auto intent = g_intent.exchange(0);
        if (intent == 1) { g_reported_refusals = 0; g_reported_other_player_reports = 0; g_next_bind = {}; }
        if (!Enabled(g_effective_settings.load())) {
            if (g_hook_slot.handle.id || g_hurt_slot.handle.id || g_buff_slot.handle.id) static_cast<void>(RemoveHook());
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!g_hook_slot.handle.id && g_compatibility.ready && now >= g_next_bind) {
            g_next_bind = now + std::chrono::milliseconds(500);
            static_cast<void>(InstallHook());
        }
    } catch (...) {
        try { Publish("status.update-failed", "Damage multiplier could not apply the requested operation."); }
        catch (...) {}
    }
}
void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) {g_hotkeys->CancelCapture();return;}
        const auto title = g_text.Label("window.title", "Damage Multiplier", "cabbird.damage-replay");
        int open = 1;
        const cabbird::sdk::UiWindow window(ui, title, &open);
        if (!window) {g_hotkeys->CancelCapture();return;}
        std::scoped_lock settings_lock(g_settings_mutex);
        auto settings = g_settings.load();
        int enabled = Enabled(settings) ? 1 : 0;
        const auto enabled_label = g_text.Text("settings.enabled", "Enabled");
        const bool toggled = ui->checkbox(ui->user, StringView(enabled_label), &enabled) != 0;
        int self_enabled = SelfEnabled(settings) ? 1 : 0;
        const auto self_label = g_text.Text("settings.self", "Self");
        bool scope_edited = ui->checkbox(ui->user, StringView(self_label), &self_enabled) != 0;
        damage_replay::PlayerRoster roster;
        std::array<int, 2> selected{};
        {
            std::scoped_lock lock(g_selection_mutex);
            roster = g_roster;
            for (std::size_t i{}; i < roster.count; ++i) selected[i] = PeerEnabledLocked(roster.peers[i].id, settings) ? 1 : 0;
        }
        for (std::size_t i{}; i < roster.count; ++i) {
            const auto& row = roster.peers[i];
            const auto identity = std::to_string(row.display_id ? row.display_id : row.id);
            const std::string_view unnamed_values[]{identity};
            const auto name = row.name.empty() ? g_text.Format("settings.player-unnamed", "Player {0}", unnamed_values) : row.name;
            const std::string_view values[]{name, identity};
            const auto label = g_text.Format("settings.player", "{0} ({1})", values) + "###damage-player-" + std::to_string(row.id);
            if (ui->checkbox(ui->user, StringView(label), &selected[i]))
                scope_edited = SetPeerEnabled(row.id, selected[i] != 0) || scope_edited;
        }
        auto count = Count(settings);
        const auto count_label = g_text.Text("settings.count", "Total calls per damage event");
        const bool edited = ui->input_uint32(ui->user, StringView(count_label), &count, 1, 10) != 0;
        if (toggled || scope_edited || edited) {
            count = (std::max)(1U, (std::min)(count, kMaximumCount));
            settings = Settings(enabled != 0, count, IncludeOtherPlayers(settings), self_enabled != 0);
            g_settings.store(settings);
            Persist(settings);
            if (toggled) g_intent.store(enabled ? 1 : 2);
        }
        g_hotkeys->Draw(ui);
    } catch (...) {if(g_hotkeys)g_hotkeys->CancelCapture();}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.damage-replay"), StringView("Damage Multiplier"), StringView("Cabbird"),
        StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
