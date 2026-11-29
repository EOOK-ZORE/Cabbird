#pragma once

#include "cabbird/plugin_support/automation.hpp"

#include <unordered_set>

namespace auto_puzzle {
using namespace cabbird::plugins::automation;

// Runtime type identities; all layout and enum values come from metadata.
constexpr auto kAoi = "Lens.Gameplay.Modules.Azur.WorldAOIMgr";
constexpr auto kItem = "Lens.Gameplay.Modules.Azur.AOIItemBase";
constexpr auto kCondition = "Lens.Gameplay.Modules.Azur.AOIItemCreateCondMgr";
constexpr auto kCheckType = "Lens.Gameplay.Modules.Azur.EAOICheckType";

class PuzzleRange final {
    struct Item {
        CabbirdIl2CppGCHandleV1 handle{};
        std::int32_t version{}, sid{};
        float original{}, applied{};
    };
public:
    bool Owned() const { return manager_ != nullptr; }
    void Update(Metadata& m, const Runtime& r, const CabbirdUnityPlayerSnapshotV1& player, float distance) {
        if (!Owned() && distance == 0) return;
        const auto& api = r.Functions();
        const auto* getter = m.Resolve(r, m.Find(r, "Lens.Gameplay.Modules.Azur.AzurWorld"), "get_AOI", kAoi, {}, true);
        Root manager(r, m.Invoke(r, getter));
        if (!manager.get()) { Clear(r); return; }
        const auto mapId = m.Field<std::int32_t>(r, manager.get(), "m_MapId", "System.Int32");
        // The manager survives scene changes; pooled item SIDs can be reused.
        // An old scene's bounds must never be sent to the new scene's tree.
        if (Owned() && (api.il2cpp_gchandle_get_target(manager_) != manager.get() || mapId_ != mapId)) Clear(r);
        if (!Owned()) {
            if (distance == 0) return;
            manager_ = api.il2cpp_gchandle_new(manager.get(), false);
            Require(manager_ != nullptr, "Puzzle AOI manager root unavailable");
            mapId_ = mapId;
        }

        Root dictionary(r, m.Field<Object*>(r, manager.get(), "m_RangeCheckDict",
            "System.Collections.Concurrent.ConcurrentDictionary<System.Int32,Lens.Gameplay.Modules.Azur.AOIItemBase>"));
        Require(dictionary.get() != nullptr, "Puzzle AOI item registry unavailable");
        auto* playable = m.Find(r, "Lens.Gameplay.Modules.Azur.AOIItemPlayable");
        auto* prop = m.Find(r, "Lens.Gameplay.Modules.Azur.AOIItem_PlayableObject");
        // ConcurrentDictionary.Values is a native snapshot, so the AOI worker
        // cannot invalidate this enumeration while it processes the bounds queue.
        auto objects = m.SelectList(r, m.CollectionValues(r, dictionary.get()), kItem, [&](Object* item) {
            if (!item) return false;
            auto* cls = api.il2cpp_object_get_class(item);
            return cls == playable || cls == prop;
        });
        std::unordered_set<Object*> live;
        for (const auto& item : objects) live.insert(item.get());
        for (auto it = items_.begin(); it != items_.end();) {
            auto* item = api.il2cpp_gchandle_get_target(it->handle);
            if (!live.contains(item) || m.Value<std::int32_t>(r, item, "get_version", "System.Int32") != it->version ||
                m.Value<std::int32_t>(r, item, "GetSID", "System.Int32") != it->sid) {
                api.il2cpp_gchandle_free(it->handle);
                it = items_.erase(it);
            } else ++it;
        }
        items_.reserve(items_.size() + objects.size());
        for (const auto& held : objects) {
            auto* item = held.get();
            auto it = std::find_if(items_.begin(), items_.end(), [&](const Item& entry) {
                return api.il2cpp_gchandle_get_target(entry.handle) == item;
            });
            const bool inRadius = distance > 0 && InDistance(m.Value<Vec3>(r, item, "GetPos", "UnityEngine.Vector3"), player, distance);
            if (!inRadius && it == items_.end()) continue;
            const auto current = m.Value<float>(r, item, "GetRange", "System.Single");
            Require(std::isfinite(current) && current >= 0, "Puzzle AOI radius is invalid");
            if (!inRadius) {
                if (current == it->applied) SetRange(m, r, item, it->original);
                api.il2cpp_gchandle_free(it->handle);
                items_.erase(it);
            } else {
                const auto original = it != items_.end() && current == it->applied ? it->original : current;
                const auto target = std::max(original, distance);
                if (current == target) continue;
                if (it == items_.end()) {
                    const auto version = m.Value<std::int32_t>(r, item, "get_version", "System.Int32");
                    const auto sid = m.Value<std::int32_t>(r, item, "GetSID", "System.Int32");
                    const auto handle = api.il2cpp_gchandle_new(item, false);
                    Require(handle != nullptr, "Puzzle AOI item root unavailable");
                    items_.push_back({handle, version, sid, original, target});
                } else { it->original = original; it->applied = target; }
                // SetAOIRange refreshes the spatial tree through its native queue.
                SetRange(m, r, item, target);
            }
        }

        Root condition(r, m.Invoke(r, m.Member(r, manager.get(), "get_CondMgr", kCondition), manager.get()));
        Require(condition.get() != nullptr, "Puzzle creation conditions unavailable");
        if (condition_ && api.il2cpp_gchandle_get_target(condition_) != condition.get()) {
            api.il2cpp_gchandle_free(condition_); condition_ = nullptr;
        }
        auto type = m.StaticField<std::int32_t>(r, kCheckType, "PlayableItem", kCheckType);
        void* args[]{&type};
        const auto current = m.Value<std::int32_t>(r, condition.get(), "GetCreateRange", "System.Int32", {kCheckType}, args);
        const auto original = condition_ && current == appliedCondition_ ? originalCondition_ : current;
        // A nonpositive native creation radius means unrestricted, not zero.
        auto target = distance > 0 && original > 0 ? std::max(original, static_cast<std::int32_t>(std::ceil(distance))) : original;
        if (current != target) {
            if (!condition_) {
                condition_ = api.il2cpp_gchandle_new(condition.get(), false);
                Require(condition_ != nullptr, "Puzzle condition root unavailable");
            }
            originalCondition_ = original; appliedCondition_ = target;
            void* change[]{&type, &target};
            m.Invoke(r, m.Member(r, condition.get(), "ChangeCreateRange", "System.Void", {kCheckType, "System.Int32"}), condition.get(), change);
        }
        if (distance == 0) Clear(r);
    }
    std::size_t ExtendedItems() const { return items_.size(); }
private:
    static void SetRange(Metadata& m, const Runtime& r, Object* item, float value) {
        void* args[]{&value};
        m.Invoke(r, m.Member(r, item, "SetAOIRange", "System.Void", {"System.Single"}), item, args);
    }
    void Clear(const Runtime& r) {
        for (const auto& item : items_) r.Functions().il2cpp_gchandle_free(item.handle);
        items_.clear();
        if (condition_) r.Functions().il2cpp_gchandle_free(condition_);
        if (manager_) r.Functions().il2cpp_gchandle_free(manager_);
        condition_ = manager_ = nullptr;
    }
    CabbirdIl2CppGCHandleV1 manager_{}, condition_{};
    std::int32_t mapId_{}, originalCondition_{}, appliedCondition_{};
    std::vector<Item> items_;
};
} // namespace auto_puzzle
