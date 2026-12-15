// Plugin origin: CarolBicsi (Cabbird plugin port).
// Source: https://github.com/CarolBcsi/Cabbird/tree/3c8a79d
// Native inventory export and release assistant from CarolBcsi/Cabbird, AGPL-3.0-only
// Game produces native snapshots; Worker writes JSON and Render edits intents
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/sdk/cabbird_sdk.h"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/config_save_queue.hpp"

#include "cabbird/plugin_support/inventory_native.hpp"
#include "cabbird/plugin_support/inventory_release.hpp"

#include "release_assist.hpp"
#include "release_scan.hpp"

#include <Windows.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using sdk::Host;
using sdk::StringView;
using sdk::Succeeded;

constexpr auto kId = "carolbicsi.home-inventory";
constexpr auto kName = "Home Inventory";

// The document of the settings of the plugin.
constexpr auto kConfig = "settings";

// The schema of that document.
constexpr auto kConfigSchema = R"json({
  "type": "object",
  "properties": {
    "autoRefresh": { "type": "boolean" },
    "refreshSeconds": { "type": "integer", "minimum": 5, "maximum": 300 },
    "release": { "type": "object" },
    "tierFilter": { "type": "integer", "minimum": -1, "maximum": 3 },
    "search": { "type": "string", "maxLength": 63 }
  }
})json";

struct Settings final {
    bool autoRefresh{false};
    std::uint32_t refreshSeconds{10};
    std::string release{"{}"};
    int tierFilter{-1};
    std::string search;
    std::string to_json() const {
        return nlohmann::json{{"autoRefresh", autoRefresh}, {"refreshSeconds", refreshSeconds},
            {"release", nlohmann::json::parse(release)}, {"tierFilter", tierFilter},
            {"search", search}}.dump();
    }
    void from_json(const std::string& text) {
        const auto j = nlohmann::json::parse(text);
        autoRefresh = j.value("autoRefresh", false);
        refreshSeconds = std::clamp(j.value("refreshSeconds", 10), 5, 300);
        release = j.value("release", nlohmann::json::object()).dump();
        tierFilter = std::clamp(j.value("tierFilter", -1), -1, 3);
        search = j.value("search", std::string{}).substr(0, 63);
    }
};

// What the export is doing and what it has done.
struct Report final {
    // idle, exporting, done or failed.
    std::string stage{"idle"};
    // The name of the step that runs now.
    std::string step{};
    // The number of the kinds of goods and of the pets of the last export.
    std::string goods{};
    std::string pets{};
    std::string species{};
    // The identity of the player, for the files of two accounts do not mix.
    std::string uid{};
    // Why the export failed, if it did.
    std::string error{};
    // How many times the data was written down.
    std::uint32_t exports{};
    bool writeFailed{};

    std::string summary(const sdk::Localizer& text) const {
        if (stage == "failed") return text.Text("export.failed", "Export failed; see the log and retry");
        if (stage == "done") {
            const std::array<std::string_view, 4> args{uid, goods, pets, species};
            return text.Format("export.done", "UID {0}: {1} item kinds, {2} pets ({3} species)", args);
        }
        if (stage == "exporting" || stage == "writing")
            return text.Text("export.busy", "Exporting");
        return {};
    }

};

// One row of the list of the pets.
struct ReleaseRow final {
    // The place of the pet in the list of the pets of the scan.
    std::size_t index{};
    std::uint64_t guid{};
    std::string name;
    // The tier of the pet, and the text of it.
    int tier{};
    std::string tierText;
    std::string reasons;
};

struct Context final {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdPluginStateServiceV1* state{};
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    CabbirdGenerationHandleV1 window{};
    cabbird::plugins::native::Cache runtimeMetadata;
    cabbird::plugins::inventory::Export exportData, scanData;
    cabbird::plugins::inventory::Release nativeRelease;
    cabbird::sdk::ConfigSaveQueue saves;
    std::wstring stateDirectory{};
    // The step of the export that runs now.
    int step{4};
    // Failed attempts also wait for the refresh interval before retrying.
    ULONGLONG lastAttempt{};
    // The last data that was written down, for it is not written twice.
    Settings settings;
    std::mutex stateMutex;
    Report report;
    std::atomic_bool running{false};
    std::atomic_bool requested{false};
    std::mutex exportMutex;
    std::vector<std::tuple<std::string, std::string, std::string, bool>> pendingExports;
    bool exportWriteScheduled{}; // protected by exportMutex

    // The release assistant.
    //
    // The pets of the warehouse are read in the game domain, and the rules
    // are worked out there too, for the list is shown in the window and the
    // window is another thread.
    ::homeinventory::release::Config releaseConfig;
    ::homeinventory::release::Tables releaseTables;
    std::atomic_bool releaseRejudgeRequested{false};
    std::vector<::homeinventory::release::Pet> releasePets;
    std::vector<::homeinventory::release::Verdict> releaseVerdicts;
    // Whether the pet of the row is chosen to be given away.
    std::vector<int> releaseChosen;
    // The rows of the list, as they are shown.  They are built when the scan
    // is done and when the filter is changed, and not on every frame.
    std::vector<ReleaseRow> releaseRows;
    // The tier the list is filtered by, or -1 for all of them.
    int releaseTierFilter{-1};
    // The text the list is searched by.
    char releaseSearch[64]{};
    // How many pets of the warehouse there are in every tier.
    std::uint32_t releaseTierCounts[4]{};
    // idle, scanning, ready, sending or failed.
    std::string releaseStage{"idle"};
    std::string releaseStatus{};
    // The pets that are given away now, and the answer of the server.
    std::vector<std::uint64_t> releasePending;
    std::vector<std::uint64_t> releaseConfirmed;
    ULONGLONG releaseDeadline{};
    ULONGLONG releaseScanRetry{};
    ULONGLONG releaseScanDeadline{};
    std::atomic_bool releaseScanRequested{false};
    std::atomic_bool releaseDoRequested{false};
    // The probe of the network of the game.
    // The names of the pets that are to be given away, for the warning.
    std::vector<std::string> releasePendingNames;
    // Whether the pets are to be given away on the next press of the button.
    // The button asks twice, for the giving away of a pet cannot be undone.
    bool releaseArmed{false};
};

// The rows of the list of the pets are built from the pets of the scan.
void RebuildReleaseRows(Context& c);



inline CabbirdStatusV1 Success() { return {CABBIRD_STATUS_V1_OK, 0, {nullptr, 0}}; }

