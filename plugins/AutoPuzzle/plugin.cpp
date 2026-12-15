#include "cabbird/plugin_support/automation.hpp"
#include "playable_units.hpp"
#include "cabbird/plugin_support/exploration_status.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_method_hook.h"
#include "puzzle_range.hpp"

#include <unordered_map>
#include <unordered_set>

namespace {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using sdk::StringView;
using sdk::Succeeded;
constexpr auto kId = "cabbird.auto-puzzle";
constexpr auto kGraph = "Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.Graph";
constexpr auto kNode = "Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.Node";
constexpr auto kFlow = "Lens.Gameplay.Modules.BigWorld.FlowCanvas.Flow";
constexpr auto kOutput = "Lens.Gameplay.Modules.BigWorld.FlowCanvas.FlowOutput";
constexpr auto kPushBox = "Azur.Gameplay.WorldPlayable.PushBox.PushBox";
constexpr auto kBoxState = "Azur.Gameplay.WorldPlayable.PushBox.EPbState";
constexpr auto kJigsaw = "Azur.Gameplay.UI.ModulePlayableJigsawPuzzleMain";
// Runtime identifiers, matched exactly, not localized UI strings.
constexpr const char* kNodes[]{
    "Azur.Gameplay.Graph.Blueprint.PuzzleTriggerNode",
    "Azur.Gameplay.Graph.Blueprint.PuzzleMutualExclusionPlayableNode",
    "Azur.Gameplay.Graph.Blueprint.PuzzleTurntableControllerDevice",
    "Azur.Gameplay.Graph.Blueprint.PuzzleGuaranteeNode"
};
struct Settings {
    int enabled{}, repairs{};
    float distance{3.f}, puzzleDistance{200.f};
    std::array<int, 6> features{1, 1, 1, 1, 1, 1};
    int unitAuto{1}, unitClaim{1}, selectedPlayable{}, selectedWorldmap{};
    float unitDelay{1.8f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, repairs, distance, puzzleDistance, features,
    unitAuto, unitClaim, selectedPlayable, selectedWorldmap, unitDelay)
Json Schema() {
    auto schema = ObjectSchema({{"enabled", ToggleSchema()}, {"repairs", ToggleSchema()},
        {"distance", NumberSchema(1, 20)}, {"puzzleDistance", NumberSchema(1, 200)}, {"features", ArraySchema(6, ToggleSchema())},
        {"unitAuto", ToggleSchema()}, {"unitClaim", ToggleSchema()}, {"unitDelay", NumberSchema(0.2, 8)},
        {"selectedPlayable", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2147483647}}},
        {"selectedWorldmap", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2147483647}}}});
    schema["required"] = {"enabled", "repairs", "distance", "puzzleDistance", "features"};
    return schema;
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Toggle(s.repairs) && Range(s.distance, 1, 20) && Range(s.puzzleDistance, 1, 200) &&
        std::all_of(s.features.begin(), s.features.end(), Toggle) && Toggle(s.unitAuto) && Toggle(s.unitClaim) &&
        Range(s.unitDelay, 0.2, 8) && s.selectedPlayable >= 0 && s.selectedWorldmap >= 0;
}
bool RepairAction(std::string_view name) {
    return name == "Azur.Gameplay.World.WorldInteract.RepairWorldItemAction" ||
        name == "Azur.Gameplay.World.WorldInteract.ChangeUnitStateAction";
}
struct Triggered { CabbirdIl2CppGCHandleV1 handle{}, graph{}; bool retain{}; };
struct GraphInventory {
    std::uint32_t graphs{}, nodes{};
    std::array<std::uint32_t, 4> matches{};
    bool operator==(const GraphInventory&) const = default;
};
struct UnitAction { std::string action; int id{}; };
struct UnitModel { Json state = Json::object(); };
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    sdk::Localizer text;
    ConfigStore config;
    Settings settings, effective;
    std::mutex settingsMutex;
    FeatureHotkeys hotkeys;
    ExplorationStatus exploration;
    std::atomic<std::shared_ptr<const Settings>> options;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    CabbirdGenerationHandleV1 window{};
    Metadata methods;
    auto_puzzle::playables::Units units;
    std::vector<std::uint32_t> excludedPlayableTypes;
    ULONGLONG nextUnitSnapshot{};
    std::atomic_bool unitRefresh{true};
    std::atomic<std::shared_ptr<const UnitAction>> unitAction;
    std::atomic<std::shared_ptr<const UnitModel>> unitModel;
    std::array<Class*, 4> nodeClasses{};
    Class* graphAssignable{};
    std::unordered_map<Class*, bool> graphAssignableCache;
    std::atomic<ULONGLONG> unitUiVisibleUntil{};
    GraphInventory inventory;
    bool inventoryReported{};
    std::uint32_t diagnosticTicks{};
    Interactions interactions;
    auto_puzzle::PuzzleRange puzzleRange;
    ULONGLONG nextRange{};
    float reportedDistance{};
    std::size_t reportedExtended{};
    CabbirdUnityMethodHookInfoV1 pushBox{sizeof(pushBox)};
    const Method* boxUpdateMethod{};
    cabbird::plugins::native::Cache boxCache;
    std::int32_t boxStarted{};
    std::atomic<DWORD> gameThread{};
    std::atomic<bool> running{}, boxFault{};
    std::atomic<std::uint32_t> boxesCompleted{};
    std::vector<Triggered> triggered;
    CabbirdIl2CppGCHandleV1 jigsaw{};
    ULONGLONG jigsawOpened{}, next{}, nextRepair{};
    std::int32_t jigsawId{};
    std::mutex logMutex;
    std::array<std::string, 8> failures;
};
std::atomic<Context*> g_active{};
std::uintptr_t g_boxOriginal{};
void Log(Context& c, std::string_view message) {
    const auto line = std::string("Auto Puzzle: ") + std::string(message);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(line));
}
void Failure(Context& c, std::size_t feature, std::string_view reason) noexcept {
    try {
        std::scoped_lock lock(c.logMutex);
        if (c.failures[feature] == reason) return;
        c.failures[feature] = reason;
        constexpr const char* labels[]{"trigger", "fire altars", "turntable", "guarantee", "push box", "jigsaw", "repair", "runtime"};
        const auto message = std::string("Auto Puzzle: UNAVAILABLE: ") + labels[feature] + ": " + std::string(reason);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
    } catch (...) {}
}
template<class Action> bool Attempt(Context& c, std::size_t feature, Action action) {
    try { action(); return true; }
    catch (const std::exception& e) { Failure(c, feature, e.what()); }
    catch (...) { Failure(c, feature, "Unexpected Game callback failure"); }
    return false;
}
auto_puzzle::playables::Options UnitOptions(const Settings& settings) {
    return {settings.enabled && settings.unitAuto, settings.unitClaim != 0, settings.puzzleDistance, settings.unitDelay};
}
void UnitsTick(Context& c, cabbird::plugins::native::Runtime& runtime, const Settings& settings) {
    const auto action = c.unitAction.exchange(nullptr);
    const auto refresh = c.unitRefresh.exchange(false);
    const auto player = ReadPlayer(c.player);
    c.units.Observe(player.generation, PlayerValid(player));
    if (!PlayerValid(player)) { c.unitModel.store(nullptr); return; }
    auto options = UnitOptions(settings);
    options.automatic = options.automatic && !c.exploration.Busy();
    const auto position = auto_puzzle::playables::Vec3{static_cast<float>(player.position[0]),
        static_cast<float>(player.position[1]), static_cast<float>(player.position[2])};
    try {
        if (action && !c.units.Action(runtime, options, position, action->action, action->id, GetTickCount64()))
            Log(c, "No eligible playable accepted the requested action");
        c.units.Tick(runtime, options, position, GetTickCount64());
        const auto now = GetTickCount64();
        const bool ui_visible = now <= c.unitUiVisibleUntil.load(std::memory_order_relaxed);
        if (action || refresh || (ui_visible && now >= c.nextUnitSnapshot)) {
            c.nextUnitSnapshot = now + 1000;
            auto model = std::make_shared<UnitModel>();
            model->state = c.units.Snapshot(runtime, options, position);
            c.unitModel.store(std::move(model));
        }
    } catch (...) { c.unitModel.store(nullptr); throw; }
}
void QueueUnitAction(Context& c, const char* action, int id = 0) {
    c.unitAction.store(std::make_shared<UnitAction>(UnitAction{action, id}));
}
CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    std::vector<FeatureHotkeys::Entry> entries;
    const auto toggle = [&](const char* id, const char* key, const char* english, int Settings::*field) {
        entries.push_back({id, key, english,
            [&c, field] { std::scoped_lock lock(c.settingsMutex); return c.settings.*field != 0; },
            [&c, field](bool value, bool transient) {
                c.effective.*field = value ? 1 : 0;
                if (transient) return;
                std::scoped_lock lock(c.settingsMutex); c.settings.*field = value ? 1 : 0;
                c.options.store(std::make_shared<const Settings>(c.settings));
                Require(c.config.Queue(Json(c.settings)), "Puzzle hotkey settings could not be queued");
            }, {}, {}});
    };
    toggle("world.auto-puzzle", "settings.enabled", "Enable auto puzzle", &Settings::enabled);
    toggle("world.puzzle-units", "units.auto", "Complete nearby playables", &Settings::unitAuto);
    toggle("world.puzzle-claim", "units.claim", "Claim playable rewards", &Settings::unitClaim);
    const auto action = [&](const char* id, const char* key, const char* english, const char* command, int Settings::*field = nullptr) {
        entries.push_back({id, key, english, {}, {}, [&c, command, field] {
            int id{}; if (field) { std::scoped_lock lock(c.settingsMutex); id = c.settings.*field; }
            QueueUnitAction(c, command, id);
        }, {}});
    };
    entries.push_back({"world.puzzle-list", "units.refresh", "Refresh puzzles", {}, {}, [&c] { c.unitRefresh.store(true); }, {}});
    action("world.puzzle-solve", "units.nearby", "Solve nearest puzzle", "nearby");
    action("world.puzzle-solve-id", "units.solve-id", "Solve selected playable", "solve", &Settings::selectedPlayable);
    action("world.puzzle-claim-id", "units.claim-id", "Claim selected playable", "claim", &Settings::selectedPlayable);
    action("world.puzzle-worldmap", "units.solve-worldmap", "Solve world-map puzzle", "worldmap", &Settings::selectedWorldmap);
    action("world.puzzle-claim-nearby", "units.claim-nearby", "Claim nearby rewards", "claimNearby");
    action("world.puzzle-activate", "units.activate", "Activate nearby mechanisms", "activate");
    action("world.puzzle-cancel", "units.cancel", "Cancel pending puzzle", "cancel");
    action("world.puzzle-clear", "units.clear", "Clear attempted puzzles", "clear");
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}
using UpdateFn = void(CABBIRD_CALL*)(Object*, float, const Method*);
struct BoxWork { Context* context{}; Object* self{}; };
CabbirdStatusV1 CABBIRD_CALL CompleteBox(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& work = *static_cast<BoxWork*>(raw); auto& c = *work.context;
    try {
        if (!c.running.load() || !c.effective.enabled || !c.effective.features[4]) return Ok();
        Require(api != nullptr, "Push-box runtime is unavailable");
        cabbird::plugins::native::Runtime r(*api, &c.boxCache);
        Require(r.Is(work.self, r.Class(kPushBox)), "Push-box receiver has the wrong type");
        const auto state = r.Value<std::int32_t>(r.Invoke(r.Method(kPushBox, "get_CurState", kBoxState), work.self));
        if (state == c.boxStarted) {
            r.Invoke(r.Method(kPushBox, "OnSuccess", "System.Void"), work.self);
            c.boxesCompleted.fetch_add(1, std::memory_order_relaxed);
        }
        return Ok();
    } catch (...) { c.boxFault.store(true); return Status(CABBIRD_STATUS_V1_UNAVAILABLE); }
}
void CABBIRD_CALL PushBoxUpdate(Object* self, float delta, const Method* method) noexcept {
    try {
        const auto original = reinterpret_cast<UpdateFn>(g_boxOriginal);
        auto* c = g_active.load(std::memory_order_acquire);
        if (!c) { if (original) original(self, delta, method); return; }
        CabbirdGenerationHandleV1 lease{};
        if (!Succeeded(c->hooks->begin_callback(c->hooks->user, c->pushBox.handle, &lease))) {
            if (original) original(self, delta, method); return;
        }
        struct End { const CabbirdUnityMethodHookServiceV1* service; CabbirdGenerationHandleV1 lease;
            ~End() { static_cast<void>(service->end_callback(service->user, lease)); } } end{c->hooks, lease};
        if (original) original(self, delta, method);
        if (!self || !c->running.load() ||
            ((c->pushBox.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) && method != c->boxUpdateMethod)) return;
        BoxWork work{c, self};
        static_cast<void>(c->hooks->with_runtime(c->hooks->user, lease, CompleteBox, &work));
    } catch (...) {}
}
void BindBox(Context& c, const Runtime& r) {
    if (c.pushBox.handle.id) {
        Require(Succeeded(c.hooks->refresh(c.hooks->user, c.pushBox.handle)), "Push-box hook changed"); return;
    }
    auto* cls = c.methods.Find(r, kPushBox);
    c.boxUpdateMethod = c.methods.Resolve(r, cls, "OnUpdate", "System.Void", {"System.Single"});
    c.boxStarted = c.methods.StaticField<std::int32_t>(r, kBoxState, "Start", kBoxState);
    const CabbirdStringViewV1 parameters[]{StringView("System.Single")};
    CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
    request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_INSTANCE, StringView("GameAssembly.dll"),
        StringView(kPushBox), StringView("OnUpdate"), StringView("System.Void"), parameters, std::size(parameters)};
    request.detour = reinterpret_cast<void*>(PushBoxUpdate); request.passthrough = &g_boxOriginal;
    request.label = StringView("cabbird.auto-puzzle.push-box");
    Require(Succeeded(c.hooks->create(c.hooks->user, &request, &c.pushBox)), "Push-box hook is unavailable");
}
CabbirdStatusV1 ReleaseBox(Context& c) {
    if (!c.pushBox.handle.id) return Ok();
    const auto status = c.hooks->release(c.hooks->user, c.pushBox.handle);
    if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) { c.pushBox.handle = {}; return Ok(); }
    return status;
}
Root NewFlow(Context& c, const Runtime& r) {
    const auto* method = c.methods.Resolve(r, c.methods.Find(r, kFlow), "get_New", kFlow, {}, true);
    Root flow(r, c.methods.Invoke(r, method));
    Require(flow.get() != nullptr, "New puzzle flow unavailable");
    return flow;
}
void CallFlow(Context& c, const Runtime& r, Object* object, const char* method, Object* flow) {
    auto* data = r.Functions().il2cpp_object_unbox(flow);
    Require(data != nullptr, "Puzzle flow storage unavailable");
    void* args[]{data};
    c.methods.Invoke(r, c.methods.Member(r, object, method, "System.Void", {kFlow}), object, args);
}
void Trigger(Context& c, const Runtime& r, Object* graph, Object* node) {
    for (auto& prior : c.triggered) {
        if (r.Functions().il2cpp_gchandle_get_target(prior.handle) == node) return;
    }
    Root output(r, c.methods.Field<Object*>(r, node, "m_DamageSuccessOutput", kOutput));
    if (!output.get()) return; // Graph ports have not been registered yet.
    auto flow = NewFlow(c, r);
    // Reserve the identity before firing: Call may synchronously stop this graph.
    auto handle = r.Functions().il2cpp_gchandle_new(node, false);
    Require(handle != nullptr, "Trigger identity root unavailable");
    auto graphHandle = r.Functions().il2cpp_gchandle_new(graph, false);
    if (!graphHandle) { r.Functions().il2cpp_gchandle_free(handle); Require(false, "Trigger graph root unavailable"); }
    try { c.triggered.push_back({handle, graphHandle}); }
    catch (...) { r.Functions().il2cpp_gchandle_free(handle); r.Functions().il2cpp_gchandle_free(graphHandle); throw; }
    CallFlow(c, r, output.get(), "Call", flow.get());
    Log(c, "trigger success output dispatched");
}
void Altars(Context& c, const Runtime& r, Object* node) {
    if (c.methods.Field<bool>(r, node, "m_HasCompleted", "System.Boolean")) return;
    Root objects(r, c.methods.Field<Object*>(r, node, "m_PlayableObjectIds", "System.Collections.Generic.List<System.Int32>"));
    if (!objects.get() || c.methods.Value<std::int32_t>(r, objects.get(), "get_Count", "System.Int32") <= 0) return;
    auto flow = NewFlow(c, r);
    const auto* sync = c.methods.Member(r, node, "SyncFinishedStateAsAllLit", "System.Void");
    const auto* finish = c.methods.Member(r, node, "TryCompleteIfReady", "System.Void", {kFlow, "System.Boolean"});
    // Native synchronization updates the index dictionary and custom state. The
    // game's readiness/timeline checks still own completion and reward dispatch.
    c.methods.Invoke(r, sync, node);
    bool deferred = true;
    void* args[]{r.Functions().il2cpp_object_unbox(flow.get()), &deferred};
    c.methods.Invoke(r, finish, node, args);
    if (c.methods.Field<bool>(r, node, "m_HasCompleted", "System.Boolean"))
        Log(c, "fire altars native completion accepted");
}
void Turntable(Context& c, const Runtime& r, Object* node) {
    if (!c.methods.Field<bool>(r, node, "m_IsTriggerListen", "System.Boolean") ||
        c.methods.Field<bool>(r, node, "m_PendingComplete", "System.Boolean")) return;
    constexpr auto element = "Azur.Gameplay.Graph.Blueprint.PuzzleTurntableControllerDevice.TurntableCompleteCondition";
    Root list(r, c.methods.Field<Object*>(r, node, "m_CompleteConditions",
        "System.Collections.Generic.List<Azur.Gameplay.Graph.Blueprint.PuzzleTurntableControllerDevice.TurntableCompleteCondition>"));
    auto conditions = c.methods.List(r, list.get(), element);
    const auto* fire = c.methods.Member(r, node, "TryFireCompleteIfMatched", "System.Boolean", {"System.Single"});
    for (const auto& entry : conditions) {
        auto angle = c.methods.Field<float>(r, entry.get(), "angle", "System.Single");
        Require(std::isfinite(angle), "Turntable condition angle is not finite");
        void* args[]{&angle};
        if (c.methods.Unbox<bool>(r, c.methods.Invoke(r, fire, node, args), "System.Boolean")) {
            Log(c, "turntable native condition matched angle=" + std::to_string(angle));
            return;
        }
    }
}
void Guarantee(Context& c, const Runtime& r, Object* node) {
    if (c.methods.Value<bool>(r, node, "get_isRunning", "System.Boolean")) {
        constexpr auto type = "Azur.Gameplay.Graph.Blueprint.PuzzleGuaranteeNode.EGuaranteeState";
        const auto before = c.methods.Field<std::int32_t>(r, node, "m_State", type);
        c.methods.Invoke(r, c.methods.Member(r, node, "TryFire", "System.Void"), node);
        const auto after = c.methods.Field<std::int32_t>(r, node, "m_State", type);
        if (before != after) Log(c, "guarantee native state changed from=" + std::to_string(before) + " to=" + std::to_string(after));
    }
}
bool Graphs(Context& c, const Runtime& r, const Settings& s) {
    if (std::none_of(s.features.begin(), s.features.begin() + 4, [](int v) { return v != 0; })) return true;
    auto& m = c.methods;
    const auto* running = m.Resolve(r, m.Find(r, kGraph), "get_runningGraphs",
        "System.Collections.Generic.IEnumerable<Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.Graph>", {}, true);
    auto graphs = m.Enumerate(r, m.Invoke(r, running), kGraph);
    if (!c.graphAssignable)
        c.graphAssignable = m.Find(r, "Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.IGraphAssignable");
    const auto is_graph_assignable = [&](Class* cls) {
        if (!cls || !c.graphAssignable) return false;
        if (const auto it = c.graphAssignableCache.find(cls); it != c.graphAssignableCache.end()) {
            return it->second;
        }
        const bool matched = r.Functions().il2cpp_class_is_assignable_from(c.graphAssignable, cls);
        c.graphAssignableCache.emplace(cls, matched);
        return matched;
    };
    bool available = true;
    GraphInventory inventory;
    std::unordered_set<Object*> visited;
    for (std::size_t i{}; i < std::size(kNodes); ++i) {
        if (s.features[i] && !c.nodeClasses[i])
            available &= Attempt(c, i, [&] { c.nodeClasses[i] = m.Find(r, kNodes[i]); });
    }
    for (std::size_t graphIndex{}; graphIndex < graphs.size(); ++graphIndex) {
        auto* graph = graphs[graphIndex].get();
        if (!graph || !visited.insert(graph).second || !m.Value<bool>(r, graph, "get_isRunning", "System.Boolean") ||
            m.Value<bool>(r, graph, "get_isPaused", "System.Boolean")) continue;
        ++inventory.graphs;
        Root nodes(r, m.Invoke(r, m.Member(r, graph, "get_allNodes",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.Node>"), graph));
        auto snapshot = m.SelectList(r, nodes.get(), kNode, [&](Object* node) {
            ++inventory.nodes;
            if (!node) return false;
            auto* cls = r.Functions().il2cpp_object_get_class(node);
            for (std::size_t i{}; i < c.nodeClasses.size(); ++i) {
                if (s.features[i] && c.nodeClasses[i] && cls == c.nodeClasses[i]) {
                    ++inventory.matches[i];
                    return true;
                }
            }
            return is_graph_assignable(cls);
        });
        for (const auto& held : snapshot) {
            // A preceding output may synchronously stop/pause the whole graph.
            if (!m.Value<bool>(r, graph, "get_isRunning", "System.Boolean") ||
                m.Value<bool>(r, graph, "get_isPaused", "System.Boolean")) break;
            auto* cls = r.Functions().il2cpp_object_get_class(held.get());
            if (is_graph_assignable(cls)) {
                // Inspect only existing instances. get_subGraph/CheckInstance can
                // instantiate a dormant asset and must not be used for discovery.
                const char* getter = "Lens.Gameplay.Modules.BigWorld.NodeCanvas.Framework.IGraphAssignable.get_currentInstance";
                if (!r.FindMethod(cls, getter, 0)) getter = "get_currentInstance";
                auto* child = m.Invoke(r, m.Member(r, held.get(), getter, kGraph), held.get());
                if (child && !visited.contains(child)) {
                    Require(graphs.size() < 4096, "Instantiated graph tree exceeds discovery bounds");
                    graphs.emplace_back(r, child);
                }
            }
            for (std::size_t i{}; i < std::size(kNodes); ++i) {
                if (!s.features[i] || cls != c.nodeClasses[i]) continue;
                available &= Attempt(c, i, [&] {
                    switch (i) {
                        case 0: Trigger(c, r, graph, held.get()); break;
                        case 1: Altars(c, r, held.get()); break;
                        case 2: Turntable(c, r, held.get()); break;
                        case 3: Guarantee(c, r, held.get()); break;
                    }
                });
            }
        }
    }
    // Decide first, then release. A failed native state read must not leave a
    // partially compacted vector containing handles already freed by erase_if.
    for (auto& entry : c.triggered) {
        auto* graph = r.Functions().il2cpp_gchandle_get_target(entry.graph);
        // Pausing a graph must not arm its success output a second time. It may
        // temporarily disappear from get_runningGraphs while remaining paused.
        entry.retain = graph && (m.Value<bool>(r, graph, "get_isRunning", "System.Boolean") ||
            m.Value<bool>(r, graph, "get_isPaused", "System.Boolean"));
    }
    std::erase_if(c.triggered, [&](const Triggered& entry) {
        if (entry.retain) return false;
        r.Functions().il2cpp_gchandle_free(entry.handle);
        r.Functions().il2cpp_gchandle_free(entry.graph);
        return true;
    });
    if (!c.inventoryReported || inventory.matches != c.inventory.matches) {
        Log(c, "graph inventory graphs=" + std::to_string(inventory.graphs) +
            " nodes=" + std::to_string(inventory.nodes) + " matches=" + Json(inventory.matches).dump());
        c.inventoryReported = true;
    }
    c.inventory = inventory;
    return available;
}
void ClearJigsaw(Context& c, const Runtime& r) {
    if (c.jigsaw) r.Functions().il2cpp_gchandle_free(c.jigsaw);
    c.jigsaw = nullptr; c.jigsawOpened = 0; c.jigsawId = 0;
}
void Jigsaw(Context& c, const Runtime& r) {
    auto& m = c.methods;
    Root name(r, m.StaticField<Object*>(r, "Gameplay.Manager.UIManager.UIPageName", "pagePlayableJigsawPuzzle", "System.String"));
    Require(name.get() != nullptr, "Jigsaw page identifier unavailable");
    const auto* getPage = m.Resolve(r, m.Find(r, "Azur.Gameplay.UI.UIManager"), "GetPage", "Azur.Gameplay.UI.Page", {"System.String"}, true);
    void* args[]{name.get()}; Root page(r, m.Invoke(r, getPage, nullptr, args));
    if (!page.get() || !m.Value<bool>(r, page.get(), "get_bOpen", "System.Boolean") ||
        !m.Value<bool>(r, page.get(), "get_isOnTop", "System.Boolean")) { ClearJigsaw(c, r); return; }
    Require(m.Name(r, page.get()) == "Azur.Gameplay.UI.PagePlayableJigsawPuzzle", "Jigsaw page type mismatch");
    Root module(r, m.Field<Object*>(r, page.get(), "m_JigsawModule", kJigsaw));
    if (!module.get()) { ClearJigsaw(c, r); return; }
    const auto id = m.Field<std::int32_t>(r, module.get(), "playableID", "System.Int32");
    if (!c.jigsaw || r.Functions().il2cpp_gchandle_get_target(c.jigsaw) != module.get() || c.jigsawId != id) {
        ClearJigsaw(c, r);
        c.jigsaw = r.Functions().il2cpp_gchandle_new(module.get(), false);
        Require(c.jigsaw != nullptr, "Jigsaw module root unavailable");
        c.jigsawOpened = GetTickCount64(); c.jigsawId = id;
    }
    if (GetTickCount64() - c.jigsawOpened < 500 || m.Field<bool>(r, module.get(), "isEnd", "System.Boolean")) return;
    m.Invoke(r, m.Member(r, module.get(), "OnJigsawCompleted", "System.Void"), module.get());
    Log(c, "jigsaw native completion dispatched playable=" + std::to_string(id));
}
CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(ApiAvailable(api), "IL2CPP API unavailable");
        Runtime r(*api);
        const auto* options = &c.effective;
        if (!options || !options->enabled || !options->features[0]) {
            for (const auto& entry : c.triggered) { api->il2cpp_gchandle_free(entry.handle); api->il2cpp_gchandle_free(entry.graph); }
            c.triggered.clear();
        }
        if (!options || !options->enabled) {
            ClearJigsaw(c, r);
            c.puzzleRange.Update(c.methods, r, {}, 0);
            c.reportedDistance = 0;
            return Ok();
        }
        bool available = true;
        using Clock = std::chrono::steady_clock;
        const auto begin = Clock::now();
        if (GetTickCount64() >= c.nextRange || c.reportedDistance != options->puzzleDistance) {
            c.nextRange = GetTickCount64() + 1000;
            available &= Attempt(c, 7, [&] {
                const bool spatial = std::any_of(options->features.begin(), options->features.begin() + 5, [](int enabled) { return enabled != 0; });
                const auto player = ReadPlayer(c.player);
                const float distance = spatial && PlayerValid(player) ? options->puzzleDistance : 0.f;
                c.puzzleRange.Update(c.methods, r, player, distance);
                const auto extended = c.puzzleRange.ExtendedItems();
                if (c.reportedDistance != distance || c.reportedExtended != extended) {
                    Log(c, "puzzle loading radius=" + std::to_string(distance) + "m extended items=" + std::to_string(extended));
                    c.reportedDistance = distance; c.reportedExtended = extended;
                }
            });
        }
        if (options->features[4]) available &= Attempt(c, 4, [&] { BindBox(c, r); });
        if (c.boxFault.exchange(false)) { Failure(c, 4, "Native completion failed"); available = false; }
        if (const auto boxes = c.boxesCompleted.exchange(0)) Log(c, "push box native completion dispatched count=" + std::to_string(boxes));
        const auto beforeGraphs = Clock::now();
        if (!Attempt(c, 7, [&] { if (!Graphs(c, r, *options)) available = false; })) available = false;
        const auto beforeJigsaw = Clock::now();
        if (options->features[5]) available &= Attempt(c, 5, [&] { Jigsaw(c, r); });
        else ClearJigsaw(c, r);
        const auto beforeRepairs = Clock::now();
        if (options->repairs && GetTickCount64() >= c.nextRepair) {
            available &= Attempt(c, 6, [&] {
                if (c.interactions.Run(c.methods, r, ReadPlayer(c.player), std::clamp(options->distance, 1.f, 20.f), RepairAction)) {
                    c.nextRepair = GetTickCount64() + 2000;
                    Log(c, "native repair confirmation dispatched");
                }
            });
        }
        const auto end = Clock::now();
        if (++c.diagnosticTicks == 5) {
            const auto micros = [](auto from, auto to) { return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count(); };
            Log(c, "update timings us: bind=" + std::to_string(micros(begin, beforeGraphs)) +
                " graphs=" + std::to_string(micros(beforeGraphs, beforeJigsaw)) +
                " jigsaw=" + std::to_string(micros(beforeJigsaw, beforeRepairs)) +
                " repairs=" + std::to_string(micros(beforeRepairs, end)));
        }
        return Status(available ? CABBIRD_STATUS_V1_OK : CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (const std::exception& e) { Failure(c, 7, e.what()); }
      catch (...) { Failure(c, 7, "Unexpected Game callback failure"); }
    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
CabbirdStatusV1 CABBIRD_CALL TickV2(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(api != nullptr, "IL2CPP API V2 is unavailable");
        cabbird::plugins::native::Runtime runtime(*api, &c.units.cache);
        const bool units = Attempt(c, 7, [&] { UnitsTick(c, runtime, c.effective); });
        const auto base = Tick(raw, &api->v1);
        return Succeeded(base) && !units ? Status(CABBIRD_STATUS_V1_UNAVAILABLE) : base;
    } catch (const std::exception& e) { Failure(c, 7, e.what()); }
      catch (...) { Failure(c, 7, "Native playable update failed"); }
    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
CabbirdStatusV1 CABBIRD_CALL RestoreRange(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(ApiAvailable(api), "IL2CPP API unavailable during puzzle range restoration");
        const Runtime runtime(*api);
        c.puzzleRange.Update(c.methods, runtime, {}, 0);
        return Ok();
    } catch (const std::exception& e) { Failure(c, 7, e.what()); }
      catch (...) { Failure(c, 7, "Puzzle range restoration failed"); }
    return Status(CABBIRD_STATUS_V1_FAILED);
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.running.store(false, std::memory_order_release);
    if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
    c.units.Reset();
    if (!c.puzzleRange.Owned()) return Ok();
    return c.il2cpp->with_runtime(c.il2cpp->user, RestoreRange, &c);
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2).get();
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->with_runtime_v2 || !c->il2cpp->release_handles ||
            !c->player || !c->player->snapshot || !c->metadata || !c->metadata->resolve_method ||
            !c->hooks || !c->hooks->create || !c->hooks->refresh || !c->hooks->release ||
            !c->hooks->begin_callback || !c->hooks->end_callback || !c->hooks->with_runtime || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto profile = sdk::LoadProfile(sdk::Host(host), "compatibility.profile.json",
            {"ap", "GameAssembly.dll", "il2cpp", "cabbird.auto-puzzle.units.v1"});
        Require(static_cast<bool>(profile), profile.error());
        const auto count = profile.value().Value("excludedCount", 16);
        Require(count > 0, "Playable exclusion profile is empty");
        for (std::uint32_t index{}; index < count; ++index) {
            const auto type = profile.value().Value("excludedType" + std::to_string(index), 10000);
            Require(std::find(c->excludedPlayableTypes.begin(), c->excludedPlayableTypes.end(), type) ==
                c->excludedPlayableTypes.end(), "Playable exclusion profile repeats a type");
            c->excludedPlayableTypes.push_back(type);
        }
        c->units.Configure(c->excludedPlayableTypes);
        c->exploration.Bind(host);
        const auto bound = c->config.Bind(host, "auto-puzzle-settings", Schema());
        if (!Succeeded(bound)) return bound;
        try {
            if (const auto document = c->config.Read()) {
                const auto loaded = document->get<Settings>();
                if (Valid(loaded)) c->settings = loaded;
                else Failure(*c, 7, "Saved settings failed validation");
            }
        } catch (...) { Failure(*c, 7, "Saved settings could not be restored"); }
        c->options.store(std::make_shared<const Settings>(c->settings));
        c->effective = c->settings;
        const auto hotkeys = BindHotkeys(*c, host);
        if (!Succeeded(hotkeys)) return hotkeys;
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release(); return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowSpecV1 spec{}; spec.struct_size = sizeof(spec); spec.id = StringView(kId);
        const auto title = c.text.Text("window.title", "Auto Puzzle"); spec.title = StringView(title);
        spec.initial_width = 380; spec.initial_height = 380; spec.minimum_width = 280; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        if (!c.config.Queue(Json(c.settings))) return Status(CABBIRD_STATUS_V1_FAILED);
        g_active.store(&c, std::memory_order_release); c.running.store(true, std::memory_order_release);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw); c.running.store(false, std::memory_order_release);
        if (c.puzzleRange.Owned()) return Status(CABBIRD_STATUS_V1_FAILED);
        if (c.cleanup.id) {
            const auto released = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(released) && released.code != CABBIRD_STATUS_V1_NOT_FOUND) return released;
            c.cleanup = {};
        }
        auto status = ReleaseBox(c);
        if (!c.hotkeys.Stop()) status = Status(CABBIRD_STATUS_V1_FAILED);
        std::vector<CabbirdIl2CppGCHandleV1> handles;
        for (const auto& entry : c.triggered) { handles.push_back(entry.handle); handles.push_back(entry.graph); }
        if (c.jigsaw) handles.push_back(c.jigsaw);
        if (!handles.empty()) {
            const auto released = c.il2cpp->release_handles(c.il2cpp->user, handles.data(), handles.size());
            if (Succeeded(released)) { c.triggered.clear(); c.jigsaw = nullptr; }
            else status = released;
        }
        if (!c.config.Stop()) { Failure(c, 7, "Settings could not be saved"); status = Status(CABBIRD_STATUS_V1_FAILED); }
        if (c.window.id) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else status = released;
        }
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    g_active.store(nullptr, std::memory_order_release);
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load()) return;
        if (const auto desired = c.options.load()) c.effective = *desired;
        if (!c.hotkeys.Update()) Failure(c, 7, "Puzzle feature hotkeys could not be applied");
        c.gameThread.store(GetCurrentThreadId(), std::memory_order_release);
        if (GetTickCount64() < c.next) return;
        c.next = GetTickCount64() + 350;
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, TickV2, &c);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_UNAVAILABLE)
            Failure(c, 7, "Game runtime callback was refused");
    } catch (...) {}
}
void DrawUnits(Context& c, const CabbirdUiServiceV1* ui) {
    c.unitUiVisibleUntil.store(GetTickCount64() + 1500, std::memory_order_relaxed);
    if (!ui->button || !ui->input_uint32 || !ui->text) return;
    if (ui->separator) ui->separator(ui->user);
    ui->checkbox(ui->user, StringView(c.text.Text("units.auto", "Complete nearby playables")), &c.settings.unitAuto);
    ui->checkbox(ui->user, StringView(c.text.Text("units.claim", "Claim playable rewards")), &c.settings.unitClaim);
    ui->slider_float(ui->user, StringView(c.text.Text("units.delay", "Completion delay (s)")), &c.settings.unitDelay, 0.2f, 8.f);
    if (ui->button(ui->user, StringView(c.text.Text("units.refresh", "Refresh puzzles")), 0, 0)) c.unitRefresh.store(true);
    if (ui->button(ui->user, StringView(c.text.Text("units.nearby", "Solve nearest puzzle")), 0, 0)) QueueUnitAction(c, "nearby");
    if (ui->button(ui->user, StringView(c.text.Text("units.claim-nearby", "Claim nearby rewards")), 0, 0)) QueueUnitAction(c, "claimNearby");
    if (ui->button(ui->user, StringView(c.text.Text("units.activate", "Activate nearby mechanisms")), 0, 0)) QueueUnitAction(c, "activate");
    if (ui->button(ui->user, StringView(c.text.Text("units.cancel", "Cancel pending puzzle")), 0, 0)) QueueUnitAction(c, "cancel");
    if (ui->button(ui->user, StringView(c.text.Text("units.clear", "Clear attempted puzzles")), 0, 0)) QueueUnitAction(c, "clear");
    auto playable = static_cast<std::uint32_t>(c.settings.selectedPlayable);
    if (ui->input_uint32(ui->user, StringView(c.text.Text("units.playable-id", "Playable ID")), &playable, 1, 100))
        c.settings.selectedPlayable = static_cast<int>(std::min(playable, 2147483647u));
    if (ui->button(ui->user, StringView(c.text.Text("units.solve-id", "Solve selected playable")), 0, 0))
        QueueUnitAction(c, "solve", c.settings.selectedPlayable);
    if (ui->button(ui->user, StringView(c.text.Text("units.claim-id", "Claim selected playable")), 0, 0))
        QueueUnitAction(c, "claim", c.settings.selectedPlayable);
    auto worldmap = static_cast<std::uint32_t>(c.settings.selectedWorldmap);
    if (ui->input_uint32(ui->user, StringView(c.text.Text("units.worldmap-id", "World-map ID")), &worldmap, 1, 100))
        c.settings.selectedWorldmap = static_cast<int>(std::min(worldmap, 2147483647u));
    if (ui->button(ui->user, StringView(c.text.Text("units.solve-worldmap", "Solve world-map puzzle")), 0, 0))
        QueueUnitAction(c, "worldmap", c.settings.selectedWorldmap);
    const auto model = c.unitModel.load();
    if (!model || !model->state.contains("items") || !model->state["items"].is_array() ||
        !ui->begin_table || !ui->table_next_row || !ui->table_next_column || !ui->end_table) return;
    if (!ui->begin_table(ui->user, StringView("auto-puzzle.units"), 5, 0, 0, 0)) return;
    ui->table_next_row(ui->user);
    for (const auto& label : {c.text.Text("units.playable-id", "Playable ID"), c.text.Text("units.worldmap-id", "World-map ID"),
             c.text.Text("units.distance", "Distance (m)"), c.text.Text("units.state", "State"), c.text.Text("units.action", "Action")}) {
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(label));
    }
    const auto pending = model->state.value("pending", 0);
    for (const auto& unit : model->state["items"]) {
        const auto id = unit.value("id", 0);
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(id)));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(unit.value("worldmap", 0))));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(static_cast<int>(unit.value("distance", 0.0)))));
        ui->table_next_column(ui->user);
        const auto state = pending == id ? c.text.Text("units.settling", "Settling") :
            unit.value("claimed", false) ? c.text.Text("units.done", "Completed") :
            unit.value("finished", false) ? c.text.Text("units.reward", "Reward available") :
            unit.value("running", false) ? c.text.Text("units.running", "In progress") : c.text.Text("units.idle", "Not started");
        ui->text(ui->user, StringView(state));
        ui->table_next_column(ui->user);
        if (unit.value("claimed", false) || pending) continue;
        const auto claim = unit.value("finished", false);
        const auto label = (claim ? c.text.Text("units.claim-row", "Claim") : c.text.Text("units.solve-row", "Solve")) + "##unit-" + std::to_string(id);
        if (ui->button(ui->user, StringView(label), 0, 0)) QueueUnitAction(c, claim ? "claim" : "solve", id);
    }
    ui->end_table(ui->user);
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->slider_float || !c.window.id) return;
        std::unique_lock settingsLock(c.settingsMutex);
        const auto before = c.settings;
        const WindowFrame window(c.windows, c.window);
        if (!window) { c.hotkeys.CancelCapture(); return; }
        {
            ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Enable auto puzzle")), &c.settings.enabled);
            ui->slider_float(ui->user, StringView(c.text.Text("settings.puzzle-distance", "Puzzle distance (m)")), &c.settings.puzzleDistance, 1.f, 200.f);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.triggers", "Puzzle triggers")), &c.settings.features[0]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.altars", "Fire altars")), &c.settings.features[1]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.turntables", "Turntables")), &c.settings.features[2]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.guarantees", "Puzzle guarantees")), &c.settings.features[3]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.push-box", "Push box")), &c.settings.features[4]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.jigsaw", "Jigsaw puzzles")), &c.settings.features[5]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.repairs", "Open nearby repair confirmations")), &c.settings.repairs);
            ui->slider_float(ui->user, StringView(c.text.Text("settings.distance", "Repair distance (m)")), &c.settings.distance, 1.f, 20.f);
            c.settings.distance = std::clamp(c.settings.distance, 1.f, 20.f);
            c.settings.puzzleDistance = std::clamp(c.settings.puzzleDistance, 1.f, 200.f);
            DrawUnits(c, ui);
        }
        if (before != c.settings) {
            c.options.store(std::make_shared<const Settings>(c.settings));
            if (!c.config.Queue(Json(c.settings))) Failure(c, 7, "Settings could not be queued for saving");
        }
        settingsLock.unlock();
        c.hotkeys.Draw(ui);
    } catch (...) {}
}
} // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        cabbird::sdk::StringView(kId), cabbird::sdk::StringView("Auto Puzzle"), cabbird::sdk::StringView("Cabbird"),
        cabbird::sdk::StringView("1.1.0"), Load, Start, Stop, Unload, Update, Draw};
    return cabbird::sdk::Ok();
}
