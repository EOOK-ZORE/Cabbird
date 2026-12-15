#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include <nlohmann/json.hpp>
#include <cmath>
#include <limits>
#include <unordered_set>

// Playable-unit rules ported from Kibo world_puzzle.cpp, AGPL-3.0-only.
// Only native metadata and scalar request state survive a Game callback.
namespace auto_puzzle::playables {
namespace n = cabbird::plugins::native;
using Json = nlohmann::json;
using Object = n::Object;
using Class = n::ClassInfo;
using Field = n::FieldInfo;
using Method = n::MethodInfo;
constexpr auto kUnit = "Lens.Gameplay.Modules.Azur.PlayableUnit";
constexpr auto kInts = "System.Collections.Generic.List<System.Int32>";
struct Vec3 { float x{}, y{}, z{}; };
struct Options { bool automatic{}, claim{true}; double range{40}, delay{1.8}; };
struct Pending { int phase{}, id{}, worldmap{}; std::uint32_t result{}; bool claim{}; std::uint64_t started{}, due{}; };
struct Bindings {
    Field *manager{}, *taskManager{}, *story{}, *dungeon{}, *service{}, *map{}, *units{}, *runningUnits{};
    Field *taskCore{}, *taskHandles{}, *activeTasks{}, *taskNodes{}, *nodeComplete{}, *conditions{}, *branches{};
    Field *taskContent{}, *entityComplete{}, *taskUnit{}, *entityData{}, *configId{};
    Class *handler{}, *condition{}, *branch{}, *taskObject{};
    std::array<Class*, 3> contentClasses{}; std::array<Field*, 3> contentIds{};
    const Method *getUnit{}, *running{}, *start{}, *startHelper{}, *canStart{}, *finish{}, *finished{}, *hasFinished{}, *claimed{}, *claim{};
    const Method *id{}, *worldmap{}, *position{}, *initialized{}, *reason{}, *config{}, *type{}, *scores{}, *rewards{}, *steps{};
    const Method *loading{}, *storyPlaying{}, *dungeonTask{}, *dungeonInstance{}, *dungeonId{}, *taskObjects{};
    const Method *allEntities{}, *handleValid{}, *handleEntity{}, *entityTransform{}, *transformPosition{}, *entityId{};
    const Method *objectsOfType{}, *objectComplete{}, *interact{};
    int worldmapReason{}, normalInteract{}; std::array<int, 4> mechanisms{};
};
class Units final {
public:
    n::Cache cache;
    void Configure(const std::vector<std::uint32_t>& types) { excluded_ = {types.begin(), types.end()}; }
    void Reset() noexcept { pending_ = {}; attempted_.clear(); lastAuto_ = lastClaim_ = 0; }
    void Observe(std::uint64_t generation, bool valid) {
        if (!valid || generation_ != generation) Reset();
        generation_ = generation;
    }
    void Tick(n::Runtime& runtime, const Options& options, Vec3 player, std::uint64_t now) {
        Frame f(*this, runtime, options, player); f.Bind();
        if (f.Blocked()) { pending_ = {}; return; }
        auto* manager = f.Static(b_.manager);
        if (!manager) { pending_ = {}; return; }
        auto& p = pending_;
        if (p.phase) {
            if (now - p.started > 11000) { p = {}; return; }
            auto* unit = f.Call(b_.getUnit, manager, {&p.id});
            if (!unit || f.Int(b_.worldmap, unit) != p.worldmap || !f.Eligible(unit, f.TaskIds())) { p = {}; return; }
            if (p.phase == 2) {
                if (now >= p.due) { if (p.claim) f.Claim(unit, now); p = {}; lastAuto_ = now; }
                return;
            }
            if (f.Finished(unit)) { p.phase = 2; p.due = now + 300; return; }
            if (now >= p.due && f.Running(manager, p.id)) {
                f.Finish(unit, p.result); p.phase = 2; p.due = now + 650; p.started = now; lastAuto_ = now; return;
            }
            if (now - p.started > 4500) p = {};
        } else if (options.automatic && now - lastAuto_ >= 2500) f.Select(manager, false, 0, now);
    }
    bool Action(n::Runtime& runtime, const Options& options, Vec3 player, std::string_view action, int id, std::uint64_t now) {
        if (action == "cancel") { pending_ = {}; return true; }
        if (action == "clear") { attempted_.clear(); return true; }
        Frame f(*this, runtime, options, player); f.Bind();
        n::Require(!f.Blocked(), "Puzzles are unavailable during loading, story or dungeon tasks");
        n::Require(!pending_.phase, "A puzzle is still settling");
        auto* manager = f.Static(b_.manager); n::Require(manager != nullptr, "Playable manager is not active");
        if (action == "activate") return f.Activate();
        if (action == "nearby") return f.Select(manager, true, 0, now);
        if (action == "worldmap") { n::Require(id > 0, "Choose a positive world-map ID"); return f.Select(manager, true, id, now); }
        const auto tasks = f.TaskIds();
        if (action == "claimNearby") {
            for (auto* unit : f.All(manager)) if (f.Eligible(unit, tasks) && f.Distance(f.Position(unit), player) <= options.range * options.range && f.Claim(unit, now)) return true;
            return false;
        }
        n::Require(id > 0, "Choose a positive playable ID");
        auto* unit = f.Call(b_.getUnit, manager, {&id});
        n::Require(f.Eligible(unit, tasks), "Playable is missing, task-owned or excluded");
        if (action == "claim") return f.Claim(unit, now);
        n::Require(action == "solve", "Unknown playable action");
        return f.Start(manager, unit, true, now);
    }
    Json Snapshot(n::Runtime& runtime, const Options& options, Vec3 player) {
        Frame f(*this, runtime, options, player); f.Bind();
        Json result{{"pending", pending_.phase ? pending_.id : 0}, {"items", Json::array()}};
        if (f.Blocked()) return result;
        auto* manager = f.Static(b_.manager); n::Require(manager != nullptr, "Playable manager is not active");
        const auto tasks = f.TaskIds();
        for (auto* unit : f.All(manager)) {
            if (!f.Eligible(unit, tasks)) continue;
            const int id = f.Int(b_.id, unit);
            const bool running = f.Running(manager, id);
            const auto distance = std::sqrt(f.Distance(f.Position(unit), player));
            if (!running && distance > std::max(120.0, options.range + 40)) continue;
            result["items"].push_back({{"id", id}, {"worldmap", f.Int(b_.worldmap, unit)},
                {"type", f.Int(b_.type, f.Call(b_.config, unit))}, {"distance", distance},
                {"running", running}, {"finished", f.Finished(unit)}, {"claimed", f.Bool(b_.claimed, nullptr, {unit})}});
        }
        std::sort(result["items"].begin(), result["items"].end(), [](const Json& a, const Json& b) {
            return std::tuple{!a.at("running").get<bool>(), a.at("distance").get<double>(), a.at("id").get<int>()} <
                std::tuple{!b.at("running").get<bool>(), b.at("distance").get<double>(), b.at("id").get<int>()};
        });
        return result;
    }
private:
    Bindings b_;
    bool bound_{};
    std::unordered_set<int> excluded_, attempted_;
    Pending pending_;
    std::uint64_t generation_{}, lastAuto_{}, lastClaim_{};
    struct Frame {
        Units& s; n::Runtime& r; const Options& o; Vec3 player;
        Frame(Units& state, n::Runtime& runtime, const Options& options, Vec3 position) : s(state), r(runtime), o(options), player(position) {}
        Object* Call(const Method* method, Object* object = nullptr, std::initializer_list<void*> args = {}) { return r.Invoke(method, object, args); }
        int Int(const Method* method, Object* object = nullptr, std::initializer_list<void*> args = {}) { return r.Value<std::int32_t>(Call(method, object, args)); }
        bool Bool(const Method* method, Object* object = nullptr, std::initializer_list<void*> args = {}) { return r.Value<bool>(Call(method, object, args)); }
        Object* Static(Field* field) { return r.Static<Object*>(field); }
        Object* Read(Object* object, Field* field) { return object ? r.Read<Object*>(object, field) : nullptr; }
        Vec3 Position(Object* unit) { return r.Value<Vec3>(Call(s.b_.position, unit), "UnityEngine.Vector3"); }
        static double Distance(Vec3 a, Vec3 b) { const double x = double(a.x) - b.x, y = double(a.y) - b.y, z = double(a.z) - b.z; return x*x+y*y+z*z; }
        void Bind();
        std::unordered_set<int> TaskIds() {
            auto& b = s.b_; std::unordered_set<int> ids;
            auto* manager = Static(b.taskManager); if (!manager) return ids;
            for (auto* item : r.Items(Call(b.taskObjects, manager))) if (r.Is(item, b.taskObject))
                if (auto* unit = Read(item, b.taskUnit)) ids.insert(Int(b.id, unit));
            for (auto* handle : r.Items(Read(Read(manager, b.taskCore), b.taskHandles))) {
                if (!r.Is(handle, b.handler)) continue;
                for (auto* group : r.Items(Read(handle, b.activeTasks))) for (auto* node : r.Items(Read(group, b.taskNodes))) {
                    if (r.Read<bool>(node, b.nodeComplete)) continue;
                    auto* conditions = r.Is(node, b.condition) ? b.conditions : r.Is(node, b.branch) ? b.branches : nullptr;
                    if (!conditions) continue;
                    for (auto* entity : r.Items(Read(node, conditions))) {
                        if (r.Read<bool>(entity, b.entityComplete)) continue;
                        auto* content = Read(entity, b.taskContent);
                        for (std::size_t i{}; i < b.contentClasses.size(); ++i)
                            if (r.Is(content, b.contentClasses[i])) ids.insert(r.Read<int>(content, b.contentIds[i]));
                    }
                }
            }
            return ids;
        }
        bool Blocked() {
            auto& b = s.b_;
            if (Bool(b.loading)) return true;
            if (auto* story = Static(b.story); story && Bool(b.storyPlaying, story)) return true;
            if (auto* dungeon = Static(b.dungeon); dungeon && (Bool(b.dungeonTask, dungeon) || Bool(b.dungeonInstance, dungeon) || Int(b.dungeonId, dungeon) > 0)) return true;
            return false;
        }
        bool Finished(Object* unit) { return Bool(s.b_.finished, nullptr, {unit}) || Bool(s.b_.hasFinished, nullptr, {unit}); }
        bool Running(Object* manager, int id) { return Bool(s.b_.running, manager, {&id}); }
        bool CanStart(Object* unit) { bool no{}; return Bool(s.b_.initialized, unit) && Bool(s.b_.canStart, unit, {&no}); }
        bool Eligible(Object* unit, const std::unordered_set<int>& tasks) {
            if (!unit) return false; auto& b = s.b_;
            const int id = Int(b.id, unit);
            if (id <= 0 || tasks.contains(id) || Int(b.worldmap, unit) <= 0 || Int(b.reason, unit) != b.worldmapReason) return false;
            auto* config = Call(b.config, unit); if (!config) return false;
            const auto steps = r.View().ReadString(Call(b.steps, config)).value_or("");
            return steps.find_first_not_of(" \t\r\n") == std::string::npos && !s.excluded_.contains(Int(b.type, config));
        }
        std::vector<Object*> All(Object* manager) {
            std::vector<Object*> result; std::unordered_set<int> ids;
            for (auto* field : {s.b_.runningUnits, s.b_.units}) for (auto* unit : r.Items(Read(manager, field)))
                if (unit && ids.insert(Int(s.b_.id, unit)).second) result.push_back(unit);
            return result;
        }
        bool Claim(Object* unit, std::uint64_t now) {
            auto& b = s.b_;
            if (!Finished(unit) || Bool(b.claimed, nullptr, {unit}) || (s.lastClaim_ && now - s.lastClaim_ < 850)) return false;
            auto* rewards = Call(b.rewards, Call(b.config, unit));
            const auto count = std::min(r.Items(rewards).size(), std::size_t(32)); if (!count) return false;
            auto* cls = r.Api().v1.il2cpp_object_get_class(rewards);
            auto* indices = r.New(cls); const auto* add = r.Method(cls, "Add", "System.Void", {"System.Int32"});
            for (int i{}; i < static_cast<int>(count); ++i) Call(add, indices, {&i});
            int all = -1; const bool accepted = Bool(b.claim, nullptr, {unit, indices, &all, nullptr});
            s.lastClaim_ = now; return accepted;
        }
        void Finish(Object* unit, std::uint32_t result) { int step{}; Call(s.b_.finish, nullptr, {unit, &step, nullptr, &result}); }
        bool Start(Object* manager, Object* unit, bool manual, std::uint64_t now) {
            auto& b = s.b_; const int id = Int(b.id, unit);
            if (Finished(unit)) return o.claim && Claim(unit, now);
            std::uint32_t score{}; for (auto value : r.Ints(Call(b.scores, Call(b.config, unit)), 32)) score = std::max(score, static_cast<std::uint32_t>(std::max(0, value)));
            const bool running = Running(manager, id);
            if (!running) {
                if (!CanStart(unit)) return false;
                bool accepted{};
                try { accepted = Bool(b.start, manager, {unit, nullptr}); } catch (const std::exception&) {}
                if (!accepted) {
                    try { accepted = Bool(b.startHelper, nullptr, {unit, nullptr}); }
                    catch (const std::exception&) {}
                }
                if (!accepted && !Running(manager, id)) return false;
            }
            s.pending_ = {running && manual ? 2 : 1, id, Int(b.worldmap, unit), score, o.claim, now,
                now + static_cast<std::uint64_t>((running && manual ? .65 : running ? std::min(o.delay, .8) : o.delay) * 1000)};
            if (running && manual) Finish(unit, score);
            s.attempted_.insert(id); s.lastAuto_ = now; return true;
        }
        bool Activate() {
            auto& b = s.b_; auto* map = Read(Static(b.service), b.map); if (!map) return false;
            std::unordered_set<int> ids;
            for (int type : b.mechanisms) for (int id : r.Ints(Call(b.objectsOfType, map, {&type}))) if (id > 0) ids.insert(id);
            int count{};
            for (auto* handle : r.Items(Call(b.allEntities))) {
                if (!Bool(b.handleValid, handle)) continue;
                auto* entity = Call(b.handleEntity, handle); auto* data = Read(entity, b.entityData); if (!data) continue;
                int id = r.Read<int>(data, b.configId);
                if (!ids.contains(id) || Bool(b.objectComplete, map, {&id})) continue;
                const auto position = r.Value<Vec3>(Call(b.transformPosition, Call(b.entityTransform, entity)), "UnityEngine.Vector3");
                if (Distance(position, player) > o.range * o.range) continue;
                int entityId = Int(b.entityId, data), zero{}, interaction = b.normalInteract; bool no{}; std::uint32_t zero32{};
                Call(b.interact, map, {&id, &entityId, &no, &interaction, &no, nullptr, &zero, &zero, nullptr, &zero32, &zero32});
                if (++count == 4) break;
            }
            return count != 0;
        }
        bool Select(Object* manager, bool manual, int worldmap, std::uint64_t now) {
            const auto tasks = TaskIds(); Object *best{}, *running{};
            double distance = o.range * o.range, runningDistance = std::numeric_limits<double>::infinity();
            for (auto* unit : All(manager)) {
                const int id = Int(s.b_.id, unit);
                if (!Eligible(unit, tasks) || (!manual && s.attempted_.contains(id)) || (Finished(unit) && (!manual || !o.claim || Bool(s.b_.claimed, nullptr, {unit})))) continue;
                if (worldmap) { if (Int(s.b_.worldmap, unit) == worldmap) { best = unit; break; } continue; }
                const auto d = Distance(Position(unit), player); const bool active = Running(manager, id);
                if (active && d < runningDistance) { running = unit; runningDistance = d; }
                if (d <= distance && (active || CanStart(unit) || Finished(unit))) { best = unit; distance = d; }
            }
            if (running) best = running;
            if (best) {
                s.attempted_.insert(Int(s.b_.id, best));
                return Start(manager, best, manual, now);
            }
            return manual && !worldmap && Activate();
        }
    };
};

inline void Units::Frame::Bind() {
    if (s.bound_) return;
    auto& b = s.b_;
    const auto world = "Lens.Gameplay.Modules.Azur.AzurWorld";
    const auto manager = "Lens.Gameplay.Modules.Azur.PlayableUnitManager";
    const auto helper = "Lens.Gameplay.Modules.Azur.PlayableUnitHelper";
    const auto config = "Azur.Gameplay.Table.TDPlayable";
    b.manager = r.Field(world, "<PlayableUnitMgr>k__BackingField", manager, true);
    b.taskManager = r.Field(world, "<TaskMgr>k__BackingField", "Azur.Gameplay.Task.TaskManager", true);
    b.story = r.Field(world, "<StoryMgr>k__BackingField", "Lens.Gameplay.Story.StoryManager", true);
    b.dungeon = r.Field(world, "<DungeonMgr>k__BackingField", "Azur.Gameplay.Dungeon.DungeonManager", true);
    b.service = r.Field(world, "<service>k__BackingField", "Azur.Gameplay.World.Service.SceneService", true);
    b.units = r.Field(manager, "m_PlayableUnits", "System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.Modules.Azur.PlayableUnit>");
    b.runningUnits = r.Field(manager, "m_RunningPlayableUnits", "System.Collections.Generic.Dictionary<System.Int32,Lens.Gameplay.Modules.Azur.PlayableUnit>");
    b.getUnit = r.Method(manager, "GetUnit", kUnit, {"System.Int32"});
    b.running = r.Method(manager, "IsPlayableRunning", "System.Boolean", {"System.Int32"});
    b.start = r.Method(manager, "TryStartPlayable", "System.Boolean", {kUnit, "System.Action"});
    b.startHelper = r.Method(helper, "TryStartPlayable", "System.Boolean", {kUnit, "System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit>"}, true);
    b.finish = r.Method(helper, "SetPlayableUnitFinish", "System.Void", {kUnit, "System.Int32", "System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit,Lens.Gameplay.Modules.Azur.WorldConst.EPlayableState>", "System.UInt32"}, true);
    b.finished = r.Method(helper, "IsFinish", "System.Boolean", {kUnit}, true);
    b.hasFinished = r.Method(helper, "HasFinished", "System.Boolean", {kUnit}, true);
    b.claimed = r.Method(helper, "IsAllRewardClaimed", "System.Boolean", {kUnit}, true);
    b.claim = r.Method(helper, "ClaimPlayableFinishRewards", "System.Boolean", {kUnit, kInts, "System.Int32", "System.Action<Lens.Gameplay.Modules.Azur.PlayableUnit,System.Boolean>"}, true);
    b.canStart = r.Method(kUnit, "CheckCanStart", "System.Boolean", {"System.Boolean"});
    b.id = r.Method(kUnit, "get_id", "System.Int32"); b.worldmap = r.Method(kUnit, "get_worldmapId", "System.Int32");
    b.position = r.Method(kUnit, "get_Pos", "UnityEngine.Vector3"); b.initialized = r.Method(kUnit, "get_initialized", "System.Boolean");
    b.reason = r.Method(kUnit, "get_createReason", "Lens.Gameplay.Modules.Azur.EPlayableCreateReason");
    b.config = r.Method(kUnit, "get_Config", config); b.type = r.Method(config, "get_type", "System.Int32");
    b.scores = r.Method(config, "get_playScore", kInts); b.rewards = r.Method(config, "get_statusReward", kInts); b.steps = r.Method(config, "get_stepRewards", "System.String");
    b.worldmapReason = r.Enum("Lens.Gameplay.Modules.Azur.EPlayableCreateReason", "Worldmap");
    b.loading = r.Method("Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean", {}, true);
    b.storyPlaying = r.Method("Lens.Gameplay.Story.StoryManager", "get_IsPlaying", "System.Boolean");
    const auto dungeon = "Azur.Gameplay.Dungeon.DungeonManager";
    b.dungeonTask = r.Method(dungeon, "IsInDungeonTask", "System.Boolean"); b.dungeonInstance = r.Method(dungeon, "IsInDungeonTaskInstance", "System.Boolean"); b.dungeonId = r.Method(dungeon, "GetCurrentDungeonTaskId", "System.Int32");
    const auto tasks = "Azur.Gameplay.Task.TaskManager";
    b.taskObjects = r.Method(tasks, "GetTaskObjects", "System.Collections.Generic.List<Azur.Gameplay.Task.TaskBaseObject>");
    b.taskCore = r.Field(tasks, "m_taskCore", "Azur.Gameplay.Task.TaskCore");
    b.taskHandles = r.Field("Azur.Gameplay.Task.TaskCore", "m_baseHandleList", "System.Collections.Generic.List<Azur.Gameplay.Task.TaskBaseHandle>");
    b.handler = r.Class("Azur.Gameplay.Task.TaskDataHandler"); b.activeTasks = r.Field(b.handler, "m_taskActiveDic", "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.Task.TaskContainerGroup>");
    b.taskNodes = r.Field("Azur.Gameplay.Task.TaskContainerGroup", "m_taskNodeList", "System.Collections.Generic.List<Azur.Gameplay.Task.TaskNodeBase>");
    b.nodeComplete = r.Field("Azur.Gameplay.Task.TaskNodeBase", "isComplate", "System.Boolean");
    b.condition = r.Class("Azur.Gameplay.Task.TaskConditionNode"); b.branch = r.Class("Azur.Gameplay.Task.TaskBranchConditionNode");
    b.conditions = r.Field(b.condition, "conditionEntities", "System.Collections.Generic.List<Azur.Gameplay.Task.TaskEntityBase>");
    b.branches = r.Field(b.branch, "conditionEntities", "System.Collections.Generic.List<Azur.Gameplay.Task.TaskEntityBase>");
    b.taskContent = r.Field("Azur.Gameplay.Task.TaskEntityBase", "m_taskContent", "Azur.Gameplay.Task.TaskContentBaseData");
    b.entityComplete = r.Field("Azur.Gameplay.Task.TaskEntityBase", "m_isComplate", "System.Boolean");
    b.taskObject = r.Class("Azur.Gameplay.Task.TaskPlayableObject"); b.taskUnit = r.Field(b.taskObject, "m_PlayableUnit", kUnit);
    const std::array<std::string_view, 3> types{"Azur.Gameplay.Task.TaskCondCompletePlayableData", "Azur.Gameplay.Task.TaskCondPlayableIsFinishData", "Azur.Gameplay.Task.TaskCondPlayableStepData"};
    for (std::size_t i{}; i < types.size(); ++i) { b.contentClasses[i] = r.Class(types[i]); b.contentIds[i] = r.Field(b.contentClasses[i], i ? "<playableID>k__BackingField" : "<playableId>k__BackingField", "System.Int32"); }
    b.allEntities = r.Method("Lens.Gameplay.Modules.BigWorld.EntityManager", "GetAllEntities", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true);
    b.handleValid = r.Method("Lens.Gameplay.Modules.BigWorld.EntityHandle", "IsValid", "System.Boolean"); b.handleEntity = r.Method("Lens.Gameplay.Modules.BigWorld.EntityHandle", "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity");
    b.entityData = r.Field("Lens.Gameplay.Modules.BigWorld.Entity", "data", "Lens.Gameplay.Modules.BigWorld.BaseData"); b.configId = r.Field("Lens.Gameplay.Modules.BigWorld.BaseData", "<configId>k__BackingField", "System.Int32");
    b.entityId = r.Method("Lens.Gameplay.Modules.BigWorld.BaseData", "get_entityId", "System.Int32");
    b.entityTransform = r.Method("Lens.Gameplay.Modules.BigWorld.Entity", "get_transform", "Lens.Gameplay.Modules.BigWorld.RelativeTransform");
    b.transformPosition = r.Method("Lens.Gameplay.Modules.BigWorld.RelativeTransform", "get_worldPosition", "UnityEngine.Vector3");
    b.map = r.Field("Azur.Gameplay.World.Service.SceneService", "map", "Azur.Gameplay.World.Service.Map.MapService");
    const auto map = "Azur.Gameplay.World.Service.Map.MapService";
    b.objectsOfType = r.Method(map, "GetObjectsIdByType", kInts, {"Lens.Gameplay.Modules.Azur.EWorldObjectType"}); b.objectComplete = r.Method(map, "IsObjectComplete", "System.Boolean", {"System.Int32"});
    b.interact = r.Method(map, "TryInteractObject", "System.Void", {"System.Int32", "System.Int32", "System.Boolean", "Protocal.Cs.WorldObjInteractType", "System.Boolean", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Int32", "System.Int32", "Protocal.Cs.ExtWorldContext", "System.UInt32", "System.UInt32"});
    b.normalInteract = r.Enum("Protocal.Cs.WorldObjInteractType", "InteractNormal");
    const std::array<std::string_view, 4> names{"PuzzleItem", "PuzzleChestItem", "PetPuzzleAttrItem", "PetPuzzleTalkItem"};
    for (std::size_t i{}; i < names.size(); ++i) b.mechanisms[i] = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", names[i]);
    n::Require(!s.excluded_.empty(), "Playable exclusion profile is empty");
    s.bound_ = true;
}
} // namespace auto_puzzle::playables