// The reason the server gives for a refusal, in the words of the player.
std::string ReleaseErrorText(const sdk::Localizer& text, int code) {
    switch (code) {
        case -1:
            return text.Text("release.error.timeout", "Request timed out; read the warehouse again");
        case -3:
            return text.Text("release.error.account_changed", "Account changed; read the warehouse again");
        case 10811:
            return text.Text("release.error.not_exist", "the pet is not there");
        case 10846:
            return text.Text("release.error.not_sent", "the request did not go out");
        case 10979:
            return text.Text("release.error.cannot_release", "the pet cannot be given away");
        case 10557:
            return text.Text("release.error.too_many", "too many pets at once");
        case 10830:
            return text.Text("release.error.locked", "the pet is locked");
        case 10879:
            return text.Text("release.error.at_work", "the pet is at work");
        case 10560:
            return text.Text("release.error.on_hero", "the pet is bound to a hero");
        case 10820:
            return text.Text("release.error.in_battle", "the pet is in a battle");
        case 10561:
            return text.Text("release.error.on_the_wheel", "the pet is on the wheel of a mount");
        case 10559:
            return text.Text("release.error.of_another_kind", "the pet is of another kind");
        default:
            return text.Format("release.error.server", "The server refused the request (code {0})",
                std::array<std::string_view, 1>{std::to_string(code)});
    }
}

// The text of one scalar field in an exported JSON document
std::string FieldOf(const nlohmann::json& document, const char* key) {
    const auto value = document.find(key);
    if (value == document.end()) return {};
    return value->is_string() ? value->get<std::string>() : value->dump();
}

bool WriteExport(const Context& c, const std::string& uid, const char* name, const std::string& data) {
    // The game UID is an account directory component, never an arbitrary path.
    if (c.stateDirectory.empty() || uid.empty() || uid.find_first_not_of("0123456789") != std::string::npos)
        return false;
    const auto directory = std::filesystem::path(c.stateDirectory) / uid;
    std::filesystem::create_directories(directory);
    const auto file = directory / name;
    auto temporary = file;
    temporary += L".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        stream.write(data.data(), static_cast<std::streamsize>(data.size()));
        stream.close();
        if (stream.fail()) return false;
    }
    return MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

void CABBIRD_CALL WriteExports(void* raw, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        for (;;) {
            decltype(c.pendingExports) pending;
            {
                std::scoped_lock lock(c.exportMutex);
                if (c.pendingExports.empty()) { c.exportWriteScheduled = false; return; }
                pending.swap(c.pendingExports);
            }
            for (const auto& [uid, name, data, final] : pending) {
                bool written{};
                try { written = WriteExport(c, uid, name.c_str(), data); } catch (...) {}
                if (!written) {
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        StringView("HomeInventory: export file write failed"));
                }
                std::scoped_lock lock(c.stateMutex);
                if (!written) { c.report.writeFailed = true; c.report.stage = "failed"; }
                if (final) {
                    if (!c.report.writeFailed && c.report.stage != "failed") {
                        c.report.stage = "done";
                        ++c.report.exports;
                    }
                }
            }
        }
    } catch (...) {
        { std::scoped_lock lock(c.exportMutex); c.exportWriteScheduled = false; }
        std::scoped_lock lock(c.stateMutex);
        c.report.stage = "failed";
    }
}

bool QueueExport(Context& c, const std::string& uid, const char* name, std::string data, bool final = false) {
    std::scoped_lock lock(c.exportMutex);
    c.pendingExports.emplace_back(uid, name, std::move(data), final);
    if (!c.exportWriteScheduled) {
        CabbirdGenerationHandleV1 task{};
        c.exportWriteScheduled = Succeeded(c.scheduler->schedule(c.scheduler->user, 0, WriteExports, &c, &task));
        if (!c.exportWriteScheduled) { c.pendingExports.clear(); return false; }
    }
    return true;
}

void ReleaseFailure(Context& c, std::string_view detail) noexcept {
    try {
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    std::scoped_lock lock(c.stateMutex);
    c.releaseStage = "failed";
    c.releaseStatus = c.text.Text("release.error.retry", "The operation failed; read the warehouse again");
    c.releaseArmed = false;
    c.releaseScanRetry = 0;
    c.releaseScanDeadline = 0;
    } catch (...) {}
}

bool MetadataMissing(std::string_view why) {
    return why.find("type unavailable") != std::string_view::npos ||
           why.find("method shape unavailable") != std::string_view::npos;
}

// The scan of the release assistant.
//
// The pets of the warehouse are read in the game domain, and the rules are
// worked out there, for the list is shown in the window and the window is
// another thread.
CabbirdStatusV1 ReleaseScanStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        cabbird::plugins::native::Runtime runtime(*api, &c.runtimeMetadata);
        cabbird::plugins::inventory::Data data(runtime);
        if (!c.scanData.owner) c.scanData.Begin(runtime, data, true);
        if (!c.scanData.Batch(runtime, data)) return Success();
        const auto result = c.scanData.Finish(runtime, data, true).dump();
        std::vector<::homeinventory::release::Pet> pets;
        ::homeinventory::release::Tables tables;
        std::string error;
        if (!::homeinventory::release::ParseScan(result, pets, tables, error)) {
            ReleaseFailure(c, "The native pet scan could not be read: " + error);
            return Success();
        }
        std::scoped_lock lock(c.stateMutex);
        const auto verdicts = ::homeinventory::release::JudgeAll(c.releaseConfig, tables, pets);
        c.releaseTables = std::move(tables);
        c.releasePets = std::move(pets);
        c.releaseVerdicts = verdicts;
        c.releaseChosen.assign(c.releasePets.size(), 0);
        c.releaseStage = "ready";
        c.releaseScanRetry = 0;
        c.releaseScanDeadline = 0;
        c.releaseStatus.clear();
        c.releaseArmed = false;
        RebuildReleaseRows(c);
        if (c.core && c.core->log) {
            std::size_t counts[4]{};
            for (const auto& verdict : verdicts) {
                switch (verdict.tier) {
                    case ::homeinventory::release::Tier::HardProtect: ++counts[0]; break;
                    case ::homeinventory::release::Tier::ValueProtect: ++counts[1]; break;
                    case ::homeinventory::release::Tier::FodderOptional: ++counts[2]; break;
                    case ::homeinventory::release::Tier::SafeRelease: ++counts[3]; break;
                }
            }
            const std::string detail = "HomeInventory: the release assistant read " +
                std::to_string(c.releasePets.size()) + " pets: " + std::to_string(counts[0]) +
                " hard, " + std::to_string(counts[1]) + " value, " + std::to_string(counts[2]) +
                " fodder, " + std::to_string(counts[3]) + " safe";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            // The reasons of the first level, and how many there are of each.
            // They are the ones that tell a rule that is too wide from a rule
            // that is right.
            std::map<std::string, std::size_t> byReason;
            for (const auto& verdict : verdicts) {
                if (verdict.tier != ::homeinventory::release::Tier::HardProtect) continue;
                for (const auto& reason : verdict.reasons) ++byReason[reason.key];
            }
            for (const auto& entry : byReason) {
                const std::string line = "HomeInventory: the reason " + entry.first + " holds " +
                    std::to_string(entry.second) + " pets";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(line));
            }
        }
        return Success();
    } catch (const std::exception& e) {
        if (MetadataMissing(e.what())) {
            c.scanData.Clear();
            std::scoped_lock lock(c.stateMutex);
            const auto now = GetTickCount64();
            if (c.releaseScanDeadline == 0) c.releaseScanDeadline = now + 30000;
            c.releaseScanRetry = now + 1000;
            return Success();
        }
        ReleaseFailure(c, e.what());
        return Success();
    } catch (...) {
        ReleaseFailure(c, "unexpected failure");
        return Success();
    }
}

