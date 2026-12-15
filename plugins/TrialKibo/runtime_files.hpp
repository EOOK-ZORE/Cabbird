#pragma once

#include "cabbird/sdk/cpp.hpp"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <streambuf>
#include <string_view>
#include <utility>

namespace trial_kibo {

// Game and Render use memory snapshots. Only Load, Worker and Stop touch disk.
class RuntimeFiles {
public:
    void Bind(const CabbirdHostApiV1* host) {
        const cabbird::sdk::Host services(host);
        scheduler_ = services.Query<CabbirdSchedulerServiceV1>(CABBIRD_SCHEDULER_SERVICE_V1_ID).get();
        core_ = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
    }

    void LogWarning(std::string_view message) const noexcept {
        try {
            if (core_ && core_->log) core_->log(core_->user,
                CABBIRD_CORE_LOG_LEVEL_V1_WARNING, cabbird::sdk::StringView(message));
        } catch (...) {}
    }

    void LogDiagnostic(std::string_view channel, std::string_view message) const noexcept {
        try {
            if (core_ && core_->log) {
                const auto text = "[" + std::string(channel) + "] " + std::string(message);
                core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, cabbird::sdk::StringView(text));
            }
        } catch (...) {}
    }

    void Load(const std::string& output_directory, const std::string& asset_directory) {
        directory_ = output_directory;
        for (const auto& entry : std::filesystem::directory_iterator(asset_directory)) {
            if (!entry.is_regular_file()) continue;
            if (auto text = ReadDisk(entry.path()))
                assets_.emplace(output_directory + "\\" + entry.path().filename().string(), std::move(*text));
        }
        if (std::filesystem::is_directory(output_directory)) {
            for (const auto& entry : std::filesystem::directory_iterator(output_directory)) {
                if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
                if (auto text = ReadDisk(entry.path())) files_[entry.path().string()].text = std::move(*text);
            }
        }
    }

    using TableOverrides = std::map<std::string, std::optional<std::string>>;

    TableOverrides ReadTableOverrides() const {
        TableOverrides overrides;
        for (const char* name : {"pet_names.json", "pet.json", "pet_dna.json", "pet_feature.json", "pet_meta.json",
                                 "mount_list.json", "pet_skins.json", "home_talents.json"}) {
            const auto path = directory_ + "\\" + name;
            overrides.emplace(path, ReadDisk(path));
        }
        return overrides;
    }

    void PublishTableOverrides(TableOverrides overrides) {
        std::scoped_lock lock(gate_);
        for (auto& [path, text] : overrides) {
            const auto file = files_.find(path);
            if (file != files_.end() && file->second.dirty) continue;
            if (text) files_[path].text = std::move(*text);
            else files_.erase(path);
        }
    }

    std::pair<bool, std::string> Read(const std::string& path) {
        std::scoped_lock lock(gate_);
        if (const auto file = files_.find(path); file != files_.end()) return {true, file->second.text};
        if (const auto asset = assets_.find(path); asset != assets_.end()) return {true, asset->second};
        return {false, {}};
    }

    nlohmann::json ReadTable(const std::string& path,
        std::initializer_list<const char*> integers, std::initializer_list<const char*> strings = {}) {
        const auto [found, text] = Read(path);
        if (!found) return nlohmann::json::array();
        auto rows = nlohmann::json::parse(text, nullptr, false);
        bool valid = rows.is_array();
        if (valid) for (const auto& row : rows) {
            if (!row.is_object()) { valid = false; break; }
            for (const auto* key : integers) {
                const auto value = row.find(key);
                if (value == row.end() || !value->is_number_integer() ||
                    *value < (std::numeric_limits<std::int32_t>::min)() ||
                    *value > (std::numeric_limits<std::int32_t>::max)()) { valid = false; break; }
            }
            for (const auto* key : strings) {
                const auto value = row.find(key);
                if (value == row.end() || !value->is_string()) { valid = false; break; }
            }
            if (!valid) break;
        }
        if (valid) return rows;
        LogWarning("TrialKibo invalid JSON table: " + path);
        return nlohmann::json::array();
    }

    void WriteTable(const std::string& path, const nlohmann::json& rows) {
        Replace(path, rows.dump(2) + "\n");
    }

