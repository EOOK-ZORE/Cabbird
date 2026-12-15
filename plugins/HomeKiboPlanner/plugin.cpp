// MVP: read homestead buildings and Kibo labor data in the Game domain,
// rank candidates per station in a Worker task, and show the result.
#include "home_data.hpp"
#include "home_dispatch.hpp"
#include "home_mcp.hpp"
#include "home_scan.hpp"

#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/services/plugin_state.h"
#include "cabbird/sdk/services/web.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <windows.h>

namespace {
using namespace cabbird::plugins;
using home_kibo::Snapshot;
using home_kibo::PlanOptions;

enum Phase : int { kIdle = 0, kScanning = 1, kParsing = 2, kReady = 3, kFailed = 4 };
enum class Action { None, Refresh, Apply, Clear };

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    std::mutex options_mutex;
    PlanOptions options;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdWebServiceV1* web{};
    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 task{};
    CabbirdGenerationHandleV1 web_app{};
    std::atomic_bool requested{false};
    std::atomic<Action> action{Action::None};
    bool dispatch_after_scan{};
    std::atomic_bool clearing{false};
    std::atomic_int clear_remaining{-1};
    // The game assigns the hub Kibos to their stations asynchronously, so the
    // rescan after a run waits a moment instead of reading stale slots.
    std::chrono::steady_clock::time_point rescan_at{};
    std::atomic<int> phase{kIdle};
    std::chrono::steady_clock::time_point next_auto_scan{};
    bool initial_scan_requested{};
    // Dispatch: one station per step, serial, each step verified by read-back.
    std::atomic_int dispatch_state{0};  // 0 idle, 1 running, 2 done, 3 failed, 4 no changes, 5 manual
    int dispatch_phase{};  // 0 hub request, 1 hub read-back, 2 facility request, 3 facility read-back
    std::atomic_size_t dispatch_index{0};
    std::atomic_int dispatch_ok{0};
    std::atomic_int dispatch_skipped{0};
    std::atomic_bool dispatch_reconcile_pending{false};
    std::atomic_size_t dispatch_reconciled_total{0};
    int dispatch_verify_attempts{};
    bool dispatch_verified{};
    bool dispatch_status_confirmed{};
    bool dispatch_status_working{};
    bool dispatch_status_released{};
    bool dispatch_checked_working{};
    bool dispatch_hub_requested{};
    std::chrono::steady_clock::time_point dispatch_next{};
    std::mutex dispatch_mutex;
    std::vector<home_kibo::DispatchStep> dispatch_steps;
    home_kibo::DispatchStep dispatch_current;
    std::string dispatch_error;
    std::atomic<std::shared_ptr<const Snapshot>> snapshot;
    std::mutex raw_mutex;
    std::string raw;
    std::filesystem::path directory;
    std::atomic<std::shared_ptr<const std::string>> failure;
    struct Diagnostic {
        const char* name;
        std::string text;
        bool append;
    };
    std::mutex diagnostic_mutex;
    std::mutex diagnostic_io;
    std::string mcp_url;
    std::vector<Diagnostic> diagnostics;
};

const char* SlotKey(std::string_view slot) {
    if (slot == "plant") return "slot.plant";
    if (slot == "water") return "slot.water";
    if (slot == "harvest") return "slot.harvest";
    if (slot == "collect") return "slot.collect";
    if (slot == "ranch-manager") return "slot.ranch-manager";
    if (slot == "pasture") return "slot.pasture";
    if (slot == "hatch") return "slot.hatch";
    return "slot.station";
}

const char* SlotEnglish(std::string_view slot) {
    if (slot == "plant") return "Plant";
    if (slot == "water") return "Water";
    if (slot == "harvest") return "Harvest";
    if (slot == "collect") return "Gather";
    if (slot == "ranch-manager") return "Ranch manager";
    if (slot == "pasture") return "Grazing";
    if (slot == "hatch") return "Hatch";
    return "Craft";
}

const char* ErrorEnglish(std::string_view code) {
    if (code == "stores") return "homestead data is not loaded";
    if (code == "lua-class") return "the game Lua manager was not found";
    if (code == "lua-started") return "the game Lua startup check is unavailable";
    if (code == "lua-off") return "the game Lua environment is not running";
    if (code == "lua-method") return "the game Lua method shape does not match";
    if (code == "lua-source") return "the scan script could not be allocated";
    if (code == "lua-invoke") return "the scan script failed";
    if (code == "lua-result") return "the scan script returned nothing";
    if (code == "lua-string") return "the scan result could not be read";
    if (code == "lua-api") return "the IL2CPP call table is incomplete";
    if (code == "parse") return "the scan result is not valid JSON";
    if (code == "scheduler") return "the worker task could not be queued";
    if (code == "lua-native") return "the scan raised a native exception";
    return "the scan failed";
}

void FailScan(Context& c, std::string reason) {
    const auto failure = std::make_shared<const std::string>(std::move(reason));
    c.failure.store(failure);
    c.phase.store(kFailed);
    if (c.dispatch_reconcile_pending.load()) {
        c.dispatch_state.store(3);
        c.dispatch_reconcile_pending.store(false);
    }
    if (!c.core || !c.core->log) return;
    try {
        const auto message = Format(c.text, "log.scan-failed", "Homestead scan failed: {0}",
                                    {std::string_view(*failure)});
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(message));
    } catch (...) {
    }
}

void WriteDiagnostic(Context& c, const char* name, std::string_view text);
void WritePlan(Context& c, const Snapshot& snapshot);
void AppendLog(Context& c, std::string_view line);

void ParseScan(Context& c) {
    std::string raw;
    {
        std::lock_guard lock(c.raw_mutex);
        raw.swap(c.raw);
    }
    WriteDiagnostic(c, "scan.json", raw);
    auto snapshot = std::make_shared<Snapshot>(home_kibo::Parse(raw));
    PlanOptions options;
    {
        std::lock_guard lock(c.options_mutex);
        options = c.options;
    }
    if (snapshot->ok) home_kibo::Plan(*snapshot, options);
    WriteDiagnostic(c, "parse.json",
                    std::string("{\"ok\":") + (snapshot->ok ? "true" : "false") +
                        ",\"rows\":" + std::to_string(snapshot->rows.size()) +
                        ",\"error\":\"" + snapshot->error + "\"}");
    if (snapshot->ok) WritePlan(c, *snapshot);
    const bool reconciling = c.dispatch_reconcile_pending.load();
    if (snapshot->ok && reconciling && c.clearing.load()) {
        const auto remaining = home_kibo::BuildClearSteps(*snapshot);
        c.clear_remaining.store(remaining ? static_cast<int>(remaining->size()) : -1);
        c.dispatch_state.store(remaining && remaining->empty() ? 2 : 3);
    } else if (snapshot->ok && reconciling) {
        std::vector<home_kibo::DispatchStep> steps;
        {
            std::lock_guard lock(c.dispatch_mutex);
            steps = c.dispatch_steps;
        }
        int confirmed = 0;
        int notConfirmed = 0;
        int reconciled = 0;
        for (const auto& step : steps) {
            if (!step.leaveVacant && (step.ranchReleaseOnly || step.releaseCurrentOnly || step.exitHubOnly))
                continue;
            ++reconciled;
            std::string actual;
            for (const auto& row : snapshot->rows) {
                const bool sameSlot = step.ranch
                    ? row.block == step.ranchBlock && row.ranchSlot == step.ranchSlot
                    : row.buildGuidValue == step.buildGuidValue && row.slot == step.slot;
                if (!sameSlot) continue;
                actual = row.currentGuid;
                break;
            }
            const bool matches = step.leaveVacant
                ? std::any_of(snapshot->builds.begin(), snapshot->builds.end(),
                    [&](const home_kibo::Build& build) { return build.guid == step.buildGuid && build.vacant; })
                : actual == step.petGuid;
            confirmed += matches ? 1 : 0;
            notConfirmed += matches ? 0 : 1;
            AppendLog(c, "{\"phase\":\"final-state\",\"slot\":\"" + step.slot +
                             "\",\"target\":\"" + step.petGuid + "\",\"actual\":\"" +
                             actual + "\",\"result\":\"" +
                             (matches ? "confirmed" : "not-confirmed") + "\"}");
        }
        c.dispatch_ok.store(confirmed);
        c.dispatch_skipped.store(notConfirmed);
        c.dispatch_reconciled_total.store(static_cast<std::size_t>(reconciled));
    }
    c.snapshot.store(snapshot);
    if (snapshot->ok)
        c.phase.store(kReady);
    else
        FailScan(c, snapshot->error);
    if (snapshot->ok && reconciling) c.dispatch_reconcile_pending.store(false);
}