void RunReleaseScan(Context& c) {
    { std::scoped_lock lock(c.stateMutex); c.releaseScanRetry = 0; }
    if (!Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseScanStep, &c))) {
        std::scoped_lock lock(c.stateMutex);
        c.releaseScanRetry = GetTickCount64() + 1000;
    }
}

// Native batches retain a managed callback inbox, never a plugin closure
CabbirdStatusV1 ReleaseDoStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        cabbird::plugins::native::Runtime runtime(*api, &c.runtimeMetadata);
        std::vector<std::uint64_t> pending;
        {
            std::scoped_lock lock(c.stateMutex);
            pending = c.releasePending;
            c.releaseConfirmed.clear(); c.releaseStage = "sending";
            c.releaseStatus = c.text.Format("release.sending", "Releasing {0} pets",
                std::array<std::string_view, 1>{std::to_string(pending.size())});
        }
        c.nativeRelease.Begin(runtime, c.scanData.owner, pending, GetTickCount64());
        c.releaseDeadline = GetTickCount64() + 15000 + pending.size() * 12000;
        return Success();
    } catch (const std::exception& e) { ReleaseFailure(c, e.what()); }
    catch (...) { ReleaseFailure(c, "Native release request failed"); }
    return Success();
}

template<class T>
bool ReceiptNumber(std::string_view text, T& number) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    return error == std::errc{} && end == text.data() + text.size();
}

// Accept only exact, cumulative GUID receipts from this selection. A timeout
// still applies removals confirmed by earlier successful callbacks and store reads.
void ApplyReleaseReceipt(Context& c, std::string_view result) {
    std::vector<std::string_view> parts;
    for (std::size_t at = 0;;) {
        const auto bar = result.find('|', at);
        parts.push_back(result.substr(at, bar == result.npos ? bar : bar - at));
        if (bar == result.npos) break;
        at = bar + 1;
    }
    std::scoped_lock lock(c.stateMutex);
    if (c.releasePending.empty()) return;
    int code{};
    std::size_t count{}, asked{};
    bool valid = parts.size() == 6 && (parts[0] == "true" || parts[0] == "false") &&
        ReceiptNumber(parts[1], code) && ReceiptNumber(parts[2], count) &&
        ReceiptNumber(parts[3], asked) && asked == c.releasePending.size();
    const std::unordered_set<std::uint64_t> selected(c.releasePending.begin(), c.releasePending.end());
    std::unordered_set<std::uint64_t> receipts;
    std::vector<std::uint64_t> gone;
    if (valid && !parts[5].empty()) {
        for (std::size_t at = 0; at < parts[5].size();) {
            const auto comma = parts[5].find(',', at);
            const auto piece = parts[5].substr(at, comma == result.npos ? comma : comma - at);
            std::uint64_t guid{};
            if (!ReceiptNumber(piece, guid) ||
                !selected.contains(guid) || !receipts.insert(guid).second) { valid = false; break; }
            gone.push_back(guid);
            if (comma == result.npos) break;
            at = comma + 1;
            if (at == parts[5].size()) valid = false;
        }
    }
    valid = valid && count == gone.size();
    for (const auto guid : c.releaseConfirmed)
        if (!receipts.contains(guid)) valid = false;
    if (valid) c.releaseConfirmed = std::move(gone);
    if (!valid || parts[0] != "true") {
        if (GetTickCount64() < c.releaseDeadline) return;
        code = -1;
    }
    if (code == 0 && c.releaseConfirmed.size() != c.releasePending.size()) code = -2;
    const auto given = c.releaseConfirmed.size();
    c.releaseStage = code == 0 || (code > 0 && given != 0) ? "ready" : "failed";
    if (code == 0) {
        c.releaseStatus = c.text.Format("release.done", "Released {0} pets",
            std::array<std::string_view, 1>{std::to_string(given)});
    } else {
        const auto reason = ReleaseErrorText(c.text, code);
        c.releaseStatus = given == 0 ? reason : c.text.Format("release.partial",
            "Released {0} pets; remaining pets were not released: {1}",
            std::array<std::string_view, 2>{std::to_string(given), reason});
    }
    const std::unordered_set<std::uint64_t> removed(c.releaseConfirmed.begin(), c.releaseConfirmed.end());
    std::erase_if(c.releasePets, [&removed](const auto& pet) {
        return removed.contains(pet.guid);
    });
    c.releasePending.clear();
    c.releaseConfirmed.clear();
    c.releaseDeadline = 0;
    c.releaseArmed = false;
    c.releaseVerdicts = ::homeinventory::release::JudgeAll(c.releaseConfig, c.releaseTables, c.releasePets);
    c.releaseChosen.assign(c.releasePets.size(), 0);
    RebuildReleaseRows(c);
    if (c.core && c.core->log) {
        const auto detail = "HomeInventory: the release of the pets: " + c.releaseStatus;
        c.core->log(c.core->user,
            code == 0 ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView(detail));
    }
}