    void Replace(const std::string& path, std::string text) {
        std::scoped_lock lock(gate_);
        files_[path] = {std::move(text), true};
    }

    bool Schedule(CabbirdTaskCallbackV1 callback, void* user, CabbirdGenerationHandleV1& task) const {
        return scheduler_ && cabbird::sdk::Succeeded(scheduler_->schedule(
            scheduler_->user, 0, callback, user, &task)) && task.id != 0;
    }

    void ScheduleFlush() noexcept {
        try {
            std::scoped_lock lock(gate_);
            if (scheduled_) return;
            bool dirty = false;
            for (const auto& [path, file] : files_) dirty |= file.dirty;
            if (!dirty) return;
            CabbirdGenerationHandleV1 task{};
            scheduled_ = Schedule(SaveTask, this, task);
        } catch (...) {}
    }

    bool Flush() noexcept {
        try {
            std::scoped_lock io_lock(io_gate_);
            std::map<std::string, std::string> pending;
            {
                std::scoped_lock lock(gate_);
                for (auto& [path, file] : files_) {
                    if (file.dirty) {
                        pending.emplace(path, file.text);
                        file.dirty = false;
                    }
                }
            }
            if (pending.empty()) return true;
            std::error_code error;
            std::filesystem::create_directories(directory_, error);
            bool saved = true;
            for (const auto& [path, text] : pending) {
                std::ofstream output(path, std::ios::binary | std::ios::trunc);
                output.write(text.data(), static_cast<std::streamsize>(text.size()));
                output.close();
                if (!output) {
                    std::scoped_lock lock(gate_);
                    files_[path].dirty = true;
                    saved = false;
                }
            }
            if (!saved && core_ && core_->log) core_->log(core_->user,
                CABBIRD_CORE_LOG_LEVEL_V1_WARNING, cabbird::sdk::StringView("TrialKibo diagnostic export failed"));
            return saved;
        } catch (...) { return false; }
    }

private:
    static std::optional<std::string> ReadDisk(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) return std::nullopt;
        return std::string(std::istreambuf_iterator<char>(input), {});
    }

    struct File { std::string text; bool dirty{}; };
    static void CABBIRD_CALL SaveTask(void* raw, CabbirdGenerationHandleV1) noexcept {
        auto& files = *static_cast<RuntimeFiles*>(raw);
        {
            std::scoped_lock lock(files.gate_);
            files.scheduled_ = false;
        }
        files.Flush();
    }
    std::mutex gate_, io_gate_;
    std::map<std::string, File> files_;
    std::map<std::string, std::string> assets_;
    std::string directory_;
    const CabbirdSchedulerServiceV1* scheduler_{};
    const CabbirdCoreServiceV1* core_{};
    bool scheduled_{};
};

class DiagnosticLogBuffer : public std::streambuf {
public:
    DiagnosticLogBuffer(RuntimeFiles& files, std::string_view channel)
        : files_(files), channel_(channel) {}
    ~DiagnosticLogBuffer() override { sync(); }
private:
    std::streamsize xsputn(const char* data, std::streamsize count) override {
        pending_.append(data, static_cast<std::size_t>(count));
        std::size_t begin{};
        for (auto end = pending_.find('\n'); end != std::string::npos; end = pending_.find('\n', begin)) {
            if (end != begin) files_.LogDiagnostic(channel_, std::string_view(pending_).substr(begin, end - begin));
            begin = end + 1;
        }
        pending_.erase(0, begin);
        return count;
    }
    int_type overflow(int_type c) override {
        if (!traits_type::eq_int_type(c, traits_type::eof())) {
            const char byte = traits_type::to_char_type(c);
            xsputn(&byte, 1);
        }
        return traits_type::not_eof(c);
    }
    int sync() override {
        if (!pending_.empty()) {
            files_.LogDiagnostic(channel_, pending_);
            pending_.clear();
        }
        return 0;
    }
    RuntimeFiles& files_;
    std::string channel_;
    std::string pending_;
};

class DiagnosticLog : public std::ostream {
public:
    DiagnosticLog(RuntimeFiles& files, std::string_view channel)
        : std::ostream(nullptr), buffer_(files, channel) { rdbuf(&buffer_); }
    void close() { flush(); }
private:
    DiagnosticLogBuffer buffer_;
};

} // namespace trial_kibo
