// Native warehouse scanning, release rules and inventory export.
// Game publishes immutable snapshots; Render sends typed requests. All file
// writes run on Worker, and no plugin source is evaluated in the game VM.

#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/inventory_native.hpp"
#include "cabbird/plugin_support/inventory_release.hpp"
#include "cabbird/sdk/cabbird_sdk.h"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"

#include "release_assist.hpp"
#include "release_scan.hpp"

#include <nlohmann/json.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
namespace inventory = cabbird::plugins::inventory;
using NativeRuntime = cabbird::plugins::native::Runtime;
using cabbird::plugins::automation::WindowFrame;
using sdk::Host;
using sdk::StringView;
using sdk::Succeeded;

constexpr auto kId = "cabbird.kibo-release";
constexpr auto kName = "Kibo Release";

// The document of the settings of the plugin.
constexpr auto kConfig = "settings";

// The schema of that document.
constexpr auto kConfigSchema = R"json({
  "type": "object",
  "properties": {
    "autoRefresh": { "type": "boolean" },
    "refreshSeconds": { "type": "integer", "minimum": 5, "maximum": 300 },
    "release": { "type": "object" }
  }
})json";

// Reads a document of the plugin, and gives an empty one when the document
// is not of the shape that is wanted.
nlohmann::json ReadDocument(const std::string& text) {
    if (text.empty()) return nlohmann::json::object();
    try {
        return nlohmann::json::parse(text);
    } catch (...) {
        return nlohmann::json::object();
    }
}

struct Settings final {
    // Whether the data is written down again and again while the game runs.
    bool autoRefresh{false};
    // How often it is written down, in seconds.
    std::uint32_t refreshSeconds{10};