CabbirdStatusV1 ReleaseCheckStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        cabbird::plugins::native::Runtime runtime(*api, &c.runtimeMetadata);
        c.nativeRelease.Tick(runtime, GetTickCount64());
        ApplyReleaseReceipt(c, c.nativeRelease.Receipt());
    } catch (...) {
        // Earlier groups remain confirmed when a later request or read fails
        try { ApplyReleaseReceipt(c, c.nativeRelease.Receipt()); } catch (...) {}
    }
    return Success();
}

// The text of a reason of the rules.
//
// The rules name their texts by a key, for the key is known at the run and
// not at the compile.  The catalog of the plugin has the Chinese of every
// reason, and the English of it is the fallback of the call.
std::string ReasonText(const sdk::Localizer& text, const std::string& key,
                        const std::vector<std::string_view>& arguments) {
    if (key == "release.reason.exempt_box")
        return text.Text("release.reason.exempt_box", "a house that is not looked at");
    if (key == "release.reason.ranch")
        return text.Text("release.reason.ranch", "at work in the pasture");
    if (key == "release.reason.home")
        return text.Text("release.reason.home", "at work in the homestead");
    if (key == "release.reason.show")
        return text.Text("release.reason.show", "on a stand");
    if (key == "release.reason.hero")
        return text.Text("release.reason.hero", "bound to a hero");
    if (key == "release.reason.roulette")
        return text.Text("release.reason.roulette", "on the wheel of a mount");
    if (key == "release.reason.locked")
        return text.Text("release.reason.locked", "locked");
    if (key == "release.reason.special")
        return text.Text("release.reason.special", "of another colour");
    if (key == "release.reason.fed")
        return text.Text("release.reason.fed", "a fruit was given for it");
    if (key == "release.reason.raised")
        return text.Text("release.reason.raised", "it was raised by hand");
    if (key == "release.reason.starter")
        return text.Text("release.reason.starter", "one of the first pets of the game");
    if (key == "release.reason.whitelist")
        return text.Text("release.reason.whitelist", "of a species that is kept");
    if (key == "release.reason.game_says_no")
        return text.Text("release.reason.game_says_no", "the game says it cannot be given away");
    if (key == "release.reason.protected_name")
        return text.Text("release.reason.protected_name", "the player keeps it");
    if (key == "release.reason.ss")
        return text.Text("release.reason.ss", "of SS or SSS");
    if (key == "release.reason.doubles")
        return text.Text("release.reason.doubles", "of two S or better");
    if (key == "release.reason.fastest")
        return text.Text("release.reason.fastest", "the fastest mount of its species");
    if (key == "release.reason.one_gold")
        return text.Text("release.reason.one_gold", "one gold word");
    if (key == "release.reason.one_s")
        return text.Text("release.reason.one_s", "of one S");
    if (key == "release.reason.last_of_species")
        return text.Text("release.reason.last_of_species", "the last one of its species");
    if (key == "release.reason.favor" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.favor", "favour {0}", values);
    }
    if (key == "release.reason.grade" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.grade", "grade {0}", values);
    }
    if (key == "release.reason.gold" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.gold", "{0} gold words", values);
    }
    if (key == "release.reason.labor" && arguments.size() >= 3) {
        const std::array<std::string_view, 3> values{arguments[0], arguments[1], arguments[2]};
        return text.Format("release.reason.labor", "{0} of the best {1} of the warehouse ({2})", values);
    }
    if (key == "release.reason.talent" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.talent", "a talent of the third level: {0}", values);
    }
    if (key == "release.reason.talent_function" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.talent_function", "a talent of its own: {0} Lv.3", values);
    }
    if (key == "release.reason.talent_weak" && arguments.size() >= 2) {
        const std::array<std::string_view, 2> values{arguments[0], arguments[1]};
        return text.Format("release.reason.talent_weak",
            "a talent of the third level, not of the best {0}: {1}", values);
    }
    if (key == "release.reason.mount_speed" && arguments.size() >= 1) {
        const std::array<std::string_view, 1> values{arguments[0]};
        return text.Format("release.reason.mount_speed", "a fast mount ({0}%)", values);
    }
    return key;
}

// The text of the tier of a pet.
std::string TierText(const sdk::Localizer& text, ::homeinventory::release::Tier tier) {
    switch (tier) {
        case ::homeinventory::release::Tier::HardProtect:
            return text.Text("release.tier.hard_protect", "hard protect");
        case ::homeinventory::release::Tier::ValueProtect:
            return text.Text("release.tier.value_protect", "value protect");
        case ::homeinventory::release::Tier::FodderOptional:
            return text.Text("release.tier.fodder_optional", "fodder");
        case ::homeinventory::release::Tier::SafeRelease:
            return text.Text("release.tier.safe_release", "safe to give away");
    }
    return text.Text("release.tier.safe_release", "safe to give away");
}

// Builds the rows of the list from the pets of the scan.
//
// The rows are built once and not on every frame, for there are hundreds of
// pets and the window is drawn many times a second.
void RebuildReleaseRows(Context& c) {
    std::vector<ReleaseRow> rows;
    std::uint32_t counts[4]{};
    const auto tierOf = [](::homeinventory::release::Tier tier) {
        switch (tier) {
            case ::homeinventory::release::Tier::HardProtect: return 0;
            case ::homeinventory::release::Tier::ValueProtect: return 1;
            case ::homeinventory::release::Tier::FodderOptional: return 2;
            case ::homeinventory::release::Tier::SafeRelease: return 3;
        }
        return 3;
    };
    for (std::size_t index = 0; index < c.releasePets.size(); ++index) {
        const auto tier = tierOf(c.releaseVerdicts[index].tier);
        ++counts[tier];
        if (c.releaseTierFilter >= 0 && tier != c.releaseTierFilter) continue;
        ReleaseRow row;
        row.index = index;
        row.guid = c.releasePets[index].guid;
        row.name = c.releasePets[index].name;
        row.tier = tier;
        row.tierText = TierText(c.text, c.releaseVerdicts[index].tier);
        std::string reasons;
        for (const auto& reason : c.releaseVerdicts[index].reasons) {
            if (!reasons.empty()) reasons += " / ";
            std::vector<std::string_view> arguments;
            arguments.reserve(reason.arguments.size());
            for (const auto& argument : reason.arguments) arguments.push_back(argument);
            reasons += ReasonText(c.text, reason.key, arguments);
        }
        row.reasons = reasons;
        rows.push_back(std::move(row));
    }
    std::string search;
    for (const auto character : std::string(c.releaseSearch))
        if (character != '\0') search.push_back(character);
    if (!search.empty()) {
        std::vector<ReleaseRow> kept;
        for (auto& row : rows)
            if (row.name.find(search) != std::string::npos) kept.push_back(std::move(row));
        rows = std::move(kept);
    }
    c.releaseRows = std::move(rows);
    for (int index = 0; index < 4; ++index) c.releaseTierCounts[index] = counts[index];
}