void CABBIRD_CALL ParseTask(void* user, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        ParseScan(c);
    } catch (...) {
        FailScan(c, "parse");
    }
}


void WriteDiagnostic(Context& c, const char* name, std::string_view text) {
    if (c.directory.empty()) return;
    try {
        std::lock_guard io(c.diagnostic_io);
        std::filesystem::create_directories(c.directory);
        std::ofstream file(std::filesystem::path(c.directory) / name, std::ios::binary | std::ios::trunc);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
    } catch (...) {
    }
}

void CABBIRD_CALL FlushDiagnostics(void* user, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        std::lock_guard io(c.diagnostic_io);
        std::vector<Context::Diagnostic> entries;
        {
            std::lock_guard lock(c.diagnostic_mutex);
            entries.swap(c.diagnostics);
        }
        std::filesystem::create_directories(c.directory);
        for (const auto& entry : entries) {
            std::ofstream file(std::filesystem::path(c.directory) / entry.name,
                               std::ios::binary | (entry.append ? std::ios::app : std::ios::trunc));
            file.write(entry.text.data(), static_cast<std::streamsize>(entry.text.size()));
            if (entry.append) file.put('\n');
        }
    } catch (...) {
    }
}

void QueueDiagnostic(Context& c, const char* name, std::string_view text, bool append = false) {
    if (c.directory.empty()) return;
    std::lock_guard lock(c.diagnostic_mutex);
    c.diagnostics.push_back({name, std::string(text), append});
    if (c.diagnostics.size() != 1) return;
    CabbirdGenerationHandleV1 task{};
    if (!Succeeded(c.scheduler->schedule(c.scheduler->user, 0, FlushDiagnostics, &c, &task)))
        c.diagnostics.clear();
}

void AppendLog(Context& c, std::string_view line) {
    QueueDiagnostic(c, "dispatch-log.jsonl", line, true);
}

// One plan snapshot per scan, so a recommendation can be checked against the
// numbers and the talent that produced it.
void WritePlan(Context& c, const Snapshot& snapshot) {
    auto text = [](const std::string& value) {
        std::string out = "\"";
        for (const char ch : value) {
            if (ch == '"' || ch == '\\') out.push_back('\\');
            if (ch == '\n' || ch == '\r' || ch == '\t') {
                out.push_back(' ');
                continue;
            }
            out.push_back(ch);
        }
        out.push_back('"');
        return out;
    };
    std::string plan = "{\"rows\":[";
    bool first = true;
    for (const auto& row : snapshot.rows) {
        if (!first) plan += ',';
        first = false;
        plan += "{\"build\":" + std::to_string(row.buildId);
        plan += ",\"block\":" + std::to_string(row.block);
        plan += ",\"guid\":" + text(row.buildGuid);
        plan += ",\"name\":" + text(row.buildName);
        plan += ",\"slot\":" + text(row.slot);
        plan += ",\"ranchSlot\":" + std::to_string(row.ranchSlot);
        plan += ",\"labor\":" + std::to_string(row.labor);
        plan += ",\"best\":" + text(row.bestName);
        plan += ",\"bestGuid\":" + text(row.bestGuid);
        plan += ",\"fillGuid\":" + text(row.fillGuid);
        plan += ",\"efficiency\":" + Number(row.bestEfficiency, 3);
        plan += ",\"score\":" + Number(row.bestScore, 3);
        plan += ",\"specialty\":" + text(row.specialty);
        plan += ",\"product\":" + text(row.product);
        plan += ",\"current\":" + text(row.currentNames);
        plan += ",\"bestFarmProducts\":" + text(row.bestFarmProducts);
        plan += ",\"currentFarmProducts\":" + text(row.currentFarmProducts);
        plan += ",\"currentEfficiency\":" + Number(row.currentEfficiency, 3);
        plan += '}';
    }
    plan += "]}";
    WriteDiagnostic(c, "plan.json", plan);
}


CabbirdStatusV1 CABBIRD_CALL ScanTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) {
        FailScan(c, "lua-api");
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    std::string text;
    std::string error;
    if (!home_kibo::Scan(*api, text, error)) {
        if (error.empty()) error = "lua-invoke";
        QueueDiagnostic(c, "scan-error.txt", error);
        FailScan(c, std::move(error));
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    {
        std::lock_guard lock(c.raw_mutex);
        c.raw = std::move(text);
    }
    c.phase.store(kParsing);
    CabbirdGenerationHandleV1 task{};
    const auto status = c.scheduler->schedule(c.scheduler->user, 0, ParseTask, &c, &task);
    if (!Succeeded(status)) {
        FailScan(c, "scheduler");
        return status;
    }
    c.task = task;
    return cabbird::sdk::Ok();
}

// Game domain only: moves the queued Kibo into the home hub when it is still in
// the warehouse. The facility path assumes the Kibo is already stationed in the
// hub, and the server answers a warehouse Kibo with "invalid argument".
CabbirdStatusV1 CABBIRD_CALL HubTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = "lua-api";
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::HomeHub(*api, step, text, error)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "hub" : error;
        }
        QueueDiagnostic(c, "hub-error.txt", text.empty() ? error : text);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "hub.json", text);
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"hub-request\",\"pet\":\"" + step.petGuid +
                     "\",\"initialStatus\":" + std::to_string(step.petStatus) +
                     ",\"result\":" + text + "}");
    return cabbird::sdk::Ok();
}

CabbirdStatusV1 CABBIRD_CALL ExitHubTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::HomeExit(*api, step.petGuid, text, error)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "hub-exit" : error;
        }
        QueueDiagnostic(c, "hub-exit-error.txt", text);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "hub-exit.json", text);
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"withdraw-to-warehouse\",\"pet\":\"" + step.petGuid +
                     "\",\"result\":" + text + "}");
    return cabbird::sdk::Ok();
}

// Game domain only: confirms the hub request landed before the facility request
// is sent, so a refused placement is not mistaken for an argument problem.
CabbirdStatusV1 CABBIRD_CALL HubStatusTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::PetStatus(*api, step.petGuid, text, error)) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = error.empty() ? "hub-status" : error;
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "hub-status.json", text);
    // Auto-assignment can change the work status before the first poll.
    // A confirmed hub member can still move to its planned slot.
    c.dispatch_status_confirmed = text.find("\"status\":\"7\"") != std::string::npos ||
        (c.dispatch_hub_requested && text.find("\"inHub\":true") != std::string::npos);
    c.dispatch_status_released = text.find("\"status\":\"0\"") != std::string::npos;
    c.dispatch_status_working = text.find("\"status\":\"1\"") != std::string::npos ||
                                text.find("\"status\":\"2\"") != std::string::npos ||
                                text.find("\"status\":\"5\"") != std::string::npos ||
                                text.find("\"status\":\"6\"") != std::string::npos;
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"hub-status\",\"pet\":\"" + step.petGuid +
                     "\",\"build\":\"" + step.buildGuid + "\",\"result\":" + text + "}");
    return cabbird::sdk::Ok();
}

// Game domain only: places one Kibo on a ranch slot through ReqSetProductPet.
// Slot 0 is the manager slot. The server treats a repeat of the slot's current
// occupant as a release, so the queue only ever holds a change.
CabbirdStatusV1 CABBIRD_CALL RanchTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = "lua-api";
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::RanchPlace(*api, static_cast<unsigned>(step.ranchBlock), step.ranchSlot,
                               step.petGuid, text, error, step.preserveRanch)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "ranch" : error;
        }
        QueueDiagnostic(c, "ranch-error.txt", text.empty() ? error : text);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "ranch.json", text);
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"ranch\",\"block\":" + std::to_string(step.ranchBlock) +
                     ",\"slot\":" + std::to_string(step.ranchSlot) + ",\"pet\":\"" + step.petGuid +
                     "\",\"result\":" + text + "}");
    return cabbird::sdk::Ok();
}