    // The rules of the release assistant.
    std::string release;
    std::string to_json() const {
        nlohmann::json document;
        document["autoRefresh"] = autoRefresh;
        document["refreshSeconds"] = refreshSeconds;
        document["release"] = ReadDocument(release);
        return document.dump();
    }
    void from_json(const std::string& text) {
        const auto document = ReadDocument(text);
        if (!document.is_object()) return;
        const auto refresh = document.find("autoRefresh");
        if (refresh != document.end() && refresh->is_boolean())
            autoRefresh = refresh->get<bool>();
        const auto seconds = document.find("refreshSeconds");
        if (seconds != document.end() && seconds->is_number_integer()) {
            const auto value = seconds->get<int>();
            if (value >= 5 && value <= 300) refreshSeconds = static_cast<std::uint32_t>(value);
        }
        const auto rules = document.find("release");
        if (rules != document.end() && rules->is_object()) release = rules->dump();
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

    std::string summary(const sdk::Localizer& text) const {
        if (stage == "failed") {
            const std::array<std::string_view, 1> values{error};
            return text.Format("export.summary.failed", "the export failed: {0}", values);
        }
        if (stage == "done") {
            const std::array<std::string_view, 4> values{uid, goods, pets, species};
            return text.Format("export.summary.done",
                "UID {0} · goods {1} kinds · pets {2} ({3} kinds)", values);
        }
        if (stage == "exporting") {
            const std::array<std::string_view, 1> values{step};
            return text.Format("export.summary.exporting", "the export runs: {0}", values);
        }
        // Nothing is said before there is something to say, for a text that
        // says nothing is a text that is of no use to the player.
        return {};
    }

    // The report is the same when it says the same thing.  The window reads
    // the report, and the report is published when it changes and not on
    // every frame.
    bool operator==(const Report& other) const {
        return stage == other.stage && step == other.step && goods == other.goods &&
               pets == other.pets && species == other.species && uid == other.uid &&
               error == other.error && exports == other.exports;
    }
};

// One row of the list of the pets.
struct ReleaseRow final {
    // The identity of the pet.  It names the row, for the choice of the
    // player must not move when the list of the pets does.
    std::uint64_t guid{};
    std::string name;
    // The tier of the pet, and the text of it.
    int tier{};
    // Whether the pet is of the hard tier.  A pet of that tier is never
    // given away, for the rules say that it is in use or that the player
    // has put something into it.
    bool hardProtected{false};
    std::string tierText;
    std::string reasons;
    // The name of the box of the pet.  The window gives every box a name of
    // its own, and the name tells which pet it belongs to.
    std::string checkName;
};

// The picture of the warehouse.
//
// The game domain makes it and the window reads it.  It is never changed
// once it is published, for the window may hold it while the game domain
// makes the next one.
struct ReleaseView final {
    // Grows every time the picture is made again.
    std::uint64_t generation{};
    std::uint64_t rulesVersion{};
    // Every pet of the warehouse, and not only the ones that are shown.
    std::vector<ReleaseRow> rows;
    // How many pets of the warehouse there are in every tier.
    std::uint32_t tierCounts[4]{};
    // The words of the buttons of the filter, made once when the picture is
    // made.  The window does not make them again every frame, for the making
    // of a word is an allocation and the window must not allocate.
    std::string filterLabels[5];
    // idle, scanning, ready, sending or failed.
    std::string stage{"idle"};
    std::string status{};
};

// What the window tells the game domain.
//
// The window does not touch the things of the game, for they belong to the
// game thread.  It says what it wants and the game thread does it.
struct WindowAsk final {
    // The rules of the release assistant as the player left them.
    ::cabbird::plugins::kibo_release::Config rules;
    // Grows every time the rules change.
    std::uint64_t rulesVersion{};
    // The settings of the export.
    bool autoRefresh{false};
    std::uint32_t refreshSeconds{300};
};

// The pets that are to be given away.
//
// The window asks twice, for the giving away of a pet cannot be undone.
//
// The window says which pets they are and what is to be written down about
// them.  The window does not write the log itself, for the log of the host
// takes a lock and the window must not take one.
struct ReleaseRequest final {
    std::uint64_t viewGeneration{};
    std::uint64_t rulesVersion{};
    std::vector<std::uint64_t> guids;
    // The names of the pets, in the same order.
    std::vector<std::string> names;
};

// One file of the export, held until the worker of the host writes it.
struct ExportFile final {
    std::wstring directory;
    std::wstring path;
    std::string data;
    // The name of the file, for the log says which one it is about.
    std::string name;
    bool completed{};
    bool succeeded{};
};

struct Context final {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdPluginStateServiceV1* state{};
    // The worker of the host, for the files of the export are written there
    // and not in the game callback.
    const CabbirdSchedulerServiceV1* scheduler{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    CabbirdGenerationHandleV1 window{};
    cabbird::plugins::native::Cache runtimeMetadata;
    inventory::Export exportData, scanData;
    inventory::Release nativeRelease;
    std::uint32_t releaseOwner{};
    bool scanActive{};
    cabbird::sdk::ConfigSaveQueue saves;
    std::wstring stateDirectory{};
    // The step of the export that runs now.
    int step{4};
    // The time the last export ended, for the timer of the refresh.
    // When the last attempt at the export was made, and not when it
    // succeeded, for the game is not ready at the beginning and the write
    // fails then.
    ULONGLONG lastAttempt{};
    // The last data that was written down, for it is not written twice.
    std::string lastGoods;
    std::string lastPets;
    Settings settings;
    // What the export has to say.  It is made in the game domain and the
    // window reads it.
    Report report;
    // The report that was published last.  The report is published when it
    // changes and not on every frame, for the window reads it and the making
    // of a report every frame is an allocation for nothing.
    Report publishedReport;
    std::atomic<std::shared_ptr<const Report>> exportReport;
    std::atomic_bool running{false};
    std::atomic_bool requested{false};

    // The window owns the things below, for the game domain never reads
    // them and it is the only one that writes them.
    //
    // The values of the settings that the window shows and the player
    // changes.  They are told to the game domain in the ask, and the game
    // domain is the one that writes them down.
    bool uiAutoRefresh{false};
    std::uint32_t uiRefreshSeconds{10};
    // The words of the window that do not change.  They are made once, for
    // the making of a word is an allocation and the window must not
    // allocate.
    std::string labelScanPets;
    std::string labelExport;
    std::string labelSearch;
    std::string labelCancel;
    std::string labelWarning;
    std::string labelAutoRefresh;
    std::string labelRefreshSeconds;
    // The words of the rules that the player may change.
    std::string labelMinGrade;
    std::string labelLaborTop;
    std::string labelTalentTop;
    std::string labelMountSpeed;
    std::string labelProtectStarters;
    std::string labelKeepOne;
    std::string labelKeepFastest;
    std::string labelProtectSsDim;
    std::string labelProtectDoubleS;
    std::string labelProtectMatchedTalent;
    // The word of the export, and the report it was made from.  The report
    // is kept, for a report that is let go may be made again at the same
    // place and the word would be the old one.
    std::shared_ptr<const Report> summaryReport;
    std::string summaryText;

    // The release assistant.
    //
    // The pets of the warehouse are read in the game domain, and the rules
    // are worked out there too, for the list is shown in the window and the
    // window is another thread.  The two do not touch the same things: the
    // game domain publishes a picture of the warehouse and the window tells
    // it what it wants.
    ::cabbird::plugins::kibo_release::Config releaseConfig;
    // The tables of the last scan, for the rules may be told again without
    // reading the warehouse once more.
    ::cabbird::plugins::kibo_release::Tables releaseTables;
    std::vector<::cabbird::plugins::kibo_release::Pet> releasePets;
    std::vector<::cabbird::plugins::kibo_release::Verdict> releaseVerdicts;
    // The rows of the list, as the game domain has them.  They are built
    // when the scan is done and when the rules change, and not on every
    // frame.
    std::vector<ReleaseRow> releaseRows;
    // How many pets of the warehouse there are in every tier.
    std::uint32_t releaseTierCounts[4]{};
    // The version of the rules the rows were made with.  It is the version
    // the game domain has worked out, and it is not the version of the
    // window.
    std::uint64_t releaseRulesVersion{};
    // How many times the picture of the warehouse was made.
    std::uint64_t releaseGeneration{};
    // The picture of the warehouse, for the window to read.
    std::atomic<std::shared_ptr<const ReleaseView>> releaseView;
    // What the window wants, for the game domain to do.
    std::atomic<std::shared_ptr<const WindowAsk>> windowAsk;
    // The file that is to be written by the worker of the host, and the
    // lock that guards it.  The game domain puts the file there and the
    // worker takes it away.
    std::mutex exportLock_;
    std::deque<std::shared_ptr<ExportFile>> exportPending_;
    std::shared_ptr<ExportFile> exportActive_;
    // The pets that are to be given away.
    std::atomic<std::shared_ptr<const ReleaseRequest>> releaseRequest;
    // The pets the window chose, and their names.  The window fills them and
    // puts them into the request that the game domain takes away, for the
    // game domain never reads them itself.
    std::vector<std::uint64_t> releaseChosenGuids;
    std::vector<std::string> releaseChosenNames;
    // The names of the pets that are chosen, as they are shown to the
    // player.  They are made when the button is armed.
    std::string releaseChosenNamesText;
    std::string releaseValueWarning;
    // idle, scanning, ready, sending or failed.
    std::string releaseStage{"idle"};
    std::string releaseStatus{};
    // The pets that are given away now, and the answer of the server.
    std::vector<std::uint64_t> releasePending;
    ULONGLONG releaseDeadline{};
    // Poll the managed reply inbox at a bounded rate.
    ULONGLONG releaseCheckAt{};
    std::atomic_bool releaseScanRequested{false};
    // When the scan of the warehouse is to be tried again, and until when
    // it is to be tried, for the metadata of the game is not all there
    // while the game is loading.
    ULONGLONG releaseScanRetry{};
    ULONGLONG releaseScanDeadline{};

    // The window owns the things below, for the game domain never reads
    // them and it is the only one that writes them.
    //
    // The rules as the player left them.
    ::cabbird::plugins::kibo_release::Config releaseRules;
    // The version of the rules of the window.  It grows every time the
    // player changes one, and the game domain works the rows out again when
    // it is not the version it has.
    std::uint64_t releaseRulesWindowVersion{};
    // The pets the player chose, by their identity.
    std::unordered_set<std::uint64_t> releaseChosen;
    // The tier the list is filtered by, or -1 for all of them.
    int releaseTierFilter{-1};
    // The text the list is searched by.
    char releaseSearch[64]{};
    // The rows that are shown, and the picture they were taken from.
    std::vector<std::size_t> releaseVisible;
    std::uint64_t releaseVisibleGeneration{};
    bool releaseVisibleDirty{true};
    // Whether the pets are to be given away on the next press of the button.
    // The button asks twice, for the giving away of a pet cannot be undone.
    bool releaseArmed{false};
    // The word of the button of the release, and the number of pets it says.
    // They are made when the number changes and not every frame.
    std::string releaseLabel;
    std::size_t releaseLabelCount{~0ull};
    // Whether the button was armed the last time the word was made, for
    // the word of the two is not the same.
    bool releaseLabelArmed{false};
    // How many of the pets that were chosen are of the hard tier and are
    // not given away.
    // The pets that are chosen and are of the hard tier, and the word that
    // says how many of them there are.  The word is made when the number
    // changes and not every frame.
    std::size_t releaseBlockedCount{~0ull};
    std::string releaseBlockedLabel;
    // The word of the button that chooses every pet of the list.
    std::string selectAllLabel;
    std::size_t selectAllCount{~0ull};
    bool selectAllEvery{false};
};

// The rows of the list of the pets are built from the pets of the scan.
void BuildReleaseRows(Context& c);
void PublishReleaseView(Context& c);
void SayRelease(Context& c, const char* stage, std::string status);

// Tells the game domain what the window wants.
//
// The window and the game domain are threads of their own, and the window
// says what it wants instead of touching the things of the game.
void PublishAsk(Context& c) {
    auto ask = std::make_shared<WindowAsk>();
    ask->rules = c.releaseRules;
    ask->rulesVersion = c.releaseRulesWindowVersion;
    ask->autoRefresh = c.uiAutoRefresh;
    ask->refreshSeconds = c.uiRefreshSeconds;
    c.windowAsk.store(std::move(ask), std::memory_order_release);
}

inline CabbirdStatusV1 Success() { return {CABBIRD_STATUS_V1_OK, 0, {nullptr, 0}}; }

// The reason the server gives for a refusal, in the words of the player.
std::string ReleaseErrorText(const sdk::Localizer& text, int code) {
    switch (code) {
        case -1:
            // The server did not answer at all, for the answer of the
            // server that says nothing is not a refusal.
            return text.Text("release.status.no_answer", "the server did not answer");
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
        default: {
            // The code of the server is not known, and it is told as it is.
            const std::string number = std::to_string(code);
            const std::array<std::string_view, 1> values{number};
            return text.Format("release.error.other", "the server refused: the code is {0}", values);
        }
    }
}

// The name of a value in the JSON of the export, as the script of the mod
// takes it out of it.
std::string FieldOf(const std::string& json, const char* key) {
    const std::string needle = std::string("\"") + key + "\":";
    const auto at = json.find(needle);
    if (at == std::string::npos) return {};
    auto index = at + needle.size();
    while (index < json.size() && (json[index] == ' ' || json[index] == '\t')) ++index;
    if (index >= json.size()) return {};
    if (json[index] == '"') {
        const auto end = json.find('"', index + 1);
        if (end == std::string::npos) return {};
        return json.substr(index + 1, end - index - 1);
    }
    const auto end = json.find_first_of(",}\n", index);
    return json.substr(index, end == std::string::npos ? std::string::npos : end - index);
}

// Makes the directory of a path, and the directories above it.
bool MakeDirectory(const std::wstring& path) {
    auto index = path.find_first_of(L"\\/");
    while (index != std::wstring::npos) {
        const auto part = path.substr(0, index);
        if (!part.empty()) ::CreateDirectoryW(part.c_str(), nullptr);
        index = path.find_first_of(L"\\/", index + 1);
    }
    return ::CreateDirectoryW(path.c_str(), nullptr) != 0 ||
           ::GetLastError() == ERROR_ALREADY_EXISTS;
}

// Used by Worker tasks and by Lifecycle Stop after the host drains callbacks.
bool WriteExportFile(Context& c, const ExportFile& job) {
    const auto write = [&]() {
        if (!MakeDirectory(job.directory)) return false;
        const std::wstring temporary = job.path + L".tmp";
        {
            std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
            if (!stream) return false;
            stream.write(job.data.data(), static_cast<std::streamsize>(job.data.size()));
            stream.flush();
            if (!stream) return false;
            stream.close();
            if (!stream) return false;
        }
        if (MoveFileExW(temporary.c_str(), job.path.c_str(), MOVEFILE_REPLACE_EXISTING))
            return true;
        DeleteFileW(temporary.c_str());
        return false;
    };
    try { if (write()) return true; } catch (...) {}
    if (c.core && c.core->log) {
        const std::string detail = "KiboRelease: the file could not be written: " + job.name;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    }
    return false;
}

void CABBIRD_CALL ExportWriteTask(void* raw, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::shared_ptr<ExportFile> job;
        {
            std::scoped_lock lock(c.exportLock_);
            if (c.exportPending_.empty()) return;
            job = std::move(c.exportPending_.front());
            c.exportPending_.pop_front();
        }
        const bool succeeded = WriteExportFile(c, *job);
        std::scoped_lock lock(c.exportLock_);
        job->succeeded = succeeded;
        job->completed = true;
    } catch (...) {}
}

// Game alone owns the report and deduplication state. Worker only acknowledges I/O.
void CollectExportResult(Context& c) {
    std::shared_ptr<ExportFile> job;
    {
        std::scoped_lock lock(c.exportLock_);
        if (!c.exportActive_ || !c.exportActive_->completed) return;
        job = std::move(c.exportActive_);
    }
    if (!job->succeeded) {
        c.report.stage = "failed";
        c.report.error = job->name == "inventory.json"
            ? c.text.Text("export.error.goods_not_written", "the goods could not be written down")
            : c.text.Text("export.error.pets_not_written", "the pets could not be written down");
        c.step = 4;
        return;
    }
    if (job->name == "inventory.json") {
        c.lastGoods = std::move(job->data);
        c.step = 1;
    } else {
        c.lastPets = std::move(job->data);
        ++c.report.exports;
        c.report.stage = "done";
        c.report.error.clear();
        c.step = 4;
    }
}

// The name of the directory of one account.
//
// The name comes from the game, and it is put into a path, so it is looked
// at before it is used.  A name that has a path in it is not a name, and a
// name that is not made of letters and marks is not one either.
bool SafeFolderName(const std::string& uid, std::string& out) {
    out.clear();
    if (uid.empty() || uid.size() > 64) return false;
    for (const auto character : uid) {
        const auto value = static_cast<unsigned char>(character);
        const auto letter = (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
                            (value >= 'a' && value <= 'z') || value == '-' || value == '_';
        if (!letter) return false;
    }
    out = uid;
    return true;
}

// Writes one file of the export.  The files of two accounts do not mix, for
// they are put in a directory of their own.
bool WriteExport(Context& c, const std::string& uid, const char* name, const std::string& data) {
    if (c.stateDirectory.empty() || !c.scheduler || !c.scheduler->schedule) return false;
    auto job = std::make_shared<ExportFile>();
    job->directory = c.stateDirectory;
    std::string folder;
    if (SafeFolderName(uid, folder)) {
        job->directory += std::wstring(folder.begin(), folder.end());
        job->directory += L'\\';
    } else if (!uid.empty()) {
        // The name of the account is not one that may be used, so the file
        // goes into the directory of the plugin itself.
        if (c.core && c.core->log) {
            const std::string detail =
                "KiboRelease: the name of the account is not one that may be used, and the "
                "files are written into the directory of the plugin";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
    }
    job->path = job->directory + std::wstring(name, name + std::strlen(name));
    job->name = name;
    job->data = data;
    {
        // The file is handed to the worker of the host and not taken away
        // from here, for the worker may never come to it and the file must
        // not be lost.
        std::scoped_lock lock(c.exportLock_);
        c.exportPending_.push_back(job);
        c.exportActive_ = job;
    }
    CabbirdGenerationHandleV1 task{};
    const auto status = c.scheduler->schedule(c.scheduler->user, 0, ExportWriteTask, &c, &task);
    if (!Succeeded(status)) {
        // The worker was not given the task, so the file is taken
        // back out of the queue.  A file that is left there may be
        // written later, and then it is an old file that is written
        // over a new one.
        std::scoped_lock lock(c.exportLock_);
        const auto found = std::find(c.exportPending_.begin(), c.exportPending_.end(), job);
        if (found != c.exportPending_.end()) c.exportPending_.erase(found);
        c.exportActive_.reset();
        return false;
    }
    return true;
}
// Each Game callback copies at most sixty pets. Only native snapshots and
// runtime-owned metadata survive between callbacks.
CabbirdStatusV1 ReleaseScanStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        NativeRuntime runtime(*api, &c.runtimeMetadata);
        inventory::Data data(runtime);
        if (!c.scanActive) {
            c.scanData.Begin(runtime, data, true);
            c.scanActive = true;
        }
        if (!c.scanData.Batch(runtime, data)) return Success();
        const auto document = c.scanData.Finish(runtime, data, true);
        std::vector<::cabbird::plugins::kibo_release::Pet> pets;
        ::cabbird::plugins::kibo_release::Tables tables;
        std::string uid, error;
        if (!::cabbird::plugins::kibo_release::ParseScan(document.dump(), pets, tables, uid, error))
            throw std::runtime_error(error);
        c.releaseOwner = c.scanData.owner;
        c.scanData.Clear(); c.scanActive = false;
        c.releaseScanRetry = c.releaseScanDeadline = 0;
        c.releaseTables = std::move(tables);
        c.releasePets = std::move(pets);
        c.releaseVerdicts = ::cabbird::plugins::kibo_release::JudgeAll(c.releaseConfig, c.releaseTables, c.releasePets);
        std::map<std::string, std::size_t> unknown;
        for (const auto& pet : c.releasePets) for (const auto& field : pet.uncertainReasons) ++unknown[field];
        for (const auto& [field, count] : unknown) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("KiboRelease: cannot confirm " + field + " for " + std::to_string(count) + " pets"));
        BuildReleaseRows(c);
        const auto count = std::to_string(c.releasePets.size());
        const std::array<std::string_view, 1> values{count};
        SayRelease(c, "ready", c.text.Format("release.status.warehouse", "the warehouse holds {0} pets", values));
        return Success();
    } catch (const std::exception& e) {
        c.scanData.Clear(); c.scanActive = false;
        const std::string why = e.what();
        if (why.find("unavailable") != std::string::npos) {
            if (!c.releaseScanDeadline) c.releaseScanDeadline = GetTickCount64() + 30000;
            c.releaseScanRetry = GetTickCount64() + 1000;
            SayRelease(c, "scanning", c.text.Text("release.status.waiting_game",
                "The game data is unavailable; retrying shortly"));
        } else SayRelease(c, "failed", c.text.Text("release.status.scan_failed", "the warehouse could not be read"));
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("KiboRelease: native scan failed: " + why));
    } catch (...) {
        c.scanData.Clear(); c.scanActive = false;
        SayRelease(c, "failed", c.text.Text("release.status.unexpected", "unexpected failure"));
    }
    return Success();
}