// The panel of the release assistant.
//
// The pets of the warehouse are shown with the tier the rules gave them and
// the reasons of it, and the ones that are chosen are given away when the
// player says so.
void DrawRelease(Context& c, const CabbirdUiServiceV1* ui) {
    std::string stage;
    std::string status;
    {
        std::scoped_lock lock(c.stateMutex);
        stage = c.releaseStage;
        status = c.releaseStatus;
    }

    if (ui->button_enabled && ui->button_enabled(ui->user,
            StringView(c.text.Text("action.scan_pets", "Read the pets of the warehouse")),
            0.0f, 0.0f, stage == "idle" || stage == "ready" || stage == "failed")) {
        std::scoped_lock lock(c.stateMutex);
        c.releaseStage = "scanning";
        c.releaseScanRetry = 0;
        c.releaseScanDeadline = 0;
        c.releaseArmed = false;
        c.releaseScanRequested.store(true, std::memory_order_release);
    }
    if (!status.empty()) ui->text(ui->user, StringView(status));

    ::homeinventory::release::Config rules;
    { std::scoped_lock lock(c.stateMutex); rules = c.releaseConfig; }
    const auto beforeRules = rules.to_json();
    // The rules the player may change.
    if (ui->input_uint32 && ui->checkbox) {
        auto grade = static_cast<std::uint32_t>(rules.minGradeRank);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("release.min_grade",
                                "The grade that is kept")), &grade, 1, 1)) {
            if (grade >= 1 && grade <= 9) {
                rules.minGradeRank = static_cast<int>(grade);
            }
        }
        auto labor = static_cast<std::uint32_t>(rules.laborTopN);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("release.labor_top",
                                "The best of the warehouse that are kept for their work")),
            &labor, 1, 1)) {
            if (labor >= 1 && labor <= 50) {
                rules.laborTopN = static_cast<int>(labor);
            }
        }
        auto talent = static_cast<std::uint32_t>(rules.matchedTalentLaborTopN);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("release.talent_top",
                                "The best of the warehouse that are kept for their talent")),
            &talent, 1, 5)) {
            if (talent >= 1 && talent <= 50) {
                rules.matchedTalentLaborTopN = static_cast<int>(talent);
            }
        }
        auto speed = static_cast<std::uint32_t>(rules.minMountSpeedCoeff);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("release.mount_speed",
                                "The smallest speed of a mount that is kept")), &speed, 1, 100)) {
            if (speed >= 100 && speed <= 20000) {
                rules.minMountSpeedCoeff = static_cast<int>(speed);
            }
        }
        auto starters = rules.protectStarters ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("release.protect_starters",
                            "Keep the first pets of the game and their lines")), &starters)) {
            rules.protectStarters = starters != 0;
        }
        auto one = rules.keepOnePerSpecies ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("release.keep_one",
                            "Keep one pet of every species")), &one)) {
            rules.keepOnePerSpecies = one != 0;
        }
        auto fastest = rules.protectFastestPerMount ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("release.keep_fastest",
                            "Keep the fastest mount of every species")), &fastest)) {
            rules.protectFastestPerMount = fastest != 0;
        }
    }

    if (const auto document = rules.to_json(); document != beforeRules) {
        std::scoped_lock lock(c.stateMutex);
        c.releaseConfig = std::move(rules);
        c.settings.release = document;
        c.saves.Queue(c.settings.to_json());
        c.releaseArmed = false;
        c.releaseRejudgeRequested.store(true);
    }

    {
        std::scoped_lock lock(c.stateMutex);
        std::size_t marked = 0;
        {
            for (const auto& row : c.releaseRows)
                if (row.index < c.releaseChosen.size() && c.releaseChosen[row.index]) ++marked;
        }
        const auto count = std::to_string(marked);
        const std::array<std::string_view, 1> arguments{count};
        const auto canRelease = marked != 0 && c.releaseStage == "ready" && !c.releaseRejudgeRequested.load();
        const auto label = c.releaseArmed
            ? c.text.Format("action.release_confirm", "Confirm the release ({0})", arguments)
            : c.text.Format("action.release_selected", "Release ({0})", arguments);
        if (ui->button && canRelease) {
            const auto pressed = ui->button(ui->user, StringView(label), 0.0f, 0.0f);
            if (pressed) {
                if (!c.releaseArmed) {
                    // The first press: the pets that are to be given away are
                    // named, and the button asks for the second press.
                    std::vector<std::string> names;
                    {
                        for (const auto& row : c.releaseRows)
                            if (row.index < c.releaseChosen.size() && c.releaseChosen[row.index])
                                names.push_back(row.name);
                    }
                    c.releasePending.clear();
                    for (const auto& row : c.releaseRows)
                        if (row.index < c.releaseChosen.size() && c.releaseChosen[row.index])
                            c.releasePending.push_back(row.guid);
                    c.releasePendingNames = names;
                    c.releaseArmed = true;
                    if (c.core && c.core->log) {
                        std::string detail = "HomeInventory: the pets that are to be given away: ";
                        for (const auto& name : names) {
                            detail += name;
                            detail += ", ";
                        }
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                    }
                } else {
                    // The second press: the pets are given away.
                    const auto pending = c.releasePending;
                    c.releaseArmed = false;
                    if (c.core && c.core->log) {
                        const std::string detail = "HomeInventory: " +
                            std::to_string(pending.size()) +
                            " pets are asked to be given away";
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                    StringView(detail));
                    }
                    if (!pending.empty()) {
                        c.releaseStage = "queued";
                        c.releaseDoRequested.store(true, std::memory_order_release);
                    }
                }
            }
        }
        if (c.releaseArmed) {
            ui->text(ui->user, StringView(c.text.Text("release.warning",
                "Releasing a pet cannot be undone, please be careful")));
            std::string list;
            for (const auto& name : c.releasePendingNames) {
                if (!list.empty()) list += ", ";
                list += name;
            }
            ui->text(ui->user, StringView(list));
        }
    }

    // The filter of the list: the tier, and the name.
    {
        std::uint32_t counts[4]{};
        int filter = 0;
        std::string search;
        {
            std::scoped_lock lock(c.stateMutex);
            for (int index = 0; index < 4; ++index) counts[index] = c.releaseTierCounts[index];
            filter = c.releaseTierFilter;
            for (const auto character : std::string(c.releaseSearch))
                if (character != '\0') search.push_back(character);
        }
        bool changed = false;
        if (ui->button_selected) {
            // The buttons of the filter, one for the whole list and one for
            // every tier of it.  Every one of them says how many there are.
            // The texts of the numbers live as long as the buttons are drawn,
            // for a text that is only a view of a string that is gone is a
            // text that is nothing.
            const auto every = std::to_string(counts[0] + counts[1] + counts[2] + counts[3]);
            const auto hard = std::to_string(counts[0]);
            const auto value = std::to_string(counts[1]);
            const auto fodder = std::to_string(counts[2]);
            const auto safe = std::to_string(counts[3]);
            const std::array<std::string_view, 1> everyView{every};
            const std::array<std::string_view, 1> hardView{hard};
            const std::array<std::string_view, 1> valueView{value};
            const std::array<std::string_view, 1> fodderView{fodder};
            const std::array<std::string_view, 1> safeView{safe};
            const auto press = [&](const std::string& label, int wanted, int value) {
                if (ui->same_line) ui->same_line(ui->user, 0.0f, 6.0f);
                if (ui->button_selected(ui->user, StringView(label), 0.0f, 0.0f, wanted, 1)) {
                    filter = value;
                    changed = true;
                }
            };
            const auto allLabel = c.text.Format("release.filter.all", "All {0}", everyView);
            if (ui->button_selected(ui->user, StringView(allLabel), 0.0f, 0.0f, filter < 0, 1)) {
                filter = -1;
                changed = true;
            }
            const auto hardLabel = c.text.Format("release.filter.hard_protect", "hard protect {0}", hardView);
            press(hardLabel, filter == 0, 0);
            const auto valueLabel = c.text.Format("release.filter.value_protect", "value protect {0}", valueView);
            press(valueLabel, filter == 1, 1);
            const auto fodderLabel = c.text.Format("release.filter.fodder_optional", "fodder {0}", fodderView);
            press(fodderLabel, filter == 2, 2);
            const auto safeLabel = c.text.Format("release.filter.safe_release", "safe to give away {0}", safeView);
            press(safeLabel, filter == 3, 3);
        }
        // The button that chooses every pet of the list that is shown, and
        // the one that takes the choice away again.
        if (ui->button) {
            std::size_t shown = 0;
            std::size_t picked = 0;
            {
                std::scoped_lock lock(c.stateMutex);
                for (const auto& row : c.releaseRows) {
                    ++shown;
                    if (row.index < c.releaseChosen.size() && c.releaseChosen[row.index]) ++picked;
                }
            }
            const auto every = shown != 0 && picked == shown;
            const auto count = std::to_string(shown);
            const std::array<std::string_view, 1> countView{count};
            const auto label = every
                ? c.text.Format("release.clear_all", "Clear the choice ({0})", countView)
                : c.text.Format("release.select_all", "Choose every one ({0})", countView);
            if (ui->same_line) ui->same_line(ui->user, 0.0f, 6.0f);
            if (ui->button(ui->user, StringView(label), 0.0f, 0.0f)) {
                std::scoped_lock lock(c.stateMutex);
                for (const auto& row : c.releaseRows)
                    if (row.index < c.releaseChosen.size())
                        c.releaseChosen[row.index] = every ? 0 : 1;
                c.releaseArmed = false;
            }
        }
        if (ui->input_text) {
            char buffer[64]{};
            { std::scoped_lock lock(c.stateMutex); std::memcpy(buffer, c.releaseSearch, sizeof(buffer)); }
            if (ui->input_text(ui->user, StringView(c.text.Text("release.search", "Search the name")),
                    buffer, sizeof(buffer), 0)) {
                { std::scoped_lock lock(c.stateMutex); std::memcpy(c.releaseSearch, buffer, sizeof(buffer)); }
                changed = true;
            }
        }
        if (changed) {
            std::scoped_lock lock(c.stateMutex);
            c.releaseTierFilter = filter;
            c.settings.tierFilter = filter;
            c.settings.search = c.releaseSearch;
            c.releaseArmed = false;
            c.saves.Queue(c.settings.to_json());
            RebuildReleaseRows(c);
        }
    }

    // The list of the pets.
    std::vector<ReleaseRow> rows;
    std::vector<int> chosen;
    {
        std::scoped_lock lock(c.stateMutex);
        rows = c.releaseRows;
        chosen = c.releaseChosen;
    }
    if (rows.empty()) return;

    // How many of the pets are chosen, for the button that gives them away.
    std::size_t marked = 0;
    for (const auto& row : rows)
        if (row.index < chosen.size() && chosen[row.index]) ++marked;

    // The list is in a child of its own, for it is long and it must be able
    // to be read without moving the rest of the window.  The height is a
    // number of its own, for a child that fills the rest of a window that is
    // already full is a child of nothing.
    const auto child = ui->begin_child && ui->end_child;
    if (child) ui->begin_child(ui->user, StringView("home-inventory-release-list"), 0.0f, 240.0f, 0);
    if (ui->begin_table && ui->table_next_row && ui->table_next_column && ui->end_table) {
        if (ui->begin_table(ui->user, StringView("home-inventory-release-grid"), 4,
                CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            for (const auto& row : rows) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                auto picked = row.index < chosen.size() ? chosen[row.index] : 0;
                if (ui->checkbox(ui->user, StringView("##rel" + std::to_string(row.index)), &picked)) {
                    chosen[row.index] = picked;
                    // The choice is kept, for it is the choice of the player
                    // and not of a frame.
                    std::scoped_lock lock(c.stateMutex);
                    if (row.index < c.releasePets.size() && c.releasePets[row.index].guid == row.guid &&
                        row.index < c.releaseChosen.size()) c.releaseChosen[row.index] = picked;
                    c.releaseArmed = false;
                }
                ui->table_next_column(ui->user);
                ui->text(ui->user, StringView(row.name));
                ui->table_next_column(ui->user);
                ui->text(ui->user, StringView(row.tierText));
                ui->table_next_column(ui->user);
                ui->text(ui->user, StringView(row.reasons));
            }
            ui->end_table(ui->user);
        }
    }
    if (child) ui->end_child(ui->user);
}

