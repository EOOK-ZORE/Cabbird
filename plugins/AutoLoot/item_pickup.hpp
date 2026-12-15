#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>

namespace auto_loot {
namespace n = cabbird::plugins::native;
class ItemPickup final {
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kService = "Azur.Gameplay.World.Service.SceneService";
    static constexpr auto kMap = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr auto kEntityManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
    static constexpr auto kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    static constexpr auto kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
    static constexpr auto kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
    static constexpr auto kItem = "Lens.Gameplay.Modules.BigWorld.ItemEntity";
    static constexpr auto kItemKind = "Azur.Gameplay.Modules.EItemType";
    static constexpr auto kItemInfo = "Azur.Gameplay.Modules.GenericItemInfo";
    static constexpr auto kInteract = "Azur.Gameplay.World.WorldInteract.WorldInteractObject";
    static constexpr auto kInteractKind = "Azur.Gameplay.World.WorldInteract.InteractType";
    static constexpr auto kManager = "Azur.Gameplay.World.WorldInteract.WorldInteractManager";
    static constexpr auto kReason = "Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason";
    using Object = n::Object;
    using Vec3 = std::array<float, 3>;

    static Object* Static(n::Runtime& r, const char* type, const char* name, const char* result) {
        return r.Invoke(r.Method(type, name, result, {}, true));
    }
    template<class T> static T Value(n::Runtime& r, Object* object, const char* owner,
                                     const char* name, const char* result) {
        return r.Value<T>(r.Invoke(r.Method(owner, name, result), object), result);
    }
    static bool Near(const Vec3& point, const CabbirdUnityPlayerSnapshotV1& player, float radius) {
        double square{};
        for (std::size_t i{}; i < 3; ++i) {
            if (!std::isfinite(point[i])) return false;
            const auto delta = point[i] - player.position[i];
            square += delta * delta;
        }
        return square <= static_cast<double>(radius) * radius;
    }
    static bool InstanceOf(const CabbirdIl2CppApiV2& api, Object* object, n::ClassInfo* type) {
        return object && api.v1.il2cpp_class_is_assignable_from(type, api.v1.il2cpp_object_get_class(object));
    }
    static std::vector<Object*> Snapshot(n::Runtime& r, Object* collection) {
        std::vector<Object*> values;
        if (!collection) return values;
        auto* cls = r.Api().v1.il2cpp_object_get_class(collection);
        const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_Count", "System.Int32"), collection));
        n::Require(count >= 0, "Item interaction list has an invalid count");
        const auto limit = std::min(count, 4096);
        const auto* item = r.Method(cls, "get_Item", "@ref", {"System.Int32"});
        values.reserve(limit);
        for (std::int32_t i{}; i < limit; ++i) values.push_back(r.Invoke(item, collection, {&i}));
        return values;
    }
    int Category(n::Runtime& r, int config) {
        if (const auto found = categories_.find(config); found != categories_.end()) return found->second;
        const auto* lookup = r.Method("Azur.Gameplay.Modules.ItemHelper", "GetItemConfig", kItemInfo,
            {kItemKind, "System.Int32"}, true);
        for (std::size_t i{}; i < itemTypes_.size(); ++i) {
            auto kind = itemTypes_[i];
            Object* raw{};
            // A config id belongs to one item category; other category lookups
            // may be rejected by the game's own configuration provider.
            try { raw = r.Invoke(lookup, nullptr, {&kind, &config}); }
            catch (const std::exception&) { continue; }
            n::Root row(r, raw);
            if (row.Get() && r.Read<int>(row.Get(), "itemId", "System.Int32") == config &&
                r.Read<int>(row.Get(), "itemBigType", kItemKind) == kind) {
                categories_[config] = static_cast<int>(i);
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    template<class Settings>
    int Items(n::Runtime& r, const CabbirdIl2CppApiV2& api, Object* map,
              const CabbirdUnityPlayerSnapshotV1& player, const Settings& settings, std::uint64_t now) {
        if (!settings.items || std::none_of(settings.itemCategories.begin(), settings.itemCategories.end(),
                [](int value) { return value != 0; })) return 0;
        if (!itemsBound_) {
            constexpr const char* names[]{"CommonItem", "Pet", "Currency", "HomeBuilding", "PetEgg",
                "Accessory", "TaskItem", "CollectionTool"};
            for (std::size_t i{}; i < itemTypes_.size(); ++i) itemTypes_[i] = r.Enum(kItemKind, names[i]);
            normal_ = r.Enum("Protocal.Cs.WorldObjInteractType", "InteractNormal");
            itemsBound_ = true;
        }
        n::Root list(r, Static(r, kEntityManager, "GetAllItems",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>"));
        const auto* interact = r.Method(kMap, "TryInteractObject", "System.Void", {
            "System.Int32", "System.Int32", "System.Boolean", "Protocal.Cs.WorldObjInteractType",
            "System.Boolean", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Int32", "System.Int32",
            "Protocal.Cs.ExtWorldContext", "System.UInt32", "System.UInt32"});
        int sent{};
        for (auto* handle : Snapshot(r, list.Get())) {
            if (sent >= settings.maxSends) break;
            if (!handle || !Value<bool>(r, handle, kHandle, "IsValid", "System.Boolean")) continue;
            n::Root entity(r, r.Invoke(r.Method(kHandle, "get_entity", kEntity), handle));
            if (!entity.Get()) continue;
            n::Root data(r, r.Ref(entity.Get(), "data"));
            if (!data.Get()) continue;
            n::Require(r.Is(data.Get(), r.Class(kData)), "Item entity data has an incompatible runtime type");
            auto id = r.Read<int>(data.Get(), "<entityId>k__BackingField", "System.Int32");
            auto config = r.Read<int>(data.Get(), "<configId>k__BackingField", "System.Int32");
            if (id <= 0 || config <= 0 || itemDue_.contains(id)) continue;
            if (InstanceOf(api, entity.Get(), r.Class(kItem)) &&
                r.Read<int>(data.Get(), "<registeredID>k__BackingField", "System.Int32") > 0) continue;
            if (!Near(Value<Vec3>(r, data.Get(), kData, "GetPosition", "UnityEngine.Vector3"), player, settings.distance)) continue;
            const auto category = Category(r, config);
            if (category < 0 || !settings.itemCategories[category]) continue;
            itemDue_[id] = now + 2000;
            bool no{}; int zero{}; std::uint32_t zeroUnsigned{};
            r.Invoke(interact, map, {&config, &id, &no, &normal_, &no, nullptr, &zero, &zero,
                nullptr, &zeroUnsigned, &zeroUnsigned});
            ++sent;
        }
        return sent;
    }
    template<class Settings>
    int Books(n::Runtime& r, const CabbirdUnityPlayerSnapshotV1& player,
              const Settings& settings, std::uint64_t now, int budget) {
        if (!settings.books || budget <= 0) return 0;
        if (!booksBound_) {
            book_ = r.Enum(kInteractKind, "pickUpBook");
            voice_ = r.Enum(kInteractKind, "FoundVoiceOnce");
            click_ = r.Enum(kReason, "BtnClick");
            booksBound_ = true;
        }
        n::Root manager(r, Static(r, kWorld, "get_InteractMgr", kManager));
        if (!manager.Get()) return 0;
        const auto* getAll = r.Method(kManager, "GetAllWorldInteracts", "System.Void", {
            "System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"});
        // The game clears and fills this ref input list; it does not allocate it.
        auto* listType = r.Api().il2cpp_class_from_type(r.Api().v1.il2cpp_method_get_param(getAll, 0));
        Object* output = r.New(listType);
        r.Invoke(getAll, manager.Get(), {&output});
        n::Root list(r, output);
        int sent{};
        for (auto* object : Snapshot(r, list.Get())) {
            if (sent >= budget) break;
            if (!object || !Value<bool>(r, object, kInteract, "get_IsEnabled", "System.Boolean") ||
                !Value<bool>(r, object, kInteract, "get_CanTrigger", "System.Boolean")) continue;
            auto id = Value<int>(r, object, kInteract, "GetSID", "System.Int32");
            if (id <= 0 || bookDue_.contains(id)) continue;
            const auto kind = Value<int>(r, object, kInteract, "GetInteractType", kInteractKind);
            if (kind != book_ && kind != voice_) continue;
            if (kind == voice_) {
                n::Root action(r, r.Invoke(r.Method(kInteract, "GetAction",
                    "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase"), object));
                if (!action.Get() || r.Read<bool>(action.Get(), "m_Played", "System.Boolean")) continue;
            }
            if (!Near(Value<Vec3>(r, object, kInteract, "GetWorldPosition", "UnityEngine.Vector3"), player, settings.distance)) continue;
            bookDue_[id] = now + 3500;
            r.Invoke(r.Method(kInteract, "TriggerInteractEvt", "System.Void", {kReason}), object, {&click_});
            ++sent;
        }
        return sent;
    }
public:
    template<class Settings>
    int Tick(const CabbirdIl2CppApiV2& api, const CabbirdUnityPlayerSnapshotV1& player,
             const Settings& settings, std::uint64_t now) {
        if (!cabbird::plugins::PlayerValid(player)) return 0;
        n::Runtime r(api, &cache_);
        if (r.Value<bool>(Static(r, "Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean"))) return 0;
        n::Root world(r, Static(r, kWorld, "get_Instance", kWorld));
        n::Root service(r, Static(r, kWorld, "get_service", kService));
        if (!world.Get() || !service.Get() || !Value<bool>(r, service.Get(), kService, "get_inScene", "System.Boolean")) return 0;
        n::Root story(r, Static(r, kWorld, "get_StoryMgr", "Lens.Gameplay.Story.StoryManager"));
        if (story.Get() && Value<bool>(r, story.Get(), "Lens.Gameplay.Story.StoryManager", "get_IsPlaying", "System.Boolean")) return 0;
        constexpr auto dungeonType = "Azur.Gameplay.Dungeon.DungeonManager";
        n::Root dungeon(r, Static(r, kWorld, "get_DungeonMgr", dungeonType));
        if (dungeon.Get() && (Value<bool>(r, dungeon.Get(), dungeonType, "IsInDungeonTask", "System.Boolean") ||
            Value<bool>(r, dungeon.Get(), dungeonType, "IsInDungeonTaskInstance", "System.Boolean") ||
            Value<int>(r, dungeon.Get(), dungeonType, "GetCurrentDungeonTaskId", "System.Int32") > 0)) return 0;
        const auto scene = Value<int>(r, world.Get(), kWorld, "get_CurWorldId", "System.Int32");
        if (scene != scene_) { Reset(); scene_ = scene; }
        std::erase_if(itemDue_, [now](const auto& item) { return item.second <= now; });
        std::erase_if(bookDue_, [now](const auto& item) { return item.second <= now; });
        n::Root map(r, r.Ref(service.Get(), "map", kMap));
        if (!map.Get()) return 0;
        const auto sent = Items(r, api, map.Get(), player, settings, now);
        return sent + Books(r, player, settings, now, settings.maxSends - sent);
    }
    void Reset() {
        categories_.clear(); itemDue_.clear(); bookDue_.clear(); scene_ = 0;
    }
private:
    n::Cache cache_;
    std::unordered_map<int, int> categories_;
    std::unordered_map<int, std::uint64_t> itemDue_, bookDue_;
    std::array<int, 8> itemTypes_{};
    int scene_{}, normal_{}, book_{}, voice_{}, click_{};
    bool itemsBound_{}, booksBound_{};
};
}