CabbirdStatusV1 CABBIRD_CALL RanchReleaseTask(void* user,
                                              const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    bool found = false;
    bool vacant = false;
    if (!home_kibo::RanchVerify(*api, static_cast<unsigned>(step.sourceRanchBlock),
                                step.sourceRanchSlot, step.petGuid, found, vacant, text, error) ||
        (!found && !vacant)) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = error.empty() ? "vacancy" : error;
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    if (vacant) return cabbird::sdk::Ok();
    if (!home_kibo::RanchPlace(*api, static_cast<unsigned>(step.sourceRanchBlock),
                               step.sourceRanchSlot, step.petGuid, text, error)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "ranch-release" : error;
        }
        QueueDiagnostic(c, "ranch-release-error.txt", text);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "ranch-release.json", text);
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"ranch-release\",\"block\":" +
                     std::to_string(step.sourceRanchBlock) + ",\"slot\":" +
                     std::to_string(step.sourceRanchSlot) + ",\"pet\":\"" + step.petGuid +
                     "\",\"result\":" + text + "}");
    return cabbird::sdk::Ok();
}

// Game domain only: kept as the crop placement hook. The last 0x180C call
// crashed while its response was being processed, so this path fails closed.
CabbirdStatusV1 CABBIRD_CALL CropTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = "lua-api";
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::CropPlace(*api, step, text, error)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "crop" : error;
        }
        QueueDiagnostic(c, "crop.json", text);
        QueueDiagnostic(c, "crop-error.txt", error.empty() ? "crop" : error);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    QueueDiagnostic(c, "crop.json", text);
    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                     ",\"phase\":\"crop\",\"slot\":\"" + step.slot + "\",\"pet\":\"" +
                     step.petGuid + "\",\"build\":\"" + step.buildGuid + "\",\"result\":\"sent\"}");
    return cabbird::sdk::Ok();
}

CabbirdStatusV1 CABBIRD_CALL DispatchTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = "lua-api";
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    home_kibo::DispatchStep step;
    {
        std::lock_guard lock(c.dispatch_mutex);
        step = c.dispatch_current;
    }
    std::string text;
    std::string error;
    if (!home_kibo::Dispatch(*api, step, text, error)) {
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "lua-invoke" : error;
        }
        QueueDiagnostic(c, "dispatch-error.txt", text.empty() ? error : text);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
    {
        const auto diagnostic = "{\"pet\":\"" + step.petGuid + "\",\"labor\":" +
                                std::to_string(step.labor) + ",\"build\":\"" +
                                step.buildGuid + "\",\"result\":" + text + "}";
        QueueDiagnostic(c, "dispatch.json", diagnostic);
        AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                         ",\"phase\":\"dispatch\",\"slot\":\"" + step.slot + "\",\"pet\":\"" +
                         step.petGuid + "\",\"build\":\"" + step.buildGuid + "\",\"result\":" +
                         text + "}");
    }
    return cabbird::sdk::Ok();
}

bool ReadTarget(Context& c, const CabbirdIl2CppApiV1& api,
                const home_kibo::DispatchStep& step, bool preflight) {
    bool found = false;
    bool vacant = false;
    std::string output;
    std::string error;
    const bool read = step.ranch
        ? home_kibo::RanchVerify(api, static_cast<unsigned>(step.ranchBlock), step.ranchSlot,
                                 step.petGuid, found, vacant, output, error)
        : step.crop
            ? home_kibo::CropVerify(api, step.buildGuidValue,
                                    step.hubOnly ? "any" : step.slot, step.petGuid, found,
                                    vacant, output, error)
            : home_kibo::Verify(api, step.buildGuidValue, step.petGuid, found, vacant, output, error);
    QueueDiagnostic(c, "verify.json", output);
    std::string expected;
    if (step.ranch) {
        expected = step.ranchSlot == 0
            ? "\"manager\":\"" + step.expectedGuid + "\""
            : "{\"i\":" + std::to_string(step.ranchSlot) + ",\"pet\":\"" +
                  step.expectedGuid + "\"}";
    } else if (step.crop) {
        expected = "\"pet\":\"" + step.expectedGuid + "\"";
    } else {
        expected = "\"" + step.expectedGuid + "\"";
    }
    const bool expectedStillThere = !step.expectedGuid.empty() && output.find(expected) != std::string::npos;
    if (step.ranchReleaseOnly) {
        if (!read || (preflight && !vacant && !expectedStillThere)) {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = !read && !error.empty() ? error : (preflight ? "vacancy" : "verify");
            return false;
        }
        if (!preflight) c.dispatch_verified = vacant;
        return true;
    }
    if (step.releaseCurrentOnly) {
        if (!read || (preflight && !vacant && !found)) {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_error = error.empty() ? "verify" : error;
            return false;
        }
        c.dispatch_verified = vacant;
        return true;
    }
    if (!read || (preflight && !found && !vacant && !expectedStillThere)) {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_error = !read && !error.empty() ? error : (preflight ? "vacancy" : "verify");
        return false;
    }
    c.dispatch_verified = found;
    if (!preflight) {
        AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                         ",\"phase\":\"verify\",\"found\":" + (found ? "true" : "false") +
                         ",\"pet\":\"" + step.petGuid + "\",\"build\":\"" + step.buildGuid + "\"}");
    }
    return true;
}

CabbirdStatusV1 CABBIRD_CALL VacancyTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        if (api && ReadTarget(c, *api, c.dispatch_current, true))
            return cabbird::sdk::Ok();
    } catch (...) {
    }
    return Status(CABBIRD_STATUS_V1_FAILED);
}

CabbirdStatusV1 CABBIRD_CALL PlacementPreflightTask(void* user,
                                                    const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        home_kibo::DispatchStep place;
        {
            std::lock_guard lock(c.dispatch_mutex);
            place = c.dispatch_steps.at(c.dispatch_current.placementIndex);
        }
        if (!api || !ReadTarget(c, *api, place, true)) return Status(CABBIRD_STATUS_V1_FAILED);
        if (place.ranch && place.preserveRanch && !c.dispatch_verified) {
            std::string error;
            if (!home_kibo::RanchPlacementPreflight(*api, place, error)) {
                std::lock_guard lock(c.dispatch_mutex);
                c.dispatch_error = error.empty() ? "ranch-read" : error;
                return Status(CABBIRD_STATUS_V1_FAILED);
            }
        }
        return cabbird::sdk::Ok();
    } catch (...) {
    }
    return Status(CABBIRD_STATUS_V1_FAILED);
}

CabbirdStatusV1 CABBIRD_CALL VerifyTask(void* user, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(user);
        if (api && ReadTarget(c, *api, c.dispatch_current, false))
            return cabbird::sdk::Ok();
    } catch (...) {
    }
    return Status(CABBIRD_STATUS_V1_FAILED);
}

void StartDispatch(Context& c, Action action);

void FinishDispatch(Context& c, int state) {
    c.phase.store(kReady);
    // The game finishes the hub-to-station assignment a few seconds after the
    // queue, so the rescan waits instead of reporting empty slots.
    c.rescan_at = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    c.dispatch_reconcile_pending.store(true);
    c.dispatch_state.store(state);
}