// Each pet batch copies at most sixty pets into the native export document
CabbirdStatusV1 ExportStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        c.lastAttempt = GetTickCount64();
        cabbird::plugins::native::Runtime runtime(*api, &c.runtimeMetadata);
        cabbird::plugins::inventory::Data data(runtime);
        const auto stepName = c.step == 0 ? "goods" : "pets";
        {
            std::scoped_lock lock(c.stateMutex);
            if (c.step == 0) c.report.writeFailed = false;
            c.report.stage = "exporting"; c.report.step = stepName;
        }
        if (c.step == 0) {
            const auto document = cabbird::plugins::inventory::Inventory(runtime, data);
            const auto uid = FieldOf(document, "player_uid");
            {
                std::scoped_lock lock(c.stateMutex);
                c.report.uid = uid; c.report.goods = FieldOf(document, "item_count");
            }
            if (!QueueExport(c, uid, "inventory.json", document.dump(2) + "\n")) {
                std::scoped_lock lock(c.stateMutex); c.report.stage = "failed"; c.step = 4;
            } else c.step = 1;
            return Success();
        }
        if (c.step == 1) { c.exportData.Begin(runtime, data); c.step = 2; return Success(); }
        if (c.step == 2) {
            if (c.exportData.Batch(runtime, data)) c.step = 3;
            return Success();
        }
        const auto document = c.exportData.Finish(runtime, data);
        const auto uid = FieldOf(document, "player_uid");
        {
            std::scoped_lock lock(c.stateMutex);
            c.report.uid = uid; c.report.pets = FieldOf(document, "total_pets");
            c.report.species = FieldOf(document, "unique_species");
            c.report.stage = c.report.writeFailed ? "failed" : "writing";
        }
        if (!QueueExport(c, uid, "pets.json", document.dump(2) + "\n", true)) {
            std::scoped_lock lock(c.stateMutex); c.report.stage = "failed";
        }
        c.exportData.Clear(); c.step = 4;
    } catch (const std::exception& e) {
        try {
            { std::scoped_lock lock(c.stateMutex); c.report.stage = "failed"; c.report.error = e.what(); c.step = 4; }
            c.exportData.Clear();
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView(std::string("HomeInventory: native export failed: ") + e.what()));
        } catch (...) {}
    } catch (...) {
        try { std::scoped_lock lock(c.stateMutex); c.report.stage = "failed"; c.step = 4; c.exportData.Clear(); } catch (...) {}
    }
    return Success();
}

}  // namespace