bool LiveRulesAllow(Context& c, NativeRuntime& runtime, cabbird::plugins::native::Object* pet) {
    using cabbird::plugins::native::Require;
    cabbird::plugins::kibo_release::Pet current;
    current.petId = runtime.Read<std::int32_t>(pet, "configId", "System.Int32");
    const auto box = runtime.Read<std::uint32_t>(pet, "boxId", "System.UInt32") / 100;
    if (box) {
        inventory::Data data(runtime);
        for (const auto* method : {"getPetBoxCustomName", "getPetBoxDisplayName", "getPetBoxName"}) {
            current.boxName = data.Text(data.Optional(data.petStore, method, {data.x.Box(box)}));
            if (!current.boxName.empty()) break;
        }
        Require(!current.boxName.empty(), "Pet box name is unavailable");
    }
    // One pet alone is the last of its species to the rules, and every pet
    // would be refused.  That rule is for the whole warehouse: ReleaseDoStep
    // has seen to it already.
    auto rules = c.releaseConfig;
    rules.keepOnePerSpecies = false;
    return cabbird::plugins::kibo_release::JudgeAll(rules, c.releaseTables, {current})[0].tier !=
        cabbird::plugins::kibo_release::Tier::HardProtect;
}

CabbirdStatusV1 ReleaseDoStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        NativeRuntime runtime(*api, &c.runtimeMetadata);
        if (c.releaseConfig.keepOnePerSpecies) {
            // By the warehouse as it is now, which may not be the one that
            // was scanned.
            std::vector<std::pair<std::uint64_t, int>> warehouse;
            for (auto* pet : runtime.Items(inventory::OwnPets(runtime, inventory::Store(runtime)))) {
                if (pet) warehouse.emplace_back(runtime.Read<std::uint64_t>(pet, "guid", "System.UInt64"),
                                                runtime.Read<std::int32_t>(pet, "configId", "System.Int32"));
            }
            auto allowed = ::cabbird::plugins::kibo_release::LeaveOnePerSpecies(
                c.releasePets, warehouse, c.releasePending);
            if (allowed.size() != c.releasePending.size()) {
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView("KiboRelease: " +
                    std::to_string(c.releasePending.size() - allowed.size()) +
                    " pets stay, for one of every species is kept"));
            }
            c.releasePending = std::move(allowed);
            if (c.releasePending.empty()) {
                SayRelease(c, "ready", c.text.Text("release.status.kept_one",
                    "nothing was given away: one pet of every species is kept"));
                return Success();
            }
        }
        c.nativeRelease.Begin(runtime, c.releaseOwner, c.releasePending, GetTickCount64(),
            [&c](auto& r, auto* pet) { return LiveRulesAllow(c, r, pet); });
        const auto count = std::to_string(c.releasePending.size());
        const std::array<std::string_view, 1> values{count};
        SayRelease(c, "sending", c.text.Format("release.status.sending", "the game is asked to give {0} pets away", values));
        c.releaseDeadline = GetTickCount64() + 22000 + c.releasePending.size() * 12000;
        c.releaseCheckAt = 0;
    } catch (const std::exception& e) {
        SayRelease(c, "failed", c.text.Text("release.status.not_taken", "the game did not take the request"));
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView(std::string("KiboRelease: native release refused: ") + e.what()));
    } catch (...) {
        SayRelease(c, "failed", c.text.Text("release.status.unexpected", "unexpected failure"));
    }
    return Success();
}

