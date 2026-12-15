// Included by world.cpp inside its private namespace. Only Lua UI presenters
// receive a private read environment; the shared HeroStore and HeroData stay real.
namespace visual_tuning {
const void *started{}, *evaluate{};
bool installed{}, polling{};
ULONGLONG next_poll{};
std::string last_error;

constexpr std::string_view kPresenterScript = R"lua(
local key = "__cabbird_appearance_grade_visual_v1"
local state = rawget(_G, key)
if not enabled then
    if not state then return end
    state.enabled = false
    for i = #state.patches, 1, -1 do
        local patch = state.patches[i]
        if rawget(patch.class, patch.name) == patch.wrapper then
            rawset(patch.class, patch.name, patch.originalRaw)
        end
    end
    for instance, original in pairs(state.instances) do
        pcall(function()
            original(instance)
            if instance.heroGuid then state.realGrades[instance.heroGuid] = instance.heroStar end
        end)
    end
    for instance, detail in pairs(state.details) do
        pcall(function()
            detail.options.heroStar = state.realGrades[detail.options.heroGuid] or detail.options.heroStar
            detail.original(instance, detail.options)
        end)
    end
    rawset(_G, key, nil)
    return
end
assert(debug and debug.getupvalue and debug.upvaluejoin and debug.setupvalue
       and load and string.dump, "Grade UI function isolation is unavailable")
if not state then
    state = {enabled = true, patches = {}, classes = {}, realGrades = {},
             instances = setmetatable({}, {__mode = "k"}), details = setmetatable({}, {__mode = "k"})}
    rawset(_G, key, state)
end
state.enabled = true

local function patch(class, name, wrapper)
    local original = class[name]
    assert(type(original) == "function", "Grade UI method is unavailable: " .. name)
    local record = {class = class, name = name, originalRaw = rawget(class, name), wrapper = wrapper(original)}
    state.patches[#state.patches + 1] = record
    rawset(class, name, record.wrapper)
end

local function visualCopy(original)
    local clone = assert(load(string.dump(original), "@cabbird/grade-ui-visual", "b"))
    local foundEnvironment = false
    for i = 1, 64 do
        local name, value = debug.getupvalue(original, i)
        if not name then break end
        if name == "_ENV" then
            assert(type(value) == "table" and type(value.L_HeroStore) == "table",
                   "Grade UI HeroStore is unavailable")
            local realStore = value.L_HeroStore
            local store = setmetatable({getHeroStar = function(_, hero)
                local real = realStore:getHeroStar(hero)
                if hero and hero.guid then state.realGrades[hero.guid] = real end
                return 6
            end}, {__index = realStore})
            local environment = setmetatable({L_HeroStore = store}, {__index = value})
            debug.setupvalue(clone, i, environment)
            foundEnvironment = true
        else
            debug.upvaluejoin(clone, i, original, i)
        end
    end
    assert(foundEnvironment, "Grade UI renderer has no isolated environment")
    return clone
end

local function install(class)
    if state.classes[class] then return end
    -- Only these two presenters read the cosmetic grade. No shared getter,
    -- prototype data, native preview, growth event or reward callback is changed.
    local refresh = class.refreshHeroStar
    local refreshVisual = visualCopy(refresh)
    local sync = class.syncHeroStar
    local syncVisual = visualCopy(sync)
    patch(class, "refreshHeroStar", function(original)
        return function(self, ...)
            if not state.enabled then return original(self, ...) end
            state.instances[self] = refresh
            return refreshVisual(self, ...)
        end
    end)
    patch(class, "syncHeroStar", function(original)
        return function(self, ...)
            if not state.enabled then return original(self, ...) end
            return syncVisual(self, ...)
        end
    end)
    patch(class, "close", function(original)
        return function(self, ...)
            state.instances[self] = nil
            return original(self, ...)
        end
    end)
    state.classes[class] = true
end

local function installDetail(class)
    if state.classes[class] then return end
    -- Treat this screen as a preview so its activation/reward controls cannot
    -- use the cosmetic grade to invoke a real upgrade or reward operation.
    patch(class, "preOpen", function(original)
        return function(self, options, ...)
            if not state.enabled or type(options) ~= "table" then return original(self, options, ...) end
            local preview = {}
            for name, value in pairs(options) do preview[name] = value end
            local realOptions = {}
            for name, value in pairs(options) do realOptions[name] = value end
            realOptions.heroStar = state.realGrades[options.heroGuid] or options.heroStar
            state.details[self] = {original = original, options = realOptions}
            preview.heroStar, preview.isPreview = 6, true
            return original(self, preview, ...)
        end
    end)
    patch(class, "close", function(original)
        return function(self, ...)
            state.details[self] = nil
            return original(self, ...)
        end
    end)
    state.classes[class] = true
end

local function inspect(cache)
    if type(cache) ~= "table" then return end
    for name, class in pairs(cache) do
        if type(name) == "string" and type(class) == "table" then
            local normalized = name:gsub("/", "."):lower()
            if normalized == "ui.pages.heropanel.moduleherograde" then
                install(class)
            elseif normalized == "ui.pages.heropanel.pageherogradedetail" then
                installDetail(class)
            end
        end
    end
end
-- Modules are loaded on demand. Inspect caches without requiring/opening pages.
state.poll = function()
    inspect(package.loaded)
    inspect(package.pageLoaded)
end
state.poll()
)lua";
constexpr std::string_view kPollScript = R"lua(
local state = rawget(_G, "__cabbird_appearance_grade_visual_v1")
assert(state and type(state.poll) == "function", "Grade UI poll is unavailable")
state.poll()
)lua";

void Bind() {
    auto* manager = Class("Lens.Framework.Managers", "LuaManager");
    if (!started) started = Method(manager, "IsLuaStarted", {}, "System.Boolean", true);
    if (!evaluate) evaluate = Method(manager, "DoString", {"System.String"}, "System.Object[]", true);
}
bool Ready() { return started && evaluate; }
bool Apply(bool enabled, std::string& error) {
    if (!enabled && !installed) return true;
    if (!Ready()) { error = "Grade UI Lua metadata is unavailable"; return false; }
    if (!True(started, nullptr, error)) {
        if (!error.empty()) return false;
        installed = polling = false;
        if (!enabled) return true; // A stopped VM owns no live presenter patches.
        error = "Grade UI Lua VM has not started"; return false;
    }
    const std::string script = enabled && polling ? std::string(kPollScript) :
        std::string("local enabled = ") + (enabled ? "true\n" : "false\n") + std::string(kPresenterScript);
    auto* managed = api->string_new_len(script.data(), static_cast<unsigned>(script.size()));
    if (!managed) { error = "Grade UI script allocation failed"; return false; }
    ManagedRoot root(*api, managed); void* args[]{managed};
    // Keep cleanup enabled even if a chunk fails after installing some methods.
    installed = true;
    Call(evaluate, nullptr, args, error);
    if (!error.empty()) { polling = false; return false; }
    installed = polling = enabled; return true;
}
bool Set(bool enabled, std::string& error) {
    if (!Apply(enabled, error)) { last_error = error; return false; }
    hero_max_tuning = enabled; next_poll = 0; last_error.clear(); return true;
}
void Tick() {
    if (!hero_max_tuning || GetTickCount64() < next_poll) return;
    next_poll = GetTickCount64() + 1000;
    std::string error;
    if (!Apply(true, error)) last_error = error; else last_error.clear();
}
bool Stop(std::string& error) {
    if (!Apply(false, error)) return false;
    started = evaluate = nullptr; polling = false; next_poll = 0; last_error.clear(); return true;
}
} // namespace visual_tuning
