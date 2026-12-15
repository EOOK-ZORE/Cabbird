#pragma once
// Native port of Kibo's capture flow by 1136665827 (CarolBcsi/Kibo 4c3eb0a),
// with route/port contributions by Sakuya, teki0815 and CarolBicsi

#include "cabbird/plugin_support/native_reply.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <string>

// Native counterpart of Kibo's card -> capture -> settlement transaction. Game
// metadata supplies every protocol identifier and object shape. The only async
// receiver is a managed ReplyInbox; the network never retains plugin code.
namespace cabbird::plugins::native {
struct CapturePosition { float x{}, y{}, z{}; };
static_assert(sizeof(CapturePosition) == 3 * sizeof(float));
struct CaptureCreature {
    std::int32_t entityId{}, petId{}, specialType{}, configId{};
    std::uint64_t uuid{};
    CapturePosition position{};
    std::string name;
    bool catchable{}, hostile{}, boss{};
    float hp{}, totalHp{};
};
inline constexpr auto kCaptureWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
inline constexpr auto kCaptureEntities = "Lens.Gameplay.Modules.BigWorld.EntityManager";
inline constexpr auto kCaptureHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
inline constexpr auto kCaptureManager = "Lens.Gameplay.Modules.BigWorld.PetCatchManager";

inline Object* CaptureManager(Runtime& r) {
    return r.Invoke(r.Method(kCaptureWorld, "get_PetCatchManagerMgr", kCaptureManager, {}, true));
}
inline std::int32_t CaptureWorldId(Runtime& r) {
    auto* proxy = r.Invoke(r.Method(kCaptureWorld, "get_proxyCenter", "Azur.Gameplay.World.Proxy.ProxyManager", {}, true));
    Require(proxy != nullptr, "World proxy is unavailable");
    return r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.World.Proxy.ProxyManager", "get_curWorldId", "System.Int32"), proxy));
}
inline Object* CaptureHandleOf(Runtime& r, std::int32_t entity) {
    return r.Invoke(r.Method(kCaptureEntities, "GetEntity", kCaptureHandle, {"System.Int32"}, true), nullptr, {&entity});
}
inline Object* CaptureData(Runtime& r, Object* handle) {
    if (!handle || !r.Value<bool>(r.Invoke(r.Method(kCaptureHandle, "IsValid", "System.Boolean"), handle))) return nullptr;
    auto* entity = r.Ref(handle, "<entity>k__BackingField", "Lens.Gameplay.Modules.BigWorld.Entity");
    auto* data = entity ? r.Ref(entity, "data", "@ref") : nullptr;
    Require(!data || r.Is(data, r.Class("Lens.Gameplay.Modules.BigWorld.BaseData")), "Entity data type mismatch");
    return data;
}
inline std::optional<CaptureCreature> ReadCaptureCreature(Runtime& r, Object* handle) {
    auto* data = CaptureData(r, handle);
    if (!data || !r.Is(data, r.Class("Lens.Gameplay.Modules.BigWorld.MonsterData"))) return {};
    auto* cls = r.Api().v1.il2cpp_object_get_class(data);
    CaptureCreature row;
    row.entityId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_entityId", "System.Int32"), data));
    row.uuid = r.Read<std::uint64_t>(data, "UUID", "System.UInt64");
    if (row.entityId <= 0 || !row.uuid) return {};
    auto entity_id = row.entityId;
    if (r.Value<bool>(r.Invoke(r.Method(kCaptureEntities, "IsEntityDead", "System.Boolean", {"System.Int32"}, true), nullptr, {&entity_id}))) return {};
    row.position = r.Value<CapturePosition>(r.Invoke(r.Method(cls, "GetPosition", "UnityEngine.Vector3"), data), "UnityEngine.Vector3");
    if (!std::isfinite(row.position.x) || !std::isfinite(row.position.y) || !std::isfinite(row.position.z)) return {};
    row.configId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_configId", "System.Int32"), data));
    auto* name = r.Invoke(r.Method(cls, "get_configName", "System.String"), data);
    row.name = name ? r.View().ReadString(name).value_or(std::string{}) : std::string{};
    auto* config = r.Invoke(r.Method(cls, "get_config", "Azur.Gameplay.Table.TDEnemy"), data);
    if (config) row.petId = r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemy", "get_petId", "System.Int32"), config));
    if (row.petId <= 0 && row.configId > 0) {
        auto id = row.configId;
        bool silent = false;
        auto* enemy = r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyTable", "GetData", "Azur.Gameplay.Table.TDEnemy",
            {"System.Int32", "System.Boolean"}, true), nullptr, {&id, &silent});
        if (!enemy || r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemy", "get_id", "System.Int32"), enemy)) != id) {
            auto* pack = r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyPackTable", "GetData", "Azur.Gameplay.Table.TDEnemyPack",
                {"System.Int32", "System.Boolean"}, true), nullptr, {&id, &silent});
            if (pack && r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyPack", "get_id", "System.Int32"), pack)) == id) {
                id = r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyPack", "get_enemyId", "System.Int32"), pack));
                enemy = id > 0 ? r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyTable", "GetData", "Azur.Gameplay.Table.TDEnemy",
                    {"System.Int32", "System.Boolean"}, true), nullptr, {&id, &silent}) : nullptr;
            } else enemy = nullptr;
        }
        if (enemy && r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemy", "get_id", "System.Int32"), enemy)) == id) {
            row.petId = r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemy", "get_petId", "System.Int32"), enemy));
            if (row.name.empty()) {
                auto* label = r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemy", "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString"), enemy);
                if (label) {
                    auto* text = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.Config.LangString", "get_value", "System.String"), label);
                    if (text) row.name = r.View().ReadString(text).value_or(std::string{});
                }
            }
        }
    }
    row.specialType = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_SpecialTypeParam", "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType"), data),
        "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType");
    const auto entity_type = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_entityType", "Lens.Gameplay.Modules.BigWorld.EEntityType"), data),
        "Lens.Gameplay.Modules.BigWorld.EEntityType");
    const auto camp = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_campType", "Lens.Gameplay.Modules.BigWorld.ECampType"), data),
        "Lens.Gameplay.Modules.BigWorld.ECampType");
    row.boss = entity_type == r.Enum("Lens.Gameplay.Modules.BigWorld.EEntityType", "KiBoBoss");
    row.hostile = camp == r.Enum("Lens.Gameplay.Modules.BigWorld.ECampType", "Monster") ||
        camp == r.Enum("Lens.Gameplay.Modules.BigWorld.ECampType", "Monster2");
    auto* properties = r.Invoke(r.Method(cls, "get_aliveProperty", "Lens.Gameplay.Modules.BigWorld.AliveProperty"), data);
    if (properties) {
        row.hp = r.Value<float>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.AliveProperty", "get_hp", "System.Single"), properties));
        row.totalHp = r.Value<float>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.AliveProperty", "get_TotalHp", "System.Single"), properties));
    }
    auto* hero = r.Invoke(r.Method(kCaptureEntities, "get_ControllingHeroEntity", kCaptureHandle, {}, true));
    auto* manager = CaptureManager(r);
    row.catchable = hero && manager && r.Value<bool>(r.Invoke(r.Method(kCaptureManager, "CanMonsterBeCatch", "System.Boolean",
        {kCaptureHandle, kCaptureHandle}), manager, {handle, hero}));
    return row;
}

