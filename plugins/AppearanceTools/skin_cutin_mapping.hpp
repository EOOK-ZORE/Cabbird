#pragma once
#include "cabbird/sdk/il2cpp.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace cabbird::plugins::appearance::skin_cutin {
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Api = CabbirdIl2CppApiV2;
struct Replacement {
    int skill{}, skin_skill{};
    std::string source, target;
    // These are semantic configuration values, not memory layout offsets.
    std::array<int, 6> behavior{};
};
struct Mapping {
    int hero{}, clothing{};
    std::vector<Replacement> replacements;
};

// Short-lived Game-domain reader. Managed values are rooted only for this read;
// the resulting mapping owns strings and IDs, never game object pointers.
class Reader final {
public:
    explicit Reader(const Api& api) : a_(api) {}
    ~Reader() { for (auto handle : roots_) a_.v1.il2cpp_gchandle_free(handle); }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    std::string Type(const CabbirdIl2CppTypeV1* t) const { return sdk::il2cpp::Context(a_.v1).TypeName(t); }
    Class* Find(std::string_view ns, std::string_view name) {
        const auto key = std::string(ns) + "." + std::string(name);
        if (auto it = classes_.find(key); it != classes_.end()) return it->second;
        std::size_t count{};
        const auto** assemblies = a_.v1.il2cpp_domain_get_assemblies(a_.v1.il2cpp_domain_get(), &count);
        Class* result{};
        if (!assemblies || count > 4096) throw std::runtime_error("Cutin assembly metadata unavailable");
        for (std::size_t i = 0; i < count; ++i) {
            auto* image = a_.v1.il2cpp_assembly_get_image(assemblies[i]);
            auto* cls = a_.v1.il2cpp_class_from_name(image, std::string(ns).c_str(), std::string(name).c_str());
            if (cls) { if (result && result != cls) throw std::runtime_error("Ambiguous cutin class: " + key); result = cls; }
        }
        if (!result) throw std::runtime_error("Missing cutin class: " + key);
        classes_.emplace(key, result); return result;
    }
    const Method* Resolve(Class* cls, std::string_view name, std::string_view result,
                          std::initializer_list<std::string_view> parameters = {}, bool is_static = false) {
        std::string signature = std::string(name) + ":" + std::string(result) + (is_static ? ":static" : ":instance");
        for (auto p : parameters) signature += ":" + std::string(p);
        auto key = std::make_pair(cls, signature);
        if (auto it = methods_.find(key); it != methods_.end()) return it->second;
        for (auto* owner = cls; owner; owner = a_.v1.il2cpp_class_get_parent(owner)) {
            const Method* found{}; void* iterator{};
            while (auto* method = a_.v1.il2cpp_class_get_methods(owner, &iterator)) {
                if (name != a_.v1.il2cpp_method_get_name(method) || parameters.size() != a_.v1.il2cpp_method_get_param_count(method)) continue;
                uint32_t impl{};
                if (bool(a_.v1.il2cpp_method_get_flags(method, &impl) & 0x10) != is_static) continue;
                if (!result.empty() && Type(a_.v1.il2cpp_method_get_return_type(method)) != result) continue;
                bool match = true; uint32_t i{};
                for (auto p : parameters) if (Type(a_.v1.il2cpp_method_get_param(method, i++)) != p) match = false;
                if (!match) continue;
                if (found) throw std::runtime_error("Ambiguous cutin method: " + signature);
                found = method;
            }
            if (found) { methods_.emplace(key, found); return found; }
        }
        throw std::runtime_error("Missing cutin method: " + signature);
    }
    Object* Keep(Object* value) {
        if (value) {
            auto handle = a_.v1.il2cpp_gchandle_new(value, false);
            if (!handle) throw std::runtime_error("Cutin value rooting failed");
            try { roots_.push_back(handle); }
            catch (...) { a_.v1.il2cpp_gchandle_free(handle); throw; }
        }
        return value;
    }
    Object* Call(const Method* method, Object* object = nullptr, void** args = nullptr) {
        Object* result{}, *exception{};
        void* instance = object;
        if (object && a_.il2cpp_class_is_valuetype(a_.il2cpp_method_get_class(method))) instance = a_.v1.il2cpp_object_unbox(object);
        if (!sdk::il2cpp::Context(a_.v1).Invoke(method, static_cast<Object*>(instance), args, &result, &exception) || exception)
            throw std::runtime_error(std::string("Cutin invocation failed: ") + a_.v1.il2cpp_method_get_name(method));
        return Keep(result);
    }
    Object* Get(Object* object, std::string_view property, std::string_view type) {
        if (!object) throw std::runtime_error("Null cutin value: " + std::string(property));
        return Call(Resolve(a_.v1.il2cpp_object_get_class(object), "get_" + std::string(property), type), object);
    }
    template<class T> T Value(Object* boxed, std::string_view type) {
        if (!boxed) throw std::runtime_error("Null cutin scalar");
        auto* cls = a_.v1.il2cpp_object_get_class(boxed); uint32_t alignment{};
        if (Type(a_.v1.il2cpp_class_get_type(cls)) != type || !a_.il2cpp_class_is_valuetype(cls) || a_.il2cpp_class_value_size(cls, &alignment) != sizeof(T))
            throw std::runtime_error("Cutin scalar shape mismatch: " + std::string(type));
        T result{}; std::memcpy(&result, a_.v1.il2cpp_object_unbox(boxed), sizeof(result)); return result;
    }
    int Int(Object* object, std::string_view property) { return Value<int>(Get(object, property, "System.Int32"), "System.Int32"); }
    bool Bool(Object* object, std::string_view property) { return Value<bool>(Get(object, property, "System.Boolean"), "System.Boolean"); }
    std::string Text(Object* value) {
        if (!value) throw std::runtime_error("Null cutin string");
        const auto text = sdk::il2cpp::Context(a_.v1).ReadString(value, 4096);
        if (!text) throw std::runtime_error("Unreadable cutin string");
        return *text;
    }
    template<class T> T Field(Object* object, std::string_view name, std::string_view type) {
        if (!object) throw std::runtime_error("Null cutin field owner");
        auto* cls = a_.v1.il2cpp_object_get_class(object);
        CabbirdFieldInfoV1* field{};
        for (auto* owner = cls; owner; owner = a_.v1.il2cpp_class_get_parent(owner)) {
            auto* candidate = a_.v1.il2cpp_class_get_field_from_name(owner, std::string(name).c_str());
            if (candidate && Type(a_.v1.il2cpp_field_get_type(candidate)) == type) { field = candidate; break; }
        }
        if (!field || (a_.v1.il2cpp_field_get_flags(field) & 0x10)) throw std::runtime_error("Cutin field metadata changed: " + std::string(name));
        auto* fc = a_.il2cpp_class_from_type(a_.v1.il2cpp_field_get_type(field)); uint32_t alignment{};
        const auto size = a_.il2cpp_class_is_valuetype(fc) ? a_.il2cpp_class_value_size(fc, &alignment) : sizeof(void*);
        if (size != sizeof(T) || a_.il2cpp_field_get_offset(field) + size > static_cast<size_t>(a_.il2cpp_class_instance_size(cls))) throw std::runtime_error("Cutin field bounds changed");
        T value{}; a_.v1.il2cpp_field_get_value(object, field, &value); return value;
    }
    Object* Wrap(std::string_view type, int pointer) {
        auto* cls = Find("Azur.Core.MMap", type); uint32_t alignment{};
        if (!a_.il2cpp_class_is_valuetype(cls) || a_.il2cpp_class_value_size(cls, &alignment) != sizeof(pointer)) throw std::runtime_error("Cutin config wrapper shape changed");
        auto* boxed = Keep(a_.il2cpp_object_new(cls)); void* setter[]{&pointer};
        Call(Resolve(cls, "set_pointerOffset", "System.Void", {"System.Int32"}), boxed, setter);
        if (!Bool(boxed, "isValidConfig")) throw std::runtime_error("Cutin config wrapper is invalid");
        return boxed;
    }
    bool Location(std::string_view path) {
        auto* text = Keep(a_.il2cpp_string_new_len(path.data(), static_cast<uint32_t>(path.size())));
        void* args[]{text};
        return Value<bool>(Call(Resolve(Find("Lens.Framework", "AzurAssets"), "CheckLocationValid", "System.Boolean", {"System.String"}, true), nullptr, args), "System.Boolean");
    }
    std::vector<Object*> Array(Object* value, std::string_view item_type) {
        if (!value) throw std::runtime_error("Null cutin array");
        const int count = Int(value, "Count");
        if (count < 0 || count > 4096 || (visited_ += static_cast<unsigned>(count)) > 32768) throw std::runtime_error("Cutin configuration traversal bound exceeded");
        const auto* item = Resolve(a_.v1.il2cpp_object_get_class(value), "get_Item", item_type, {"System.Int32"});
        std::vector<Object*> result;
        for (int i = 0; i < count; ++i) { void* args[]{&i}; result.push_back(Call(item, value, args)); }
        return result;
    }
    Object* Table(std::string_view name, int id) {
        const std::string data = "Azur.Gameplay.Table." + std::string(name);
        auto* cls = Find("Azur.Gameplay.Table", std::string(name) + "Table");
        bool warn = false; void* args[]{&id, &warn};
        return Call(Resolve(cls, "GetData", data, {"System.Int32", "System.Boolean"}, true), nullptr, args);
    }
    std::map<int, int> Skills(Object* row, std::string_view property) {
        auto* dictionary = Get(row, property, "System.Collections.Generic.Dictionary<System.Int32,System.Int32>");
        auto* keys = Get(dictionary, "Keys", "System.Collections.Generic.Dictionary.KeyCollection<System.Int32,System.Int32>");
        auto* iterator = Call(Resolve(a_.v1.il2cpp_object_get_class(keys), "GetEnumerator", ""), keys);
        auto* cls = a_.v1.il2cpp_object_get_class(iterator);
        const auto* next = Resolve(cls, "MoveNext", "System.Boolean");
        const auto* item = Resolve(a_.v1.il2cpp_object_get_class(dictionary), "get_Item", "System.Int32", {"System.Int32"});
        std::map<int, int> result;
        while (Value<bool>(Call(next, iterator), "System.Boolean")) {
            if (result.size() >= 256) throw std::runtime_error("Cutin skill slot bound exceeded");
            int key = Int(iterator, "Current"); void* args[]{&key};
            result.emplace(key, Value<int>(Call(item, dictionary, args), "System.Int32"));
        }
        return result;
    }
    Object* Config(Object* reference, std::string_view expected, bool allow_other_type = false) {
        void* args[]{a_.v1.il2cpp_object_unbox(reference)};
        auto* value = Call(Resolve(Find("Azur.Core.MMap", "ConfigUObjectTable"), "GetConfigObject", "Azur.Core.MMap.ConfigObject", {"Azur.Core.MMap.UObjectId"}, true), nullptr, args);
        if (!Bool(value, "isValid")) throw std::runtime_error("Cutin config reference is unavailable");
        auto* type = Get(value, "runtimeType", "System.Type");
        const auto actual = Text(Get(type, "FullName", "System.String"));
        if (actual != "Azur.Core.MMap." + std::string(expected)) {
            if (allow_other_type) return nullptr;
            throw std::runtime_error("Cutin config type " + actual + "; expected " + std::string(expected));
        }
        return Wrap(expected, Field<int>(value, "pointerOffset", "System.Int32"));
    }
    struct Timeline {
        int player{}, track{}, group{}, line{}, fps{};
        std::array<int, 6> behavior{};
        float fade{};
        std::string path;
        // behaviorIndex identifies the authored object and differs between skin
        // assets. Match its track/time coordinates, not that per-asset ID.
        auto Key() const { return std::tie(player, track, group, line, fps, behavior[0], behavior[1], behavior[3], behavior[4], behavior[5], fade); }
    };
    std::vector<Timeline> Timelines(int skill) {
        void* args[]{&skill};
        auto* control = Call(Resolve(Find("Lens.Gameplay.Modules.BigWorld", "SkillConfigManager"), "GetById", "Azur.Core.MMap.ConfigSkillControlData", {"System.Int32"}, true), nullptr, args);
        if (!Bool(control, "isValidConfig") || Int(control, "skillId") != skill) throw std::runtime_error("Cutin skill config unavailable: " + std::to_string(skill));
        auto* players = Get(control, "skillPlayers", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigSkillPlayerData>");
        std::vector<Timeline> result; int player_index{};
        for (auto* player : Array(players, "Azur.Core.MMap.ConfigSkillPlayerData")) {
            auto* tracks = Get(player, "skillTrackDatas", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.UObjectId>");
            for (auto* ref : Array(tracks, "Azur.Core.MMap.UObjectId")) {
                auto* track = Config(ref, "ConfigBehaviorlineTrackControlData");
                if (Bool(track, "mute")) continue;
                auto* lines = Get(track, "behaviorlineControl", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.ConfigBehaviorlineControlData>");
                int line_index{};
                for (auto* line : Array(lines, "Azur.Core.MMap.ConfigBehaviorlineControlData")) {
                    auto* behaviors = Get(line, "behaviorList", "Azur.Core.Collection.ConfigArray<Azur.Core.MMap.UObjectId>");
                    for (auto* behavior_ref : Array(behaviors, "Azur.Core.MMap.UObjectId")) {
                        auto* behavior = Config(behavior_ref, "ConfigTimelineBehaviorV2Data", true);
                        if (!behavior) continue;
                        Timeline t; t.player = player_index; t.track = Int(track, "trackIndex"); t.group = Int(track, "trackGroupIndex"); t.line = line_index; t.fps = Int(control, "framePerSecond");
                        const char* properties[]{"behaviorGroupId", "timelineGroupIndex", "behaviorIndex", "startFrame", "frameCount", "showUI"};
                        for (std::size_t i = 0; i < t.behavior.size(); ++i) t.behavior[i] = Int(behavior, properties[i]);
                        t.fade = Value<float>(Get(behavior, "crossFadeTime", "System.Single"), "System.Single");
                        t.path = Text(Get(behavior, "timelinePath", "System.String"));
                        result.push_back(std::move(t));
                    }
                    ++line_index;
                }
            }
            ++player_index;
        }
        return result;
    }
    static void AddSkillPairs(std::map<int, int>& pairs, const std::map<int, int>& original,
                             const std::map<int, int>& selected) {
        for (auto [slot, source] : original) {
            if (source <= 0) continue;
            const auto it = selected.find(slot);
            // Missing/disabled slots cannot authorize a skill-wide replacement.
            const int target = it == selected.end() || it->second <= 0 ? 0 : it->second;
            auto [pair, inserted] = pairs.emplace(source, target);
            // Keep identity pairs too: A->A and A->B is ambiguous at runtime.
            // Zero marks a conflict and remains excluded on later slot merges.
            if (!inserted && pair->second != target) pair->second = 0;
        }
    }
    static std::vector<Replacement> PairTimelines(int source_skill, int target_skill,
                                                const std::vector<Timeline>& original,
                                                const std::vector<Timeline>& selected) {
        std::vector<Replacement> result;
        for (const auto& source : original) {
            const auto same_key = [&](const auto& value) { return source.Key() == value.Key(); };
            if (std::count_if(original.begin(), original.end(), same_key) != 1 ||
                std::count_if(selected.begin(), selected.end(), same_key) != 1) continue;
            const auto& target = *std::find_if(selected.begin(), selected.end(), same_key);
            if (source.path.empty() || target.path.empty() || source.path == target.path) continue;
            result.push_back({source_skill, target_skill, source.path, target.path, source.behavior});
        }
        return result;
    }
    Mapping Build(int hero, int clothing) {
        Mapping output{hero, clothing, {}};
        auto* skin = Table("TDHeroClothing", clothing);
        if (Int(skin, "clothingid") != clothing || Int(skin, "hero") != hero) throw std::runtime_error("Cutin clothing does not belong to hero");
        auto* base = Table("TDHero", hero);
        if (Int(base, "id") != hero) throw std::runtime_error("Cutin base hero row unavailable");
        const int battle = Int(skin, "battleInfo");
        auto* dressed = Table("TDHeroBattleInfo", battle);
        if (Int(dressed, "id") != battle) throw std::runtime_error("Cutin battle row unavailable");
        std::map<int, int> pairs;
        for (auto property : {"skillList", "aerialSkillList"})
            AddSkillPairs(pairs, Skills(base, property), Skills(dressed, property));
        for (auto [source_skill, target_skill] : pairs) {
            if (target_skill <= 0 || source_skill == target_skill) continue;
            const auto original = Timelines(source_skill), selected = Timelines(target_skill);
            for (auto& replacement : PairTimelines(source_skill, target_skill, original, selected)) {
                if (!Location(replacement.target)) throw std::runtime_error("Cutin destination asset unavailable");
                output.replacements.push_back(std::move(replacement));
            }
        }
        return output;
    }
private:
    const Api& a_;
    unsigned visited_{};
    std::vector<CabbirdIl2CppGCHandleV1> roots_;
    std::map<std::string, Class*, std::less<>> classes_;
    std::map<std::pair<Class*, std::string>, const Method*> methods_;
};
} // namespace cabbird::plugins::appearance::skin_cutin
