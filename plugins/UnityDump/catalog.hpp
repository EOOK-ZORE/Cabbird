#pragma once
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace unity_dump {
using namespace cabbird::sdk;
class Catalog {
    enum class Phase { Idle, Requested, Capture, Write, Complete, Failed };
    const CabbirdIl2CppServiceV2* runtime_{};
    const CabbirdSchedulerServiceV1* scheduler_{};
    const CabbirdCoreServiceV1* core_{};
    const Localizer* text_{};
    std::atomic<Phase> phase_{Phase::Idle};
    std::vector<nlohmann::json> chunks_; // Game owns until the Worker task is submitted
    struct Manifest { std::string name, version; CabbirdIl2CppGCHandleV1 assets{}; };
    std::vector<Manifest> manifests_; // Only GC handles survive a Game callback
    cabbird::plugins::native::Cache metadata_cache_;
    std::size_t package_index_{};
    std::uint32_t asset_index_{};
    bool captured_{};
    std::string directory_; // Request publishes the immutable path to Game/Worker
    mutable std::mutex result_mutex_;
    std::string result_; // Render reads a snapshot of the Worker result

    template<class T> static const T* Query(const Host& host, const char* id) {
        const auto service = host.Query<T>(id);
        return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
    }
    void Failure(std::string_view detail) {
        const auto line = text_->Format("log.catalog-failed", "Resource catalog export failed: {0}", std::array<std::string_view, 1>{detail});
        core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(line));
        { std::lock_guard lock(result_mutex_); result_ = line; }
        phase_.store(Phase::Failed);
    }
    void ReleaseSnapshots(const CabbirdIl2CppApiV1& api) noexcept {
        for (auto& manifest : manifests_) if (manifest.assets) {
            api.il2cpp_gchandle_free(manifest.assets);
            manifest.assets = nullptr;
        }
        manifests_.clear(); package_index_ = 0; asset_index_ = 0; captured_ = false;
    }
    static CabbirdStatusV1 CABBIRD_CALL Capture(void* user, const CabbirdIl2CppApiV2* api) noexcept {
        auto& c = *static_cast<Catalog*>(user);
        try {
            namespace n = cabbird::plugins::native;
            if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
                throw std::runtime_error("Catalog IL2CPP v2 API unavailable");
            n::Runtime rt(*api, &c.metadata_cache_);
            il2cpp::Context strings(api->v1);
            const auto text = [&](n::Object* value) {
                const auto result = strings.ReadString(value, 4 * 1024 * 1024);
                if (!result) throw std::runtime_error("Unreadable catalog string");
                return *result;
            };
            if (!c.captured_) {
                auto* packages = rt.Invoke(rt.Method("YooAsset.YooAssets", "GetAllPackages",
                    "System.Collections.Generic.List<YooAsset.ResourcePackage>", {}, true));
                for (auto* package : rt.Items(packages)) {
                    auto* impl = rt.Ref(package, "_playModeImpl", "YooAsset.IPlayMode");
                    if (!impl) continue;
                    auto* manifest = rt.Ref(impl, "_activeManifest", "YooAsset.PackageManifest");
                    if (!manifest) continue;
                    auto* assets = rt.Ref(manifest, "AssetCompactArray", "YooAsset.PackageAssetCompact[]");
                    if (!assets) throw std::runtime_error("Active resource catalog has no asset array");
                    const auto name = text(rt.Ref(manifest, "PackageName", "System.String"));
                    const auto version = text(rt.Ref(manifest, "PackageVersion", "System.String"));
                    c.manifests_.push_back({name, version, nullptr});
                    c.manifests_.back().assets = api->v1.il2cpp_gchandle_new(assets, false);
                    if (!c.manifests_.back().assets) throw std::runtime_error("Cannot retain active catalog assets");
                }
                if (c.manifests_.empty()) throw std::runtime_error("No initialized resource package catalog");
                c.captured_ = true;
            }
            auto rows = nlohmann::json::array();
            while (c.package_index_ < c.manifests_.size() && rows.size() < 512) {
                const auto& manifest = c.manifests_[c.package_index_];
                auto* assets = api->v1.il2cpp_gchandle_get_target(manifest.assets);
                if (!assets) throw std::runtime_error("Resource catalog asset array was revoked");
                const auto count = api->v1.il2cpp_array_length(assets);
                if (c.asset_index_ >= count) { ++c.package_index_; c.asset_index_ = 0; continue; }
                auto* asset = rt.ArrayGet(assets, c.asset_index_);
                auto* pathValue = rt.FieldBox(asset, rt.Field("YooAsset.PackageAssetCompact",
                    "AssetPath", "Azur.Core.MMap.VString"));
                auto* pathString = rt.Invoke(rt.Method("Azur.Core.MMap.VString", "get_value", "System.String"), pathValue);
                auto path = text(pathString);
                if (path.empty()) throw std::runtime_error("Resource catalog has an empty asset path");
                rows.push_back({{"package", manifest.name}, {"version", manifest.version}, {"path", std::move(path)}});
                ++c.asset_index_;
            }
            c.chunks_.push_back(std::move(rows));
            if (c.package_index_ == c.manifests_.size()) {
                c.ReleaseSnapshots(api->v1);
                c.phase_.store(Phase::Write);
                CabbirdGenerationHandleV1 task{};
                if (!Succeeded(c.scheduler_->schedule(c.scheduler_->user, 0, Write, &c, &task)))
                    throw std::runtime_error("Cannot schedule catalog file output");
            }
            return Ok();
        } catch (const std::exception& e) {
            if (api && api->struct_size >= sizeof(*api)) c.ReleaseSnapshots(api->v1);
            try { c.Failure(e.what()); } catch (...) {}
        } catch (...) {
            if (api && api->struct_size >= sizeof(*api)) c.ReleaseSnapshots(api->v1);
            try { c.Failure("Unexpected native catalog exception"); } catch (...) {}
        }
        return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};
    }
    static void CABBIRD_CALL Write(void* user, CabbirdGenerationHandleV1) noexcept {
        auto& c = *static_cast<Catalog*>(user);
        try {
            FILETIME stamp{}; GetSystemTimeAsFileTime(&stamp);
            const auto root = std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(c.directory_.data()), c.directory_.size())).lexically_normal();
            if (!root.is_absolute()) throw std::runtime_error("Catalog directory must be an absolute path");
            const auto run = std::to_string((static_cast<std::uint64_t>(stamp.dwHighDateTime) << 32) | stamp.dwLowDateTime) + "/";
            std::filesystem::create_directories(root / run);
            auto index = nlohmann::json{{"schemaVersion", 1}, {"source", "active-package-manifests"}, {"resources", nlohmann::json::array()}, {"luaModules", nlohmann::json::array()}};
            std::size_t resourceCount{}, moduleCount{}, part{};
            const auto save = [&](const std::string& name, const nlohmann::json& document) {
                const auto bytes = document.dump(2);
                const auto destination = root / std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(name.data()), name.size()));
                auto temporary = destination; temporary += L".tmp";
                try {
                    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
                    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    file.close();
                    if (!file || !MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                        throw std::runtime_error("Cannot write " + c.directory_ + "/" + name);
                } catch (...) { std::error_code ignored; std::filesystem::remove(temporary, ignored); throw; }
            };
            for (const auto& chunk : c.chunks_) {
                const auto& resources = chunk;
                auto modules = nlohmann::json::array();
                for (const auto& row : resources) {
                    const auto path = row.at("path").get<std::string>();
                    const auto lua = path.find("/Lua/");
                    if (lua != std::string::npos && path.ends_with(".lua.bytes")) {
                        const auto src = path.find("/src/", lua);
                        if (src != std::string::npos) {
                            auto module = row; module["module"] = path.substr(src + 5, path.size() - src - 5 - 10);
                            modules.push_back(std::move(module));
                        }
                    }
                }
                // Keep Game batch boundaries instead of building one huge file.
                const auto resourceFile = run + "resources-" + std::to_string(part) + ".json";
                save(resourceFile, {{"schemaVersion", 1}, {"entries", resources}});
                index["resources"].push_back({{"file", resourceFile}, {"count", resources.size()}});
                resourceCount += resources.size();
                if (!modules.empty()) {
                    const auto moduleFile = run + "lua-modules-" + std::to_string(part) + ".json";
                    save(moduleFile, {{"schemaVersion", 1}, {"entries", modules}});
                    index["luaModules"].push_back({{"file", moduleFile}, {"count", modules.size()}});
                    moduleCount += modules.size();
                }
                ++part;
            }
            index["resourceCount"] = resourceCount; index["luaModuleCount"] = moduleCount;
            save("index.json", index); // Publish only complete inventories.
            const auto count = std::to_string(resourceCount), luaCount = std::to_string(moduleCount);
            const auto encoded = (root / L"index.json").u8string();
            const std::string path(reinterpret_cast<const char*>(encoded.data()), encoded.size());
            const auto line = c.text_->Format("log.catalog-written", "Wrote {0} resources and {1} Lua modules to {2}", std::array<std::string_view, 3>{count, luaCount, path});
            c.core_->log(c.core_->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(line));
            { std::lock_guard lock(c.result_mutex_); c.result_ = line; }
            c.chunks_.clear(); c.phase_.store(Phase::Complete);
        } catch (const std::exception& e) { try { c.Failure(e.what()); } catch (...) {} }
        catch (...) { try { c.Failure("Unexpected catalog writer exception"); } catch (...) {} }
    }
    static CabbirdStatusV1 CABBIRD_CALL ClearRuntime(void* user, const CabbirdIl2CppApiV2* api) noexcept {
        auto& c = *static_cast<Catalog*>(user);
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return {CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};
        c.ReleaseSnapshots(api->v1);
        return Ok();
    }
    static CabbirdStatusV1 CABBIRD_CALL Cleanup(void* user) noexcept {
        auto& c = *static_cast<Catalog*>(user);
        try {
            return c.manifests_.empty() ? Ok() : c.runtime_->with_runtime_v2(c.runtime_->user, ClearRuntime, &c);
        } catch (...) { return {CABBIRD_STATUS_V1_FAILED, 0, {}}; }
    }