void AdvanceDispatch(Context& c, std::chrono::steady_clock::time_point stamp, bool placed) {
    const auto& step = c.dispatch_current;
    if (step.ranchReleaseOnly || step.releaseCurrentOnly || step.exitHubOnly) {
        if (placed) {
            AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                             ",\"phase\":\"release-verified\",\"slot\":\"" + step.slot +
                             "\",\"pet\":\"" +
                             step.petGuid + "\"}");
        } else if (!c.clearing.load()) {
            {
                std::lock_guard lock(c.dispatch_mutex);
                if (c.dispatch_error.empty()) c.dispatch_error = "ranch-release-verify";
            }
            FinishDispatch(c, 3);
            return;
        }
        c.dispatch_index.fetch_add(1);
        c.dispatch_phase = 0;
        c.dispatch_next = stamp + std::chrono::milliseconds(250);
        return;
    }
    if (placed) {
        c.dispatch_ok.fetch_add(1);
    } else {
        const auto& failedStep = c.dispatch_current;
        std::string reason;
        {
            std::lock_guard lock(c.dispatch_mutex);
            reason = c.dispatch_error;
        }
        AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                         ",\"phase\":\"skip\",\"pet\":\"" + failedStep.petGuid +
                         "\",\"build\":\"" + failedStep.buildGuid + "\",\"slot\":\"" +
                         failedStep.slot + "\",\"reason\":\"" + reason + "\"}");
        c.dispatch_skipped.fetch_add(1);
    }
    c.dispatch_index.fetch_add(1);
    c.dispatch_phase = 0;
    c.dispatch_next = stamp + std::chrono::milliseconds(250);
}

bool DispatchUnavailable(std::string_view reason) {
    return reason == "no-store" || reason == "no-build";
}

void HandleStepFailure(Context& c, std::chrono::steady_clock::time_point stamp) {
    std::string reason;
    {
        std::lock_guard lock(c.dispatch_mutex);
        reason = c.dispatch_error;
    }
    if (reason.empty() || reason == "lua-api" || DispatchUnavailable(reason) ||
        reason == "capacity-unavailable" || reason == "lua-off" || reason == "lua-native" ||
        reason == "no-manager" || reason == "no-callback" || reason == "no-callback-type" ||
        reason == "crop-no-store-class" || reason == "crop-no-method" || reason == "crop" ||
        reason == "crop-invoke") {
        FinishDispatch(c, 3);
        return;
    }
    if (c.dispatch_current.ranchReleaseOnly || c.dispatch_current.releaseCurrentOnly ||
        c.dispatch_current.exitHubOnly) {
        if (c.clearing.load())
            AdvanceDispatch(c, stamp, false);
        else
            FinishDispatch(c, 3);
        return;
    }
    AdvanceDispatch(c, stamp, false);
}

