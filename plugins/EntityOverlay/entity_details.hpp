#pragma once

#include "cabbird/plugin_support/automation.hpp"

#include <chrono>
#include <set>

namespace entity_overlay {
using namespace cabbird::plugins::automation;

enum class DetailKind : std::uint32_t { Other, Chest, Collectible, Teleport };
struct Detail {
    float hp{}, weakness{};
    bool hasHp{}, hasWeakness{}, shiny{};
    DetailKind kind{};
};
struct MapMark {
    Vec3 position;
    std::int32_t id{}, group{};
    std::string label;
    bool active{}, complete{};
};
struct ProjectedMark {
    MapMark mark;
    Vec3 screen;
    float screenHeight{};
};
// Unity's documented Matrix4x4 value uses column-major storage
struct Matrix4 { float values[16]{}; };
static_assert(sizeof(Matrix4) == 64 && sizeof(Vec3) == 12);
inline Vec3 ProjectPoint(Vec3 point, const Matrix4& view, const Matrix4& projection, float width, float height) {
    const auto& a = view.values;
    const auto& b = projection.values;
    const float x = a[0]*point.x + a[4]*point.y + a[8]*point.z + a[12];
    const float y = a[1]*point.x + a[5]*point.y + a[9]*point.z + a[13];
    const float z = a[2]*point.x + a[6]*point.y + a[10]*point.z + a[14];
    const float w = a[3]*point.x + a[7]*point.y + a[11]*point.z + a[15];
    const float cx = b[0]*x + b[4]*y + b[8]*z + b[12]*w;
    const float cy = b[1]*x + b[5]*y + b[9]*z + b[13]*w;
    const float cw = b[3]*x + b[7]*y + b[11]*z + b[15]*w;
    if (!std::isfinite(cw) || std::abs(cw) < 0.000001f) return {0, 0, -1};
    return {(cx/cw + 1)*width*0.5f, (cy/cw + 1)*height*0.5f, -z};
}

// All methods run inside with_runtime. Only numbers and native strings escape
// a callback; metadata identities are runtime-owned and are never engine objects
class Details final {
public:
    Detail Inspect(const Runtime& runtime, Object* data, bool health, bool toughness, bool flash) {
        Detail result;
        const auto name = metadata_.Name(runtime, data);
        if (name.find("Chest") != std::string::npos) result.kind = DetailKind::Chest;
        else if (name.find("Transfer") != std::string::npos) result.kind = DetailKind::Teleport;
        else if (name.find("ItemData") != std::string::npos) result.kind = DetailKind::Collectible;
        if (flash) {
            auto* cls = runtime.Functions().il2cpp_object_get_class(data);
            if (runtime.FindMethod(cls, "get_IsFlash", 0))
                result.shiny = metadata_.Value<bool>(runtime, data, "get_IsFlash", "System.Boolean");
        }
        if (health || toughness) {
            auto* cls = runtime.Functions().il2cpp_object_get_class(data);
            auto* field = runtime.FindField(cls, "<aliveProperty>k__BackingField");
            if (field) {
                Root alive(runtime, metadata_.Field<Object*>(runtime, data, "<aliveProperty>k__BackingField",
                    "Lens.Gameplay.Modules.BigWorld.AliveProperty"));
                if (alive.get()) {
                    if (health) result.hasHp = Number(runtime, alive.get(), "get_hp", result.hp);
                    if (toughness) result.hasWeakness = Number(runtime, alive.get(), "get_weaknessPoint", result.weakness);
                }
            }
        }
        return result;
    }

