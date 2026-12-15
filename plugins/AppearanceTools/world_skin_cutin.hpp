// Included inside world.cpp's private namespace after its appearance state.
namespace local_cutin {
struct Cached {
    skin_cutin::Mapping mapping;
    std::string error;
    std::chrono::steady_clock::time_point retry_after{};
};
std::map<std::uint32_t, Cached> mappings;
MethodHook start_hook, path_hook;
using StartFunction = void(*)(ManagedObject*, const void*);
using PathFunction = ManagedObject*(*)(void*, const void*);
StartFunction original_start{};
PathFunction original_path{};
const skin_cutin::Replacement* active{}; // Game-only synchronous Start scope.
std::string hook_error, prepare_error, selection_error, path_error;

void Prepare(std::uint32_t hero, std::uint32_t clothing) noexcept {
    try {
        const auto now = std::chrono::steady_clock::now();
        const auto it = mappings.find(hero);
        if (it != mappings.end() && it->second.mapping.clothing == static_cast<int>(clothing) &&
            (it->second.error.empty() || now < it->second.retry_after)) return;
        Cached entry; entry.mapping.hero = static_cast<int>(hero); entry.mapping.clothing = static_cast<int>(clothing);
        try { skin_cutin::Reader reader(api->Api()); entry.mapping = reader.Build(static_cast<int>(hero), static_cast<int>(clothing)); }
        catch (const std::exception& e) { entry.error = e.what(); }
        catch (...) { entry.error = "Local cutin mapping preparation failed"; }
        // Retrying configuration reads must not request a model refresh. Bound
        // the cost while assets are still loading or the configuration is invalid.
        if (!entry.error.empty()) entry.retry_after = now + std::chrono::seconds(5);
        mappings[hero] = std::move(entry);
        prepare_error.clear();
    } catch (...) { prepare_error = "Local cutin mapping preparation failed"; }
}
std::optional<skin_cutin::Replacement> Select(ManagedObject* self) {
    skin_cutin::Reader reader(api->Api());
    auto* entity = reader.Get(self, "entity", "Lens.Gameplay.Modules.BigWorld.AliveEntity");
    auto* controlling = reader.Call(reader.Resolve(reader.Find("Lens.Gameplay.Modules.BigWorld", "EntityManager"),
        "get_ControllingHeroEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", {}, true));
    if (!entity || reader.Get(controlling, "entity", "Lens.Gameplay.Modules.BigWorld.Entity") != entity) return {};
    auto* data = reader.Keep(reader.Field<ManagedObject*>(entity, "data", "Lens.Gameplay.Modules.BigWorld.AliveData"));
    auto* config = reader.Get(data, "heroConfig", "Azur.Gameplay.Table.TDHero");
    const auto hero = static_cast<std::uint32_t>(reader.Int(config, "id"));
    const auto selected = chosen_hero_configs.find(hero);
    const auto cached = mappings.find(hero);
    if (selected == chosen_hero_configs.end() || cached == mappings.end() || !cached->second.error.empty() ||
        cached->second.mapping.clothing != static_cast<int>(selected->second)) return {};
    const int skill = reader.Field<int>(self, "<skillId>k__BackingField", "System.Int32");
    const auto& replacements = cached->second.mapping.replacements;
    if (std::none_of(replacements.begin(), replacements.end(), [&](const auto& r) { return r.skill == skill; })) return {};
    auto* behavior = reader.Wrap("ConfigTimelineBehaviorV2Data", reader.Field<int>(self, "m_data", "Azur.Core.MMap.ConfigTimelineBehaviorV2Data"));
    const auto path = reader.Text(reader.Get(behavior, "timelinePath", "System.String"));
    std::array<int, 6> key{};
    const char* properties[]{"behaviorGroupId", "timelineGroupIndex", "behaviorIndex", "startFrame", "frameCount", "showUI"};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = reader.Int(behavior, properties[i]);
    std::optional<skin_cutin::Replacement> result;
    for (const auto& r : replacements) if (r.skill == skill && r.source == path && r.behavior == key) {
        if (result) return {}; // A non-unique runtime binding keeps the original.
        result = r;
    }
    return result;
}
void StartHook(ManagedObject* self, const void* method) {
    CallbackLease callback;
    auto passthrough = [&] { if (original_start) original_start(self, method); };
    try {
        if (api && api->RunHook(start_hook, [&] {
            std::optional<skin_cutin::Replacement> selection;
            struct Scope {
                const skin_cutin::Replacement* previous;
                Scope() : previous(active) { active = nullptr; }
                ~Scope() { active = previous; }
            } scope;
            try {
                if (hero_enabled.load(std::memory_order_acquire) && start_hook.MatchesMethod(method) && path_hook.Healthy()) {
                    selection = Select(self);
                    selection_error.clear();
                }
            } catch (const std::exception& e) { selection_error = e.what(); }
            catch (...) { selection_error = "Local cutin selection failed"; }
            // The native async loader reads this getter before its first await.
            // Copy the mapping for this invocation, without retaining a game object.
            active = selection ? &*selection : nullptr;
            passthrough();
        }, passthrough)) return;
        passthrough();
    } catch (...) { /* Do not retry a native call that already started. */ }
}
ManagedObject* PathHook(void* config, const void* method) {
    CallbackLease callback;
    ManagedObject* result{};
    auto passthrough = [&] { if (original_path) result = original_path(config, method); };
    try {
        if (api && api->RunHook(path_hook, [&] {
            passthrough();
            if (!active || !hero_enabled.load(std::memory_order_acquire) || !path_hook.MatchesMethod(method)) return;
            try {
                if (api->String(result) != active->source) return;
                auto* replacement = api->string_new_len(active->target.data(), static_cast<unsigned>(active->target.size()));
                if (!replacement) throw std::runtime_error("Local cutin path allocation failed");
                result = replacement;
                path_error.clear();
            } catch (const std::exception& e) { path_error = e.what(); }
            catch (...) { path_error = "Local cutin path substitution failed"; }
        }, passthrough)) return result;
        passthrough();
    } catch (...) { /* Keep any successfully returned original path. */ }
    return result;
}
void Install() noexcept {
    try {
        skin_cutin::Reader reader(api->Api());
        const auto* start = reader.Resolve(reader.Find("Lens.Gameplay.Modules.BigWorld", "TimelineBehaviorV2"), "Start", "System.Void");
        auto* config_class = reader.Find("Azur.Core.MMap", "ConfigTimelineBehaviorV2Data");
        uint32_t alignment{};
        if (!api->class_is_valuetype(config_class) || api->class_value_size(config_class, &alignment) != sizeof(int))
            throw std::runtime_error("Cutin configuration wrapper shape changed");
        const auto* path = reader.Resolve(config_class, "get_timelinePath", "System.String");
        if (!start_hook.Installed() && !start_hook.Install(*api, start, reinterpret_cast<void*>(&StartHook), reinterpret_cast<void**>(&original_start), hook_error)) return;
        if (!path_hook.Installed() && !path_hook.Install(*api, path, reinterpret_cast<void*>(&PathHook), reinterpret_cast<void**>(&original_path), hook_error)) return;
        hook_error.clear();
    } catch (const std::exception& e) { hook_error = e.what(); }
    catch (...) { hook_error = "Local cutin hook setup failed"; }
}
std::string Reason() {
    if (!hook_error.empty()) return hook_error;
    if (!start_hook.Healthy() || !path_hook.Healthy()) return "Local cutin hook coverage was lost";
    if (!prepare_error.empty()) return prepare_error;
    if (!selection_error.empty()) return selection_error;
    if (!path_error.empty()) return path_error;
    for (const auto& [hero, value] : mappings) if (chosen_hero_configs.contains(hero) && !value.error.empty()) return value.error;
    return {};
}
void Clear() {
    mappings.clear(); prepare_error.clear(); selection_error.clear(); path_error.clear();
}
bool Stop(std::string& error) {
    if (!start_hook.Remove(error) || !path_hook.Remove(error)) return false;
    Clear(); active = nullptr; hook_error.clear();
    original_start = nullptr; original_path = nullptr;
    return true;
}
} // namespace local_cutin