CabbirdStatusV1 ReleaseCheckStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        NativeRuntime runtime(*api, &c.runtimeMetadata);
        c.nativeRelease.Tick(runtime, GetTickCount64(),
            [&c](auto& r, auto* pet) { return LiveRulesAllow(c, r, pet); });
        if (!c.nativeRelease.Done()) return Success();
        const auto& gone = c.nativeRelease.Confirmed();
        std::erase_if(c.releasePets, [&](const auto& pet) {
            return std::find(gone.begin(), gone.end(), pet.guid) != gone.end();
        });
        c.releaseVerdicts = ::cabbird::plugins::kibo_release::JudgeAll(c.releaseConfig, c.releaseTables, c.releasePets);
        BuildReleaseRows(c);
        const auto code = c.nativeRelease.Code();
        const auto count = std::to_string(gone.size());
        if (code) {
            const auto reason = ReleaseErrorText(c.text, code);
            const std::array<std::string_view, 2> values{count, reason};
            SayRelease(c, "failed", c.text.Format("release.status.gave_some",
                "the server gave {0} pets away and refused the rest: {1}", values));
        } else {
            const std::array<std::string_view, 1> values{count};
            SayRelease(c, "ready", c.text.Format("release.status.gave_all", "the server gave {0} pets away", values));
        }
        c.releasePending.clear();
    } catch (const std::exception& e) {
        if (GetTickCount64() >= c.releaseDeadline)
            SayRelease(c, "failed", c.text.Text("release.status.no_answer", "the server did not answer"));
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView(std::string("KiboRelease: native release check failed: ") + e.what()));
    } catch (...) {
        if (GetTickCount64() >= c.releaseDeadline)
            SayRelease(c, "failed", c.text.Text("release.status.no_answer", "the server did not answer"));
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
    if (key == "release.reason.talent_unprotected") {
        const std::array<std::string_view, 2> values{arguments.size() > 0 ? arguments[0] : "",
                                                    arguments.size() > 1 ? arguments[1] : ""};
        return text.Format("release.reason.talent_unprotected",
            "a talent of the third level that fits its work (in the best {0}, the protection is off): {1}",
            values);
    }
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
    if (key == "release.reason.uncertain")
        return text.Text("release.reason.uncertain", "something about it could not be read");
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
std::string TierText(const sdk::Localizer& text, ::cabbird::plugins::kibo_release::Tier tier) {
    switch (tier) {
        case ::cabbird::plugins::kibo_release::Tier::HardProtect:
            return text.Text("release.tier.hard_protect", "hard protect");
        case ::cabbird::plugins::kibo_release::Tier::ValueProtect:
            return text.Text("release.tier.value_protect", "value protect");
        case ::cabbird::plugins::kibo_release::Tier::FodderOptional:
            return text.Text("release.tier.fodder_optional", "fodder");
        case ::cabbird::plugins::kibo_release::Tier::SafeRelease:
            return text.Text("release.tier.safe_release", "safe to give away");
    }
    return text.Text("release.tier.safe_release", "safe to give away");
}

// Builds the rows of the list from the pets of the scan.
//
// The rows are built once and not on every frame, for there are hundreds of
// pets and the window is drawn many times a second.  Every pet of the
// warehouse is in the rows, and the window shows the ones that are wanted.
void BuildReleaseRows(Context& c) {
    std::vector<ReleaseRow> rows;
    std::uint32_t counts[4]{};
    const auto tierOf = [](::cabbird::plugins::kibo_release::Tier tier) {
        switch (tier) {
            case ::cabbird::plugins::kibo_release::Tier::HardProtect: return 0;
            case ::cabbird::plugins::kibo_release::Tier::ValueProtect: return 1;
            case ::cabbird::plugins::kibo_release::Tier::FodderOptional: return 2;
            case ::cabbird::plugins::kibo_release::Tier::SafeRelease: return 3;
        }
        return 3;
    };
    for (std::size_t index = 0; index < c.releasePets.size(); ++index) {
        const auto tier = tierOf(c.releaseVerdicts[index].tier);
        ++counts[tier];
        ReleaseRow row;
        row.guid = c.releasePets[index].guid;
        row.name = c.releasePets[index].name;
        row.tier = tier;
        row.hardProtected =
            c.releaseVerdicts[index].tier == ::cabbird::plugins::kibo_release::Tier::HardProtect;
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
        row.checkName = "##rel" + std::to_string(row.guid);
        rows.push_back(std::move(row));
    }
    c.releaseRows = std::move(rows);
    for (int index = 0; index < 4; ++index) c.releaseTierCounts[index] = counts[index];
}

// Publishes the picture of the warehouse for the window to read.
//
// A picture is never changed once it is published, for the window may hold
// it while the game domain makes the next one.
void PublishReleaseView(Context& c) {
    auto view = std::make_shared<ReleaseView>();
    view->generation = ++c.releaseGeneration;
    view->rulesVersion = c.releaseRulesVersion;
    view->rows = c.releaseRows;
    for (int index = 0; index < 4; ++index) view->tierCounts[index] = c.releaseTierCounts[index];
    view->stage = c.releaseStage;
    view->status = c.releaseStatus;
    // The words of the buttons of the filter are made here, once for the
    // picture, and not in the window every frame.
    {
        const auto& counts = view->tierCounts;
        const std::string all = std::to_string(counts[0] + counts[1] + counts[2] + counts[3]);
        const std::string hard = std::to_string(counts[0]);
        const std::string value = std::to_string(counts[1]);
        const std::string fodder = std::to_string(counts[2]);
        const std::string safe = std::to_string(counts[3]);
        const std::array<std::string_view, 1> allArgs{all};
        const std::array<std::string_view, 1> hardArgs{hard};
        const std::array<std::string_view, 1> valueArgs{value};
        const std::array<std::string_view, 1> fodderArgs{fodder};
        const std::array<std::string_view, 1> safeArgs{safe};
        view->filterLabels[0] = c.text.Format("release.filter.all", "All {0}", allArgs);
        view->filterLabels[1] = c.text.Format("release.filter.hard_protect", "hard protect {0}", hardArgs);
        view->filterLabels[2] = c.text.Format("release.filter.value_protect", "value protect {0}", valueArgs);
        view->filterLabels[3] = c.text.Format("release.filter.fodder_optional", "fodder {0}", fodderArgs);
        view->filterLabels[4] = c.text.Format("release.filter.safe_release", "safe to give away {0}", safeArgs);
    }
    c.releaseView.store(std::move(view), std::memory_order_release);
}

// Says what the release assistant is doing now, and shows it to the window.
void SayRelease(Context& c, const char* stage, std::string status) {
    c.releaseStage = stage;
    c.releaseStatus = std::move(status);
    PublishReleaseView(c);
}

// The panel of the release assistant.
//
// The pets of the warehouse are shown with the tier the rules gave them and
// the reasons of it, and the ones that are chosen are given away when the
// player says so.
//
// The window is a thread of its own.  It reads the picture the game domain
// published and it tells the game domain what it wants, and it touches
// nothing else.
void DrawRelease(Context& c, const CabbirdUiServiceV1* ui) {
    const auto view = c.releaseView.load(std::memory_order_acquire);
    if (!view) return;
    const auto stage = view->stage;

    // The rows that are shown: the tier that is wanted and the name that is
    // searched for.  They are found again when the picture changes or when
    // the player asks for another list.
    const auto findVisible = [&c, &view]() {
        c.releaseVisible.clear();
        // The search is a buffer of its own, and it ends with a zero, for
        // the window must not make a string of it every frame.
        const std::string_view search(c.releaseSearch);
        for (std::size_t index = 0; index < view->rows.size(); ++index) {
            const auto& row = view->rows[index];
            if (c.releaseTierFilter >= 0 && row.tier != c.releaseTierFilter) continue;
            if (!search.empty() && row.name.find(search) == std::string::npos) continue;
            c.releaseVisible.push_back(index);
        }
        c.releaseVisibleGeneration = view->generation;
        c.releaseVisibleDirty = false;
    };
    if (c.releaseVisibleDirty || c.releaseVisibleGeneration != view->generation) {
        // The choice of the player is of the pets that are there.
        std::unordered_set<std::uint64_t> present;
        for (const auto& row : view->rows) present.insert(row.guid);
        for (auto it = c.releaseChosen.begin(); it != c.releaseChosen.end();) {
            if (present.count(*it) == 0) it = c.releaseChosen.erase(it);
            else ++it;
        }
        // The names of the pets that were to be given away are of a list
        // that is not there any more.
        c.releaseArmed = false;
        c.releaseChosenGuids.clear();
        c.releaseChosenNames.clear();
        c.releaseChosenNamesText.clear();
        findVisible();
    }

    if (ui->button_enabled && ui->button_enabled(ui->user,
            StringView(c.labelScanPets),
            0.0f, 0.0f, stage != "scanning" && stage != "sending")) {
        c.releaseScanRequested.store(true, std::memory_order_release);
    }
    if (!view->status.empty()) ui->text(ui->user, StringView(view->status));

    // The rules the player may change.
    //
    // The rules are told to the game domain, for the pets of the warehouse
    // are worked out there, and the game domain publishes the rows again.
    const auto rulesChanged = [&c]() {
        c.releaseArmed = false;
        c.releaseChosen.clear();
        c.releaseChosenGuids.clear();
        c.releaseChosenNames.clear();
        c.releaseChosenNamesText.clear();
        c.releaseValueWarning.clear();
        ++c.releaseRulesWindowVersion;
        PublishAsk(c);
    };
    if (ui->input_uint32 && ui->checkbox) {
        auto grade = static_cast<std::uint32_t>(c.releaseRules.minGradeRank);
        if (ui->input_uint32(ui->user, StringView(c.labelMinGrade), &grade, 1, 1)) {
            if (grade >= 1 && grade <= 9) {
                c.releaseRules.minGradeRank = static_cast<int>(grade);
                rulesChanged();
            }
        }
        auto labor = static_cast<std::uint32_t>(c.releaseRules.laborTopN);
        if (ui->input_uint32(ui->user, StringView(c.labelLaborTop), &labor, 1, 1)) {
            if (labor >= 1 && labor <= 50) {
                c.releaseRules.laborTopN = static_cast<int>(labor);
                rulesChanged();
            }
        }
        auto talent = static_cast<std::uint32_t>(c.releaseRules.matchedTalentLaborTopN);
        if (ui->input_uint32(ui->user, StringView(c.labelTalentTop), &talent, 1, 5)) {
            if (talent >= 1 && talent <= 50) {
                c.releaseRules.matchedTalentLaborTopN = static_cast<int>(talent);
                rulesChanged();
            }
        }
        auto speed = static_cast<std::uint32_t>(c.releaseRules.minMountSpeedCoeff);
        if (ui->input_uint32(ui->user, StringView(c.labelMountSpeed), &speed, 1, 100)) {
            if (speed >= 100 && speed <= 20000) {
                c.releaseRules.minMountSpeedCoeff = static_cast<int>(speed);
                rulesChanged();
            }
        }
        auto starters = c.releaseRules.protectStarters ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelProtectStarters), &starters)) {
            c.releaseRules.protectStarters = starters != 0;
            rulesChanged();
        }
        auto one = c.releaseRules.keepOnePerSpecies ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelKeepOne), &one)) {
            c.releaseRules.keepOnePerSpecies = one != 0;
            rulesChanged();
        }
        auto fastest = c.releaseRules.protectFastestPerMount ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelKeepFastest), &fastest)) {
            c.releaseRules.protectFastestPerMount = fastest != 0;
            rulesChanged();
        }
        auto ssDim = c.releaseRules.protectSSDim ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelProtectSsDim), &ssDim)) {
            c.releaseRules.protectSSDim = ssDim != 0;
            rulesChanged();
        }
        auto doubleS = c.releaseRules.protectDoubleS ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelProtectDoubleS), &doubleS)) {
            c.releaseRules.protectDoubleS = doubleS != 0;
            rulesChanged();
        }
        auto matched = c.releaseRules.protectMatchedLv3Talent ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.labelProtectMatchedTalent), &matched)) {
            c.releaseRules.protectMatchedLv3Talent = matched != 0;
            rulesChanged();
        }
    }

    {
        // Only the pets that may be given away are counted, for a pet of
        // the hard tier is not given away and the number of the button must
        // not be one that is bigger than what the button does.
        std::size_t marked = 0;
        std::size_t blocked = 0;
        for (const auto index : c.releaseVisible) {
            const auto& row = view->rows[index];
            if (c.releaseChosen.count(row.guid) == 0) continue;
            if (row.hardProtected) ++blocked;
            else ++marked;
        }
        const auto canRelease = marked != 0 && stage == "ready" &&
            view->rulesVersion == c.releaseRulesWindowVersion;
        // The word of the button is made once and is kept, for the making
        // of a word is an allocation and the window must not allocate.  It
        // is made again when the button changes its meaning, for the word
        // of the two is not the same.
        if (c.releaseLabelCount != marked || c.releaseLabelArmed != c.releaseArmed) {
            c.releaseLabelCount = marked;
            c.releaseLabelArmed = c.releaseArmed;
            const auto count = std::to_string(marked);
            const std::array<std::string_view, 1> arguments{count};
            c.releaseLabel = c.releaseArmed
                ? c.text.Format("action.release_confirm", "Confirm the release ({0})", arguments)
                : c.text.Format("action.release_selected", "Release ({0})", arguments);
        }
        // The word of the note about the pets that are left out is made once
        // and is kept, for the same reason.
        if (c.releaseBlockedCount != blocked) {
            c.releaseBlockedCount = blocked;
            if (blocked == 0) {
                c.releaseBlockedLabel.clear();
            } else {
                const auto count = std::to_string(blocked);
                const std::array<std::string_view, 1> arguments{count};
                c.releaseBlockedLabel = c.text.Format("release.warning.protected",
                    "{0} pets of the hard tier are not given away", arguments);
            }
        }
        if (!c.releaseBlockedLabel.empty()) {
            ui->text(ui->user, StringView(c.releaseBlockedLabel));
        }
        const auto& label = c.releaseLabel;
        if (ui->button && canRelease) {
            const auto pressed = ui->button(ui->user, StringView(label), 0.0f, 0.0f);
            if (pressed) {
                if (!c.releaseArmed) {
                    // The first press: the pets that are to be given away are
                    // named, and the button asks for the second press.
                    //
                    // The names are put into the buffers of the context and
                    // are read there by the game domain, which is the one
                    // that writes the log down.
                    c.releaseChosenGuids.clear();
                    c.releaseChosenNames.clear();
                    std::size_t valuable = 0;
                    for (const auto index : c.releaseVisible) {
                        const auto& row = view->rows[index];
                        if (c.releaseChosen.count(row.guid) == 0) continue;
                        // A pet of the hard tier is never given away, and
                        // the rules say why it is of that tier.
                        if (row.hardProtected) continue;
                        c.releaseChosenGuids.push_back(row.guid);
                        c.releaseChosenNames.push_back(row.name);
                        if (row.tier == 1) ++valuable;
                    }
                    c.releaseArmed = true;
                    c.releaseValueWarning.clear();
                    if (valuable) {
                        const auto count = std::to_string(valuable);
                        const std::array<std::string_view, 1> values{count};
                        c.releaseValueWarning = c.text.Format("release.warning.valuable",
                            "Includes {0} pets recommended for keeping", values);
                    }
                    c.releaseChosenNamesText.clear();
                    for (const auto& name : c.releaseChosenNames) {
                        if (!c.releaseChosenNamesText.empty()) c.releaseChosenNamesText += ", ";
                        c.releaseChosenNamesText += name;
                    }
                } else {
                    // The second press: the pets are given away.
                    c.releaseArmed = false;
                    if (!c.releaseChosenGuids.empty()) {
                        auto request = std::make_shared<ReleaseRequest>();
                        request->viewGeneration = view->generation;
                        request->rulesVersion = view->rulesVersion;
                        request->guids = c.releaseChosenGuids;
                        request->names = c.releaseChosenNames;
                        c.releaseRequest.store(std::move(request), std::memory_order_release);
                    }
                }
            }
        }
        if (c.releaseArmed) {
            ui->text(ui->user, StringView(c.labelWarning));
            if (!c.releaseValueWarning.empty()) ui->text(ui->user, StringView(c.releaseValueWarning));
            // The names of the pets are made once, when the button is armed,
            // and are kept, for the window must not make a string of them
            // every frame.  They are wrapped, for there may be many of them.
            if (ui->text_wrapped) ui->text_wrapped(ui->user, StringView(c.releaseChosenNamesText));
            else ui->text(ui->user, StringView(c.releaseChosenNamesText));
            // The button that takes the asking back, for the player may
            // change their mind before the second press.
            if (ui->button) {
                if (ui->same_line) ui->same_line(ui->user, 0.0f, 6.0f);
                if (ui->button(ui->user, StringView(c.labelCancel), 0.0f, 0.0f)) {
                    c.releaseArmed = false;
                    c.releaseChosenGuids.clear();
                    c.releaseChosenNames.clear();
                    c.releaseChosenNamesText.clear();
                }
            }
        }
    }

    // The filter of the list: the tier, and the name.
    {
        int filter = c.releaseTierFilter;
        // The search is a buffer of its own, and it ends with a zero, for
        // the window must not make a string of it every frame.
        const std::string_view search(c.releaseSearch);
        bool changed = false;
        if (ui->button_selected) {
            // The buttons of the filter, one for the whole list and one for
            // every tier of it.  Every one of them says how many there are.
            // The words come from the picture, for the window must not make
            // a word of its own every frame.
            const auto press = [&](const std::string& label, int wanted, int value) {
                if (ui->same_line) ui->same_line(ui->user, 0.0f, 6.0f);
                if (ui->button_selected(ui->user, StringView(label), 0.0f, 0.0f, wanted, 1)) {
                    filter = value;
                    changed = true;
                }
            };
            if (ui->button_selected(ui->user, StringView(view->filterLabels[0]), 0.0f, 0.0f, filter < 0, 1)) {
                filter = -1;
                changed = true;
            }
            press(view->filterLabels[1], filter == 0, 0);
            press(view->filterLabels[2], filter == 1, 1);
            press(view->filterLabels[3], filter == 2, 2);
            press(view->filterLabels[4], filter == 3, 3);
        }
        // The button that chooses every pet of the list that is shown, and
        // the one that takes the choice away again.
        //
        // The all-tiers view offers only safe pets for bulk selection. Other
        // tiers require an explicit filter or individual choices.
        if (ui->button) {
            std::size_t offered = 0;
            std::size_t picked = 0;
            for (const auto index : c.releaseVisible) {
                const auto& row = view->rows[index];
                if (row.hardProtected || (c.releaseTierFilter < 0 && row.tier != 3)) continue;
                ++offered;
                if (c.releaseChosen.count(row.guid) != 0) ++picked;
            }
            const auto every = offered != 0 && picked == offered;
            // The word of the button is made once and is kept, for the making
            // of a word is an allocation and the window must not allocate.
            if (c.selectAllCount != offered || c.selectAllEvery != every) {
                c.selectAllCount = offered;
                c.selectAllEvery = every;
                const auto count = std::to_string(offered);
                const std::array<std::string_view, 1> countView{count};
                c.selectAllLabel = every
                    ? c.text.Format("release.clear_all", "Clear the choice ({0})", countView)
                    : c.releaseTierFilter < 0
                        ? c.text.Format("release.select_safe", "Choose safe pets ({0})", countView)
                        : c.text.Format("release.select_all", "Choose every one ({0})", countView);
            }
            const auto& label = c.selectAllLabel;
            if (offered != 0) {
                if (ui->same_line) ui->same_line(ui->user, 0.0f, 6.0f);
                if (ui->button(ui->user, StringView(label), 0.0f, 0.0f)) {
                    for (const auto index : c.releaseVisible) {
                        const auto& row = view->rows[index];
                        if (every) {
                            c.releaseChosen.erase(row.guid);
                            continue;
                        }
                        // The button chooses every pet that may be given
                        // away.  A pet of the hard tier is not one of them.
                        if (row.hardProtected || (c.releaseTierFilter < 0 && row.tier != 3)) continue;
                        c.releaseChosen.insert(row.guid);
                    }
                    // The choice is not the one that was armed, for it is a
                    // different one now.
                    c.releaseArmed = false;
                }
            }
        }
        if (ui->input_text) {
            char buffer[64]{};
            std::memcpy(buffer, c.releaseSearch, sizeof(buffer));
            if (ui->input_text(ui->user, StringView(c.labelSearch),
                    buffer, sizeof(buffer), 0)) {
                std::memcpy(c.releaseSearch, buffer, sizeof(buffer));
                changed = true;
            }
        }
        if (changed) {
            c.releaseTierFilter = filter;
            c.releaseVisibleDirty = true;
            // The list is another one, and so is the choice that was armed.
            c.releaseArmed = false;
            findVisible();
        }
    }

    // The list of the pets.
    if (c.releaseVisible.empty()) return;

    // The list is in a child of its own, for it is long and it must be able
    // to be read without moving the rest of the window.  The height is a
    // number of its own, for a child that fills the rest of a window that is
    // already full is a child of nothing.
    const auto child = ui->begin_child && ui->end_child;
    if (child) ui->begin_child(ui->user, StringView("kibo-release-list"), 0.0f, 240.0f, 0);
    if (ui->begin_table && ui->table_next_row && ui->table_next_column && ui->end_table) {
        if (ui->begin_table(ui->user, StringView("kibo-release-grid"), 4,
                CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            for (const auto index : c.releaseVisible) {
                const auto& row = view->rows[index];
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                auto picked = c.releaseChosen.count(row.guid) != 0 ? 1 : 0;
                // The name of the box is the identity of the pet, for the
                // window must not make a name of its own every frame.  The
                // name is made in the picture of the warehouse.
                if (ui->checkbox(ui->user, StringView(row.checkName), &picked)) {
                    if (picked) c.releaseChosen.insert(row.guid);
                    else c.releaseChosen.erase(row.guid);
                    // The choice is not the one that was armed, for it is a
                    // different one now.  The second press must give away
                    // what the player sees and not what the player saw
                    // before.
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

// The native export keeps the existing JSON format and Worker write queue.
CabbirdStatusV1 ExportStep(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        c.lastAttempt = GetTickCount64();
        NativeRuntime runtime(*api, &c.runtimeMetadata);
        inventory::Data data(runtime);
        c.report.stage = "exporting";
        c.report.step = c.step == 0 ? "goods" : "pets";
        if (c.step == 0) {
            const auto document = inventory::Inventory(runtime, data).dump(2) + "\n";
            c.report.uid = FieldOf(document, "player_uid");
            c.report.goods = FieldOf(document, "item_count");
            if (document == c.lastGoods) c.step = 1;
            else if (WriteExport(c, c.report.uid, "inventory.json", document)) c.step = 5;
            else throw std::runtime_error("Inventory export could not be queued");
            return Success();
        }
        if (c.step == 1) { c.exportData.Begin(runtime, data); c.step = 2; return Success(); }
        if (c.step == 2) {
            if (c.exportData.Batch(runtime, data)) c.step = 3;
            return Success();
        }
        const auto document = c.exportData.Finish(runtime, data).dump(2) + "\n";
        c.exportData.Clear();
        c.report.uid = FieldOf(document, "player_uid");
        c.report.pets = FieldOf(document, "total_pets");
        c.report.species = FieldOf(document, "unique_species");
        if (document == c.lastPets) { c.report.stage = "done"; c.report.error.clear(); c.step = 4; }
        else if (WriteExport(c, c.report.uid, "pets.json", document)) c.step = 5;
        else throw std::runtime_error("Pet export could not be queued");
    } catch (const std::exception& e) {
        c.report.stage = "failed";
        c.report.error = c.text.Text("export.error.unexpected", "unexpected failure");
        c.step = 4; c.exportData.Clear();
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView(std::string("KiboRelease: native export failed: ") + e.what()));
    } catch (...) {
        c.report.stage = "failed";
        c.report.error = c.text.Text("export.error.unexpected", "unexpected failure");
        c.step = 4; c.exportData.Clear();
    }
    return Success();
}

CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        NativeRuntime runtime(*api, &c.runtimeMetadata);
        c.nativeRelease.Reset(runtime);
        c.exportData.Clear(); c.scanData.Clear(); c.scanActive = false;
        return Success();
    } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);
        return c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupRuntime, &c);
    } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
}

