#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "puzzle_range.hpp"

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
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, repairs, distance, puzzleDistance, features)
Json Schema() {
    return ObjectSchema({{"enabled", ToggleSchema()}, {"repairs", ToggleSchema()},
        {"distance", NumberSchema(1, 20)}, {"puzzleDistance", NumberSchema(1, 200)}, {"features", ArraySchema(6, ToggleSchema())}});
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Toggle(s.repairs) && Range(s.distance, 1, 20) && Range(s.puzzleDistance, 1, 200) &&
        std::all_of(s.features.begin(), s.features.end(), Toggle);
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
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    sdk::Localizer text;
    ConfigStore config;
    Settings settings;
    std::atomic<std::shared_ptr<const Settings>> options;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdHookServiceV1* hooks{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    CabbirdGenerationHandleV1 window{};
    Metadata methods;
    std::array<Class*, 4> nodeClasses{};
    Class* graphAssignable{};
    GraphInventory inventory;
    bool inventoryReported{};
    std::uint32_t diagnosticTicks{};
    Interactions interactions;
    auto_puzzle::PuzzleRange puzzleRange;
    ULONGLONG nextRange{};
    float reportedDistance{};
    std::size_t reportedExtended{};
    Hook pushBox;
    std::uintptr_t boxState{}, boxSuccess{};
    const Method *boxStateMethod{}, *boxSuccessMethod{};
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
void Log(Context& c, std::string_view message) {
    const auto line = std::string("Auto Puzzle: ") + std::string(message);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(line));
}
void Failure(Context& c, std::size_t feature, std::string_view reason) {
    std::scoped_lock lock(c.logMutex);
    if (c.failures[feature] == reason) return;
    c.failures[feature] = reason;
    constexpr const char* labels[]{"trigger", "fire altars", "turntable", "guarantee", "push box", "jigsaw", "repair", "runtime"};
    const auto message = std::string("Auto Puzzle: UNAVAILABLE: ") + labels[feature] + ": " + std::string(reason);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
}
template<class Action> bool Attempt(Context& c, std::size_t feature, Action action) {
    try { action(); return true; }
    catch (const std::exception& e) { Failure(c, feature, e.what()); }
    catch (...) { Failure(c, feature, "Unexpected Game callback failure"); }
    return false;
}
using UpdateFn = void(CABBIRD_CALL*)(Object*, float, const Method*);
using BoxStateFn = std::int32_t(CABBIRD_CALL*)(Object*, const Method*);
using BoxSuccessFn = void(CABBIRD_CALL*)(Object*, const Method*);
// POD-only SEH leaf: a native state transition can invalidate its receiver.
bool CompleteBox(Context* c, Object* self) noexcept {
    __try {
        if (reinterpret_cast<BoxStateFn>(c->boxState)(self, c->boxStateMethod) == c->boxStarted) {
            reinterpret_cast<BoxSuccessFn>(c->boxSuccess)(self, c->boxSuccessMethod);
            c->boxesCompleted.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void CABBIRD_CALL PushBoxUpdate(Object* self, float delta, const Method* method) noexcept {
    try {
        auto* c = g_active.load(std::memory_order_acquire);
        if (!c) return;
        const HookLease lease(c->hooks, c->pushBox.handle);
        if (!lease) return;
        reinterpret_cast<UpdateFn>(c->pushBox.original)(self, delta, method);
        const auto options = c->options.load();
        if (self && c->running.load() && options && options->enabled && options->features[4] &&
            c->gameThread.load() == GetCurrentThreadId() && !CompleteBox(c, self)) c->boxFault.store(true);
    } catch (...) {}
}
void BindBox(Context& c, const Runtime& r) {
    if (c.pushBox.handle.id) return;
    auto* cls = c.methods.Find(r, kPushBox);
    c.boxStateMethod = c.methods.Resolve(r, cls, "get_CurState", kBoxState);
    c.boxSuccessMethod = c.methods.Resolve(r, cls, "OnSuccess", "System.Void");
    c.boxStarted = c.methods.StaticField<std::int32_t>(r, kBoxState, "Start", kBoxState);
    c.boxState = Native(c.metadata, kPushBox, "get_CurState", kBoxState);
    c.boxSuccess = Native(c.metadata, kPushBox, "OnSuccess", "System.Void");
    const auto target = Native(c.metadata, kPushBox, "OnUpdate", "System.Void", {"System.Single"});
    Install(c.hooks, c.pushBox, target, reinterpret_cast<void*>(&PushBoxUpdate), "cabbird.auto-puzzle.push-box");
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
            return r.Functions().il2cpp_class_is_assignable_from(c.graphAssignable, cls);
        });
        for (const auto& held : snapshot) {
            // A preceding output may synchronously stop/pause the whole graph.
            if (!m.Value<bool>(r, graph, "get_isRunning", "System.Boolean") ||
                m.Value<bool>(r, graph, "get_isPaused", "System.Boolean")) break;
            auto* cls = r.Functions().il2cpp_object_get_class(held.get());
            if (r.Functions().il2cpp_class_is_assignable_from(c.graphAssignable, cls)) {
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
    if (!c.inventoryReported || inventory != c.inventory) {
        Log(c, "graph inventory graphs=" + std::to_string(inventory.graphs) +
            " nodes=" + std::to_string(inventory.nodes) + " matches=" + Json(inventory.matches).dump());
        c.inventory = inventory;
        c.inventoryReported = true;
    }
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
        const auto options = c.options.load();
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
CabbirdStatusV1 CABBIRD_CALL RestoreRange(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(ApiAvailable(api), "IL2CPP API unavailable during puzzle range restoration");
        c.puzzleRange.Update(c.methods, Runtime(*api), {}, 0);
        return Ok();
    } catch (const std::exception& e) { Failure(c, 7, e.what()); }
      catch (...) { Failure(c, 7, "Puzzle range restoration failed"); }
    return Status(CABBIRD_STATUS_V1_FAILED);
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.running.store(false, std::memory_order_release);
    if (!c.puzzleRange.Owned()) return Ok();
    return c.il2cpp->with_runtime(c.il2cpp->user, RestoreRange, &c);
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->release_handles ||
            !c->player || !c->player->snapshot || !c->metadata || !c->metadata->resolve_method ||
            !HooksAvailable(c->hooks) || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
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
        auto status = c.pushBox.Release(c.hooks);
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
        c.gameThread.store(GetCurrentThreadId(), std::memory_order_release);
        if (GetTickCount64() < c.next) return;
        c.next = GetTickCount64() + 250;
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Tick, &c);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_UNAVAILABLE)
            Failure(c, 7, "Game runtime callback was refused");
    } catch (...) {}
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->slider_float || !c.window.id) return;
        const auto before = c.settings;
        const WindowFrame window(c.windows, c.window);
        if (window) {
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
        }
        if (before != c.settings) {
            c.options.store(std::make_shared<const Settings>(c.settings));
            if (!c.config.Queue(Json(c.settings))) Failure(c, 7, "Settings could not be queued for saving");
        }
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