void UpdatePlanner(Context& c) {
    std::unique_lock optionsLock(c.options_mutex);
    if (c.phase.load() == kParsing) return;
    const auto action = c.action.load();
    if (action == Action::Refresh) {
        c.dispatch_state.store(0);
        c.rescan_at = {};
        c.failure.store({});
        c.requested.store(true);
        c.phase.store(kScanning);
        c.action.store(Action::None);
    }
    if (c.rescan_at != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() >= c.rescan_at) {
        c.rescan_at = {};
        c.requested.store(true);
    }
    if (action == Action::Apply || action == Action::Clear) {
        const int phase = c.phase.load();
        if (c.dispatch_after_scan && (phase == kReady || phase == kFailed)) {
            c.dispatch_after_scan = false;
            if (phase == kReady) {
                StartDispatch(c, action);
            } else {
                c.dispatch_state.store(3);
            }
            c.action.store(Action::None);
        } else if (!c.dispatch_after_scan) {
            c.dispatch_after_scan = true;
            c.clearing.store(action == Action::Clear);
            c.clear_remaining.store(-1);
            {
                std::lock_guard lock(c.dispatch_mutex);
                c.dispatch_steps.clear();
                c.dispatch_error.clear();
            }
            c.dispatch_index.store(0);
            c.dispatch_ok.store(0);
            c.dispatch_skipped.store(0);
            c.dispatch_state.store(0);
            c.requested.store(true);
        }
    }
    optionsLock.unlock();
    // Serial dispatch: one request, then a read-back before the next one. The
    // game's placement path is one-station-at-a-time and a burst would race the
    // server snapshot.
    if (c.dispatch_state.load() == 1) {
        const auto stamp = std::chrono::steady_clock::now();
        if (stamp < c.dispatch_next) return;
        std::size_t total = 0;
        {
            std::lock_guard lock(c.dispatch_mutex);
            total = c.dispatch_steps.size();
        }
        const auto index = c.dispatch_index.load();
        if (index >= total) {
            FinishDispatch(c, 2);
            return;
        }
        const int phase = c.dispatch_phase;
        if (phase == 0) {
            home_kibo::DispatchStep step;
            {
                std::lock_guard lock(c.dispatch_mutex);
                c.dispatch_current = c.dispatch_steps[index];
                c.dispatch_error.clear();
                step = c.dispatch_current;
            }
            c.dispatch_verified = false;
            c.dispatch_checked_working = false;
            c.dispatch_hub_requested = false;
            if (!c.clearing.load() && step.placementIndex != home_kibo::kIndependentWithdrawal &&
                (step.ranchReleaseOnly || step.releaseCurrentOnly || step.exitHubOnly)) {
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, PlacementPreflightTask, &c))) {
                    FinishDispatch(c, 3);
                    return;
                }
                if (c.dispatch_verified) {
                    c.dispatch_index.store(step.placementIndex);
                    return;
                }
            }
            if (step.exitHubOnly) {
                if (c.clearing.load() &&
                    Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, HubStatusTask, &c)) &&
                    c.dispatch_status_released) {
                    AdvanceDispatch(c, stamp, true);
                    return;
                }
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, ExitHubTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_hub_requested = true;
                c.dispatch_phase = 1;
                c.dispatch_verify_attempts = 0;
                c.dispatch_next = stamp + std::chrono::milliseconds(1200);
                return;
            }
            const bool directRanch = step.ranch && step.ranchSlot > 0;
            // Ranch grazing slots use a separate capacity domain. Every home
            // work assignment, including crop slots, passes through the hub.
            if (!step.ranchReleaseOnly &&
                !Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, VacancyTask, &c))) {
                HandleStepFailure(c, stamp);
                return;
            }
            if (!step.releaseCurrentOnly && !step.ranchReleaseOnly && c.dispatch_verified) {
                AdvanceDispatch(c, stamp, true);
                return;
            }

            if (step.releaseCurrentOnly) {
                if (c.dispatch_verified) {
                    AdvanceDispatch(c, stamp, true);
                    return;
                }
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, ExitHubTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_hub_requested = true;
                c.dispatch_phase = 1;
                c.dispatch_next = stamp + std::chrono::milliseconds(1200);
            } else if (step.releaseRanch) {
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, RanchReleaseTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_phase = step.ranchReleaseOnly ? 3 : 1;
                c.dispatch_next = stamp + std::chrono::milliseconds(1200);
            } else if (directRanch) {
                // The server's grazing request accepts warehouse and working
                // Kibo directly, clears any source job, and removes a producer
                // from the hub list. Avoid consuming a temporary hub slot.
                AppendLog(c, "{\"step\":" + std::to_string(index) +
                                 ",\"phase\":\"ranch-direct\",\"slot\":" +
                                 std::to_string(step.ranchSlot) + ",\"pet\":\"" +
                                 step.petGuid + "\",\"status\":" +
                                 std::to_string(step.petStatus) + "}");
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, RanchTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_phase = 3;
                c.dispatch_verify_attempts = 0;
                c.dispatch_next = stamp + std::chrono::milliseconds(700);
                return;
            } else if (step.petStatus == 7) {
                c.dispatch_phase = 2;
                c.dispatch_next = stamp;
            } else {
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, HubTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_hub_requested = true;
                c.dispatch_phase = 1;
                c.dispatch_next = stamp + std::chrono::milliseconds(1500);
            }
            c.dispatch_verify_attempts = 0;
            return;
        }
        if (phase == 1) {
            const auto& step = c.dispatch_current;
            const auto status = c.il2cpp->with_runtime(c.il2cpp->user, HubStatusTask, &c);
            if (!Succeeded(status)) {
                HandleStepFailure(c, stamp);
                return;
            }
            if (c.dispatch_current.exitHubOnly) {
                if (c.dispatch_status_released) {
                    AdvanceDispatch(c, stamp, true);
                } else if (++c.dispatch_verify_attempts >= 8) {
                    {
                        std::lock_guard lock(c.dispatch_mutex);
                        c.dispatch_error = "hub-exit-timeout";
                    }
                    AdvanceDispatch(c, stamp, false);
                } else {
                    c.dispatch_next = stamp + std::chrono::milliseconds(600);
                }
                return;
            }
            if (c.dispatch_current.releaseCurrentOnly) {
                const bool read = Succeeded(c.il2cpp->with_runtime(
                    c.il2cpp->user, VerifyTask, &c));
                if (!read) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                if (c.dispatch_status_released && c.dispatch_verified) {
                    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                                     ",\"phase\":\"release-confirmed\",\"pet\":\"" +
                                     c.dispatch_current.petGuid + "\"}");
                    AdvanceDispatch(c, stamp, true);
                } else if (++c.dispatch_verify_attempts >= 8) {
                    {
                        std::lock_guard lock(c.dispatch_mutex);
                        c.dispatch_error = c.dispatch_status_released ? "release-not-vacant"
                                                        : "release-not-withdrawn";
                    }
                    AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                                     ",\"phase\":\"release-blocked\",\"pet\":\"" +
                                     c.dispatch_current.petGuid + "\"}");
                    AdvanceDispatch(c, stamp, false);
                } else {
                    c.dispatch_next = stamp + std::chrono::milliseconds(600);
                }
                return;
            }
            if (c.dispatch_hub_requested && !c.dispatch_status_confirmed && c.dispatch_status_working &&
                !step.ranch && !step.releaseRanch && !step.hubOnly) {
                // Some clients immediately report a field or facility worker
                // again after the hub request. The hub attempt has already
                // been made, and the server's station handlers support an
                // atomic replacement from that working state. Use the exact
                // placement request now instead of retrying a hub transition
                // that the server did not apply.
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, VacancyTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                if (c.dispatch_verified) {
                    AdvanceDispatch(c, stamp, true);
                    return;
                }
                const auto place = step.crop ? CropTask : DispatchTask;
                AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                                 ",\"phase\":\"hub-working-fallback\",\"slot\":\"" +
                                 step.slot + "\",\"pet\":\"" + step.petGuid +
                                 "\",\"status\":" + std::to_string(step.petStatus) + "}");
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, place, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_phase = 3;
                c.dispatch_verify_attempts = 0;
                c.dispatch_next = stamp + std::chrono::milliseconds(700);
                return;
            }
            if (c.dispatch_status_released && !c.dispatch_hub_requested) {
                if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, HubTask, &c))) {
                    HandleStepFailure(c, stamp);
                    return;
                }
                c.dispatch_hub_requested = true;
                c.dispatch_verify_attempts = 0;
                c.dispatch_next = stamp + std::chrono::milliseconds(1500);
                return;
            }
            if (!c.dispatch_status_confirmed) {
                const int maxAttempts = step.hubOnly ? 20 : 8;
                const bool exhausted = ++c.dispatch_verify_attempts >= maxAttempts;
                if (exhausted || (!step.releaseCurrentOnly && c.dispatch_status_working &&
                                  (step.hubOnly || !c.dispatch_checked_working))) {
                    c.dispatch_checked_working = c.dispatch_status_working;
                    if (Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, VerifyTask, &c))) {
                        if (c.dispatch_verified) {
                            AdvanceDispatch(c, stamp, true);
                            return;
                        }
                    } else {
                        std::lock_guard lock(c.dispatch_mutex);
                        if (DispatchUnavailable(c.dispatch_error)) {
                            FinishDispatch(c, 3);
                            return;
                        }
                    }
                }
                if (exhausted) {
                    {
                        std::lock_guard lock(c.dispatch_mutex);
                        c.dispatch_error = step.hubOnly ? "hub-assignment-timeout" : "hub-timeout";
                    }
                    AdvanceDispatch(c, stamp, false);
                    return;
                }
                c.dispatch_next = stamp + std::chrono::milliseconds(600);
                return;
            }
            c.dispatch_phase = 2;
            c.dispatch_next = stamp;
            return;
        }
        if (phase == 2) {
            const auto& step = c.dispatch_current;
            if (step.releaseCurrentOnly) {
                AdvanceDispatch(c, stamp, true);
                return;
            }
            if (step.hubOnly) {
                AppendLog(c, "{\"step\":" + std::to_string(c.dispatch_index.load()) +
                                 ",\"phase\":\"hub-only\",\"slot\":\"" + step.slot +
                                 "\",\"pet\":\"" + step.petGuid + "\"}");
                AdvanceDispatch(c, stamp, true);
                return;
            }
            if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, VacancyTask, &c))) {
                HandleStepFailure(c, stamp);
                return;
            }
            if (c.dispatch_verified) {
                AdvanceDispatch(c, stamp, true);
                return;
            }
            const auto place = step.ranch ? RanchTask
                               : step.crop ? CropTask
                                           : DispatchTask;
            if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, place, &c))) {
                HandleStepFailure(c, stamp);
                return;
            }
            c.dispatch_phase = 3;
            c.dispatch_verify_attempts = 0;
            c.dispatch_next = stamp + std::chrono::milliseconds(700);
            return;
        }
        if (!Succeeded(c.il2cpp->with_runtime(c.il2cpp->user, VerifyTask, &c))) {
            HandleStepFailure(c, stamp);
            return;
        }
        if (c.dispatch_verified) {
            AdvanceDispatch(c, stamp, true);
        } else if (++c.dispatch_verify_attempts >= 8) {
            {
                std::lock_guard lock(c.dispatch_mutex);
                c.dispatch_error = "verify-timeout";
            }
            AdvanceDispatch(c, stamp, false);
        } else {
            c.dispatch_next = stamp + std::chrono::milliseconds(600);
        }
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    // Try once after startup. If the home Lua store is not initialized yet,
    // leave retry timing to the user so Update does not hammer the failing path.
    const int phase = c.phase.load();
    if (!c.initial_scan_requested && (phase == kIdle || phase == kFailed) &&
        now >= c.next_auto_scan) {
        c.initial_scan_requested = true;
        c.requested.store(true);
    }
    if (phase == kParsing || !c.requested.exchange(false)) return;
    c.phase.store(kScanning);
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, ScanTask, &c);
    if (!Succeeded(status) && c.phase.load() == kScanning) FailScan(c, "lua-api");
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        UpdatePlanner(c);
    } catch (...) {
        if (c.dispatch_state.load() == 1)
            FinishDispatch(c, 3);
        else
            c.phase.store(kFailed);
    }
}

void StartDispatch(Context& c, Action action) {
    const auto snapshot = c.snapshot.load();
    if (!snapshot) return;
    const bool clearing = action == Action::Clear;
    c.clearing.store(clearing);
    std::vector<home_kibo::DispatchStep> steps;
    if (clearing) {
        auto clear = home_kibo::BuildClearSteps(*snapshot);
        if (!clear || clear->empty()) {
            c.clear_remaining.store(clear ? 0 : -1);
            c.dispatch_state.store(clear ? 2 : 3);
            return;
        }
        steps = std::move(*clear);
    } else {
        steps = home_kibo::BuildDispatchSteps(*snapshot);
    }
    if (steps.empty()) {
        bool pending = !snapshot->withdrawals.empty();
        for (const auto& row : snapshot->rows) {
            if (!row.bestGuid.empty() && row.currentGuid != row.bestGuid &&
                !home_kibo::SamePastureOutput(row)) {
                pending = true;
                break;
            }
        }
        c.dispatch_state.store(pending ? 5 : 4);
        return;
    }
    {
        std::lock_guard lock(c.dispatch_mutex);
        c.dispatch_steps = std::move(steps);
        c.dispatch_error.clear();
        c.dispatch_current = {};
    }
    c.dispatch_index.store(0);
    c.dispatch_ok.store(0);
    c.dispatch_skipped.store(0);
    c.dispatch_reconciled_total.store(0);
    c.dispatch_phase = 0;
    c.dispatch_verify_attempts = 0;
    c.dispatch_next = std::chrono::steady_clock::now();
    c.dispatch_state.store(1);
}