CabbirdStatusV1 Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Host(host).Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        c->il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V1_ID, 2).get();
        c->windows = Host(host).Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        c->state = Host(host).Query<CabbirdPluginStateServiceV1>(CABBIRD_PLUGIN_STATE_SERVICE_V1_ID).get();
        c->scheduler = Host(host).Query<CabbirdSchedulerServiceV1>(
            CABBIRD_SCHEDULER_SERVICE_V1_ID, CABBIRD_SCHEDULER_SERVICE_V1_VERSION).get();
        c->lifecycle = Host(host).Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->config ||
            !c->config->register_schema || !c->config->read || !c->config->write_atomic ||
            !c->scheduler || !c->scheduler->schedule || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup) {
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
                if (Succeeded(reading) && version == 1 && size <= bytes.size())
                    c->settings.from_json(std::string(reinterpret_cast<const char*>(bytes.data()), size));
                // The rules of the release assistant are a part of the
                // settings, and they are given back to the rules.
                if (!c->settings.release.empty())
                    c->releaseConfig.from_json(c->settings.release);
                // The window shows the rules and tells the game domain what
                // the player left, so it starts with the same ones.
                c->releaseRules = c->releaseConfig;
            }
        }
        // The values that the window shows are the ones that were left.
        c->uiAutoRefresh = c->settings.autoRefresh;
        c->uiRefreshSeconds = c->settings.refreshSeconds;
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
                    const std::string detail = "KiboRelease: the files are written into " + text;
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
        const auto title = c.text.Text("window.title", "Kibo Release");
        spec.title = StringView(title);
        spec.initial_width = 520;
        spec.initial_height = 460;
        spec.minimum_width = 280;
        spec.minimum_height = 160;
        spec.default_open = 0;
        // The words of the window that do not change are made here, for the
        // making of a word is an allocation and the window must not
        // allocate.
        c.labelScanPets = c.text.Text("action.scan_pets", "Read the pets of the warehouse");
        c.labelExport = c.text.Text("action.export", "Export the data");
        c.labelSearch = c.text.Text("release.search", "Search the name");
        c.labelCancel = c.text.Text("action.release_cancel", "Take it back");
        c.labelWarning = c.text.Text("release.warning",
            "Releasing a pet cannot be undone, please be careful");
        c.labelAutoRefresh = c.text.Text("settings.auto_refresh",
            "Write the data down again and again");
        c.labelRefreshSeconds = c.text.Text("settings.refresh_seconds",
            "Seconds between two exports");
        c.labelMinGrade = c.text.Text("release.min_grade", "The grade that is kept");
        c.labelLaborTop = c.text.Text("release.labor_top",
            "The best of the warehouse that are kept for their work");
        c.labelTalentTop = c.text.Text("release.talent_top",
            "The best of the warehouse that are kept for their talent");
        c.labelMountSpeed = c.text.Text("release.mount_speed",
            "The smallest speed of a mount that is kept");
        c.labelProtectStarters = c.text.Text("release.protect_starters",
            "Keep the first pets of the game and their lines");
        c.labelKeepOne = c.text.Text("release.keep_one", "Keep one pet of every species");
        c.labelKeepFastest = c.text.Text("release.keep_fastest",
            "Keep the fastest mount of every species");
        c.labelProtectSsDim = c.text.Text("release.protect_ss_dim",
            "Keep the pets that have a skill of SS or SSS");
        c.labelProtectDoubleS = c.text.Text("release.protect_double_s",
            "Keep the pets that have two skills of S or better");
        c.labelProtectMatchedTalent = c.text.Text("release.protect_matched_talent",
            "Keep the pets that have a talent of the third level that fits their work");
        // The game domain is told what the window wants, for the window is
        // another thread and it cannot touch the things of the game.
        PublishAsk(c);
        // The picture of the warehouse is published at once, for the window
        // has to show the panel before the warehouse is read.
        PublishReleaseView(c);
        if (!c.cleanup.id) {
            const auto cleanup = c.lifecycle->register_stop_cleanup(c.lifecycle->user, Cleanup, &c, &c.cleanup);
            if (!Succeeded(cleanup)) return cleanup;
        }
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        c.running.store(true, std::memory_order_release);
        // The data is written down when the player asks for it, and not
        // when the plugin is loaded, for the game is not ready then and the
        // write would fail.
        return Success();
    } catch (...) {
        return {CABBIRD_STATUS_V1_FAILED, 0, {nullptr, 0}};
    }
}

