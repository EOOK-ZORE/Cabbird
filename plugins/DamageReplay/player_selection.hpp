#pragma once

#include "cabbird/sdk/il2cpp.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>

namespace damage_replay {
struct PlayerRow {
    std::uint32_t id{};
    std::uint64_t display_id{};
    std::int32_t player_entity{}, controlled_entity{};
    std::string name;
};
struct PlayerRoster {
    std::array<PlayerRow, 2> peers;
    std::size_t count{};
};
struct PlayerSelection {
    std::uint32_t id{};
    bool enabled{true};
};

// Read only in with_runtime on Game. Cache metadata identities, never managed
// objects. Render and damage admission consume copied account/entity identities.
class PlayerRosterReader {
    using Object = CabbirdIl2CppObjectV1;
    using Class = CabbirdIl2CppClassV1;
    using Method = CabbirdMethodInfoV1;
    using Field = CabbirdFieldInfoV1;
    using Runtime = cabbird::sdk::il2cpp::Context;
    struct Binding {
        Class *manager{}, *other{}, *uint32_type{};
        Field *manager_field{}, *present_field{};
        const Method *center{}, *self{}, *player{}, *display{}, *entity{}, *control{}, *name{}, *array{};
    } binding_;

    static const Method* Find(const Runtime& runtime, Class* owner, const char* name, const char* result,
                              bool is_static, std::initializer_list<const char*> parameters = {}) {
        const auto& api = runtime.Functions();
        for (; owner; owner = api.il2cpp_class_get_parent(owner)) {
            const Method* selected{};
            void* iterator{};
            while (const auto* method = api.il2cpp_class_get_methods(owner, &iterator)) {
                const auto* candidate = api.il2cpp_method_get_name(method);
                std::uint32_t implementation{};
                if (!candidate || std::strcmp(candidate, name) || api.il2cpp_method_get_param_count(method) != parameters.size() ||
                    runtime.TypeName(api.il2cpp_method_get_return_type(method)) != result ||
                    (((api.il2cpp_method_get_flags(method, &implementation) & 0x10u) != 0) != is_static)) continue;
                bool matches = true;
                std::uint32_t index{};
                for (const auto* expected : parameters)
                    matches = matches && runtime.TypeName(api.il2cpp_method_get_param(method, index++)) == expected;
                if (!matches) continue;
                if (selected) throw std::runtime_error(std::string("player metadata method is ambiguous: ") + name);
                selected = method;
            }
            if (selected) return selected;
        }
        throw std::runtime_error(std::string("player metadata method unavailable: ") + name);
    }
    static Field* FindField(const Runtime& runtime, Class* owner, const char* name, const char* type, bool is_static) {
        const auto& api = runtime.Functions();
        auto* field = runtime.FindField(owner, name);
        if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != type ||
            (((api.il2cpp_field_get_flags(field) & 0x10u) != 0) != is_static))
            throw std::runtime_error(std::string("player metadata field unavailable: ") + name);
        return field;
    }
    static Object* Invoke(const Runtime& runtime, const Method* method, Object* instance, void** arguments = nullptr) {
        Object* result{};
        if (!runtime.Invoke(method, instance, arguments, &result))
            throw std::runtime_error("player roster invocation failed");
        return result;
    }
    template<class T> static T Value(const Runtime& runtime, const Method* method, Object* instance) {
        auto* boxed = Invoke(runtime, method, instance);
        const auto* value = boxed ? runtime.Functions().il2cpp_object_unbox(boxed) : nullptr;
        if (!value) throw std::runtime_error("player roster scalar is unavailable");
        T result{};
        std::memcpy(&result, value, sizeof(result));
        return result;
    }
    void Bind(const Runtime& runtime) {
        const auto& api = runtime.Functions();
        if (!api.il2cpp_domain_get || !api.il2cpp_domain_get_assemblies || !api.il2cpp_assembly_get_image ||
            !api.il2cpp_image_get_name || !api.il2cpp_class_from_name || !api.il2cpp_class_get_methods ||
            !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count || !api.il2cpp_method_get_param ||
            !api.il2cpp_type_get_name || !api.il2cpp_type_get_object || !api.il2cpp_class_get_type || !api.il2cpp_free ||
            !api.il2cpp_runtime_invoke || !api.il2cpp_object_unbox ||
            !api.il2cpp_field_static_get_value || !api.il2cpp_field_get_value || !api.il2cpp_field_get_flags ||
            !api.il2cpp_method_get_return_type || !api.il2cpp_method_get_flags || !api.il2cpp_class_get_parent ||
            !api.il2cpp_class_get_field_from_name || !api.il2cpp_field_get_type || !api.il2cpp_object_get_class ||
            !api.il2cpp_class_is_assignable_from || !api.il2cpp_array_length || !api.il2cpp_array_object_header_size ||
            !api.il2cpp_string_length || !api.il2cpp_string_chars)
            throw std::runtime_error("player roster IL2CPP APIs are unavailable");
        Binding b;
        auto* world = runtime.FindClass("Assembly-CSharp.dll", "Lens.Gameplay.Modules.Azur", "AzurWorld");
        b.manager = runtime.FindClass("Assembly-CSharp.dll", "Azur.Gameplay.PlayerModule", "PlayerManager");
        auto* center = runtime.FindClass("Assembly-CSharp.dll", "Azur.Gameplay.PlayerModule", "PlayerDataCenter");
        auto* player = runtime.FindClass("Assembly-CSharp.dll", "Azur.Gameplay.PlayerModule", "AzurPlayerData");
        b.other = runtime.FindClass("Assembly-CSharp.dll", "Azur.Gameplay.PlayerModule", "OtherPlayerData");
        b.uint32_type = runtime.FindClass("mscorlib.dll", "System", "UInt32");
        auto* array = runtime.FindClass("mscorlib.dll", "System", "Array");
        if (!world || !b.manager || !center || !player || !b.other || !b.uint32_type || !array)
            throw std::runtime_error("player roster declaring types are unavailable");
        b.manager_field = FindField(runtime, world, "<playerMgr>k__BackingField", "Azur.Gameplay.PlayerModule.PlayerManager", true);
        b.present_field = FindField(runtime, center, "presentPlayerIds", "System.Collections.Generic.HashSet<System.UInt32>", false);
        b.center = Find(runtime, b.manager, "get_playerDataCenter", "Azur.Gameplay.PlayerModule.PlayerDataCenter", false);
        b.self = Find(runtime, b.manager, "get_myPlayerId", "System.UInt32", false);
        b.player = Find(runtime, b.manager, "GetOtherPlayerData", "Azur.Gameplay.PlayerModule.OtherPlayerData", false, {"System.UInt32"});
        b.display = Find(runtime, player, "get_displayPlayerId", "System.UInt64", false);
        b.entity = Find(runtime, player, "get_playerEntityId", "System.Int32", false);
        b.control = Find(runtime, b.other, "get_mainControlEntityId", "System.Int32", false);
        b.name = Find(runtime, b.other, "get_playerName", "System.String", false);
        b.array = Find(runtime, array, "CreateInstance", "System.Array", true, {"System.Type", "System.Int32"});
        binding_ = b;
    }
public:
    PlayerRoster Read(const CabbirdIl2CppApiV1& api) {
        const Runtime runtime(api);
        if (!binding_.manager) Bind(runtime);
        const auto& b = binding_;
        Object* manager{};
        api.il2cpp_field_static_get_value(b.manager_field, &manager);
        if (!manager) return {};
        if (!api.il2cpp_class_is_assignable_from(b.manager, api.il2cpp_object_get_class(manager)))
            throw std::runtime_error("player manager instance type disagrees with metadata");
        auto* center = Invoke(runtime, b.center, manager);
        if (!center) return {};
        Object* present{};
        api.il2cpp_field_get_value(center, b.present_field, &present);
        if (!present) return {};
        auto* set_class = api.il2cpp_object_get_class(present);
        if (runtime.TypeName(api.il2cpp_class_get_type(set_class)) != "System.Collections.Generic.HashSet<System.UInt32>")
            throw std::runtime_error("present player collection type disagrees with metadata");
        const auto count = Value<std::int32_t>(runtime, Find(runtime, set_class, "get_Count", "System.Int32", false), present);
        if (count < 0 || count > 3) throw std::runtime_error("player selection supports at most three players in the current map");
        if (!count) return {};
        auto* type = api.il2cpp_type_get_object(api.il2cpp_class_get_type(b.uint32_type));
        auto length = count;
        void* create_arguments[]{type, &length};
        auto* ids = Invoke(runtime, b.array, nullptr, create_arguments);
        if (!ids || api.il2cpp_array_length(ids) != static_cast<std::uint32_t>(count) ||
            runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(ids))) != "System.UInt32[]")
            throw std::runtime_error("player identity array shape disagrees with metadata");
        void* copy_arguments[]{ids};
        Invoke(runtime, Find(runtime, set_class, "CopyTo", "System.Void", false, {"System.UInt32[]"}), present, copy_arguments);
        const auto header = runtime.ArrayElementBase();
        if (!header) throw std::runtime_error("player identity array header is unavailable");
        std::array<std::uint32_t, 3> accounts{};
        std::memcpy(accounts.data(), reinterpret_cast<const std::uint8_t*>(ids) + header, count * sizeof(accounts[0]));
        std::sort(accounts.begin(), accounts.begin() + count);
        const auto self = Value<std::uint32_t>(runtime, b.self, manager);
        if (!self) return {};
        PlayerRoster roster;
        for (std::int32_t i{}; i < count; ++i) {
            if (!accounts[i] || accounts[i] == self) continue;
            void* arguments[]{&accounts[i]};
            auto* player = Invoke(runtime, b.player, manager, arguments);
            if (!player) continue; // The player can be present before its data is ready.
            if (!api.il2cpp_class_is_assignable_from(b.other, api.il2cpp_object_get_class(player)) || roster.count == roster.peers.size())
                throw std::runtime_error("peer player data shape disagrees with metadata");
            auto& row = roster.peers[roster.count++];
            row.id = accounts[i];
            row.display_id = Value<std::uint64_t>(runtime, b.display, player);
            row.player_entity = Value<std::int32_t>(runtime, b.entity, player);
            row.controlled_entity = Value<std::int32_t>(runtime, b.control, player);
            row.name = runtime.ReadString(Invoke(runtime, b.name, player), 256).value_or("");
        }
        return roster;
    }
};
} // namespace damage_replay
