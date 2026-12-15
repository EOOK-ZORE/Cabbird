// Developer script action ported from Kibo's dev/debug.lua menu command
// The host storage owns files; Worker reads and Game executes only on request
#include "cabbird/plugin_support/lua.hpp"
#include "cabbird/plugin_support/automation.hpp"

#include <atomic>
#include <mutex>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using cabbird::plugins::automation::WindowFrame;
enum class Error { None, Read, TooLarge, Encoding, Schedule, Runtime };
struct Script { std::uint64_t revision{}; std::string source; };
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdStorageServiceV1* storage{};
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    CabbirdGenerationHandleV1 window{};
    LuaBridge lua;
    std::mutex mutex;
    std::atomic_bool running{};
    std::array<char, 241> file{};
    std::string path{"debug.lua"};
    std::uint64_t revision{}, readRevision{};
    std::string readPath;
    bool reading{}, executing{};
    std::optional<Script> pending;
    std::vector<std::string> output;
    Error error{};
};
void Log(Context& c, std::string_view reason) noexcept {
    try {
        if (c.core && c.core->log) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView(std::string("LuaConsole: ") + std::string(reason)));
    } catch (...) {}
}
void Cancel(Context& c) {
    ++c.revision;
    c.pending.reset();
    c.error = Error::None;
}
void CABBIRD_CALL ReadScript(void* raw, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::string path;
        std::uint64_t revision;
        {
            std::scoped_lock lock(c.mutex);
            if (!c.running.load() || c.revision != c.readRevision) { c.reading = false; return; }
            path = c.readPath; revision = c.readRevision;
        }
        Error error{};
        std::size_t size{};
        std::string source;
        const auto query = c.storage->read(c.storage->user, StringView(path), {}, &size);
        if (!Succeeded(query) && query.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) error = Error::Read;
        else if (size > 1024U * 1024U) error = Error::TooLarge;
        else {
            source.resize(size);
            const auto result = c.storage->read(c.storage->user, StringView(path),
                {reinterpret_cast<std::uint8_t*>(source.data()), source.size()}, &size);
            if (!Succeeded(result) || size > source.size()) error = Error::Read;
            else source.resize(size);
            if (error == Error::None) {
                if (source.starts_with("\xef\xbb\xbf")) source.erase(0, 3);
                if (!source.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                    source.data(), static_cast<int>(source.size()), nullptr, 0) == 0) error = Error::Encoding;
            }
        }
        {
            std::scoped_lock lock(c.mutex);
            c.reading = false;
            if (!c.running.load() || c.revision != revision) return;
            c.error = error;
            if (error == Error::None) c.pending = Script{revision, std::move(source)};
        }
        if (error != Error::None) Log(c, error == Error::TooLarge ? "Script exceeds the 1 MiB limit" :
            error == Error::Encoding ? "Script is not valid UTF-8" : "Script file could not be read");
    } catch (...) {
        try {
            std::scoped_lock lock(c.mutex);
            c.reading = false;
            if (c.running.load() && c.revision == c.readRevision) c.error = Error::Read;
        } catch (...) {}
    }
}
void RequestRun(Context& c) {
    std::scoped_lock lock(c.mutex);
    if (!c.running.load() || c.reading || c.executing || c.pending || c.path.empty()) return;
    c.readRevision = ++c.revision; c.readPath = c.path; c.reading = true; c.error = Error::None;
    c.output.clear();
    CabbirdGenerationHandleV1 task{};
    if (!Succeeded(c.scheduler->schedule(c.scheduler->user, 0, ReadScript, &c, &task))) {
        c.reading = false;
        c.error = Error::Schedule;
    }
}
struct Execution { Context& context; const Script& script; };
CabbirdStatusV1 CABBIRD_CALL Execute(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& execution = *static_cast<Execution*>(raw);
    auto& c = execution.context;
    try {
        {
            std::scoped_lock lock(c.mutex);
            if (!c.running.load() || c.revision != execution.script.revision) return Ok();
        }
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const LuaRuntime runtime(*api);
        std::string error;
        std::vector<std::string> values;
        bool succeeded = c.lua.Bind(runtime, error) && c.lua.Started(runtime, error);
        if (succeeded) succeeded = c.lua.Evaluate(runtime, execution.script.source, values, error);
        if (!succeeded && error.empty()) error = "The game Lua VM has not started";
        {
            std::scoped_lock lock(c.mutex);
            if (c.revision == execution.script.revision && c.running.load()) {
                c.output = succeeded ? std::move(values) : std::vector<std::string>{error};
                c.error = succeeded ? Error::None : Error::Runtime;
            }
        }
        if (!succeeded) Log(c, error);
        return succeeded ? Ok() : Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::optional<Script> script;
        {
            std::scoped_lock lock(c.mutex);
            if (!c.running.load() || !c.pending) return;
            script = std::move(c.pending); c.pending.reset(); c.executing = true;
        }
        Execution execution{c, *script};
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Execute, &execution);
        std::scoped_lock lock(c.mutex);
        c.executing = false;
        if (!Succeeded(status) && c.revision == script->revision) c.error = Error::Runtime;
    } catch (...) {
        try { std::scoped_lock lock(c.mutex); c.executing = false; c.error = Error::Runtime; } catch (...) {}
    }
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->input_text || !ui->button_enabled || !ui->text) return;
        const WindowFrame frame(c.windows, c.window);
        if (!frame) return;
        if (ui->input_text(ui->user, StringView(c.text.Text("script.file", "Script file")), c.file.data(), c.file.size(), 0)) {
            std::scoped_lock lock(c.mutex);
            c.path = c.file.data();
            c.config.Queue(Json{{"path", c.path}});
        }
        bool canRun{}, canStop{};
        Error error;
        std::vector<std::string> output;
        {
            std::scoped_lock lock(c.mutex);
            canStop = c.reading || c.pending.has_value();
            canRun = !canStop && !c.executing && !c.path.empty(); error = c.error; output = c.output;
        }
        if (ui->button_enabled(ui->user, StringView(c.text.Text("action.run", "Run")), 0, 0, canRun)) RequestRun(c);
        if (ui->button_enabled(ui->user, StringView(c.text.Text("action.stop", "Cancel queued script")), 0, 0, canStop)) {
            std::scoped_lock lock(c.mutex);
            Cancel(c);
        }
        if (error == Error::Read) ui->text(ui->user, StringView(c.text.Text("error.read", "Cannot read the script from plugin storage")));
        if (error == Error::TooLarge) ui->text(ui->user, StringView(c.text.Text("error.large", "Script exceeds 1 MiB")));
        if (error == Error::Encoding) ui->text(ui->user, StringView(c.text.Text("error.encoding", "Save the script as UTF-8")));
        if (error == Error::Schedule) ui->text(ui->user, StringView(c.text.Text("error.schedule", "Cannot queue the script read")));
        if (error == Error::Runtime && output.empty()) ui->text(ui->user, StringView(c.text.Text("error.runtime", "Cannot execute the script in the game Lua VM")));
        for (const auto& line : output) ui->text(ui->user, StringView(line));
    } catch (...) { Log(c, "Draw callback failed"); }
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->storage = Query<CabbirdStorageServiceV1>(host, CABBIRD_STORAGE_SERVICE_V1_ID);
        c->scheduler = Query<CabbirdSchedulerServiceV1>(host, CABBIRD_SCHEDULER_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        if (!c->storage || !c->storage->read || !c->scheduler || !c->scheduler->schedule ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto configured = c->config.Bind(host, "lua-console-settings", ObjectSchema({
            {"path", {{"type", "string"}, {"maxLength", 240}}}}));
        if (!Succeeded(configured)) return configured;
        if (const auto settings = c->config.Read()) c->path = settings->at("path").get<std::string>();
        if (c->path.size() >= c->file.size()) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
        std::memcpy(c->file.data(), c->path.c_str(), c->path.size() + 1);
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Lua Console");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("lua-console"); spec.title = StringView(title);
        spec.initial_width = 600; spec.initial_height = 420;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto result = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(result)) c.running.store(true);
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        { std::scoped_lock lock(c.mutex); Cancel(c); }
        const bool saved = c.config.Stop();
        if (c.window.id) {
            const auto result = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(result) && result.code != CABBIRD_STATUS_V1_NOT_FOUND) return result;
            c.window = {};
        }
        return saved ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) || descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.lua-console"), StringView("Lua Console"), StringView("Cabbird"),
        StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