    // Keep the recovered per-frame budget. Reacquire the live collections each
    // frame instead of retaining managed objects or a borrowed runtime API table
    void ScanMap(const Runtime& runtime) {
        Root world(runtime, metadata_.Invoke(runtime, metadata_.Resolve(runtime,
            metadata_.Find(runtime, "Lens.Gameplay.Modules.Azur.AzurWorld"), "get_Instance",
            "Lens.Gameplay.Modules.Azur.AzurWorld", {}, true)));
        if (!world.get()) { ResetMap(); return; }
        const auto city = metadata_.Value<std::int32_t>(runtime, world.get(), "get_CurWorldId", "System.Int32");
        Root service(runtime, metadata_.Invoke(runtime, metadata_.Resolve(runtime,
            metadata_.Find(runtime, "Lens.Gameplay.Modules.Azur.AzurWorld"), "get_service",
            "Azur.Gameplay.World.Service.SceneService", {}, true)));
        if (!service.get()) { ResetMap(); return; }
        Root map(runtime, metadata_.Field<Object*>(runtime, service.get(), "map",
            "Azur.Gameplay.World.Service.Map.MapService"));
        if (!map.get()) { ResetMap(); return; }
        const auto identity = reinterpret_cast<std::uintptr_t>(map.get());
        if (city != world_ || identity != mapIdentity_) {
            ResetMap(); world_ = city; mapIdentity_ = identity;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < nextScan_) return;
        static constexpr std::pair<const char*, int> kinds[]{
            {"ChestGold",1},{"ChestSilver",1},{"ChestIron",1},{"ChestWooden",1},{"Chest",1},
            {"PuzzleChestItem",1},{"ChestEnemies",1},{"Oculus",2},{"Wumi",2},{"GuideNavigator",2},
            {"PuzzleItem",2},{"RepairItem",2},{"PetPuzzleAttrItem",2},{"PetPuzzleTalkItem",2},{"Playable",2},
            {"Item",3},{"BreakableItem",3},{"PlayableBreakableItem",3},{"KiboEgg",4},
            {"AffixBoss",5},{"KiboArea",5},{"FixedEnemies",5},{"RandomEnemies",5},
            {"TransferPointSmall",6},{"TransferPointSecondary",6},{"STP",6},
            {"FishingPoint",7},{"WildBuffPoint",7},{"NestCoopPoint",7}};
        std::size_t work = 24;
        const auto deadline = now + std::chrono::microseconds(750);
        while (category_ < std::size(kinds) && work && std::chrono::steady_clock::now() < deadline) {
            const auto [name, group] = kinds[category_];
            const auto type = metadata_.StaticField<std::int32_t>(runtime,
                "Lens.Gameplay.Modules.Azur.EWorldObjectType", name,
                "Lens.Gameplay.Modules.Azur.EWorldObjectType");
            void* args[]{const_cast<std::int32_t*>(&city), const_cast<std::int32_t*>(&type)};
            auto* mapClass = runtime.Functions().il2cpp_object_get_class(map.get());
            const auto* candidate = runtime.FindMethodBySignature(mapClass, "GetObjectsIdByType",
                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
            Require(candidate != nullptr, "Map ID collection method is unavailable");
            const auto listType = runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(candidate));
            Root ids(runtime, metadata_.Invoke(runtime, metadata_.Member(runtime, map.get(), "GetObjectsIdByType",
                listType.c_str(), {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}), map.get(), args));
            if (!ids.get()) { ++category_; index_ = 0; --work; continue; }
            const auto count = metadata_.Value<std::int32_t>(runtime, ids.get(), "get_Count", "System.Int32");
            Require(count >= 0 && count <= 100000, "Map ID collection size is invalid");
            if (index_ >= count) { ++category_; index_ = 0; --work; continue; }
            while (index_ < count && work && std::chrono::steady_clock::now() < deadline) {
                --work;
                auto index = index_++;
                void* itemArgs[]{&index};
                const auto id = metadata_.Value<std::int32_t>(runtime, ids.get(), "get_Item", "System.Int32",
                    {"System.Int32"}, itemArgs);
                if (id <= 0 || !seen_.insert(id).second) continue;
                const auto mark = ReadMapMark(runtime, map.get(), city, id, group);
                if (mark) pending_.push_back(*mark);
            }
        }
        if (category_ == std::size(kinds)) {
            Require(metadata_.Value<std::int32_t>(runtime, world.get(), "get_CurWorldId", "System.Int32") == city,
                "World changed during map scanning");
            marks_ = std::move(pending_);
            pending_.clear(); seen_.clear(); category_ = 0; index_ = 0;
            nextScan_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        }
    }