std::string DispatchReason(Context& c, const std::string& raw) {
    if (raw == "no-manager")
        return std::string(c.text.Text("dispatch.no-manager", "the pet manager is unavailable"));
    if (raw == "no-callback-type" || raw == "no-callback")
        return std::string(c.text.Text("dispatch.no-callback", "a game callback could not be created"));
    if (raw == "verify" || raw == "no-build" || raw.ends_with("-timeout"))
        return std::string(c.text.Text("dispatch.verify", "the game did not confirm the placement"));
    if (raw == "hub" || raw == "hub-exit" || raw == "hub-status")
        return std::string(c.text.Text("dispatch.hub", "the Kibo could not be stationed in the home hub"));
    if (raw == "ranch" || raw == "ranch-release" || raw == "no-ranch")
        return std::string(c.text.Text("dispatch.ranch", "the Kibo could not be placed on the ranch"));
    if (raw == "already-grazing")
        return std::string(c.text.Text("dispatch.already-grazing", "the Kibo is already grazing in another slot"));
    if (raw == "ranch-read")
        return std::string(c.text.Text("dispatch.ranch-read", "current grazing assignments could not be read"));
    if (raw == "crop")
        return std::string(c.text.Text("dispatch.crop", "the Kibo could not be assigned to the planting hut"));
    if (raw == "crop-no-method" || raw == "crop-no-store-class" ||
        raw == "crop-unsafe-sender")
        return std::string(c.text.Text("dispatch.crop-unavailable",
                                       "the planting-hut request is not available in this game build"));
    if (raw == "pet-not-stored" || raw == "pet-status")
        return std::string(c.text.Text("dispatch.pet-not-stored", "the recommended Kibo has left the warehouse"));
    if (raw == "capacity-full")
        return std::string(c.text.Text("dispatch.capacity-full", "the home placement limit has been reached"));
    if (raw == "capacity-unavailable" || raw == "no-store")
        return std::string(c.text.Text("dispatch.capacity-unavailable", "home capacity could not be read"));
    if (raw == "vacancy")
        return std::string(c.text.Text("dispatch.vacancy", "the target slot could no longer be confirmed vacant"));
    if (raw == "release-not-vacant")
        return std::string(c.text.Text("dispatch.release-not-vacant",
                                       "the current Kibo is still occupying this slot"));
    if (raw == "release-not-withdrawn")
        return std::string(c.text.Text("dispatch.release-not-withdrawn",
                                       "the current Kibo did not return to storage"));
    if (raw == "release-verify")
        return std::string(c.text.Text("dispatch.release-verify",
                                       "the current slot could not be checked after withdrawal"));
    if (raw == "lua-api" || raw == "lua-off" || raw == "lua-invoke" || raw == "lua-native")
        return std::string(c.text.Text("dispatch.lua", "the game Lua environment is unavailable"));
    return std::string(c.text.Text("dispatch.unknown", "the game rejected the request"));
}

// --- MCP ------------------------------------------------------------------
// cabbird.web owns the loopback listener and the session token; this plugin only
// answers one authenticated POST. Tools read atomic state and raise the same
// flags the window buttons raise, so the Game domain stays the only writer.

std::string_view ViewOf(CabbirdStringViewV1 value) {
    return value.data != nullptr ? std::string_view(value.data, value.size) : std::string_view{};
}

CabbirdStatusV1 Reply(CabbirdWebResponseV1* response, std::uint32_t status, std::string_view body) {
    if (response == nullptr) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    if (!body.empty() && response->body.data == nullptr)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    if (body.size() > response->body.size) return Status(CABBIRD_STATUS_V1_BUFFER_TOO_SMALL);
    if (!body.empty()) std::memcpy(response->body.data, body.data(), body.size());
    response->http_status = status;
    response->content_type = CABBIRD_WEB_CONTENT_TYPE_V1_JSON;
    response->body_size = body.size();
    return Status(CABBIRD_STATUS_V1_OK);
}

bool CanRequestAction(Context& c) {
    const int phase = c.phase.load();
    return c.action.load() == Action::None && phase != kScanning && phase != kParsing &&
        !c.requested.load() && c.dispatch_state.load() != 1 && !c.dispatch_reconcile_pending.load();
}

bool RequestAction(Context& c, Action action) {
    std::lock_guard lock(c.options_mutex);
    if (!CanRequestAction(c)) return false;
    if (action != Action::Refresh && c.phase.load() != kReady) return false;
    if (action == Action::Apply) {
        const auto snapshot = c.snapshot.load();
        if (!snapshot || !snapshot->ok || snapshot->limit <= 0 ||
            (snapshot->rows.empty() && snapshot->withdrawals.empty())) return false;
    }
    c.action.store(action);
    return true;
}

bool SetPlanOptions(Context& c, PlanOptions options) {
    std::lock_guard lock(c.options_mutex);
    if (!CanRequestAction(c)) return false;
    if (c.options == options) return true;
    if (!c.config.Queue(Json{{"lean", options.lean}, {"mill", options.mill}, {"hatch", options.hatch},
                             {"preferRefund", options.preferRefund}, {"preserveRanch", options.preserveRanch}}))
        return false;
    c.options = options;
    c.action.store(Action::Refresh);
    return true;
}

class McpBridge final : public home_kibo::PlannerControl {
public:
    explicit McpBridge(Context& context) : context_(context) {}

    home_kibo::PlannerView Read() override {
        home_kibo::PlannerView view;
        const auto action = context_.action.load();
        view.phase = action == Action::Refresh ? kScanning : context_.phase.load();
        if (const auto failure = context_.failure.load()) view.failure = *failure;
        const bool queued = action == Action::Apply || action == Action::Clear;
        view.dispatch_state = queued ? 6 : context_.dispatch_state.load();
        view.clearing = queued ? action == Action::Clear
                               : view.dispatch_state != 0 && context_.clearing.load();
        view.clear_remaining = queued ? -1 : context_.clear_remaining.load();
        view.dispatch_index = context_.dispatch_index.load();
        view.dispatch_ok = context_.dispatch_ok.load();
        view.dispatch_skipped = context_.dispatch_skipped.load();
        view.reconcile_pending = context_.dispatch_reconcile_pending.load();
        {
            std::lock_guard lock(context_.dispatch_mutex);
            view.dispatch_total = context_.dispatch_steps.size();
            view.dispatch_error = context_.dispatch_error;
        }
        view.snapshot = context_.snapshot.load();
        {
            std::lock_guard lock(context_.options_mutex);
            view.options = context_.options;
        }
        return view;
    }

    bool RequestScan() override { return RequestAction(context_, Action::Refresh); }

    bool RequestApply() override { return RequestAction(context_, Action::Apply); }

    bool RequestClear() override { return RequestAction(context_, Action::Clear); }

    bool Configure(PlanOptions options) override { return SetPlanOptions(context_, options); }

private:
    Context& context_;
};

CabbirdStatusV1 CABBIRD_CALL ServeMcp(void* user, const CabbirdWebRequestV1* request,
                                      CabbirdWebResponseV1* response) noexcept {
    auto* context = static_cast<Context*>(user);
    if (context == nullptr || request == nullptr) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        if (ViewOf(request->path) != "/api/mcp")
            return Reply(response, 404, "{\"error\":\"not_found\"}");
        // The reader has no SSE support: answer GET with the status the MCP
        // spec uses to say "this server does not open server-to-client streams".
        if (ViewOf(request->method) != "POST")
            return Reply(response, 405, "{\"error\":\"method_not_allowed\"}");
        McpBridge bridge(*context);
        const auto body = home_kibo::HandleRequest(ViewOf(request->body), bridge);
        // A JSON-RPC notification has no response; MCP expects 202 with no body.
        return body.empty() ? Reply(response, 202, {}) : Reply(response, 200, body);
    } catch (...) {
        return Reply(response, 500, "{\"error\":\"internal\"}");
    }
}