CabbirdStatusV1 Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);
        // Exports are optional snapshots. Cancel an unfinished snapshot instead of
        // doing unbounded file I/O on Lifecycle after Worker callbacks drain.
        bool unfinished{};
        {
            std::scoped_lock lock(c.exportLock_);
            unfinished = c.exportActive_ && !c.exportActive_->completed;
            c.exportPending_.clear();
            c.exportActive_.reset();
        }
        if (unfinished && c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView("KiboRelease: unfinished export cancelled during stop"));
        // The state of the export and of the release is put back to the
        // beginning, for the plugin may be started again and the steps of
        // the export must not go on from where they were.
        c.step = 4;
        c.requested.store(false, std::memory_order_release);
        c.releaseStage = "idle";
        c.releaseStatus.clear();
        c.releasePending.clear();
        c.releaseDeadline = 0;
        c.releaseCheckAt = 0;
        c.releaseScanRetry = 0;
        c.releaseScanDeadline = 0;
        c.releaseScanRequested.store(false, std::memory_order_release);
        c.releaseRequest.store(nullptr, std::memory_order_release);
        c.releaseOwner = 0;
        c.exportData.Clear(); c.scanData.Clear(); c.scanActive = false;
        c.runtimeMetadata = {};
        if (const auto ask = c.windowAsk.load(std::memory_order_acquire)) {
            c.settings.autoRefresh = ask->autoRefresh;
            c.settings.refreshSeconds = ask->refreshSeconds;
            c.settings.release = ask->rules.to_json();
            c.saves.Queue(c.settings.to_json());
        }
        if (!c.saves.Flush() && c.core && c.core->log) {
            const std::string detail = "KiboRelease: the settings could not be saved";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        if (c.window.id) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
        }
        return c.nativeRelease.ReleaseHandles(c.il2cpp) ? Success()
            : CabbirdStatusV1{CABBIRD_STATUS_V1_FAILED, 0, {}};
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
        CollectExportResult(c);
        // What the export has to say is published for the window, for the
        // window is a thread of its own.  It is published when it changes
        // and not on every frame, for the window reads it and the making of
        // a report every frame is an allocation for nothing.
        if (!(c.report == c.publishedReport)) {
            c.publishedReport = c.report;
            c.exportReport.store(std::make_shared<const Report>(c.report));
        }
        if (!c.running.load(std::memory_order_acquire)) return;
        if (!c.il2cpp || !c.il2cpp->with_runtime_v2 || c.step == 5) return;
        // The export runs one step per frame, for the pets are read in
        // batches and the game must not be held still while they are read.
        if (c.step == 4) {
            // The export is done.  It starts again when it is asked for, or
            // when the refresh is on and its time has come.
            const auto ask = c.windowAsk.load(std::memory_order_acquire);
            const auto autoRefresh = ask != nullptr && ask->autoRefresh;
            const auto refreshSeconds = ask != nullptr ? ask->refreshSeconds : 0u;
            if (c.requested.exchange(false)) {
                c.step = 0;
            } else if (autoRefresh && refreshSeconds != 0 &&
                       GetTickCount64() - c.lastAttempt >= refreshSeconds * 1000) {
                c.step = 0;
                c.lastGoods.clear();
                c.lastPets.clear();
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
        // The settings the player left are made into a document here and are
        // written down here, for the window must not make a document and
        // must not take the lock of the queue.
        //
        // The rules the player left are worked out with the pets of the
        // warehouse again, and the picture of the warehouse is published
        // anew.
        if (const auto ask = c.windowAsk.load(std::memory_order_acquire)) {
            bool changed = false;
            if (ask->autoRefresh != c.settings.autoRefresh) {
                c.settings.autoRefresh = ask->autoRefresh;
                changed = true;
            }
            if (ask->refreshSeconds != c.settings.refreshSeconds) {
                c.settings.refreshSeconds = ask->refreshSeconds;
                changed = true;
            }
            if (ask->rulesVersion != c.releaseRulesVersion) {
                c.releaseRulesVersion = ask->rulesVersion;
                c.releaseConfig = ask->rules;
                c.settings.release = c.releaseConfig.to_json();
                changed = true;
                c.releaseVerdicts = ::cabbird::plugins::kibo_release::JudgeAll(
                    c.releaseConfig, c.releaseTables, c.releasePets);
                BuildReleaseRows(c);
                PublishReleaseView(c);
            }
            if (changed && !c.saves.Queue(c.settings.to_json()) && c.core && c.core->log) {
                const std::string detail = "KiboRelease: the settings could not be saved";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        if (!c.il2cpp || !c.il2cpp->with_runtime_v2) return;
        // The scan waits for the metadata of the game when the game is
        // still loading, and it gives up when the game has not come in
        // half a minute.
        if (c.releaseScanRetry != 0 && GetTickCount64() >= c.releaseScanRetry) {
            c.releaseScanRetry = 0;
            if (GetTickCount64() < c.releaseScanDeadline) {
                c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseScanStep, &c);
                return;
            } else {
                SayRelease(c, "failed", c.text.Text("release.status.scan_failed", "the warehouse could not be read"));
            }
        }
        if (c.scanActive) {
            c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseScanStep, &c);
            return;
        }
        if (c.releaseScanRequested.exchange(false)) {
            if (c.releaseStage == "sending") return;
            c.releaseScanRetry = 0;
            c.releaseScanDeadline = 0;
            SayRelease(c, "scanning", c.text.Text("release.status.scanning",
                "the warehouse is being read"));
            c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseScanStep, &c);
            return;
        }
        // The player asked for the pets to be given away.
        if (auto request = c.releaseRequest.exchange(nullptr)) {
            if (c.releaseStage == "sending") return;
            const auto ask = c.windowAsk.load(std::memory_order_acquire);
            if (c.releaseStage != "ready" || request->viewGeneration != c.releaseGeneration ||
                request->rulesVersion != c.releaseRulesVersion || !ask ||
                request->rulesVersion != ask->rulesVersion) {
                SayRelease(c, c.releaseStage.c_str(), c.text.Text("release.status.selection_changed",
                    "The warehouse or rules changed; select and confirm again"));
                return;
            }
            std::vector<std::uint64_t> eligible;
            for (const auto guid : request->guids) {
                for (std::size_t i = 0; i < c.releasePets.size(); ++i) {
                    if (c.releasePets[i].guid == guid &&
                        c.releaseVerdicts[i].tier != ::cabbird::plugins::kibo_release::Tier::HardProtect) {
                        eligible.push_back(guid);
                        break;
                    }
                }
            }
            if (eligible.empty()) return;
            // The log is written here and not in the window, for the log of
            // the host takes a lock and the window must not take one.
            if (c.core && c.core->log) {
                std::string detail = "KiboRelease: the pets that are to be given away: ";
                for (const auto& name : request->names) {
                    detail += name;
                    detail += ", ";
                }
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                const std::string count = "KiboRelease: " +
                    std::to_string(request->guids.size()) +
                    " pets are asked to be given away";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(count));
            }
            c.releasePending = std::move(eligible);
            c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseDoStep, &c);
            return;
        }
        // Poll the managed reply inbox without retaining a borrowed runtime.
        if (c.releaseStage == "sending") {
            const auto now = GetTickCount64();
            if (now >= c.releaseDeadline) {
                SayRelease(c, "failed", c.text.Text("release.status.no_answer", "the server did not answer"));
                return;
            }
            if (now >= c.releaseCheckAt) {
                c.releaseCheckAt = now + 200;
                c.il2cpp->with_runtime_v2(c.il2cpp->user, ReleaseCheckStep, &c);
            }
        }
    } catch (...) {}
}

void Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load(std::memory_order_acquire) || !ui || ui->struct_size < sizeof(*ui) ||
            !ui->button || !ui->text || !c.window.id) return;
        const WindowFrame window(c.windows, c.window);
        if (!window) return;
        // The word of the export is made when the report changes, for the
        // making of a word is an allocation and the window must not
        // allocate.  The report it was made from is kept, for a report that
        // is let go may be made again at the same place.
        const auto report = c.exportReport.load(std::memory_order_acquire);
        if (report) {
            if (c.summaryReport.get() != report.get()) {
                c.summaryReport = report;
                c.summaryText = report->summary(c.text);
            }
            if (!c.summaryText.empty()) ui->text(ui->user, StringView(c.summaryText));
        }
        if (ui->button(ui->user, StringView(c.labelExport), 0.0f, 0.0f)) {
            c.requested.store(true, std::memory_order_release);
        }
        if (ui->checkbox) {
            auto autoRefresh = c.uiAutoRefresh ? 1 : 0;
            if (ui->checkbox(ui->user, StringView(c.labelAutoRefresh), &autoRefresh)) {
                c.uiAutoRefresh = autoRefresh != 0;
                PublishAsk(c);
            }
        }
        if (ui->input_uint32) {
            auto seconds = c.uiRefreshSeconds;
            if (ui->input_uint32(ui->user, StringView(c.labelRefreshSeconds), &seconds, 1, 5)) {
                if (seconds >= 5 && seconds <= 300) {
                    c.uiRefreshSeconds = seconds;
                    PublishAsk(c);
                }
            }
        }
        DrawRelease(c, ui);
        // The settings are written down by the game domain, for the window
        // must not make a document and must not take the lock of the queue.
    } catch (...) {}
}

}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {nullptr, 0}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
                   StringView(kId), StringView(kName), StringView("Cabbird"), StringView("1.0.0"),
                   Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