class NativeCapture final {
public:
    using Clock = std::chrono::steady_clock;
    enum class Stage { Resolving, Card, Pet, Settlement, Refund, Complete, Failed };
    struct Request {
        std::uint64_t token{};
        std::int32_t petId{}, specialType{}, worldId{}, entityId{};
        std::uint64_t uuid{};
        std::array<double, 3> position{};
        double radius{25};
        std::uint32_t ball{};
        int waitSeconds{12};
        bool requireCatchable{};
    };
    struct Result {
        Stage stage{Stage::Resolving};
        bool success{}, timedOut{}, cancelled{};
        std::string error;
        CaptureCreature target;
        std::uint32_t ball{}, catchKey{};
        std::uint64_t guid{};
        [[nodiscard]] bool Terminal() const noexcept { return stage == Stage::Complete || stage == Stage::Failed; }
    };
    bool Prepare(Runtime& r, std::uint32_t ball) {
        // The whole transaction must be supported before the first reservation.
        // Checking only its current step could debit a card before discovering
        // that a later response is reset by the game's response pool.
        if (!protocols_ready_) {
            for (const auto name : {"CSProtoCatchPetCard", "CSProtoCatchPet", "CSProtoCatchPetPlayOver"})
                RequireUnpooledReply(r, r.Enum("Protocal.ProtoID.CSProtoIDType", name));
            protocols_ready_ = true;
        }
        if (!ball) {
            auto* manager = CaptureManager(r);
            Require(manager != nullptr, "Capture manager is unavailable");
            ball = r.Value<std::uint32_t>(r.Invoke(r.Method(kCaptureManager, "GetCurrentCatchBallId", "System.UInt32"), manager));
        }
        Require(ball && ball <= INT32_MAX, "Select a capture card");
        auto* bag = r.Invoke(r.Method(kCaptureWorld, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager", {}, true));
        Require(bag != nullptr, "Capture inventory is unavailable");
        auto item = static_cast<std::int32_t>(ball);
        const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(bag),
            "getItemNumByItemId", "System.Int32", {"System.Int32"}), bag, {&item}));
        Require(count > 0, "The selected capture card is depleted");
        prepared_ = ball;
        return true;
    }
    void Begin(Runtime& r, Request request) {
        Require(request.token && !jobs_.contains(request.token), "Capture request token is missing or reused");
        Require(request.worldId > 0 && CaptureWorldId(r) == request.worldId && request.petId >= 0 &&
            (request.petId > 0 || (request.entityId > 0 && request.uuid != 0)) &&
            request.specialType >= 0 && request.specialType <= 5 && std::isfinite(request.radius) && request.radius > 0 &&
            std::all_of(request.position.begin(), request.position.end(), [](double value) { return std::isfinite(value); }),
            "Capture target belongs to an incompatible world or identity");
        if (!request.ball) request.ball = prepared_;
        Prepare(r, request.ball);
        request.ball = prepared_;
        request.waitSeconds = std::clamp(request.waitSeconds, 1, 30);
        auto owned = std::make_unique<Job>();
        owned->request = request; owned->result.ball = request.ball; owned->epoch = epoch_;
        owned->deadline = Clock::now() + std::chrono::seconds(request.waitSeconds);
        // Publish ownership before allocation or Invoke can submit a request.
        // A managed invocation may throw after its observable network effect.
        auto& job = *jobs_.emplace(request.token, std::move(owned)).first->second;
        try {
        if (request.entityId) {
            const auto row = ReadCaptureCreature(r, CaptureHandleOf(r, request.entityId));
            Require(row && Match(*row, request) && (!request.uuid || request.uuid == row->uuid), "Capture target changed before submission");
            job.result.target = *row;
            SendCard(r, job, true);
        } else {
            auto* list = r.Invoke(r.Method(kCaptureEntities, "GetAllMonsters", "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true));
            Require(list != nullptr, "Live capture targets are unavailable");
            job.list = r.Api().v1.il2cpp_gchandle_new(list, false);
            Require(job.list != nullptr, "Capture target scan root is unavailable");
        }
        } catch (...) {
            if (!job.unreconciled) { job.result.stage = Stage::Failed; ResetJob(r, job); }
            throw;
        }
    }
    Result Poll(Runtime& r, std::uint64_t token) {
        const auto found = jobs_.find(token);
        Require(found != jobs_.end(), "Capture request was not found");
        Advance(r, *found->second);
        return found->second->result;
    }
    void Tick(Runtime& r) {
        std::exception_ptr first;
        for (auto& [token, job] : jobs_) {
            static_cast<void>(token);
            try { Advance(r, *job); } catch (...) { if (!first) first = std::current_exception(); }
        }
        if (first) std::rethrow_exception(first);
    }
    void Timeout(std::uint64_t token) {
        const auto found = jobs_.find(token);
        if (found == jobs_.end()) return;
        auto& job = *found->second;
        job.result.timedOut = true; job.result.cancelled = true;
        if (job.result.error.empty()) job.result.error = "capture_timeout";
    }
    void Expire(std::uint64_t token) { Timeout(token); }
    bool Forget(Runtime& r, std::uint64_t token) {
        const auto found = jobs_.find(token);
        if (found == jobs_.end()) return true;
        auto& job = *found->second;
        if (!job.result.Terminal() || job.unreconciled) { Timeout(token); return false; }
        ResetJob(r, job); jobs_.erase(found); return true;
    }
    bool Stop(Runtime& r) {
        ++epoch_;
        for (auto& [token, job] : jobs_) { static_cast<void>(token); job->result.cancelled = true; }
        std::exception_ptr first;
        try { Tick(r); } catch (...) { first = std::current_exception(); }
        bool drained = true;
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            auto& job = *it->second;
            if (job.result.Terminal() && !job.unreconciled) { ResetJob(r, job); it = jobs_.erase(it); }
            else { drained = false; ++it; }
        }
        if (first) std::rethrow_exception(first);
        return drained;
    }
    [[nodiscard]] bool Owned() const noexcept { return !jobs_.empty(); }
    [[nodiscard]] bool Has(std::uint64_t token) const noexcept { return jobs_.contains(token); }
    std::string Inspect(std::uint64_t token) const {
        const auto found = jobs_.find(token);
        if (found == jobs_.end()) return "capture request not found";
        const auto& j = *found->second;
        return "token=" + std::to_string(token) + " world=" + std::to_string(j.request.worldId) + " entity=" +
            std::to_string(j.result.target.entityId) + " uuid=" + std::to_string(j.result.target.uuid) +
            " stage=" + std::to_string(static_cast<int>(j.result.stage)) + " error=" + j.result.error;
    }
private:
    struct Job {
        Request request;
        Result result;
        ReplyInbox inbox;
        CabbirdIl2CppGCHandleV1 list{};
        std::size_t index{};
        std::uint64_t epoch{};
        Clock::time_point deadline{};
        double nearest{std::numeric_limits<double>::infinity()};
        bool unreconciled{};
    };
    static double Distance(const CaptureCreature& row, const Request& request) {
        const double x = row.position.x - request.position[0], y = row.position.y - request.position[1], z = row.position.z - request.position[2];
        return x * x + y * y + z * z;
    }
    static bool Match(const CaptureCreature& row, const Request& request) {
        return (request.petId == 0 || row.petId == request.petId) && row.specialType == request.specialType && Distance(row, request) <= request.radius * request.radius &&
            (!request.requireCatchable || row.catchable);
    }
    static void Property(Runtime& r, Object* object, std::string_view name, std::string_view type, void* value) {
        r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), "set_" + std::string(name), "System.Void", {type}), object, {value});
    }
    template<class T> static void Property(Runtime& r, Object* object, std::string_view name, T value) {
        Property(r, object, name, ScalarName<T>(), &value);
    }
    static void Send(Runtime& r, Job& job, Object* request, std::string_view protocol, Stage stage) {
        auto id = r.Enum("Protocal.ProtoID.CSProtoIDType", protocol);
        auto channel = r.Enum("Lens.Framework.Managers.NetChannel", "Main");
        auto state = r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.Core.Net.NetManager", "get_GameConnectStatus",
            "Azur.Gameplay.Core.Net.EGameConnectStatus", {}, true)), "Azur.Gameplay.Core.Net.EGameConnectStatus");
        Require(state == r.Enum("Azur.Gameplay.Core.Net.EGameConnectStatus", "InGame"), "Capture network is reconnecting");
        const auto* send = r.Method("Azur.Gameplay.Core.Net.NetManager", "SendMessage", "System.Void",
            {"Protocal.ProtoID.CSProtoIDType", "ProtoBuf.IExtensible", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean", "Lens.Framework.Managers.NetChannel"}, true);
        ReplyInbox next;
        next.Create(r);
        auto* callback = next.Callback(r);
        job.inbox.Reset(r);
        job.inbox.Swap(next);
        job.result.stage = stage;
        job.unreconciled = true;
        job.deadline = Clock::now() + std::chrono::seconds(job.request.waitSeconds);
        bool mask = false;
        r.Invoke(send, nullptr, {&id, request, callback, &mask, &channel});
    }
    static std::uint32_t Weather(Runtime& r) {
        auto* value = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.GameTime", "GetServerPeriod", "@enum32", {}, true));
        return static_cast<std::uint32_t>(r.Value<std::int32_t>(value, "@enum32"));
    }
    static void SendCard(Runtime& r, Job& job, bool create) {
        auto* request = r.New("Protocal.Cs.CSCatchPetCard");
        Property(r, request, "clientParam", job.result.target.uuid);
        Property(r, request, "itemId", job.request.ball);
        Property(r, request, "isCreate", create);
        if (!create) Property(r, request, "catchKey", job.result.catchKey);
        Send(r, job, request, "CSProtoCatchPetCard", create ? Stage::Card : Stage::Refund);
    }
    static void SendPet(Runtime& r, Job& job, const CaptureCreature& current) {
        auto* request = r.New("Protocal.Cs.CSCatchPet");
        Property(r, request, "tarId", current.uuid); Property(r, request, "itemId", job.request.ball);
        Property(r, request, "catchKey", job.result.catchKey); Property(r, request, "dayWeather", Weather(r));
        auto* position = r.New("Protocal.Cs.EntityPosition");
        Property(r, position, "x", current.position.x); Property(r, position, "y", current.position.y); Property(r, position, "z", current.position.z);
        Property(r, request, "position", "Protocal.Cs.EntityPosition", position);
        Send(r, job, request, "CSProtoCatchPet", Stage::Pet);
    }
    static void SendSettlement(Runtime& r, Job& job) {
        auto* request = r.New("Protocal.Cs.CSCatchPetPlayOver");
        Property(r, request, "tarId", job.result.target.uuid); Property(r, request, "dayWeather", Weather(r));
        Send(r, job, request, "CSProtoCatchPetPlayOver", Stage::Settlement);
    }
    void Advance(Runtime& r, Job& job) {
        if (job.result.Terminal()) return;
        if (job.epoch != epoch_) job.result.cancelled = true;
        if (!job.result.cancelled && CaptureWorldId(r) != job.request.worldId) job.result.cancelled = true;
        if (Clock::now() >= job.deadline) { job.result.timedOut = true; job.result.cancelled = true; if (job.result.error.empty()) job.result.error = "capture_timeout"; }
        if (job.result.stage == Stage::Resolving) {
            if (job.result.cancelled) { job.result.stage = Stage::Failed; ResetJob(r, job); return; }
            auto* list = r.Api().v1.il2cpp_gchandle_get_target(job.list);
            Require(list != nullptr, "Capture target scan was released");
            auto* cls = r.Api().v1.il2cpp_object_get_class(list);
            const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_Count", "System.Int32"), list));
            Require(count >= 0 && count <= 100000, "Live capture target count is invalid");
            for (unsigned budget{}; job.index < static_cast<std::size_t>(count) && budget < 16; ++budget) {
                auto index = static_cast<std::int32_t>(job.index++);
                auto* handle = r.Invoke(r.Method(cls, "get_Item", kCaptureHandle, {"System.Int32"}), list, {&index});
                auto row = ReadCaptureCreature(r, handle);
                if (row && Match(*row, job.request)) {
                    const auto distance = Distance(*row, job.request);
                    if (distance < job.nearest) { job.nearest = distance; job.result.target = *row; }
                }
            }
            if (job.index != static_cast<std::size_t>(count)) return;
            r.Api().v1.il2cpp_gchandle_free(std::exchange(job.list, nullptr));
            if (!job.result.target.uuid) { job.result.stage = Stage::Failed; job.result.error = "target_not_found"; return; }
            const auto current = ReadCaptureCreature(r, CaptureHandleOf(r, job.result.target.entityId));
            if (!current || current->uuid != job.result.target.uuid || !Match(*current, job.request)) {
                job.result.stage = Stage::Failed; job.result.error = "target_changed"; return;
            }
            job.result.target = *current;
            SendCard(r, job, true); return;
        }
        const auto reply = job.inbox.Poll(r);
        if (!reply) return; // A timeout never repeats an already submitted request.
        const auto stage = job.result.stage;
        if (stage == Stage::Card || stage == Stage::Refund) {
            if (reply->code != 0) {
                job.inbox.Reset(r); job.result.stage = Stage::Failed;
                job.result.error = (stage == Stage::Card ? "card_rejected:" : "refund_rejected:") + std::to_string(reply->code);
                // A definitive server response completes this RPC even when
                // the requested refund was rejected. Preserve the failure for
                // the user, rather than retaining an inbox that can never move.
                job.unreconciled = false;
                return;
            }
            if (stage == Stage::Refund) {
                // The original game/fork refund callback consumes only code.
                // Its msgId+sequence and this unique inbox establish identity;
                // the server does not promise optional credential echoes here.
                job.inbox.Reset(r); job.unreconciled = false; job.result.stage = Stage::Failed;
                job.result.success = false;
                if (job.result.error.empty()) job.result.error = "capture_cancelled";
                return;
            }
            Require(r.TypeName(reply->payload) == "Protocal.Cs.SCCatchPetCard", "Capture-card response type mismatch");
            auto* cls = r.Api().v1.il2cpp_object_get_class(reply->payload);
            const auto key = r.Value<std::uint32_t>(r.Invoke(r.Method(cls, "get_catchKey", "System.UInt32"), reply->payload));
            // Only catchKey is required by the original card response contract.
            // The transport key and this flight's inbox identify the response;
            // optional echo fields are not evidence about server guarantees.
            Require(key > 0, "Capture-card response has no credentials"); job.result.catchKey = key;
            if (job.result.cancelled) { SendCard(r, job, false); return; }
            const auto current = ReadCaptureCreature(r, CaptureHandleOf(r, job.result.target.entityId));
            if (job.result.cancelled || !current || current->uuid != job.result.target.uuid || !Match(*current, job.request)) {
                job.result.cancelled = true; SendCard(r, job, false); return;
            }
            SendPet(r, job, *current); return;
        }
        if (stage == Stage::Pet) {
            if (reply->code != 0) { job.result.error = "capture_rejected:" + std::to_string(reply->code); SendCard(r, job, false); return; }
            Require(r.TypeName(reply->payload) == "Protocal.Cs.SCCatchPet", "Capture response type mismatch");
            auto* cls = r.Api().v1.il2cpp_object_get_class(reply->payload);
            job.result.success = r.Value<bool>(r.Invoke(r.Method(cls, "get_success", "System.Boolean"), reply->payload));
            job.result.guid = r.Value<std::uint64_t>(r.Invoke(r.Method(cls, "get_guid", "System.UInt64"), reply->payload));
            SendSettlement(r, job); return;
        }
        if (stage == Stage::Settlement) {
            if (reply->code != 0) { job.inbox.Reset(r); job.unreconciled = false; job.result.success = false;
                job.result.stage = Stage::Failed; job.result.error = "settlement_rejected:" + std::to_string(reply->code); return; }
            // The settlement callback has no payload contract in the source;
            // code confirms the already submitted, independently tracked RPC.
            job.inbox.Reset(r); job.unreconciled = false;
            job.result.stage = job.result.success ? Stage::Complete : Stage::Failed;
            if (!job.result.success) job.result.error = "capture_unsuccessful";
        }
    }
    static void ResetJob(Runtime& r, Job& job) {
        job.inbox.Reset(r);
        if (job.list) r.Api().v1.il2cpp_gchandle_free(std::exchange(job.list, nullptr));
    }
    std::map<std::uint64_t, std::unique_ptr<Job>> jobs_;
    std::uint64_t epoch_{};
    std::uint32_t prepared_{};
    bool protocols_ready_{};
};
}