public:
    bool Bind(const CabbirdHostApiV1* api, const Localizer* text) {
        const Host host(api); text_ = text;
        const auto runtime = host.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        runtime_ = runtime && runtime->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? runtime.get() : nullptr;
        scheduler_ = Query<CabbirdSchedulerServiceV1>(host, CABBIRD_SCHEDULER_SERVICE_V1_ID);
        core_ = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto* lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        CabbirdGenerationHandleV1 cleanup{};
        return runtime_ && runtime_->with_runtime_v2 && scheduler_ && core_ && lifecycle &&
            Succeeded(lifecycle->register_stop_cleanup(lifecycle->user, Cleanup, this, &cleanup));
    }
    void Request(std::string directory) {
        if (Busy()) return;
        directory_ = std::move(directory);
        { std::lock_guard lock(result_mutex_); result_.clear(); }
        phase_.store(Phase::Requested);
    }
    std::string Result() const { std::lock_guard lock(result_mutex_); return result_; }
    bool Busy() const { const auto phase = phase_.load(); return phase == Phase::Requested || phase == Phase::Capture || phase == Phase::Write; }
    bool Failed() const { return phase_.load() == Phase::Failed; }
    void Update() noexcept {
        const auto phase = phase_.load();
        if (phase != Phase::Requested && phase != Phase::Capture) return;
        try {
            if (phase == Phase::Requested) {
                if (!manifests_.empty() && !Succeeded(runtime_->with_runtime_v2(runtime_->user, ClearRuntime, this))) {
                    Failure("Cannot clear the previous catalog capture"); return;
                }
                chunks_.clear(); phase_.store(Phase::Capture);
            }
            const auto status = runtime_->with_runtime_v2(runtime_->user, Capture, this);
            if (!Succeeded(status) && phase_.load() != Phase::Failed) Failure("Game runtime is unavailable");
        } catch (...) { try { Failure("Unexpected Game callback exception"); } catch (...) {} }
    }
};
}