namespace {

CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        cabbird::plugins::native::Runtime runtime(*api, &c.runtimeMetadata);
        c.nativeRelease.Reset(runtime);
        c.exportData.Clear(); c.scanData.Clear(); c.step = 4;
        c.requested.store(false); c.releaseScanRequested.store(false); c.releaseDoRequested.store(false);
        return Success();
    } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        return c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupRuntime, &c);
    } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
}

CabbirdStatusV1 Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Host(host).Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        c->il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2).get();
        c->windows = Host(host).Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        c->state = Host(host).Query<CabbirdPluginStateServiceV1>(CABBIRD_PLUGIN_STATE_SERVICE_V1_ID).get();
        c->scheduler = Host(host).Query<CabbirdSchedulerServiceV1>(CABBIRD_SCHEDULER_SERVICE_V1_ID).get();
        c->lifecycle = Host(host).Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        const auto complete = [](const auto* service) { return service && service->struct_size >= sizeof(*service); };
        if (!complete(c->core) || !complete(c->il2cpp) ||
            !complete(c->windows) || !complete(c->config) || !complete(c->state) ||
            !complete(c->scheduler) || !complete(c->lifecycle))
            return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {nullptr, 0}};
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->windows || !c->windows->register_window || !c->scheduler ||
            !c->scheduler->schedule || !c->state || !c->state->directory || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->config ||
            !c->config->register_schema || !c->config->read || !c->config->write_atomic) {
            return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {nullptr, 0}};
        }
        c->saves.Bind(host, c->config, kConfig, 1);
        // The schema of the settings of the plugin.
        CabbirdGenerationHandleV1 schema{};
        const auto registered = c->config->register_schema(c->config->user, StringView(kConfig), 1,
                                                           {reinterpret_cast<const std::uint8_t*>(
                                                                kConfigSchema),
                                                            std::strlen(kConfigSchema)},
                                                           &schema);
        if (!Succeeded(registered)) return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {nullptr, 0}};
        // The settings of the plugin, as they were left the last time.
        {
            std::size_t size{};
            std::uint32_t version{};
            const auto asked = c->config->read(c->config->user, StringView(kConfig), &version, {}, &size);
            if ((Succeeded(asked) || asked.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) && size > 0 &&
                size <= 65536 && version == 1) {
                std::vector<std::uint8_t> bytes(size);
                const auto reading = c->config->read(c->config->user, StringView(kConfig), &version,
                                                     {bytes.data(), bytes.size()}, &size);
                if (Succeeded(reading) && version == 1 && size <= bytes.size()) {
                    try {
                        c->settings.from_json(std::string(reinterpret_cast<const char*>(bytes.data()), size));
                        c->releaseConfig.from_json(c->settings.release);
                    } catch (...) {
                        c->settings = {};
                        c->releaseConfig = {};
                        c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            StringView("HomeInventory: invalid saved settings; using defaults"));
                    }
                }
            }
        }
        c->settings.release = c->releaseConfig.to_json();
        c->releaseTierFilter = c->settings.tierFilter;
        std::memcpy(c->releaseSearch, c->settings.search.c_str(), c->settings.search.size() + 1);
        // The directory the files of the export are written into.
        if (c->state && c->state->directory) {
            std::vector<char> buffer(4096);
            size_t size = buffer.size();
            const auto status = c->state->directory(c->state->user, buffer.data(), &size);
            if (status.code == CABBIRD_STATUS_V1_OK && size > 0 && size < buffer.size()) {
                std::string text(buffer.data(), size);
                while (!text.empty() && text.back() == '\0') text.pop_back();
                const auto characters = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                                            static_cast<int>(text.size()), nullptr, 0);
                if (characters > 0) {
                    std::wstring wide(static_cast<std::size_t>(characters), L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                        wide.data(), characters);
                    while (!wide.empty() && wide.back() == L'\0') wide.pop_back();
                    while (wide.size() > 1 && (wide.back() == L'\\' || wide.back() == L'/')) wide.pop_back();
                    if (!wide.empty()) c->stateDirectory = wide + L'\\';
                }
                if (c->core && c->core->log) {
                    const std::string detail = "HomeInventory: the files are written into " + text;
                    c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            }
        }
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Success();
    } catch (...) {
        return {CABBIRD_STATUS_V1_FAILED, 0, {nullptr, 0}};
    }
}