    std::vector<ProjectedMark> ProjectMap(const Runtime& runtime, const double origin[3], float maximumDistance,
                                         bool chests, bool items, bool monsters, bool teleport) {
        std::vector<ProjectedMark> projected;
        if (marks_.empty()) return projected;
        Root camera(runtime, metadata_.Invoke(runtime, metadata_.Resolve(runtime,
            metadata_.Find(runtime, "UnityEngine.Camera"), "get_main", "UnityEngine.Camera", {}, true)));
        if (!camera.get()) return projected;
        const auto width = metadata_.Value<std::int32_t>(runtime, camera.get(), "get_pixelWidth", "System.Int32");
        const auto height = metadata_.Value<std::int32_t>(runtime, camera.get(), "get_pixelHeight", "System.Int32");
        const auto view = metadata_.Value<Matrix4>(runtime, camera.get(), "get_worldToCameraMatrix", "UnityEngine.Matrix4x4");
        const auto projection = metadata_.Value<Matrix4>(runtime, camera.get(), "get_projectionMatrix", "UnityEngine.Matrix4x4");
        Require(width > 0 && height > 0, "Camera viewport is unavailable");
        const auto squared = [&](const MapMark& mark) {
            const double dx = mark.position.x - origin[0], dy = mark.position.y - origin[1], dz = mark.position.z - origin[2];
            return dx * dx + dy * dy + dz * dz;
        };
        std::vector<const MapMark*> ordered;
        ordered.reserve(marks_.size());
        for (const auto& mark : marks_) ordered.push_back(&mark);
        std::stable_sort(ordered.begin(), ordered.end(), [&](const auto* first, const auto* second) {
            return squared(*first) < squared(*second);
        });
        bool projectionValidated{};
        for (const auto* entry : ordered) {
            const auto& mark = *entry;
            if (mark.group != 6 && (!mark.active || mark.complete)) continue;
            if ((mark.group <= 2 && !chests) || ((mark.group == 3 || mark.group == 4 || mark.group == 7) && !items) ||
                (mark.group == 5 && !monsters) || (mark.group == 6 && !teleport)) continue;
            const auto distance = std::sqrt(squared(mark));
            if (!std::isfinite(distance) || (maximumDistance > 0 && distance > maximumDistance)) continue;
            const auto screen = ProjectPoint(mark.position, view, projection, static_cast<float>(width), static_cast<float>(height));
            if (!std::isfinite(screen.x) || !std::isfinite(screen.y) || !std::isfinite(screen.z)) continue;
            if (screen.z > 0 && !projectionValidated) {
                auto point = mark.position;
                void* args[]{&point};
                const auto native = metadata_.Value<Vec3>(runtime, camera.get(), "WorldToScreenPoint", "UnityEngine.Vector3",
                    {"UnityEngine.Vector3"}, args);
                Require(std::isfinite(native.x) && std::isfinite(native.y) && std::isfinite(native.z) &&
                    std::abs(native.x - screen.x) < 0.5f && std::abs(native.y - screen.y) < 0.5f &&
                    std::abs(native.z - screen.z) < 0.01f, "Map projection does not match the active camera");
                projectionValidated = true;
            }
            projected.push_back({mark, screen, static_cast<float>(height)});
            if (projected.size() >= 256) break;
        }
        return projected;
    }
    void ResetMap() {
        marks_.clear(); pending_.clear(); seen_.clear(); category_ = 0; index_ = 0;
        world_ = 0; mapIdentity_ = 0; nextScan_ = {};
    }

private:
    bool Number(const Runtime& runtime, Object* owner, const char* getter, float& value) {
        const auto& api = runtime.Functions();
        auto* cls = api.il2cpp_object_get_class(owner);
        const auto* candidate = runtime.FindMethod(cls, getter, 0);
        if (!candidate) return false;
        const auto type = runtime.TypeName(api.il2cpp_method_get_return_type(candidate));
        if (type != "System.Single" && type != "Lens.Gameplay.Modules.BigWorld.MyFloat") return false;
        Root boxed(runtime, metadata_.Invoke(runtime, metadata_.Member(runtime, owner, getter, type.c_str()), owner));
        if (!boxed.get()) return false;
        if (type == "System.Single") value = metadata_.Unbox<float>(runtime, boxed.get(), "System.Single");
        else {
            // Pass the runtime-owned unboxed value, never a copied MyFloat layout
            const auto* convert = metadata_.Resolve(runtime,
                metadata_.Find(runtime, "Lens.Gameplay.Modules.BigWorld.MyFloat"), "op_Implicit", "System.Single",
                {"Lens.Gameplay.Modules.BigWorld.MyFloat"}, true);
            void* storage = api.il2cpp_object_unbox(boxed.get());
            Require(storage != nullptr, "MyFloat storage is unavailable");
            void* args[]{storage};
            Root converted(runtime, metadata_.Invoke(runtime, convert, nullptr, args));
            value = metadata_.Unbox<float>(runtime, converted.get(), "System.Single");
        }
        return std::isfinite(value);
    }
    std::optional<MapMark> ReadMapMark(const Runtime& runtime, Object* map, std::int32_t city,
                                     std::int32_t id, int group) {
        MapMark mark; mark.id = id; mark.group = group;
        void* idArgs[]{&id};
        mark.active = metadata_.Value<bool>(runtime, map, "IsObjectActive", "System.Boolean", {"System.Int32"}, idArgs);
        mark.complete = group != 6 && metadata_.Value<bool>(runtime, map, "IsObjectComplete", "System.Boolean",
            {"System.Int32"}, idArgs);
        void* rowArgs[]{&id, &city};
        Root row(runtime, metadata_.Invoke(runtime, metadata_.Resolve(runtime,
            metadata_.Find(runtime, "Azur.Gameplay.Table.TDWorldmapTable"), "GetData", "Azur.Gameplay.Table.TDWorldmap",
            {"System.Int32", "System.Int32"}, true), nullptr, rowArgs));
        std::int32_t spawner{};
        if (row.get() && metadata_.Value<std::int32_t>(runtime, row.get(), "get_id", "System.Int32") == id &&
            metadata_.Value<std::int32_t>(runtime, row.get(), "get_cityId", "System.Int32") == city) {
            mark.position = metadata_.Value<Vec3>(runtime, row.get(), "get_Position", "UnityEngine.Vector3");
            spawner = metadata_.Value<std::int32_t>(runtime, row.get(), "get_spawnerId", "System.Int32");
        } else {
            Root dynamic(runtime, metadata_.Invoke(runtime, metadata_.Member(runtime, map, "GetDynamicData",
                "Azur.Gameplay.Table.WorldMapObjCfgData", {"System.Int32"}), map, idArgs));
            if (!dynamic.get() || metadata_.Field<std::int32_t>(runtime, dynamic.get(), "worldMapId", "System.Int32") != id ||
                metadata_.Field<std::int32_t>(runtime, dynamic.get(), "mapId", "System.Int32") != city) return {};
            mark.position = metadata_.Field<Vec3>(runtime, dynamic.get(), "pos", "UnityEngine.Vector3");
            spawner = metadata_.Field<std::int32_t>(runtime, dynamic.get(), "spawnerId", "System.Int32");
        }
        if (!std::isfinite(mark.position.x) || !std::isfinite(mark.position.y) || !std::isfinite(mark.position.z)) return {};
        if (spawner > 0) {
            bool printError{};
            void* spawnerArgs[]{&spawner, &printError};
            Root config(runtime, metadata_.Invoke(runtime, metadata_.Resolve(runtime,
                metadata_.Find(runtime, "Azur.Gameplay.Table.TDWorldSpawnerTable"), "GetData", "Azur.Gameplay.Table.TDWorldSpawner",
                {"System.Int32", "System.Boolean"}, true), nullptr, spawnerArgs));
            if (config.get()) {
                Root localized(runtime, metadata_.Invoke(runtime, metadata_.Member(runtime, config.get(), "get_name",
                    "Lens.Gameplay.Modules.BigWorld.Config.LangString"), config.get()));
                if (localized.get()) {
                    Root text(runtime, metadata_.Invoke(runtime, metadata_.Member(runtime, localized.get(), "get_value",
                        "System.String"), localized.get()));
                    mark.label = runtime.ReadString(text.get()).value_or(std::string{});
                }
            }
        }
        return mark;
    }
    Metadata metadata_;
    std::vector<MapMark> marks_, pending_;
    std::set<std::int32_t> seen_;
    std::int32_t world_{}, index_{};
    std::uintptr_t mapIdentity_{}; // Compared for scene identity; never dereferenced
    std::size_t category_{};
    std::chrono::steady_clock::time_point nextScan_;
};
} // namespace entity_overlay