void RegisterMcp(Context& c) {
    if (c.web == nullptr || c.web->register_application == nullptr)
        return;
    CabbirdGenerationHandleV1 application{};
    if (!Succeeded(c.web->register_application(c.web->user, StringView("assets/mcp"), ServeMcp, &c,
                                               &application)))
        return;
    c.web_app = application;

    if (!c.web->application_url) return;
    std::size_t size{};
    if (!Succeeded(c.web->application_url(c.web->user, application, nullptr, &size)) || size < 2)
        return;
    std::string url(size, '\0');
    if (!Succeeded(c.web->application_url(c.web->user, application, url.data(), &size)) ||
        size < 2 || size > url.size()) return;
    url.resize(size - 1);
    c.mcp_url = std::move(url);
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    if (ui->developer_mode_enabled && ui->developer_mode_enabled(ui->user) &&
        ui->text_link && !c.mcp_url.empty())
        ui->text_link(ui->user, StringView(c.text.Text("mcp.connect", "Open MCP connection page")),
                      StringView(c.mcp_url));
    const auto refresh = c.text.Text("action.refresh", "Scan Kibo and refresh recommendations");
    const int phase = c.phase.load();
    const bool canAct = CanRequestAction(c);
    PlanOptions options;
    {
        std::lock_guard lock(c.options_mutex);
        options = c.options;
    }
    const auto mode = std::string(options.lean
        ? c.text.Text("mode.lean", "Schedule: lean")
        : c.text.Text("mode.full", "Schedule: all stations"));
    const auto production = std::string(options.preferRefund
        ? c.text.Text("mode.refund", "Production: prioritize refunds")
        : c.text.Text("mode.efficiency", "Production: prioritize efficiency"));
    if (canAct) {
        auto next = options;
        if (ui->button(ui->user, StringView(mode + "###home-schedule-mode"), 0.0F, 0.0F)) next.lean = !options.lean;
        if (ui->button(ui->user, StringView(production + "###home-production-priority"), 0.0F, 0.0F))
            next.preferRefund = !options.preferRefund;
        if (next.lean && ui->checkbox) {
            ui->checkbox(ui->user, StringView(c.text.Text("mode.mill", "Staff the mill")), &next.mill);
            ui->checkbox(ui->user, StringView(c.text.Text("mode.hatch", "Staff up to three incubators")), &next.hatch);
        }
        if (next != options && SetPlanOptions(c, next)) return;
    } else {
        ui->text(ui->user, StringView(mode));
        ui->text(ui->user, StringView(production));
    }
    if (canAct && ui->button(ui->user, StringView(refresh), 0.0F, 0.0F))
        RequestAction(c, Action::Refresh);
    const auto snapshot = c.snapshot.load();
    if (phase == kScanning) {
        ui->text(ui->user, StringView(c.text.Text("status.scanning", "Reading homestead data...")));
        return;
    }
    if (phase == kParsing) {
        ui->text(ui->user, StringView(c.text.Text("status.parsing", "Ranking workers...")));
        return;
    }
    if (phase == kFailed) {
        const auto failure = c.failure.load();
        const std::string_view reason = failure ? std::string_view(*failure) : std::string_view{};
        const auto message = c.text.Text("error." + std::string(reason), ErrorEnglish(reason));
        ui->text_wrapped(ui->user, StringView(Format(c.text, "status.failed", "Scan failed: {0}", {message})));
        return;
    }
    if (phase != kReady || !snapshot || !snapshot->ok) return;
    const auto visibleRows = std::count_if(snapshot->rows.begin(), snapshot->rows.end(),
                                           [](const auto& row) { return !row.preserved; });
    ui->text(ui->user,
             StringView(Format(c.text, "status.summary", "Kibo {0} · buildings {1} · stations {2}",
                               {Number(static_cast<double>(snapshot->pets.size()), 0),
                                Number(static_cast<double>(snapshot->matchedBuilds), 0),
                                Number(static_cast<double>(visibleRows), 0)})));
    const int dispatch = c.dispatch_state.load();
    if (dispatch != 2 && snapshot->stationed >= 0 && snapshot->limit > 0) {
        ui->text(ui->user,
                 StringView(Format(c.text, "status.stationed", "Stationed {0} / {1}",
                                   {Number(static_cast<double>(snapshot->stationed), 0),
                                    Number(static_cast<double>(snapshot->limit), 0)})));
    }
    const bool clearing = c.clearing.load();
    if (canAct) {
        if (ui->checkbox) {
            auto next = options;
            ui->checkbox(ui->user,
                         StringView(c.text.Text("mode.preserve-ranch", "Keep current grazing Kibo")),
                         &next.preserveRanch);
            if (next != options && SetPlanOptions(c, next)) return;
        }
        if ((visibleRows > 0 || !snapshot->withdrawals.empty()) && snapshot->limit > 0 &&
            ui->button(ui->user, StringView(c.text.Text("action.dispatch", "Apply recommendations")), 0.0F,
                       0.0F))
            RequestAction(c, Action::Apply);
        if (ui->button(ui->user, StringView(c.text.Text("action.clear", "Withdraw all stationed Kibo")), 0.0F,
                       0.0F))
            RequestAction(c, Action::Clear);
    }
    if (dispatch != 1) {
        if (clearing && (dispatch == 2 || dispatch == 3)) {
            if (c.dispatch_reconcile_pending.load()) {
                ui->text(ui->user, StringView(c.text.Text("status.clear-checking", "Checking remaining assignments")));
            } else {
                const int remaining = c.clear_remaining.load();
                if (remaining == 0)
                    ui->text(ui->user, StringView(c.text.Text("status.clear-done", "No Kibo remain stationed")));
                else if (remaining > 0)
                    ui->text(ui->user, StringView(Format(c.text, "status.clear-remaining",
                                                        "{0} home assignments remain",
                                                        {Number(static_cast<double>(remaining), 0)})));
                else
                    ui->text(ui->user, StringView(c.text.Text("status.clear-unavailable",
                                                             "Could not verify all home assignments")));
            }
        } else {
            if (dispatch == 4) {
                ui->text(ui->user,
                         StringView(c.text.Text("status.up-to-date", "All current recommendations are in place")));
            }
            if (dispatch == 5) {
                ui->text(ui->user,
                         StringView(c.text.Text("status.manual", "Remaining recommendations require manual placement")));
            }
            if ((dispatch == 2 || dispatch == 3) && c.dispatch_reconcile_pending.load()) {
                ui->text(ui->user,
                         StringView(c.text.Text("status.dispatch-reconciling",
                                                "Checking the final homestead assignments")));
            }
            if ((dispatch == 2 || dispatch == 3) && !c.dispatch_reconcile_pending.load()) {
                ui->text(ui->user,
                         StringView(Format(c.text, "status.dispatch-done",
                                           "Checked {0}, in place {1}, unconfirmed {2}; home capacity {3}/{4}",
                                           {Number(static_cast<double>(c.dispatch_reconciled_total.load()), 0),
                                            Number(static_cast<double>(c.dispatch_ok.load()), 0),
                                            Number(static_cast<double>(c.dispatch_skipped.load()), 0),
                                            Number(static_cast<double>(snapshot->stationed), 0),
                                            Number(static_cast<double>(snapshot->limit), 0)})));
            }
            if (dispatch == 3 && !c.dispatch_reconcile_pending.load()) {
                std::string reason;
                {
                    std::lock_guard lock(c.dispatch_mutex);
                    reason = c.dispatch_error;
                }
                ui->text_wrapped(ui->user,
                         StringView(Format(c.text, "status.dispatch-failed", "Placement stopped: {0}",
                                           {DispatchReason(c, reason)})));
            }
        }
    } else {
        std::size_t total = 0;
        {
            std::lock_guard lock(c.dispatch_mutex);
            total = c.dispatch_steps.size();
        }
        const auto current = Number(static_cast<double>(std::min(c.dispatch_index.load() + 1, total)), 0);
        const auto count = Number(static_cast<double>(total), 0);
        const auto progress = clearing
            ? Format(c.text, "status.clear-progress", "Withdrawing {0}/{1}", {current, count})
            : Format(c.text, "status.dispatch-progress", "Dispatching {0}/{1}", {current, count});
        ui->text(ui->user, StringView(progress));
    }
    if (snapshot->rows.empty()) {
        ui->text(ui->user, StringView(c.text.Text("status.empty", "No station could be ranked")));
        return;
    }
    if (visibleRows == 0) return;
    if (!ui->begin_table || !ui->end_table || !ui->table_next_row || !ui->table_next_column) return;
    if (!ui->begin_table(ui->user, StringView("home-kibo-planner-table"), 5,
                         CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0.0F, 0.0F)) return;
    struct EndTable {
        const CabbirdUiServiceV1* service;
        ~EndTable() { service->end_table(service->user); }
    } end{ui};
    // Every cell, including the first, needs its own table_next_column call.
    const auto cell = [&](std::string_view value) {
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(value));
    };
    ui->table_next_row(ui->user);
    cell(c.text.Text("column.building", "Building"));
    cell(c.text.Text("column.slot", "Station"));
    cell(c.text.Text("column.current", "Current"));
    cell(c.text.Text("column.best", "Best"));
    cell(c.text.Text("column.gain", "Gain"));
    for (const auto& row : snapshot->rows) {
        if (row.preserved) continue;
        ui->table_next_row(ui->user);
        std::string label;
        if (!row.buildName.empty())
            label = row.buildName;
        else if (row.buildId > 0)
            label = "#" + std::to_string(row.buildId);
        else
            label = c.text.Text("cell.ranch", "Ranch");
        cell(label);
        cell(c.text.Text(SlotKey(row.slot), SlotEnglish(row.slot)));
        cell(row.currentNames.empty() ? c.text.Text("cell.empty", "empty") : row.currentNames);
        if (row.refundPriority && row.bestRefundPercent > 0.0)
            cell(Format(c.text, "cell.refund", "{0} ({1}% refund)",
                        {row.bestName, Number(row.bestRefundPercent, 1)}));
        else
            cell(row.bestName);
        const double currentEfficiency = row.currentNames.empty() ? 0.0 : row.currentEfficiency;
        const double gain = (1.0 + row.bestEfficiency) /
                            (1.0 + currentEfficiency) - 1.0;
        if (home_kibo::IsOptimal(row)) {
            cell(c.text.Text("cell.optimal", "already best"));
        } else {
            const auto gainText = (gain >= 0.0 ? "+" : "") + Number(gain * 100.0, 1) + "%";
            cell(gainText);
        }
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open)
            return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow {
            Context& context;
            ~EndWindow() { static_cast<void>(context.windows->end(context.windows->user, context.window)); }
        } end{c};
        if (!visible) return;
        DrawContent(c);
    } catch (...) {
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->scheduler = Query<CabbirdSchedulerServiceV1>(host, CABBIRD_SCHEDULER_SERVICE_V1_ID);
        // Optional: without the loopback web service the planner still works, it
        // just has no MCP surface for an external client.
        c->web = Query<CabbirdWebServiceV1>(host, CABBIRD_WEB_SERVICE_V1_ID);
        if (!c->ui || !c->ui->text || !c->ui->text_wrapped || !c->ui->button ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->state || !c->windows->begin || !c->windows->end ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->scheduler || !c->scheduler->schedule)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto schema = ObjectSchema({{"lean", ToggleSchema()}, {"mill", ToggleSchema()}, {"hatch", ToggleSchema()}});
        schema["properties"]["preferRefund"] = ToggleSchema();
        schema["properties"]["preserveRanch"] = ToggleSchema();
        const auto bound = c->config.Bind(host, "home-kibo-planner-settings", schema);
        if (!Succeeded(bound)) return bound;
        try {
            if (const auto saved = c->config.Read()) {
                const auto flag = [&](const char* key) {
                    const auto value = saved->find(key);
                    return value != saved->end() && value->is_number_integer() && *value == 1;
                };
                c->options = {flag("lean"), flag("mill"), flag("hatch"), flag("preferRefund"),
                              !saved->contains("preserveRanch") || flag("preserveRanch")};
            }
        } catch (...) {
            if (c->core && c->core->log)
                c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                             StringView("Home Kibo Planner settings could not be restored"));
        }
        // Diagnostics files go to the plugin state directory. Writing under the
        // package directory makes the host reload the plugin, which closed the
        // window right after a scan.
        if (const auto* state = Query<CabbirdPluginStateServiceV1>(host, CABBIRD_PLUGIN_STATE_SERVICE_V1_ID);
            state && state->directory) {
            char buffer[1024]{};
            std::size_t size = sizeof(buffer);
            if (Succeeded(state->directory(state->user, buffer, &size)) && size > 0 &&
                size <= sizeof(buffer)) {
                // The host reports the required size including the trailing NUL.
                const auto length = buffer[size - 1] == '\0' ? size - 1 : size;
                // The host hands out UTF-8. A narrow string would be read in the system code page, which
                // throws for most Chinese paths on code page 950 and fails the start.
                c->directory = std::u8string(reinterpret_cast<const char8_t*>(buffer), length);
            }
        }
        c->next_auto_scan = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        *output = c.release();
        return cabbird::sdk::Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Home Kibo Planner");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("home-kibo-planner");
        spec.title = StringView(title);
        spec.initial_width = 720;
        spec.initial_height = 520;
        spec.minimum_width = 360;
        spec.minimum_height = 220;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto registered = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(registered)) return registered;
        // Earlier builds generated this file with a session token.
        if (!c.directory.empty()) {
            std::error_code error;
            std::filesystem::remove(std::filesystem::path(c.directory) / "mcp.json", error);
            if (error && c.core && c.core->log)
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            StringView("Could not remove the legacy Home Kibo Planner MCP configuration"));
        }
        RegisterMcp(c);
        return registered;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (c.task.id && c.scheduler && c.scheduler->cancel) {
            static_cast<void>(c.scheduler->cancel(c.scheduler->user, c.task));
            c.task = {};
        }
        // Drop the MCP application before the window check: a generation whose
        // window failed to register can still own a web application.
        if (c.web_app.id && c.web != nullptr && c.web->unregister_application != nullptr) {
            static_cast<void>(c.web->unregister_application(c.web->user, c.web_app));
            c.web_app = {};
        }
        c.mcp_url.clear();
        c.action.store(Action::None);
        c.requested.store(false);
        c.dispatch_after_scan = false;
        c.dispatch_reconcile_pending.store(false);
        c.dispatch_state.store(0);
        {
            std::lock_guard lock(c.dispatch_mutex);
            c.dispatch_steps.clear();
            c.dispatch_current = {};
            c.dispatch_error.clear();
        }
        c.dispatch_verify_attempts = 0;
        c.dispatch_verified = false;
        c.dispatch_status_confirmed = false;
        c.dispatch_status_working = false;
        c.dispatch_status_released = false;
        c.dispatch_checked_working = false;
        c.dispatch_hub_requested = false;
        c.dispatch_next = {};
        c.dispatch_phase = 0;
        c.dispatch_index.store(0);
        c.dispatch_ok.store(0);
        c.dispatch_skipped.store(0);
        c.dispatch_reconciled_total.store(0);
        c.clearing.store(false);
        c.clear_remaining.store(-1);
        {
            std::lock_guard lock(c.diagnostic_mutex);
            c.diagnostics.clear();
        }
        {
            std::lock_guard lock(c.raw_mutex);
            c.raw.clear();
        }
        c.failure.store({});
        c.rescan_at = {};
        c.initial_scan_requested = false;
        c.next_auto_scan = std::chrono::steady_clock::now();
        c.phase.store(kIdle);
        c.snapshot.store({});
        const auto saved = c.config.Stop() ? cabbird::sdk::Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (!c.window.id) return saved;
        const auto released = c.windows->release_window(c.windows->user, c.window);
        if (!Succeeded(released) && released.code != CABBIRD_STATUS_V1_NOT_FOUND) return released;
        c.window = {};
        return saved;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {
    }
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d),
          CABBIRD_PLUGIN_API_V1_MAJOR,
          CABBIRD_PLUGIN_API_V1_MINOR,
          cabbird::sdk::StringView("cabbird.home-kibo-planner"),
          cabbird::sdk::StringView("Home Kibo Planner"),
          cabbird::sdk::StringView("\u5E15\u9C81"),
          cabbird::sdk::StringView("1.1.1"),
          Load,
          Start,
          Stop,
          Unload,
          Update,
          Draw};
    return cabbird::sdk::Ok();
}