CabbirdStatusV1 Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView(kId);
        const auto title = c.text.Text("window.title", "Home Inventory");
        spec.title = StringView(title);
        spec.initial_width = 520;
        spec.initial_height = 460;
        spec.minimum_width = 280;
        spec.minimum_height = 160;
        spec.default_open = 0;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        c.running.store(true, std::memory_order_release);
        return Success();
    } catch (...) {
        return {CABBIRD_STATUS_V1_FAILED, 0, {nullptr, 0}};
    }
}

CabbirdStatusV1 Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);
        // Host has drained Worker callbacks; finish any queued file work on Lifecycle.
        WriteExports(&c, {});
        if (!c.nativeRelease.ReleaseHandles(c.il2cpp)) return {CABBIRD_STATUS_V1_FAILED, 0, {}};
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
        }
        const auto saved = c.saves.Flush();
        if (!saved && c.core && c.core->log) {
            const std::string detail = "HomeInventory: the settings could not be saved";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        if (c.window.id) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
        }
        return saved ? Success() : CabbirdStatusV1{CABBIRD_STATUS_V1_FAILED, 0, {}};
    } catch (...) {
        return {CABBIRD_STATUS_V1_FAILED, 0, {nullptr, 0}};
    }
}

void Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {}
}

// The release assistant runs in the game domain, for the pets of the
// warehouse are read there.
void UpdateRelease(void* raw) noexcept;

void Update(void* raw, double) noexcept {
    // The release assistant is asked for on its own, and it is asked for
    // before the export, for the export returns early when it is done.
    UpdateRelease(raw);
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load(std::memory_order_acquire)) return;
        if (!c.il2cpp || !c.il2cpp->with_runtime_v2) return;
        // The export runs one step per frame, for the pets are read in
        // batches and the game must not be held still while they are read.
        if (c.step == 4) {
            { std::scoped_lock lock(c.exportMutex); if (c.exportWriteScheduled) return; }
            Settings settings;
            { std::scoped_lock lock(c.stateMutex);
              if (c.report.stage == "writing") return;
              settings = c.settings; }
            // The export is done.  It starts again when it is asked for, or
            // when the refresh is on and its time has come.
            if (c.requested.exchange(false)) {
                c.step = 0;
            } else if (settings.autoRefresh &&
                       GetTickCount64() - c.lastAttempt >= settings.refreshSeconds * 1000) {
                c.step = 0;
            } else {
                return;
            }
        } else {
            c.requested.store(false, std::memory_order_release);
        }
        c.il2cpp->with_runtime_v2(c.il2cpp->user, ExportStep, &c);
    } catch (...) {}
}

// The release assistant runs in the game domain, for the pets of the
// warehouse are read there.
void UpdateRelease(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load(std::memory_order_acquire)) return;
        if (!c.il2cpp || !c.il2cpp->with_runtime_v2) return;
        if (c.releaseScanRequested.exchange(false)) {
            c.scanData.Clear();
            {
                std::scoped_lock lock(c.stateMutex);
                c.releaseStage = "scanning";
                c.releaseStatus = c.text.Text("release.scanning", "Reading pets");
                c.releaseScanDeadline = GetTickCount64() + 30000;
                c.releaseScanRetry = 0;
            }
            RunReleaseScan(c);
            return;
        }
        if (c.releaseDoRequested.exchange(false)) {
            if (!Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseDoStep, &c)))
                ReleaseFailure(c, "HomeInventory: release dispatch unavailable");
            return;
        }
        std::string stage;
        {
            std::scoped_lock lock(c.stateMutex);
            stage = c.releaseStage;
        }
        if (stage == "scanning") {
            ULONGLONG retry{}, deadline{};
            { std::scoped_lock lock(c.stateMutex); retry = c.releaseScanRetry; deadline = c.releaseScanDeadline; }
            if (retry != 0 && GetTickCount64() >= deadline)
                ReleaseFailure(c, "HomeInventory: metadata unavailable after thirty seconds");
            else if (GetTickCount64() >= retry)
                RunReleaseScan(c);
        }
        if (stage == "ready" && c.releaseRejudgeRequested.exchange(false)) {
            std::scoped_lock lock(c.stateMutex);
            c.releaseVerdicts = ::homeinventory::release::JudgeAll(c.releaseConfig, c.releaseTables, c.releasePets);
            c.releaseChosen.assign(c.releasePets.size(), 0);
            c.releaseArmed = false;
            RebuildReleaseRows(c);
        }
        if (stage == "sending" &&
            !Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseCheckStep, &c)))
            ApplyReleaseReceipt(c, {});
    } catch (...) {}
}

void Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->button || !ui->text || !c.window.id) return;
        const WindowFrame window(c.windows, c.window);
        if (!window) return;
        Report report;
        Settings settings;
        std::string releaseStage;
        {
            std::scoped_lock lock(c.stateMutex);
            report = c.report;
            settings = c.settings;
            releaseStage = c.releaseStage;
        }
        if (ui->button(ui->user, StringView(c.text.Text("action.export", "Export the data")), 0.0f, 0.0f)) {
            c.requested.store(true, std::memory_order_release);
        }
        if (const auto summary = report.summary(c.text); !summary.empty())
            ui->text(ui->user, StringView(summary));
        if (ui->checkbox) {
            auto autoRefresh = settings.autoRefresh ? 1 : 0;
            if (ui->checkbox(ui->user, StringView(c.text.Text("settings.auto_refresh",
                                "Write the data down again and again")), &autoRefresh)) {
                std::scoped_lock lock(c.stateMutex);
                c.settings.autoRefresh = autoRefresh != 0;
                c.saves.Queue(c.settings.to_json());
            }
        }
        if (ui->input_uint32) {
            auto seconds = settings.refreshSeconds;
            if (ui->input_uint32(ui->user, StringView(c.text.Text("settings.refresh_seconds",
                                "Seconds between two exports")), &seconds, 1, 5)) {
                if (seconds >= 5 && seconds <= 300) {
                    std::scoped_lock lock(c.stateMutex);
                    c.settings.refreshSeconds = seconds;
                    c.saves.Queue(c.settings.to_json());
                }
            }
        }
        DrawRelease(c, ui);
    } catch (...) {}
}

}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
                   StringView(kId), StringView(kName), StringView("CarolBicsi"), StringView("1.1.1"),
                   Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
