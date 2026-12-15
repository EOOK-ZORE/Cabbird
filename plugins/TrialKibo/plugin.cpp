// Plugin origin: W//Z; fork integration by CarolBicsi.
// Source: https://github.com/CarolBcsi/Cabbird/tree/8664560
// Local trial kibo. Species, feature and genes come from the live process.
// Classes, fields and methods use runtime metadata; dictionary layouts use the package profile.
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_method_hook.h"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include <nlohmann/json.hpp>
#include <array>
#include <charconv>
#include "runtime_files.hpp"
#include "runtime_access.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "user32.lib")

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace {
using cabbird::sdk::Ok;
using cabbird::sdk::StringView;
using cabbird::sdk::Succeeded;

CabbirdStatusV1 Fail(uint32_t code) noexcept { return {code, 0, {nullptr, 0}}; }
using Context = trial_kibo::Runtime;
using cabbird::sdk::il2cpp::Il2CppClass;
using cabbird::sdk::il2cpp::Il2CppObject;
using cabbird::sdk::il2cpp::MethodInfo;
using Object = CabbirdIl2CppObjectV1;

bool RuntimeAvailable(const CabbirdIl2CppApiV2* api) {
    return api && api->struct_size >= sizeof(*api) && api->api_version == 2 &&
        api->v1.struct_size >= sizeof(api->v1) && api->v1.api_version == 1 &&
        api->il2cpp_object_new && api->il2cpp_field_set_value && api->il2cpp_class_is_valuetype &&
        api->il2cpp_class_is_enum && api->il2cpp_class_value_size && api->il2cpp_class_instance_size &&
        api->il2cpp_class_from_type && api->il2cpp_field_get_offset && api->il2cpp_type_is_byref &&
        api->il2cpp_class_get_element_class;
}

cabbird::sdk::Localizer g_text;
std::string Tr(const char* key, const char* fallback) { return g_text.Text(key, fallback); }
std::string LocalizedStatus(const char* key, const char* fallback, std::initializer_list<std::string_view> arguments) {
    return g_text.Format(key, fallback, {arguments.begin(), arguments.size()});
}

using DictionaryLayout = trial_kibo::DictionaryLayout;
DictionaryLayout g_layout;

bool LoadLayout(const cabbird::sdk::Host& services, std::string& error) {
    const auto profile = cabbird::sdk::LoadProfile(services, "compatibility.profile.json",
        {"ap", "GameAssembly.dll", "il2cpp", "trial-kibo-dictionaries-v1"});
    if (!profile) { error = profile.error(); return false; }
    try {
        const auto& p = profile.value();
        DictionaryLayout layout{p.Value("entryWideSize", 256, 8), p.Value("entryNarrowSize", 256, 4),
            p.Value("hash", 256, 4), p.Value("next", 256, 4), p.Value("key", 256, 8),
            p.Value("valueWide", 256, 8), p.Value("valueNarrow", 256, 4)};
        if (layout.hash + sizeof(int32_t) > layout.next || layout.next + sizeof(int32_t) > layout.key ||
            layout.key + sizeof(uint64_t) > layout.wide_value || layout.wide_value + sizeof(uint64_t) > layout.wide_size ||
            layout.key + sizeof(int32_t) > layout.narrow_value || layout.narrow_value + sizeof(int32_t) > layout.narrow_size)
            throw std::runtime_error("overlapping or undersized dictionary entry layout");
        g_layout = layout;
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}

constexpr uint32_t kFieldStatic = 0x0010;
std::string g_plugin_dir;
std::string g_out_dir;
std::string g_cfg_path;
trial_kibo::RuntimeFiles g_files;

std::string Utf8ToAcp(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) return utf8;
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), wide.data(), wlen);
    const int alen = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), wlen, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return utf8;
    std::string acp(static_cast<size_t>(alen), '\0');
    WideCharToMultiByte(CP_ACP, 0, wide.c_str(), wlen, acp.data(), alen, nullptr, nullptr);
    return acp;
}

std::string AcpToUtf8(const std::string& acp) {
    if (acp.empty()) return {};
    const int wlen = MultiByteToWideChar(CP_ACP, 0, acp.c_str(), static_cast<int>(acp.size()), nullptr, 0);
    if (wlen <= 0) return acp;
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_ACP, 0, acp.c_str(), static_cast<int>(acp.size()), wide.data(), wlen);
    const int ulen = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return acp;
    std::string utf8(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wlen, utf8.data(), ulen, nullptr, nullptr);
    return utf8;
}

void InitPluginPaths(const cabbird::sdk::Host& services) {
    std::string dir;
    if (const auto* core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        core != nullptr && core->plugin_directory != nullptr) {
        char buf[1024]{};
        size_t sz = sizeof(buf);
        if (Succeeded(core->plugin_directory(core->user, buf, &sz)) && buf[0] != '\0') {
            dir = Utf8ToAcp(std::string(buf));
        }
    }
    if (dir.empty()) {
        HMODULE hm = nullptr;
        char buf[MAX_PATH]{};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&InitPluginPaths), &hm) &&
            GetModuleFileNameA(hm, buf, MAX_PATH) > 0) {
            std::string s(buf);
            const auto slash = s.find_last_of("\\/");
            if (slash != std::string::npos) dir = s.substr(0, slash);
        }
    }
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.pop_back();
    if (dir.empty()) dir = ".";
    g_plugin_dir = dir;
    const auto state = services.Query<CabbirdPluginStateServiceV1>(CABBIRD_PLUGIN_STATE_SERVICE_V1_ID);
    if (!state || state->struct_size < sizeof(CabbirdPluginStateServiceV1) || !state->directory)
        throw std::runtime_error("TrialKibo plugin state directory service is unavailable");
    size_t size{};
    if (!Succeeded(state->directory(state->user, nullptr, &size)) || size == 0)
        throw std::runtime_error("TrialKibo plugin state directory is unavailable");
    std::vector<char> buffer(size);
    if (!Succeeded(state->directory(state->user, buffer.data(), &size)))
        throw std::runtime_error("TrialKibo plugin state directory could not be read");
    g_out_dir = Utf8ToAcp(std::string(buffer.data())) + "\\out";
    g_cfg_path = g_plugin_dir + "\\trial-kibo.cfg";
}

const std::string& PluginDir() {
    if (g_plugin_dir.empty()) {
        g_plugin_dir = ".";
        g_out_dir = ".\\out";
        g_cfg_path = ".\\trial-kibo.cfg";
    }
    return g_plugin_dir;
}
const std::string& OutDir() {
    (void)PluginDir();
    return g_out_dir;
}
const std::string& CfgPath() {
    (void)PluginDir();
    return g_cfg_path;
}
#define kOutDir (OutDir().c_str())
#define kCfg (CfgPath().c_str())
constexpr int kMaxPets = 2048;
constexpr int kMaxRows = 8000;

struct Gene {
    uint32_t id{};
    uint32_t level{0};
    uint32_t pos{1};
};

struct Owned {
    uint64_t guid{};
    int32_t config_id{};
    int32_t level{};
    uint32_t feature{};
    uint32_t rank{};
    uint32_t special{};
    std::string name;
    std::vector<Gene> genes;
};

struct Job {
    int kind{};
    uint32_t seed_index{};
    uint32_t level{10};
    uint32_t rank{1};
    uint32_t favor_lv{1};
    uint32_t star_soul_stage{1};
    uint32_t star_soul_node{1};
    uint32_t wear_skin_id{0};
    uint32_t talent_ids[3]{0, 0, 0};
    uint32_t attr_value{};
    uint32_t star_color_id{1001};
    uint32_t equip_slot{0};  // 0=active hero, 1..3=formation slot 1..3
    uint32_t target_box{0};  // 0=auto from last box, 1..20=preferred box
    uint32_t target_slot{0}; // 0=auto first free slot, 1..30=preferred slot
    // 6-dim comprehension levels: [0]=HP(5), [1]=ATK(1), [2]=DEF(3), [3]=BREAK(230), [4]=CRIT%(7), [5]=SPD(229)
    uint32_t dim_lv[6]{6, 6, 6, 6, 6, 6};
    uint32_t special{};
    int write_feature{};
    int write_genes{};
    int write_special{};
    int flash{};
    int color{};
    int colorful{};
    int auto_local_sp{1};
    int enable_hotkeys{1};
    char species[128]{};
    char feature[64]{};
    char genes[512]{};
    char custom_name[64]{};
};

struct SelectedGeneState {
    bool operator==(const SelectedGeneState&) const = default;
    int32_t id{};
    uint32_t level{0};
};

struct CatalogEntry {
    int32_t id{};
    std::string name;
    int32_t rarity{};
    int32_t mount_tag{};   // 0=none, 1=ride, 2=fly
    int32_t elem{};        // 1=火 2=风 3=地 4=木 5=冰 6=水 7=雷 8=光 9=暗
    int32_t battle_tag{};  // 2001=输出 2002=击破 2003=辅助 2004=恢复
};

struct SkinEntry {
    int32_t id{};
    int32_t kibo_id{};
    int32_t is_normal{};
    std::string name;
};

struct TalentEntry {
    int32_t id{};
    int32_t lv{};
    std::string name;
};

struct UiState {
    bool operator==(const UiState&) const = default;
    uint32_t seed_index{};
    uint32_t level{10};
    uint32_t rank{1};
    uint32_t favor_lv{1};
    uint32_t star_soul_stage{1};
    uint32_t star_soul_node{1};
    uint32_t wear_skin_id{0};
    uint32_t talent_ids[3]{0, 0, 0};
    uint32_t attr_value{};
    uint32_t star_color_id{1001};
    uint32_t target_box{0};
    uint32_t target_slot{0};
    uint32_t dim_lv[6]{6, 6, 6, 6, 6, 6};
    int write_feature{1};
    int write_genes{};
    int write_special{1};
    int flash{};
    int color{};
    int colorful{};
    int auto_local_sp{1};
    int enable_hotkeys{1};
    char species[128]{};
    char feature[64]{};
    char genes[512]{};
    char custom_name[64]{};
    char talent_filter[64]{};
    // Point-and-click picker state. IDs are authoritative; the text fields above
    // are rebuilt from these at Queue time so the spawn path stays unchanged.
    int32_t species_id{};
    int32_t feature_id{3};
    int32_t special_mode{0};          // PetSpecialType 0..5
    int32_t species_mount_filter{0};  // 0=all, 1=rideable, 2=flyable
    int32_t species_elem_filter{0};   // 0=all, 1..9=main element
    int32_t species_role_filter{0};   // 0=all, 2001..2004=battleTag
    int32_t dna_rarity_filter{0};     // 0=all, 6/5/4/3=exact rarity, -1=negative(1..2)
    char species_filter[64]{};
    char dna_filter[64]{};
    std::vector<SelectedGeneState> selected_genes;
    int picker_synced{};
};

struct NameTable {
    std::unordered_map<std::string, int32_t> by_name;
    std::unordered_map<int32_t, std::string> by_id;
};

struct Plugin {
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    CabbirdGenerationHandleV1 window{};
    std::recursive_mutex gate;
    UiState ui_state{};
    UiState saved_state{};
    std::array<nlohmann::json, 4> presets{};
    bool presets_dirty{};
    CabbirdGenerationHandleV1 preset_load{};
    size_t preset_load_slot{};
    const CabbirdConfigServiceV1* config{};
    cabbird::sdk::ConfigSaveQueue save;
    const CabbirdCoreServiceV1* core{};
    Job pending{};
    bool busy{};
    std::vector<std::string> lines;
    std::vector<CatalogEntry> pet_catalog;
    std::vector<CatalogEntry> dna_catalog;
    std::vector<CatalogEntry> feature_catalog;
    std::vector<SkinEntry> skin_catalog;
    std::vector<TalentEntry> talent_catalog;
    std::vector<uint64_t> spawned_guids;
    int catalog_loaded{};
    bool auto_mount_appearance{};
    bool game_state_touched{};
    bool local_mount_owned{};
    int auto_mount_retries{};
    double auto_mount_timer{};
    Job auto_mount_job{};
    // Deferred void rescue after RideLocalMount (entity create can be async).
    bool mount_void_rescue{};
    int mount_void_retries{};
    double mount_void_timer{};
    float mount_rescue_pos[3]{};
    float mount_rescue_rot[4]{0.f, 0.f, 0.f, 1.f};
    bool mount_rescue_valid{};
    double local_sp_timer{};
    cabbird::plugins::FeatureHotkeys hotkeys;
};

bool Has(const CabbirdUiServiceV1* ui, size_t offset, size_t width) {
    return ui != nullptr && ui->struct_size >= offset + width;
}

void SetLines(Plugin& plugin, std::vector<std::string> lines) {
    std::lock_guard<std::recursive_mutex> lock(plugin.gate);
    plugin.lines = std::move(lines);
}

std::string Trim(std::string text) {
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) text.pop_back();
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) ++start;
    return text.substr(start);
}

void CopyText(char* dest, size_t dest_size, const std::string& value) {
    if (dest == nullptr || dest_size == 0) return;
    std::snprintf(dest, dest_size, "%s", value.c_str());
}

uint32_t EncodeSpecial(int color, int flash, int colorful) {
    // PetSpecialType: 0普通 1异色 2闪光 3闪光异色 4星彩 5闪光星彩
    if (flash && colorful) return 5;
    if (colorful) return 4;
    if (flash && color) return 3;
    if (flash) return 2;
    if (color) return 1;
    return 0;
}

std::string SpecialName(uint32_t special) {
    switch (special) {
        case 1: return Tr("trial.text-001", "Alternate color");
        case 2: return Tr("trial.text-002", "Shiny");
        case 3: return Tr("trial.text-003", "Shiny alternate color");
        case 4: return Tr("trial.text-004", "Star color");
        case 5: return Tr("trial.text-005", "Shiny star color");
        default: return Tr("trial.text-006", "Normal");
    }
}

uint32_t FavorValForLevel(uint32_t lv) {
    // From CN/tables/pet_favorability.json: Lv.1..10 cumulative favor_val thresholds
    static constexpr uint32_t kThresholds[11] = {0, 0, 50, 100, 200, 400, 600, 800, 1000, 2000, 3000};
    if (lv < 1) return 0;
    if (lv > 10) return 3000;
    return kThresholds[lv];
}

std::string DnaRarityTag(int32_t rarity) {
    switch (rarity) {
        case 6: return Tr("trial.text-007", "[Rainbow 6]");
        case 5: return Tr("trial.text-008", "[Gold 5]");
        case 4: return Tr("trial.text-009", "[Purple 4]");
        case 3: return Tr("trial.text-010", "[Blue 3]");
        case 2: return Tr("trial.text-011", "[Negative 2]");
        case 1: return Tr("trial.text-012", "[Negative 1]");
        default: return "";
    }
}

std::string StarColorName(uint32_t id) {
    switch (id) {
        case 1001: return Tr("trial.text-013", "Flame orange gold");
        case 1002: return Tr("trial.text-014", "Crimson flame");
        case 1003: return Tr("trial.text-015", "Amber gold");
        case 1004: return Tr("trial.text-016", "Emerald green");
        case 1005: return Tr("trial.text-017", "Spring green");
        case 1006: return Tr("trial.text-018", "Aqua blue");
        case 1007: return Tr("trial.text-019", "Sky blue");
        case 1008: return Tr("trial.text-020", "Deep violet blue");
        case 1009: return Tr("trial.text-021", "Ocean indigo");
        case 1010: return Tr("trial.text-022", "Neon purple");
        case 1011: return Tr("trial.text-023", "Aurora turquoise");
        case 1012: return Tr("trial.text-024", "Scarlet flame");
        case 1013: return Tr("trial.text-025", "Rose red");
        case 1014: return Tr("trial.text-026", "Silver mist blue");
        case 1015: return Tr("trial.text-027", "Sunset gold");
        default: return Tr("trial.text-028", "Off");
    }
}

std::string ElemName(int32_t elem) {
    switch (elem) {
        case 1: return Tr("trial.text-029", "Fire");
        case 2: return Tr("trial.text-030", "Wind");
        case 3: return Tr("trial.text-031", "Earth");
        case 4: return Tr("trial.text-032", "Wood");
        case 5: return Tr("trial.text-033", "Ice");
        case 6: return Tr("trial.text-034", "Water");
        case 7: return Tr("trial.text-035", "Thunder");
        case 8: return Tr("trial.text-036", "Light");
        case 9: return Tr("trial.text-037", "Dark");
        default: return "";
    }
}

std::string RoleName(int32_t tag) {
    switch (tag) {
        case 2001: return Tr("trial.text-038", "Damage");
        case 2002: return Tr("trial.text-039", "Break");
        case 2003: return Tr("trial.text-040", "Support");
        case 2004: return Tr("trial.text-041", "Healing");
        default: return "";
    }
}

void WriteSpecialTable() {
    auto rows = nlohmann::json::array();
    for (std::uint32_t id = 0; id != 6; ++id) rows.push_back({{"id", id}, {"name", SpecialName(id)}});
    g_files.WriteTable(std::string(kOutDir) + "\\special.json", rows);
}

NameTable LoadNameTable(const char* file_name) {
    NameTable table;
    for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\" + file_name, {"id"}, {"name"})) {
        const auto id = row.at("id").get<std::int32_t>();
        const auto name = Trim(row.at("name").get<std::string>());
        if (id == 0 || name.empty()) continue;
        table.by_id.emplace(id, name);
        table.by_name.emplace(name, id);
    }
    return table;
}

std::vector<CatalogEntry> LoadCatalogFile(const char* file_name, bool has_rarity) {
    std::vector<CatalogEntry> entries;
    const auto rows = g_files.ReadTable(std::string(kOutDir) + "\\" + file_name,
        has_rarity ? std::initializer_list<const char*>{"id", "rarity"} : std::initializer_list<const char*>{"id"}, {"name"});
    for (const auto& row : rows) {
        CatalogEntry entry;
        entry.id = row.at("id").get<std::int32_t>();
        entry.name = Trim(row.at("name").get<std::string>());
        if (has_rarity) entry.rarity = row.at("rarity").get<std::int32_t>();
        if (entry.id == 0 || entry.name.empty()) continue;
        entries.push_back(std::move(entry));
    }
    return entries;
}

const CatalogEntry* FindCatalog(const std::vector<CatalogEntry>& catalog, int32_t id) {
    for (const auto& entry : catalog) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

bool FilterHit(const CatalogEntry& entry, const char* filter) {
    if (filter == nullptr || filter[0] == '\0') return true;
    if (entry.name.find(filter) != std::string::npos) return true;
    if (entry.mount_tag == 2 && std::string(filter).find(Tr("trial.text-048", "Flying")) != std::string::npos) return true;
    if (entry.mount_tag == 1 && std::string(filter).find(Tr("trial.text-049", "Rideable")) != std::string::npos) return true;
    return std::to_string(entry.id).find(filter) != std::string::npos;
}

bool ResolveNamedId(const NameTable& table, const std::string& raw, int32_t& id, std::string& error, const std::string& label) {
    const auto text = Trim(raw);
    if (text.empty()) {
        id = 0;
        return true;
    }
    char* end = nullptr;
    const auto numeric = std::strtol(text.c_str(), &end, 10);
    if (end != text.c_str() && *end == '\0') {
        id = static_cast<int32_t>(numeric);
        return true;
    }
    const auto it = table.by_name.find(text);
    if (it == table.by_name.end()) {
        error = std::string(Tr("trial.text-050", "Cannot find")) + label + "「" + text + Tr("trial.text-051", "\". Export the table first or use a name from the table");
        return false;
    }
    id = it->second;
    return true;
}

bool LoadCfgFromPath(const std::string& path, UiState& state) {
    std::ifstream in(path);
    if (!in) return false;
    state.custom_name[0] = '\0';
    state.wear_skin_id = 0;
    state.talent_ids[0] = state.talent_ids[1] = state.talent_ids[2] = 0;
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto split = line.find('=');
        if (split == std::string::npos) continue;
        const auto key = line.substr(0, split);
        const auto value = line.substr(split + 1);
        if (key == "genes") CopyText(state.genes, sizeof(state.genes), value);
        else if (key == "species") CopyText(state.species, sizeof(state.species), value);
        else if (key == "feature") CopyText(state.feature, sizeof(state.feature), value);
        else if (key == "customName") CopyText(state.custom_name, sizeof(state.custom_name), value);
        else if (key == "talents") {
            size_t pos = 0, idx = 0;
            while (pos < value.size() && idx < 3) {
                auto comma = value.find(',', pos);
                auto tok = value.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                state.talent_ids[idx++] = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 10));
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        } else {
            const auto number = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
            if (key == "seedIndex") state.seed_index = number;
            else if (key == "level" && number >= 1 && number <= 90) state.level = number;
            else if (key == "rank" && number >= 1 && number <= 6) state.rank = number;
            else if (key == "favorLv" && number >= 1 && number <= 10) state.favor_lv = number;
            else if (key == "starSoulStage" && number >= 1 && number <= 6) state.star_soul_stage = number;
            else if (key == "starSoulNode" && number >= 1 && number <= 6) state.star_soul_node = number;
            else if (key == "wearSkinId") state.wear_skin_id = number;
            else if (key == "attrValue") state.attr_value = number;
            else if (key == "starColorId" && (number == 0 || (number >= 1001 && number <= 1015))) state.star_color_id = number;
            else if (key == "targetBox" && number <= 20) state.target_box = number;
            else if (key == "targetSlot" && number <= 30) state.target_slot = number;
            else if (key == "dimHp" && number >= 1 && number <= 10) state.dim_lv[0] = number;
            else if (key == "dimAtk" && number >= 1 && number <= 10) state.dim_lv[1] = number;
            else if (key == "dimDef" && number >= 1 && number <= 10) state.dim_lv[2] = number;
            else if (key == "dimBreak" && number >= 1 && number <= 10) state.dim_lv[3] = number;
            else if (key == "dimCrit" && number >= 1 && number <= 10) state.dim_lv[4] = number;
            else if (key == "dimSpd" && number >= 1 && number <= 10) state.dim_lv[5] = number;
            else if (key == "writeFeature") state.write_feature = number ? 1 : 0;
            else if (key == "writeGenes") state.write_genes = number ? 1 : 0;
            else if (key == "writeSpecial") state.write_special = number ? 1 : 0;
            else if (key == "flash") state.flash = number ? 1 : 0;
            else if (key == "color") state.color = number ? 1 : 0;
            else if (key == "colorful") state.colorful = number ? 1 : 0;
            else if (key == "autoLocalSp") state.auto_local_sp = number ? 1 : 0;
            else if (key == "enableHotkeys") state.enable_hotkeys = number ? 1 : 0;
            else if (key == "configId" && state.species[0] == '\0' && number != 0)
                CopyText(state.species, sizeof(state.species), std::to_string(number));
        }
    }
    state.special_mode = state.write_special != 0
        ? static_cast<int32_t>(EncodeSpecial(state.color, state.flash, state.colorful)) : -1;
    return true;
}

std::string PresetPath(size_t slot) {
    return PluginDir() + "\\preset_" + std::to_string(slot + 1) + ".cfg";
}

std::string EncodeLegacyPreset(const UiState& state) {
    std::ostringstream out;
    out << "species=" << state.species << '\n'
        << "feature=" << state.feature << '\n'
        << "customName=" << state.custom_name << '\n'
        << "seedIndex=" << state.seed_index << '\n'
        << "level=" << state.level << '\n'
        << "rank=" << state.rank << '\n'
        << "favorLv=" << state.favor_lv << '\n'
        << "starSoulStage=" << state.star_soul_stage << '\n'
        << "starSoulNode=" << state.star_soul_node << '\n'
        << "wearSkinId=" << state.wear_skin_id << '\n'
        << "talents=" << state.talent_ids[0] << ',' << state.talent_ids[1] << ',' << state.talent_ids[2] << '\n'
        << "attrValue=" << state.attr_value << '\n'
        << "starColorId=" << state.star_color_id << '\n'
        << "targetBox=" << state.target_box << '\n'
        << "targetSlot=" << state.target_slot << '\n'
        << "dimHp=" << state.dim_lv[0] << '\n'
        << "dimAtk=" << state.dim_lv[1] << '\n'
        << "dimDef=" << state.dim_lv[2] << '\n'
        << "dimBreak=" << state.dim_lv[3] << '\n'
        << "dimCrit=" << state.dim_lv[4] << '\n'
        << "dimSpd=" << state.dim_lv[5] << '\n'
        << "writeFeature=" << state.write_feature << '\n'
        << "writeGenes=" << state.write_genes << '\n'
        << "writeSpecial=" << state.write_special << '\n'
        << "flash=" << state.flash << '\n'
        << "color=" << state.color << '\n'
        << "colorful=" << state.colorful << '\n'
        << "autoLocalSp=" << state.auto_local_sp << '\n'
        << "enableHotkeys=" << state.enable_hotkeys << '\n'
        << "genes=" << state.genes << '\n';
    return out.str();
}

constexpr const char* kSettingsId = "trial-kibo-settings-v1";


nlohmann::json EncodeState(const UiState& state) {
    nlohmann::json j = nlohmann::json::object();
    j["seed_index"] = state.seed_index;
    j["level"] = state.level;
    j["rank"] = state.rank;
    j["favor_lv"] = state.favor_lv;
    j["star_soul_stage"] = state.star_soul_stage;
    j["star_soul_node"] = state.star_soul_node;
    j["wear_skin_id"] = state.wear_skin_id;
    j["attr_value"] = state.attr_value;
    j["star_color_id"] = state.star_color_id;
    j["target_box"] = state.target_box;
    j["target_slot"] = state.target_slot;
    j["write_feature"] = state.write_feature;
    j["write_genes"] = state.write_genes;
    j["write_special"] = state.write_special;
    j["flash"] = state.flash;
    j["color"] = state.color;
    j["colorful"] = state.colorful;
    j["auto_local_sp"] = state.auto_local_sp;
    j["enable_hotkeys"] = state.enable_hotkeys;
    j["species_id"] = state.species_id;
    j["feature_id"] = state.feature_id;
    j["special_mode"] = state.special_mode;
    j["species_mount_filter"] = state.species_mount_filter;
    j["species_elem_filter"] = state.species_elem_filter;
    j["species_role_filter"] = state.species_role_filter;
    j["dna_rarity_filter"] = state.dna_rarity_filter;
    j["species"] = state.species;
    j["feature"] = state.feature;
    j["genes"] = state.genes;
    j["custom_name"] = state.custom_name;
    j["talent_filter"] = state.talent_filter;
    j["species_filter"] = state.species_filter;
    j["dna_filter"] = state.dna_filter;
    j["talent_ids"] = state.talent_ids;
    j["dim_lv"] = state.dim_lv;
    j["selected_genes"] = nlohmann::json::array();
    for (const auto& gene : state.selected_genes)
        j["selected_genes"].push_back({{"id", gene.id}, {"level", gene.level}});
    return j;
}

UiState DecodeState(const nlohmann::json& j) {
    UiState state;
    auto integer = [&](const nlohmann::json& v, int64_t lo, int64_t hi) {
        const auto n = v.get<int64_t>();
        if (n < lo || n > hi) throw std::runtime_error("stored setting exceeds its bounds");
        return n;
    };
    state.seed_index = static_cast<uint32_t>(integer(j.at("seed_index"), 0, 4294967295));
    state.level = static_cast<uint32_t>(integer(j.at("level"), 1, 90));
    state.rank = static_cast<uint32_t>(integer(j.at("rank"), 1, 6));
    state.favor_lv = static_cast<uint32_t>(integer(j.at("favor_lv"), 1, 10));
    state.star_soul_stage = static_cast<uint32_t>(integer(j.at("star_soul_stage"), 1, 6));
    state.star_soul_node = static_cast<uint32_t>(integer(j.at("star_soul_node"), 1, 6));
    state.wear_skin_id = static_cast<uint32_t>(integer(j.at("wear_skin_id"), 0, 4294967295));
    state.attr_value = static_cast<uint32_t>(integer(j.at("attr_value"), 0, 4294967295));
    state.star_color_id = static_cast<uint32_t>(integer(j.at("star_color_id"), 0, 1015));
    state.target_box = static_cast<uint32_t>(integer(j.at("target_box"), 0, 20));
    state.target_slot = static_cast<uint32_t>(integer(j.at("target_slot"), 0, 30));
    state.write_feature = static_cast<int>(integer(j.at("write_feature"), 0, 1));
    state.write_genes = static_cast<int>(integer(j.at("write_genes"), 0, 1));
    state.write_special = static_cast<int>(integer(j.at("write_special"), 0, 1));
    state.flash = static_cast<int>(integer(j.at("flash"), 0, 1));
    state.color = static_cast<int>(integer(j.at("color"), 0, 1));
    state.colorful = static_cast<int>(integer(j.at("colorful"), 0, 1));
    state.auto_local_sp = static_cast<int>(integer(j.at("auto_local_sp"), 0, 1));
    state.enable_hotkeys = static_cast<int>(integer(j.at("enable_hotkeys"), 0, 1));
    state.species_id = static_cast<int32_t>(integer(j.at("species_id"), 0, 2147483647));
    state.feature_id = static_cast<int32_t>(integer(j.at("feature_id"), 0, 2147483647));
    state.special_mode = static_cast<int32_t>(integer(j.at("special_mode"), -1, 5));
    state.species_mount_filter = static_cast<int32_t>(integer(j.at("species_mount_filter"), 0, 2));
    state.species_elem_filter = static_cast<int32_t>(integer(j.at("species_elem_filter"), 0, 9));
    state.species_role_filter = static_cast<int32_t>(integer(j.at("species_role_filter"), 0, 2004));
    state.dna_rarity_filter = static_cast<int32_t>(integer(j.at("dna_rarity_filter"), -1, 6));
    { const auto text = j.at("species").get<std::string>();
      if (text.size() >= sizeof(state.species) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.species, sizeof(state.species), text); }
    { const auto text = j.at("feature").get<std::string>();
      if (text.size() >= sizeof(state.feature) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.feature, sizeof(state.feature), text); }
    { const auto text = j.at("genes").get<std::string>();
      if (text.size() >= sizeof(state.genes) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.genes, sizeof(state.genes), text); }
    { const auto text = j.at("custom_name").get<std::string>();
      if (text.size() >= sizeof(state.custom_name) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.custom_name, sizeof(state.custom_name), text); }
    { const auto text = j.at("talent_filter").get<std::string>();
      if (text.size() >= sizeof(state.talent_filter) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.talent_filter, sizeof(state.talent_filter), text); }
    { const auto text = j.at("species_filter").get<std::string>();
      if (text.size() >= sizeof(state.species_filter) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.species_filter, sizeof(state.species_filter), text); }
    { const auto text = j.at("dna_filter").get<std::string>();
      if (text.size() >= sizeof(state.dna_filter) || text.find('\0') != std::string::npos) throw std::runtime_error("invalid stored text");
      CopyText(state.dna_filter, sizeof(state.dna_filter), text); }
    if (j.at("talent_ids").size() != 3) throw std::runtime_error("invalid stored array");
    for (size_t i = 0; i < 3; ++i) state.talent_ids[i] = static_cast<uint32_t>(integer(j.at("talent_ids").at(i), 0, 4294967295));
    if (j.at("dim_lv").size() != 6) throw std::runtime_error("invalid stored array");
    for (size_t i = 0; i < 6; ++i) state.dim_lv[i] = static_cast<uint32_t>(integer(j.at("dim_lv").at(i), 1, 10));
    if (j.at("selected_genes").size() > 12) throw std::runtime_error("too many stored genes");
    for (const auto& gene : j.at("selected_genes"))
        state.selected_genes.push_back({static_cast<int32_t>(integer(gene.at("id"), 1, INT32_MAX)),
            static_cast<uint32_t>(integer(gene.at("level"), 0, 10))});
    // Numeric picker IDs are persisted directly; do not reparse localized names.
    state.picker_synced = 1;
    return state;
}

void SaveSettings(Plugin& plugin) {
    if (plugin.ui_state == plugin.saved_state && !plugin.presets_dirty) return;
    const auto document = nlohmann::json{{"current", EncodeState(plugin.ui_state)}, {"presets", plugin.presets}}.dump();
    if (plugin.save.Queue(document)) {
        plugin.saved_state = plugin.ui_state;
        plugin.presets_dirty = false;
    }
}

void SyncPicker(Plugin& plugin, UiState& form);
void EnsureCatalog(Plugin& plugin);
void SyncLegacyPreset(Plugin& plugin, UiState& form);

bool LoadSettings(Plugin& plugin, const CabbirdHostApiV1* host) {
    const auto [found, schema_text] = g_files.Read(OutDir() + "\\settings.schema.json");
    if (!found) return false;
    CabbirdGenerationHandleV1 schema{};
    if (!Succeeded(plugin.config->register_schema(plugin.config->user, StringView(kSettingsId), 1,
            {reinterpret_cast<const uint8_t*>(schema_text.data()), schema_text.size()}, &schema))) return false;
    plugin.save.Bind(host, plugin.config, kSettingsId, 1);
    uint32_t version{};
    size_t size{};
    auto status = plugin.config->read(plugin.config->user, StringView(kSettingsId), &version, {nullptr, 0}, &size);
    if (status.code == CABBIRD_STATUS_V1_NOT_FOUND) {
        LoadCfgFromPath(kCfg, plugin.ui_state);
        EnsureCatalog(plugin);
        for (size_t i = 0; i < plugin.presets.size(); ++i) {
            UiState preset;
            if (LoadCfgFromPath(PresetPath(i), preset)) {
                SyncLegacyPreset(plugin, preset);
                plugin.presets[i] = EncodeState(preset);
            }
        }
        plugin.presets_dirty = true;
        SaveSettings(plugin);
        return true;
    }
    if (!Succeeded(status) || version != 1 || size == 0 || size > 65536) return false;
    std::vector<uint8_t> bytes(size);
    status = plugin.config->read(plugin.config->user, StringView(kSettingsId), &version,
        {bytes.data(), bytes.size()}, &size);
    if (!Succeeded(status) || version != 1 || size > bytes.size()) return false;
    const auto j = nlohmann::json::parse(bytes.begin(), bytes.begin() + size);
    const auto state = DecodeState(j.at("current"));
    const auto presets = j.at("presets").get<std::array<nlohmann::json, 4>>();
    for (const auto& preset : presets) if (!preset.is_null()) (void)DecodeState(preset);
    plugin.ui_state = state;
    plugin.saved_state = state;
    plugin.presets = presets;
    return true;
}

bool ParseGenes(const char* text, const NameTable& dna_names, std::vector<Gene>& out, std::string& error) {
    out.clear();
    if (text == nullptr || text[0] == '\0') return true;
    const std::string source(text);
    size_t cursor = 0;
    uint32_t index = 0;
    while (cursor < source.size()) {
        while (cursor < source.size() && (source[cursor] == ' ' || source[cursor] == ',')) ++cursor;
        if (cursor >= source.size()) break;
        size_t end = cursor;
        while (end < source.size() && source[end] != ',') ++end;
        std::string token = Trim(source.substr(cursor, end - cursor));
        cursor = end;
        if (token.empty()) continue;

        std::string name_or_id = token;
        uint32_t level = 0;
        uint32_t pos = index + 1;
        const auto colon1 = token.find(':');
        if (colon1 != std::string::npos) {
            name_or_id = Trim(token.substr(0, colon1));
            const auto rest = token.substr(colon1 + 1);
            const auto colon2 = rest.find(':');
            const auto level_text = Trim(rest.substr(0, colon2));
            const auto parsed_level = std::from_chars(level_text.data(), level_text.data() + level_text.size(), level);
            if (parsed_level.ec != std::errc{} || parsed_level.ptr != level_text.data() + level_text.size() || level > 10) {
                error = LocalizedStatus("error.gene-level", "Gene \"{0}\" has an invalid level (0-10)", {token});
                return false;
            }
            if (colon2 != std::string::npos) {
                const auto pos_text = Trim(rest.substr(colon2 + 1));
                const auto parsed_pos = std::from_chars(pos_text.data(), pos_text.data() + pos_text.size(), pos);
                if (parsed_pos.ec != std::errc{} || parsed_pos.ptr != pos_text.data() + pos_text.size() || pos == 0 || pos > 12) {
                    error = LocalizedStatus("error.gene-position", "Gene \"{0}\" has an invalid position (1-12)", {token});
                    return false;
                }
            }
        }
        if (index == 12) {
            error = Tr("error.gene-limit", "Select up to 12 genes");
            return false;
        }

        int32_t id = 0;
        if (!ResolveNamedId(dna_names, name_or_id, id, error, Tr("trial.text-056", "Gene"))) return false;
        if (id <= 0) {
            error = Tr("trial.text-052", "Gene \"") + name_or_id + Tr("trial.text-057", "\" is invalid");
            return false;
        }
        out.push_back(Gene{static_cast<uint32_t>(id), static_cast<uint32_t>(level), static_cast<uint32_t>(pos)});
        ++index;
    }
    return true;
}

std::string GenesText(const std::vector<Gene>& genes) {
    std::ostringstream out;
    for (size_t i = 0; i < genes.size(); ++i) {
        if (i != 0) out << ',';
        out << genes[i].id << ':' << genes[i].level << ':' << genes[i].pos;
    }
    return out.str();
}

uint64_t TrialGuid(uint64_t owned, uint32_t config_id) {
    return (owned & 0xFF000000FFFFFFFFULL) |
        ((static_cast<uint64_t>(config_id) & 0x00FFFFFFULL) << 32);
}

bool InvokeDone(Context& runtime, const MethodInfo* method, Il2CppObject* instance, void** args, Object** exception) {
    Object* ignored = nullptr;
    return runtime.Invoke(method, instance, args, &ignored, exception);
}

bool InvokeI32(Context& runtime, const MethodInfo* method, Il2CppObject* instance, void** args, int32_t& value) {
    Object* boxed = nullptr;
    if (!runtime.Invoke(method, instance, args, &boxed) || boxed == nullptr) return false;
    const auto storage = runtime.Describe(runtime.Functions().il2cpp_class_get_type(
        runtime.Functions().il2cpp_object_get_class(boxed)));
    if (storage.kind != trial_kibo::StorageKind::Integer || storage.size != sizeof(value)) return false;
    const auto* raw = static_cast<const int32_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
    if (raw == nullptr) return false;
    value = *raw;
    return true;
}

bool InvokeU32(Context& runtime, const MethodInfo* method, Il2CppObject* instance, void** args, uint32_t& value) {
    int32_t raw = 0;
    if (!InvokeI32(runtime, method, instance, args, raw)) return false;
    value = static_cast<uint32_t>(raw);
    return true;
}

bool ReadI32(Context& runtime, Il2CppObject* object, const char* name, int32_t& value) {
    return runtime.ReadScalar(object, name, value);
}
bool ReadU32(Context& runtime, Il2CppObject* object, const char* name, uint32_t& value) {
    return runtime.ReadScalar(object, name, value);
}
bool ReadU64(Context& runtime, Il2CppObject* object, const char* name, uint64_t& value) {
    return runtime.ReadScalar(object, name, value);
}
bool ReadObject(Context& runtime, Il2CppObject* object, const char* name, Object*& value) {
    return runtime.ReadReference(object, name, value);
}
Object* StaticObject(Context& runtime, Il2CppClass* klass, const char* name) {
    if (!klass || !name) return nullptr;
    auto* field = runtime.FindField(klass, name);
    if (runtime.Field(nullptr, field, true).kind != trial_kibo::StorageKind::Reference) return nullptr;
    Object* value{};
    runtime.Functions().il2cpp_field_static_get_value(field, &value);
    return value;
}

Object* TypeObject(Context& runtime, Il2CppClass* klass) {
    if (klass == nullptr) return nullptr;
    auto* type = runtime.Functions().il2cpp_class_get_type(klass);
    if (type == nullptr) return nullptr;
    return runtime.Functions().il2cpp_type_get_object(type);
}

std::string ClassName(Context& runtime, Il2CppClass* klass) {
    if (klass == nullptr) return {};
    auto* type = runtime.Functions().il2cpp_class_get_type(klass);
    return type == nullptr ? std::string{} : runtime.TypeName(type);
}

bool NameHas(const std::string& name, const char* needle) {
    return needle != nullptr && name.find(needle) != std::string::npos;
}

bool ReadPointer(Context& runtime, std::uintptr_t address, Object** out) {
    if (out == nullptr || !runtime.AllowsRead(address, sizeof(*out), trial_kibo::StorageKind::Reference)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), sizeof(*out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = nullptr;
        return false;
    }
}

bool ReadI32Raw(Context& runtime, std::uintptr_t address, int32_t* out) {
    if (out == nullptr || !runtime.AllowsRead(address, sizeof(*out), trial_kibo::StorageKind::Integer)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), sizeof(*out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}

bool ReadF32Raw(Context& runtime, std::uintptr_t address, float* out) {
    if (out == nullptr || !runtime.AllowsRead(address, sizeof(*out), trial_kibo::StorageKind::Floating)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), sizeof(*out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}

bool ReadU64Raw(Context& runtime, std::uintptr_t address, uint64_t* out) {
    if (out == nullptr || !runtime.AllowsRead(address, sizeof(*out), trial_kibo::StorageKind::Integer)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), sizeof(*out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}

bool PlausibleObject(const Object* value) {
    const auto address = reinterpret_cast<std::uintptr_t>(value);
    return address >= 0x10000 && address < 0x0000800000000000ULL && (address & 7U) == 0;
}

Object* DictionaryValueByClass(Context& runtime, Object* dictionary, const char* needle) {
    if (dictionary == nullptr || needle == nullptr) return nullptr;
    int32_t count = 0;
    Object* entries = nullptr;
    if (!ReadI32(runtime, dictionary, "_count", count) || !ReadObject(runtime, dictionary, "_entries", entries) ||
        entries == nullptr || count <= 0 || count > 20000) {
        return nullptr;
    }
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return nullptr;
    // Same entry layout the loaded player-teleport profile uses for this client:
    // 24-byte dictionary entries, reference value at byte 16.
    const auto stride = runtime.EntryStride(entries, g_layout.wide_size);
    const uint32_t value_offset = g_layout.wide_value;
    const auto length = runtime.Functions().il2cpp_array_length(entries);
    if (length < static_cast<uint32_t>(count)) return nullptr;
    for (int32_t row = 0; row < count; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * stride;
        int32_t hash = 0;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash == -1) continue;
        Object* value = nullptr;
        if (!ReadPointer(runtime, entry + value_offset, &value) || !PlausibleObject(value)) continue;
        const auto name = ClassName(runtime, runtime.Functions().il2cpp_object_get_class(value));
        if (name == needle || (name.size() > std::strlen(needle) && name.ends_with(needle) && name[name.size() - std::strlen(needle) - 1] == '.'))
            return value;
    }
    return nullptr;
}

std::string ManagedText(Context& runtime, Object* exception) {
    if (exception == nullptr) return {};
    const auto* method = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(exception), "ToString", 0);
    Object* text = nullptr;
    if (method == nullptr || !runtime.Invoke(method, exception, nullptr, &text) || text == nullptr) return Tr("trial.text-058", "Managed invocation failed");
    const auto value = runtime.ReadString(text);
    return value ? *value : Tr("trial.text-058", "Managed invocation failed");
}

bool ForEachPair(Context& runtime, Object* dictionary, bool (*visit)(Context&, Object*, void*), void* user, std::string& error) {
    if (dictionary == nullptr) {
        error = Tr("trial.text-059", "Dictionary is empty");
        return false;
    }
    auto* dictionary_class = runtime.Functions().il2cpp_object_get_class(dictionary);
    const auto* get_enumerator = runtime.FindMethod(dictionary_class, "GetEnumerator", 0);
    Object* enumerator = nullptr;
    if (get_enumerator == nullptr || !runtime.Invoke(get_enumerator, dictionary, nullptr, &enumerator) || enumerator == nullptr) {
        error = Tr("trial.text-060", "Dictionary has no GetEnumerator");
        return false;
    }
    auto* enumerator_class = runtime.Functions().il2cpp_object_get_class(enumerator);
    auto* receiver = runtime.Extended().il2cpp_class_is_valuetype(enumerator_class)
        ? reinterpret_cast<Object*>(runtime.Functions().il2cpp_object_unbox(enumerator)) : enumerator;
    if (!receiver) return false;
    const auto* move_next = runtime.FindMethod(enumerator_class, "MoveNext", 0);
    const auto* get_current = runtime.FindMethod(enumerator_class, "get_Current", 0);
    if (move_next == nullptr || get_current == nullptr) {
        error = Tr("trial.text-061", "Dictionary enumerator has no MoveNext or Current");
        return false;
    }
    for (int step = 0; step < 20000; ++step) {
        Object* boxed = nullptr;
        if (!runtime.Invoke(move_next, receiver, nullptr, &boxed) || boxed == nullptr) {
            error = Tr("trial.text-062", "MoveNext failed");
            return false;
        }
        const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
        const auto flag_type = runtime.Describe(runtime.Functions().il2cpp_class_get_type(
            runtime.Functions().il2cpp_object_get_class(boxed)));
        if (flag_type.kind != trial_kibo::StorageKind::Boolean || flag_type.size != sizeof(bool)) return false;
        if (flag == nullptr || *flag == 0) return true;
        Object* pair = nullptr;
        if (!runtime.Invoke(get_current, receiver, nullptr, &pair) || pair == nullptr) {
            error = Tr("trial.text-063", "Current failed");
            return false;
        }
        if (!visit(runtime, pair, user)) return true;
    }
    return true;
}

struct PetCollect {
    std::vector<Owned>* pets{};
    std::string* error{};
};

bool ReadGenes(Context& runtime, Object* pet, std::vector<Gene>& genes, std::string&) {
    Object* list = nullptr;
    if (!ReadObject(runtime, pet, "geneInfos", list) || !PlausibleObject(list)) return true;
    int32_t count = 0;
    Object* items = nullptr;
    if (!ReadI32(runtime, list, "_size", count) || !ReadObject(runtime, list, "_items", items) || !PlausibleObject(items)) return true;
    if (count < 0 || count > 64) count = 64;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return true;
    for (int32_t index = 0; index < count; ++index) {
        Object* gene = nullptr;
        const auto address = reinterpret_cast<std::uintptr_t>(items) + header + static_cast<std::size_t>(index) * sizeof(void*);
        if (!ReadPointer(runtime, address, &gene) || !PlausibleObject(gene)) continue;
        Gene item{};
        ReadU32(runtime, gene, "geneId", item.id);
        ReadU32(runtime, gene, "geneLv", item.level);
        ReadU32(runtime, gene, "pos", item.pos);
        genes.push_back(item);
    }
    return true;
}

bool CollectPet(Context& runtime, Object* pair, void* user) {
    auto* collect = static_cast<PetCollect*>(user);
    if (static_cast<int>(collect->pets->size()) >= kMaxPets) return false;
    Owned owned{};
    Object* pet = nullptr;
    if (!ReadU64(runtime, pair, "key", owned.guid) || !ReadObject(runtime, pair, "value", pet) || pet == nullptr) {
        *collect->error = Tr("trial.text-064", "Cannot read the kibo dictionary key or value");
        return false;
    }
    ReadI32(runtime, pet, "configId", owned.config_id);
    ReadI32(runtime, pet, "lv", owned.level);
    ReadU32(runtime, pet, "feature", owned.feature);
    ReadU32(runtime, pet, "rank", owned.rank);
    ReadU32(runtime, pet, "special", owned.special);
    Object* name = nullptr;
    if (ReadObject(runtime, pet, "petName", name) && name != nullptr) {
        if (const auto text = runtime.ReadString(name)) owned.name = *text;
    }
    if (!ReadGenes(runtime, pet, owned.genes, *collect->error)) return false;
    collect->pets->push_back(std::move(owned));
    return true;
}

Object* PetStore(Context& runtime, std::string& error) {
    auto* play_class = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
    auto* plays = StaticObject(runtime, play_class, "m_AzurPlaysDict");
    auto* home = DictionaryValueByClass(runtime, plays, "HomeManager");
    Object* store = nullptr;
    if (PlausibleObject(home)) ReadObject(runtime, home, "m_petStore", store);
    if (PlausibleObject(store)) return store;
    auto* manager_class = runtime.FindClassAnyImage("Lens.Gameplay.UI", "StoreManager");
    auto* manager = StaticObject(runtime, manager_class, "p_instance");
    Object* stores = nullptr;
    if (PlausibleObject(manager)) ReadObject(runtime, manager, "m_typeDict", stores);
    store = DictionaryValueByClass(runtime, stores, "PetStore");
    if (PlausibleObject(store)) return store;
    error = Tr("trial.text-065", "PetStore not found. Enter the game world before exporting");
    return nullptr;
}

int32_t DictionaryCount(Context& runtime, Object* dictionary) {
    int32_t count = 0;
    if (!PlausibleObject(dictionary) || !ReadI32(runtime, dictionary, "_count", count)) return -1;
    return count;
}

bool AppendPets(Context& runtime, Object* dictionary, std::vector<Owned>& pets, std::string& error) {
    int32_t count = 0;
    Object* entries = nullptr;
    if (!PlausibleObject(dictionary) || !ReadI32(runtime, dictionary, "_count", count) ||
        !ReadObject(runtime, dictionary, "_entries", entries) || !PlausibleObject(entries) || count <= 0) {
        return true;
    }
    const auto header = runtime.ArrayElementBase();
    if (header == 0 || count > 20000) {
        error = Tr("trial.text-066", "Invalid kibo dictionary entries");
        return false;
    }
    const auto entry_stride_1145 = runtime.EntryStride(entries, g_layout.wide_size);
    for (int32_t row = 0; row < count && static_cast<int>(pets.size()) < kMaxPets; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_1145;
        int32_t hash = 0;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash == -1) continue;
        Owned owned{};
        Object* pet = nullptr;
        if (!ReadU64Raw(runtime, entry + g_layout.key, &owned.guid) || !ReadPointer(runtime, entry + g_layout.wide_value, &pet) || !PlausibleObject(pet)) continue;
        if (std::any_of(pets.begin(), pets.end(), [&](const Owned& existing) { return existing.guid == owned.guid; })) continue;
        ReadI32(runtime, pet, "configId", owned.config_id);
        ReadI32(runtime, pet, "lv", owned.level);
        ReadU32(runtime, pet, "feature", owned.feature);
        ReadU32(runtime, pet, "rank", owned.rank);
        ReadU32(runtime, pet, "special", owned.special);
        Object* name = nullptr;
        if (ReadObject(runtime, pet, "petName", name) && PlausibleObject(name)) {
            if (const auto text = runtime.ReadString(name)) owned.name = *text;
        }
        if (!ReadGenes(runtime, pet, owned.genes, error)) return false;
        pets.push_back(std::move(owned));
    }
    return true;
}

bool LoadOwned(Context& runtime, std::vector<Owned>& pets, std::string& error) {
    auto* store = PetStore(runtime, error);
    if (store == nullptr) return false;
    Object* owned = nullptr;
    Object* all = nullptr;
    ReadObject(runtime, store, "ownPetDic", owned);
    ReadObject(runtime, store, "petDic", all);
    const auto owned_count = DictionaryCount(runtime, owned);
    const auto all_count = DictionaryCount(runtime, all);
    if (!AppendPets(runtime, owned, pets, error) || !AppendPets(runtime, all, pets, error)) return false;
    error = "ownPetDic=" + std::to_string(owned_count) + " petDic=" + std::to_string(all_count);
    return true;
}

void WriteOwned(const std::vector<Owned>& pets) {
    auto rows = nlohmann::json::array();
    for (size_t i = 0; i < pets.size(); ++i) {
        const auto& pet = pets[i];
        rows.push_back({{"index", i}, {"guid", std::to_string(pet.guid)}, {"configId", pet.config_id},
            {"feature", pet.feature}, {"level", pet.level}, {"rank", pet.rank}, {"special", pet.special},
            {"specialName", SpecialName(pet.special)}, {"name", pet.name}, {"genes", GenesText(pet.genes)}});
    }
    g_files.WriteTable(std::string(kOutDir) + "\\owned_pets.json", rows);
}

std::string LangValue(Context& runtime, Object* lang) {
    if (lang == nullptr) return {};
    const auto* get_value = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(lang), "get_value", 0);
    Object* text = nullptr;
    if (get_value == nullptr || !runtime.Invoke(get_value, lang, nullptr, &text) || text == nullptr) return {};
    const auto value = runtime.ReadString(text);
    return value ? *value : std::string{};
}

Object* TableInstance(Context& runtime, const char* name, std::string& error) {
    auto* klass = runtime.FindClassAnyImage("Azur.Gameplay.Table", name);
    if (klass == nullptr) {
        error = std::string(Tr("trial.text-067", "Table not found: ")) + name;
        return nullptr;
    }
    if (auto* instance = StaticObject(runtime, klass, "s_Instance"); PlausibleObject(instance)) return instance;
    const auto* get_instance = runtime.FindMethod(klass, "GetInstance", 1);
    bool force = false;
    void* instance_args[]{&force};
    Object* created = nullptr;
    if (get_instance != nullptr && runtime.Invoke(get_instance, nullptr, instance_args, &created) && PlausibleObject(created))
        return created;
    error = std::string(name) + Tr("trial.text-068", " is not loaded");
    return nullptr;
}

struct KeyCollect {
    std::vector<int32_t>* keys{};
};

bool CollectKey(Context& runtime, Object* pair, void* user) {
    auto* collect = static_cast<KeyCollect*>(user);
    if (static_cast<int>(collect->keys->size()) >= kMaxRows) return false;
    int32_t key = 0;
    if (!ReadI32(runtime, pair, "key", key)) return false;
    collect->keys->push_back(key);
    return true;
}

const MethodInfo* MethodOf(Context& runtime, Object* object, const char* name, int argc) {
    if (!PlausibleObject(object)) return nullptr;
    for (auto* klass = runtime.Functions().il2cpp_object_get_class(object); klass != nullptr;
         klass = runtime.Functions().il2cpp_class_get_parent(klass)) {
        if (const auto* method = runtime.Functions().il2cpp_class_get_method_from_name(klass, name, argc)) return method;
    }
    return nullptr;
}

std::vector<std::string> SchemeNames(Context& runtime, Object* reader) {
    std::vector<std::string> names;
    Object* array = nullptr;
    if (!ReadObject(runtime, reader, "m_SchemeNames", array) || !PlausibleObject(array)) return names;
    const auto count = runtime.Functions().il2cpp_array_length(array);
    const auto header = runtime.ArrayElementBase();
    if (header == 0 || count > 256) return names;
    for (uint32_t index = 0; index < count; ++index) {
        Object* item = nullptr;
        const auto address = reinterpret_cast<std::uintptr_t>(array) + header + static_cast<std::size_t>(index) * sizeof(void*);
        if (!ReadPointer(runtime, address, &item) || !PlausibleObject(item)) {
            names.emplace_back();
            continue;
        }
        names.push_back(runtime.ReadString(item).value_or(""));
    }
    return names;
}

bool ColumnExists(const std::vector<std::string>& names, const char* column) {
    return std::find(names.begin(), names.end(), column) != names.end();
}

std::vector<int32_t> FieldTypes(Context& runtime, Object* reader) {
    std::vector<int32_t> types;
    Object* array = nullptr;
    if (!ReadObject(runtime, reader, "m_FieldTypes", array) || !PlausibleObject(array)) return types;
    const auto count = runtime.Functions().il2cpp_array_length(array);
    const auto header = runtime.ArrayElementBase();
    if (header == 0 || count > 256) return types;
    for (uint32_t index = 0; index < count; ++index) {
        int32_t value = 0;
        if (!ReadI32Raw(runtime, reinterpret_cast<std::uintptr_t>(array) + header + static_cast<std::size_t>(index) * 4, &value)) break;
        types.push_back(value);
    }
    return types;
}

Object* ColumnObject(Context& runtime, Object* reader, const char* column) {
    Object* array = nullptr;
    if (!ReadObject(runtime, reader, "m_SchemeNames", array) || !PlausibleObject(array)) return nullptr;
    const auto count = runtime.Functions().il2cpp_array_length(array);
    const auto header = runtime.ArrayElementBase();
    if (header == 0 || count > 256) return nullptr;
    for (uint32_t index = 0; index < count; ++index) {
        Object* item = nullptr;
        const auto address = reinterpret_cast<std::uintptr_t>(array) + header + static_cast<std::size_t>(index) * sizeof(void*);
        if (!ReadPointer(runtime, address, &item) || !PlausibleObject(item)) continue;
        if (runtime.ReadString(item).value_or("") == column) return item;
    }
    return nullptr;
}

std::string ReadLang(Context& runtime, Object* reader, const MethodInfo* method, Object* column) {
    if (method == nullptr || column == nullptr) return {};
    void* args[]{column};
    Object* lang = nullptr;
    Object* exception = nullptr;
    if (!runtime.Invoke(method, reader, args, &lang, &exception) || !PlausibleObject(lang)) return {};
    const auto* get_value = MethodOf(runtime, lang, "get_value", 0);
    Object* text = nullptr;
    if (get_value == nullptr || !runtime.Invoke(get_value, lang, nullptr, &text) || !PlausibleObject(text)) return {};
    return runtime.ReadString(text).value_or("");
}

const MethodInfo* ClosedMethod(Context& runtime, Il2CppClass* klass, const char* name, int argc) {
    for (; klass != nullptr; klass = runtime.Functions().il2cpp_class_get_parent(klass)) {
        const auto type_name = ClassName(runtime, klass);
        const auto tick = type_name.find('`');
        if (tick != std::string::npos && type_name.find('<', tick) == std::string::npos &&
            type_name.find('[', tick) == std::string::npos) continue;
        if (const auto* method = runtime.Functions().il2cpp_class_get_method_from_name(klass, name, argc)) return method;
    }
    return nullptr;
}

bool MoveNext(Context& runtime, Object* enumerator, const MethodInfo* method) {
    Object* boxed = nullptr;
    if (method == nullptr || !runtime.Invoke(method, enumerator, nullptr, &boxed) || boxed == nullptr) return false;
    const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
    return flag != nullptr && *flag != 0;
}

std::string LangText(Context& runtime, Object* lang) {
    if (!PlausibleObject(lang)) return {};
    const auto* get_value = MethodOf(runtime, lang, "get_value", 0);
    Object* text = nullptr;
    if (get_value == nullptr || !runtime.Invoke(get_value, lang, nullptr, &text) || !PlausibleObject(text)) return {};
    return runtime.ReadString(text).value_or("");
}

bool ClassLooksLikeValueType(Context& runtime, Object* boxed) {
    if (!PlausibleObject(boxed)) return false;
    return runtime.Extended().il2cpp_class_is_valuetype(runtime.Functions().il2cpp_object_get_class(boxed));
}

Object* ValueThis(Context& runtime, Object* boxed) {
    if (!PlausibleObject(boxed)) return nullptr;
    if (!ClassLooksLikeValueType(runtime, boxed)) return boxed;
    void* raw = runtime.Functions().il2cpp_object_unbox(boxed);
    return raw != nullptr ? reinterpret_cast<Object*>(raw) : nullptr;
}

std::string ReadBoxedString(Context& runtime, Object* boxed) {
    if (!PlausibleObject(boxed)) return {};
    if (ClassName(runtime, runtime.Functions().il2cpp_object_get_class(boxed)) != "System.String") return {};
    return runtime.ReadString(boxed).value_or("");
}

bool UsableDisplayName(const std::string& name) {
    if (name.empty() || name == "0") return false;
    return name.find_first_not_of("0123456789-") != std::string::npos;
}

std::string LookupLang(Context& runtime, const MethodInfo* get_lang_value, Object* group_object, long long lang_key) {
    if (get_lang_value == nullptr || group_object == nullptr || lang_key == 0) return {};
    void* lang_args[]{group_object, &lang_key};
    Object* text = nullptr;
    if (!runtime.Invoke(get_lang_value, nullptr, lang_args, &text) || !PlausibleObject(text)) return {};
    return ReadBoxedString(runtime, text);
}

Object* RemapGroup(Context& runtime, const char* group_name) {
    Object* group = runtime.Functions().il2cpp_string_new(group_name);
    auto* helper = runtime.FindClassAnyImage("Azur.Gameplay.Core.Table", "TableHelper");
    const auto* get_table_name = helper != nullptr ? runtime.FindMethod(helper, "GetTableName", 1) : nullptr;
    if (get_table_name == nullptr || group == nullptr) return group;
    void* args[]{group};
    Object* remapped = nullptr;
    if (runtime.Invoke(get_table_name, nullptr, args, &remapped) && PlausibleObject(remapped)) return remapped;
    return group;
}

std::string ResolveRowName(Context& runtime, Object* row, Object* table, Object* reader,
                           const MethodInfo* get_vstring, const MethodInfo* get_lang_value, Object* group_object,
                           bool feature, bool has_rarity, int32_t row_offset, std::string& sample) {
    sample.clear();
    const char* scheme = feature ? "feature" : "name";

    // Path A: read the row stream the same way DataStreamReaderXCMMap does.
    if (PlausibleObject(reader) && row_offset > 0) {
        const auto* begin = MethodOf(runtime, reader, "BeginDataRow", 1);
        const auto* read_cur = MethodOf(runtime, reader, "ReadCurRowString", 1);
        const auto* read_lang = MethodOf(runtime, reader, "ReadLangString", 1);
        if (begin != nullptr) {
            void* begin_args[]{&row_offset};
            Object* ignored = nullptr;
            InvokeDone(runtime, begin, reader, begin_args, &ignored);
        }
        if (read_cur != nullptr) {
            Object* scheme_object = runtime.Functions().il2cpp_string_new(scheme);
            void* cur_args[]{scheme_object};
            Object* key_text_object = nullptr;
            Object* exception = nullptr;
            if (runtime.Invoke(read_cur, reader, cur_args, &key_text_object, &exception) && PlausibleObject(key_text_object)) {
                const auto key_text = ReadBoxedString(runtime, key_text_object);
                if (!key_text.empty()) {
                    long long lang_key = std::strtoll(key_text.c_str(), nullptr, 10);
                    auto name = LookupLang(runtime, get_lang_value, group_object, lang_key);
                    if (UsableDisplayName(name)) return name;
                    if (UsableDisplayName(key_text)) return key_text;
                    sample = std::string("ReadCurRowString key=") + key_text + " langEmpty";
                }
            } else if (exception != nullptr) {
                sample = "ReadCurRowString " + ManagedText(runtime, exception);
            }
        }
        if (read_lang != nullptr && begin != nullptr) {
            // name/feature is column 1 after id; seek to row start, skip id, then ReadLangString(group).
            void* begin_args[]{&row_offset};
            Object* ignored = nullptr;
            InvokeDone(runtime, begin, reader, begin_args, &ignored);
            if (const auto* read_int = MethodOf(runtime, reader, "ReadInt", 0)) {
                Object* boxed = nullptr;
                runtime.Invoke(read_int, reader, nullptr, &boxed);
            }
            void* lang_args[]{group_object};
            Object* lang = nullptr;
            Object* exception = nullptr;
            if (runtime.Invoke(read_lang, reader, lang_args, &lang, &exception) && PlausibleObject(lang)) {
                long long lang_key = 0;
                runtime.ReadScalar(lang, "langKey", lang_key);
                auto name = LangText(runtime, lang);
                if (!UsableDisplayName(name)) name = LookupLang(runtime, get_lang_value, group_object, lang_key);
                if (UsableDisplayName(name)) return name;
                if (sample.empty()) sample = "ReadLangString langKey=" + std::to_string(lang_key);
            } else if (exception != nullptr && sample.empty()) {
                sample = "ReadLangString " + ManagedText(runtime, exception);
            }
        }
    }

    Object* self = ValueThis(runtime, row);
    if (self == nullptr) return {};

    // Path B: TDPet.GetName(0) / get_name / get_feature on the unboxed row.
    if (!feature && !has_rarity) {
        const auto* get_name = MethodOf(runtime, row, "GetName", 1);
        if (get_name != nullptr) {
            int32_t special = 0;
            void* args[]{&special};
            Object* text = nullptr;
            Object* exception = nullptr;
            if (runtime.Invoke(get_name, self, args, &text, &exception) && PlausibleObject(text)) {
                const auto name = ReadBoxedString(runtime, text);
                if (UsableDisplayName(name)) return name;
                if (sample.empty()) sample = "GetName=[" + name + "]";
            } else if (exception != nullptr && sample.empty()) {
                sample = "GetName " + ManagedText(runtime, exception);
            }
        }
    }

    const char* prop = feature ? "get_feature" : "get_name";
    if (const auto* getter = MethodOf(runtime, row, prop, 0)) {
        Object* lang = nullptr;
        Object* exception = nullptr;
        if (runtime.Invoke(getter, self, nullptr, &lang, &exception) && PlausibleObject(lang)) {
            long long lang_key = 0;
            Object* group = nullptr;
            ReadObject(runtime, lang, "group", group);
            runtime.ReadScalar(lang, "langKey", lang_key);
            auto name = LangText(runtime, lang);
            if (!UsableDisplayName(name)) {
                Object* use_group = PlausibleObject(group) ? group : group_object;
                name = LookupLang(runtime, get_lang_value, use_group, lang_key);
            }
            if (UsableDisplayName(name)) return name;
            if (sample.empty())
                sample = std::string(prop) + " langKey=" + std::to_string(lang_key) +
                         " group=" + (PlausibleObject(group) ? ReadBoxedString(runtime, group) : "-");
        } else if (exception != nullptr && sample.empty()) {
            sample = std::string(prop) + " " + ManagedText(runtime, exception);
        }
    }

    if (get_vstring == nullptr || row_offset <= 0) return {};
    int32_t column_name = 1;
    void* value_args[]{&row_offset, &column_name};
    Object* vstring = nullptr;
    Object* exception = nullptr;
    if (!runtime.Invoke(get_vstring, table, value_args, &vstring, &exception) || !PlausibleObject(vstring)) {
        if (sample.empty()) sample = exception != nullptr ? ManagedText(runtime, exception) : "GetVString fail";
        return {};
    }
    const auto* get_value = MethodOf(runtime, vstring, "get_value", 0);
    Object* key_text_object = nullptr;
    std::string key_text;
    Object* vs_this = ValueThis(runtime, vstring);
    if (get_value != nullptr && vs_this != nullptr &&
        runtime.Invoke(get_value, vs_this, nullptr, &key_text_object) && PlausibleObject(key_text_object))
        key_text = ReadBoxedString(runtime, key_text_object);
    std::string name;
    if (!key_text.empty()) {
        long long lang_key = std::strtoll(key_text.c_str(), nullptr, 10);
        name = LookupLang(runtime, get_lang_value, group_object, lang_key);
        if (!UsableDisplayName(name) && UsableDisplayName(key_text)) name = key_text;
    }
    if (!UsableDisplayName(name) && sample.empty())
        sample = "keyText=[" + key_text + "]";
    return UsableDisplayName(name) ? name : std::string{};
}

bool DumpTable(Context& runtime, const char* table_name, const char* file_name, bool feature, std::string& summary) {

    trial_kibo::DiagnosticLog diag(g_files, "dump");
    auto note = [&](const std::string& text) {
        if (diag) diag << table_name << " " << text << "\n" << std::flush;
    };
    std::string error;
    auto* table = TableInstance(runtime, table_name, error);
    if (table == nullptr) {
        summary = error;
        note(error);
        return false;
    }
    auto* table_class = runtime.Functions().il2cpp_object_get_class(table);
    const auto* get_count = ClosedMethod(runtime, table_class, "get_count", 0);
    int32_t count_value = -1;
    if (get_count != nullptr) InvokeI32(runtime, get_count, table, nullptr, count_value);
    int32_t row_count = -1;
    int32_t key_start = -1;
    int32_t data_start = -1;
    int32_t row_width = -1;
    ReadI32(runtime, table, "m_RowCount", row_count);
    ReadI32(runtime, table, "m_KeyStart", key_start);
    ReadI32(runtime, table, "m_DataStart", data_start);
    ReadI32(runtime, table, "m_DataRowWidth", row_width);
    Object* reader = nullptr;
    ReadObject(runtime, table, "m_DataR", reader);
    bool has_id_list = false;
    if (PlausibleObject(reader)) {
        const auto* get_has = MethodOf(runtime, reader, "get_hasIdList", 0);
        Object* boxed = nullptr;
        if (get_has != nullptr && runtime.Invoke(get_has, reader, nullptr, &boxed) && boxed != nullptr) {
            const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
            has_id_list = flag != nullptr && *flag != 0;
        }
    }
    note("count=" + std::to_string(count_value) + " rows=" + std::to_string(row_count) +
         " keyStart=" + std::to_string(key_start) + " dataStart=" + std::to_string(data_start) +
         " rowWidth=" + std::to_string(row_width) + " hasIdList=" + std::to_string(has_id_list ? 1 : 0) +
         " reader=" + std::string(PlausibleObject(reader) ? "yes" : "no"));
    std::vector<int32_t> keys;
    if (PlausibleObject(reader) && has_id_list && key_start > 0 && row_count > 0) {
        const auto* set_pos = MethodOf(runtime, reader, "SetCurPos", 1);
        const auto* get_pos = MethodOf(runtime, reader, "GetCurPos", 0);
        const auto* read_int = MethodOf(runtime, reader, "ReadInt", 0);
        int32_t saved = 0;
        if (get_pos != nullptr) InvokeI32(runtime, get_pos, reader, nullptr, saved);
        if (set_pos != nullptr && read_int != nullptr) {
            const int32_t limit = row_count < 20000 ? row_count : 20000;
            for (int32_t index = 0; index < limit; ++index) {
                int32_t position = key_start + index * static_cast<int32_t>(sizeof(int32_t));
                void* seek_args[]{&position};
                Object* exception = nullptr;
                if (!InvokeDone(runtime, set_pos, reader, seek_args, &exception)) break;
                int32_t key = 0;
                if (!InvokeI32(runtime, read_int, reader, nullptr, key)) break;
                keys.push_back(key);
            }
        }
        if (set_pos != nullptr) {
            void* restore_args[]{&saved};
            Object* ignored = nullptr;
            InvokeDone(runtime, set_pos, reader, restore_args, &ignored);
        }
    }
    if (keys.empty()) {
        Object* offsets = nullptr;
        if (ReadObject(runtime, table, "m_DataOffset", offsets) && PlausibleObject(offsets)) {
            int32_t count = 0;
            Object* entries = nullptr;
            if (ReadI32(runtime, offsets, "_count", count) && ReadObject(runtime, offsets, "_entries", entries) &&
                PlausibleObject(entries) && count > 0 && count <= 20000) {
                const auto header = runtime.ArrayElementBase();
                const auto entry_stride_1586 = runtime.EntryStride(entries, g_layout.narrow_size);
                for (int32_t row = 0; row < count && header != 0; ++row) {
                    const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_1586;
                    int32_t hash = 0;
                    int32_t key = 0;
                    if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash == -1 || !ReadI32Raw(runtime, entry + g_layout.key, &key)) continue;
                    keys.push_back(key);
                }
            }
        }
    }
    note("keys=" + std::to_string(keys.size()));
    if (keys.empty()) {
        summary = LocalizedStatus("status.no-table-keys", "{0} has no keys, rows={1}", {table_name, std::to_string(row_count)});
        return false;
    }
    const auto* get_data = ClosedMethod(runtime, table_class, "GetData", 1);
    if (get_data == nullptr) {
        summary = std::string(table_name) + Tr("trial.text-070", " has no usable GetData");
        note("getdata=none");
        return false;
    }
    const bool has_rarity = std::string(table_name).find("Dna") != std::string::npos;
    const auto* get_vstring = ClosedMethod(runtime, table_class, "GetVString", 2);
    const auto* get_int = ClosedMethod(runtime, table_class, "GetInt", 2);
    const char* group_name = feature ? "pet_feature" : (has_rarity ? "pet_dna" : "pet");
    auto* lang_class = runtime.FindClassAnyImage("Azur.Gameplay.Core.Table", "TableMgr");
    const auto* get_lang_value = lang_class != nullptr ? runtime.FindMethod(lang_class, "GetLangValue", 2) : nullptr;
    Object* group_object = RemapGroup(runtime, group_name);
    note(std::string("group=") + (PlausibleObject(group_object) ? ReadBoxedString(runtime, group_object) : "-") +
         " langApi=" + (get_lang_value ? "yes" : "no"));
    auto rows = nlohmann::json::array();
    int written = 0;
    int named = 0;
    int mismatched = 0;
    int samples = 0;
    int32_t column_id = 0;
    int32_t column_rarity = 2;
    for (const int32_t key : keys) {
        int32_t query = key;
        void* args[]{&query};
        Object* row = nullptr;
        Object* exception = nullptr;
        if (!runtime.Invoke(get_data, nullptr, args, &row, &exception) || !PlausibleObject(row)) continue;
        int32_t row_offset = 0;
        ReadI32(runtime, row, "rowOffset", row_offset);
        if (row_offset <= 0) continue;
        if (get_int != nullptr) {
            void* id_args[]{&row_offset, &column_id};
            int32_t real_id = 0;
            if (InvokeI32(runtime, get_int, table, id_args, real_id) && real_id != key) ++mismatched;
        }
        std::string sample;
        std::string name = ResolveRowName(runtime, row, table, reader, get_vstring, get_lang_value, group_object,
                                          feature, has_rarity, row_offset, sample);
        if (name.empty() && samples < 3) {
            note("sample id=" + std::to_string(key) + " " + (sample.empty() ? "empty" : sample));
            ++samples;
        }
        nlohmann::json exported{{"id", key}, {"name", name}};
        if (has_rarity) {
            int32_t rarity = 0;
            if (get_int != nullptr) {
                void* rarity_args[]{&row_offset, &column_rarity};
                InvokeI32(runtime, get_int, table, rarity_args, rarity);
            }
            exported["rarity"] = rarity;
        }
        rows.push_back(std::move(exported));
        ++written;
        if (!name.empty()) ++named;
        if (written >= 20000) break;
    }
    g_files.WriteTable(std::string(kOutDir) + "\\" + file_name, rows);
    note("written=" + std::to_string(written) + " named=" + std::to_string(named) +
         " idMismatch=" + std::to_string(mismatched));
    summary = LocalizedStatus("status.table-exported", "{0}: {1} rows, {2} named", {file_name, std::to_string(written), std::to_string(named)});
    return written > 0;
}

using ObjectNewFn = Object* (*)(Il2CppClass*);

Object* CallObjectNew(ObjectNewFn function, Il2CppClass* klass) {
    if (function == nullptr || klass == nullptr) return nullptr;
    __try {
        return function(klass);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

Object* NewObject(Context& runtime, Il2CppClass* klass, std::string& error) {
    auto* type = TypeObject(runtime, klass);
    if (klass == nullptr || type == nullptr) {
        error = Tr("trial.text-075", "Type unavailable");
        return nullptr;
    }
    const auto class_name = ClassName(runtime, klass);
    Object* exception = nullptr;
    Object* created = nullptr;
    std::string last_error;

    auto try_note = [&](const std::string& tag, Object* exc) {
        if (!last_error.empty()) last_error += " | ";
        last_error += tag;
        last_error += exc != nullptr ? ManagedText(runtime, exc) : Tr("trial.text-076", "Returned null");
    };

    // 1) ProtoFactory.Get(Type) — correct for ProtoPoolBase when the method is present.
    auto* factory = runtime.FindClassAnyImage("", "ProtoFactory");
    if (factory == nullptr) factory = runtime.FindClassAnyImage("Protocal", "ProtoFactory");
    if (factory == nullptr) factory = runtime.FindClassAnyImage("ProtoBuf", "ProtoFactory");
    const auto* pool_get = factory != nullptr
                               ? runtime.FindMethodBySignature(factory, "Get", {"System.Type"})
                               : nullptr;
    if (pool_get != nullptr) {
        void* pool_args[]{type};
        exception = nullptr;
        created = nullptr;
        if (runtime.Invoke(pool_get, nullptr, pool_args, &created, &exception) && PlausibleObject(created))
            return created;
        try_note("ProtoFactory.Get：", exception);
    }

    // 2) ProtoFactory.Get<T>() via reflection MakeGenericMethod.
    if (factory != nullptr) {
        auto* method_class = runtime.FindClassAnyImage("System.Reflection", "MethodInfo");
        auto* type_class = runtime.FindClassAnyImage("System", "Type");
        const auto* get_method = runtime.FindMethodBySignature(type_class, "GetMethod",
                                                               {"System.String", "System.Type[]"});
        const auto* empty_types = runtime.FindMethod(type_class, "get_EmptyTypes", 0);
        const auto* make_generic =
            method_class != nullptr
                ? runtime.FindMethodBySignature(method_class, "MakeGenericMethod", {"System.Type[]"})
                : nullptr;
        Object* factory_type = TypeObject(runtime, factory);
        Object* empty = nullptr;
        if (empty_types != nullptr) runtime.Invoke(empty_types, nullptr, nullptr, &empty);
        if (get_method != nullptr && make_generic != nullptr && PlausibleObject(factory_type) && PlausibleObject(empty)) {
            Object* name = runtime.Functions().il2cpp_string_new("Get");
            void* get_args[]{name, empty};
            Object* open = nullptr;
            exception = nullptr;
            if (runtime.Invoke(get_method, factory_type, get_args, &open, &exception) && PlausibleObject(open)) {
                auto* array_class = runtime.FindClassAnyImage("System", "Array");
                const auto* create_array =
                    runtime.FindMethodBySignature(array_class, "CreateInstance", {"System.Type", "System.Int32"});
                auto* type_of_type = TypeObject(runtime, type_class);
                int32_t one = 1;
                void* arr_args[]{type_of_type, &one};
                Object* type_array = nullptr;
                if (create_array != nullptr &&
                    runtime.Invoke(create_array, nullptr, arr_args, &type_array) && PlausibleObject(type_array)) {
                    const auto* set_value =
                        runtime.FindMethodBySignature(array_class, "SetValue", {"System.Object", "System.Int32"});
                    int32_t index = 0;
                    void* set_args[]{type, &index};
                    if (set_value != nullptr && InvokeDone(runtime, set_value, type_array, set_args, &exception)) {
                        void* make_args[]{type_array};
                        Object* closed = nullptr;
                        exception = nullptr;
                        if (runtime.Invoke(make_generic, open, make_args, &closed, &exception) && PlausibleObject(closed)) {
                            const auto* invoke = runtime.FindMethodBySignature(
                                method_class, "Invoke", {"System.Object", "System.Object[]"});
                            Object* null_obj = nullptr;
                            Object* null_args = nullptr;
                            void* invoke_args[]{null_obj, null_args};
                            created = nullptr;
                            exception = nullptr;
                            if (invoke != nullptr &&
                                runtime.Invoke(invoke, closed, invoke_args, &created, &exception) &&
                                PlausibleObject(created))
                                return created;
                            try_note("ProtoFactory.Get<T>：", exception);
                        } else {
                            try_note("MakeGenericMethod：", exception);
                        }
                    }
                }
            } else {
                try_note("Type.GetMethod(Get)：", exception);
            }
        }
    }

    // 3) Uninitialized object + .ctor — initializes readonly geneInfos lists.
    auto* formatter = runtime.FindClassAnyImage("System.Runtime.Serialization", "FormatterServices");
    const auto* uninit = formatter != nullptr
                             ? runtime.FindMethodBySignature(formatter, "GetUninitializedObject", {"System.Type"})
                             : nullptr;
    if (uninit != nullptr) {
        void* uninit_args[]{type};
        exception = nullptr;
        created = nullptr;
        if (runtime.Invoke(uninit, nullptr, uninit_args, &created, &exception) && PlausibleObject(created)) {
            const auto* ctor = runtime.FindMethod(klass, ".ctor", 0);
            if (ctor != nullptr) {
                Object* ctor_exc = nullptr;
                if (InvokeDone(runtime, ctor, created, nullptr, &ctor_exc)) return created;
                try_note("ctor：", ctor_exc);
            } else {
                return created;
            }
        } else {
            try_note("GetUninitializedObject：", exception);
        }
    }

    // 4) Activator.CreateInstance(Type, nonPublic) then the plain overload.
    auto* activator = runtime.FindClassAnyImage("System", "Activator");
    const auto* create_nonpublic = activator != nullptr
                                       ? runtime.FindMethodBySignature(activator, "CreateInstance",
                                                                       {"System.Type", "System.Boolean"})
                                       : nullptr;
    if (create_nonpublic != nullptr) {
        bool non_public = true;
        void* args[]{type, &non_public};
        exception = nullptr;
        created = nullptr;
        if (runtime.Invoke(create_nonpublic, nullptr, args, &created, &exception) && PlausibleObject(created))
            return created;
        try_note("Activator(nonPublic)：", exception);
    }
    const auto* create = activator != nullptr
                             ? runtime.FindMethodBySignature(activator, "CreateInstance", {"System.Type"})
                             : nullptr;
    if (create != nullptr) {
        void* args[]{type};
        exception = nullptr;
        created = nullptr;
        if (runtime.Invoke(create, nullptr, args, &created, &exception) && PlausibleObject(created)) return created;
        try_note("Activator：", exception);
    }

    const auto object_new = runtime.Extended().il2cpp_object_new;
    if (object_new != nullptr) {
        Object* allocated = CallObjectNew(object_new, klass);
        if (PlausibleObject(allocated)) {
            const auto* ctor = runtime.FindMethod(klass, ".ctor", 0);
            if (ctor == nullptr) return allocated;
            Object* ctor_exc = nullptr;
            if (InvokeDone(runtime, ctor, allocated, nullptr, &ctor_exc)) return allocated;
            try_note("object_new ctor：", ctor_exc);
        } else {
            try_note("il2cpp_object_new：", nullptr);
        }
    } else {
        try_note(Tr("trial.text-077", "il2cpp_object_new is not exported: "), nullptr);
    }

    error = class_name + Tr("trial.text-078", " could not be created") + (last_error.empty() ? "" : " " + last_error);
    return nullptr;
}

Object* CloneObject(Context& runtime, Object* source) {
    if (!PlausibleObject(source)) return nullptr;
    const auto* clone = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(source), "MemberwiseClone", 0);
    if (clone == nullptr) return nullptr;
    Object* copied = nullptr;
    Object* exception = nullptr;
    if (!runtime.Invoke(clone, source, nullptr, &copied, &exception) || !PlausibleObject(copied)) return nullptr;
    return copied;
}

void SpawnNote(const std::string& text);

template<class T>
bool WriteFieldRaw(Context& runtime, Object* object, const char* name, const T* value) {
    return runtime.WriteScalar(object, name, value);
}
bool WriteObjectField(Context& runtime, Object* object, const char* name, Object* value) {
    return runtime.WriteReference(object, name, value);
}

const MethodInfo* FindMethodParam(Context& runtime, Il2CppClass* klass, const char* name, const char* param_needle) {
    if (klass == nullptr || name == nullptr || runtime.Functions().il2cpp_class_get_methods == nullptr) return nullptr;
    void* iter = nullptr;
    while (const auto* method = runtime.Functions().il2cpp_class_get_methods(klass, &iter)) {
        const char* method_name = runtime.Functions().il2cpp_method_get_name(method);
        if (method_name == nullptr || std::strcmp(method_name, name) != 0) continue;
        if (runtime.Functions().il2cpp_method_get_param_count(method) != 1) continue;
        const auto* param = runtime.Functions().il2cpp_method_get_param(method, 0);
        if (param == nullptr) continue;
        if (runtime.TypeName(param).find(param_needle) != std::string::npos) return method;
    }
    return nullptr;
}

void DetachListField(Context& runtime, Object* clone, const char* name) {
    Object* list = nullptr;
    if (!ReadObject(runtime, clone, name, list) || !PlausibleObject(list)) return;
    Object* copy = CloneObject(runtime, list);
    if (!PlausibleObject(copy)) return;
    Object* items = nullptr;
    if (ReadObject(runtime, copy, "_items", items) && PlausibleObject(items)) {
        Object* items_copy = CloneObject(runtime, items);
        if (PlausibleObject(items_copy)) WriteObjectField(runtime, copy, "_items", items_copy);
    }
    int32_t zero = 0;
    WriteFieldRaw(runtime, copy, "_size", &zero);
    WriteObjectField(runtime, clone, name, copy);
}

const MethodInfo* ReferenceAdd(Context& runtime, Il2CppClass* klass, Object* item, bool dictionary) {
    const MethodInfo* found{};
    for (auto* owner = klass; owner; owner = runtime.Functions().il2cpp_class_get_parent(owner)) {
        void* iterator{};
        while (const auto* method = runtime.Functions().il2cpp_class_get_methods(owner, &iterator)) {
            const auto* name = runtime.Functions().il2cpp_method_get_name(method);
            if (!name || std::strcmp(name, "Add") != 0 ||
                runtime.Functions().il2cpp_method_get_param_count(method) != (dictionary ? 2u : 1u) ||
                runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != "System.Void") continue;
            std::uint32_t implementation{};
            if (runtime.Functions().il2cpp_method_get_flags(method, &implementation) & kFieldStatic) continue;
            if (dictionary && runtime.TypeName(runtime.Functions().il2cpp_method_get_param(method, 0)) != "System.UInt64") continue;
            const auto value = runtime.Describe(runtime.Functions().il2cpp_method_get_param(method, dictionary ? 1 : 0));
            if (value.kind != trial_kibo::StorageKind::Reference ||
                (item && !runtime.Functions().il2cpp_class_is_assignable_from(value.klass,
                    runtime.Functions().il2cpp_object_get_class(item)))) continue;
            if (found) return nullptr;
            found = method;
        }
        if (found) return found;
    }
    return nullptr;
}

bool ListAppend(Context& runtime, Object* list, Object* item) {
    if (!PlausibleObject(list) || !PlausibleObject(item)) return false;
    const auto* add = ReferenceAdd(runtime, runtime.Functions().il2cpp_object_get_class(list), item, false);
    Object* exception{};
    void* args[]{item};
    return add && InvokeDone(runtime, add, list, args, &exception);
}

bool DictionaryContains(Context& runtime, Object* dictionary, uint64_t key) {
    if (!PlausibleObject(dictionary)) return false;
    const auto* contains = runtime.FindMethodBySignature(runtime.Functions().il2cpp_object_get_class(dictionary),
        "ContainsKey", {"System.UInt64"});
    if (!contains || runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(contains)) != "System.Boolean") return false;
    void* args[]{&key};
    Object* result{};
    if (!runtime.Invoke(contains, dictionary, args, &result) || !result) return false;
    const auto type = runtime.Describe(runtime.Functions().il2cpp_class_get_type(runtime.Functions().il2cpp_object_get_class(result)));
    const auto* value = static_cast<const bool*>(runtime.Functions().il2cpp_object_unbox(result));
    return type.kind == trial_kibo::StorageKind::Boolean && type.size == sizeof(bool) && value && *value;
}

bool DictionaryAppend(Context& runtime, Object* dictionary, uint64_t key, Object* value) {
    if (!PlausibleObject(dictionary) || !PlausibleObject(value)) return false;
    const auto* add = ReferenceAdd(runtime, runtime.Functions().il2cpp_object_get_class(dictionary), value, true);
    Object* exception{};
    void* args[]{&key, value};
    // The managed implementation owns hashing, resizing, free lists and GC write barriers.
    return add && InvokeDone(runtime, add, dictionary, args, &exception);
}

ObjectNewFn ObjectAllocator(Context& runtime) {
    return runtime.Extended().il2cpp_object_new;
}

Object* NewPetData(Context& runtime, uint64_t guid, std::string& error) {
    auto* klass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "PetData");
    if (klass == nullptr) {
        error = Tr("trial.text-079", "PetData not found");
        return nullptr;
    }
    Object* pet = CallObjectNew(ObjectAllocator(runtime), klass);
    if (!PlausibleObject(pet)) {
        error = Tr("trial.text-080", "PetData allocation failed");
        return nullptr;
    }
    const auto* ctor = runtime.FindMethodBySignature(klass, ".ctor", {"System.UInt64"});
    SpawnNote(std::string("pet-ctor=") + (ctor != nullptr ? "y" : "n"));
    if (ctor == nullptr) {
        error = Tr("trial.text-081", "PetData.ctor(ulong) not found");
        return nullptr;
    }
    Object* exception = nullptr;
    void* args[]{&guid};
    if (!InvokeDone(runtime, ctor, pet, args, &exception)) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-082", "PetData construction failed");
        SpawnNote("FAIL pet-ctor: " + error);
        return nullptr;
    }
    SpawnNote("pet-ctor=ok");
    return pet;
}

bool AddOwnedGene(Context& runtime, Object* list, const Gene& gene) {
    if (!PlausibleObject(list)) return false;
    auto* gene_class = runtime.FindClassAnyImage("Lens.Gameplay.UI", "CNewGeneInfo");
    std::string gene_error;
    Object* item = gene_class != nullptr ? NewObject(runtime, gene_class, gene_error) : nullptr;
    if (!PlausibleObject(item)) {
        SpawnNote("gene-new-fail " + gene_error);
        return false;
    }
    uint32_t id = gene.id;
    uint32_t gene_level = gene.level;
    uint32_t pos = gene.pos;
    if (!WriteFieldRaw(runtime, item, "geneId", &id) || !WriteFieldRaw(runtime, item, "geneLv", &gene_level) ||
        !WriteFieldRaw(runtime, item, "pos", &pos)) {
        SpawnNote("gene-field-fail " + std::to_string(id));
        return false;
    }
    const auto* add = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(list), "Add", 1);
    Object* exception = nullptr;
    void* add_args[]{item};
    if (add == nullptr || !InvokeDone(runtime, add, list, add_args, &exception)) {
        SpawnNote("gene-add-fail " + std::to_string(id));
        return false;
    }
    return true;
}

bool DictionaryHasU32(Context& runtime, Object* dictionary, uint32_t key) {
    int32_t count = 0;
    Object* entries = nullptr;
    if (!ReadI32(runtime, dictionary, "_count", count) || !ReadObject(runtime, dictionary, "_entries", entries) ||
        !PlausibleObject(entries) || count <= 0)
        return false;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return false;
    const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
    const auto entry_stride_2017 = runtime.EntryStride(entries, g_layout.wide_size);
    for (int32_t row = 0; row < limit; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_2017;
        int32_t hash = 0;
        int32_t existing = 0;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash < 0 || !ReadI32Raw(runtime, entry + g_layout.key, &existing)) continue;
        if (static_cast<uint32_t>(existing) == key) return true;
    }
    return false;
}

bool DictionaryFirstObject(Context& runtime, Object* dictionary, uint32_t& key, Object*& value) {
    int32_t count = 0;
    Object* entries = nullptr;
    if (!ReadI32(runtime, dictionary, "_count", count) || !ReadObject(runtime, dictionary, "_entries", entries) ||
        !PlausibleObject(entries) || count <= 0)
        return false;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return false;
    const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
    const auto entry_stride_2036 = runtime.EntryStride(entries, g_layout.wide_size);
    for (int32_t row = 0; row < limit; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_2036;
        int32_t hash = 0;
        int32_t existing = 0;
        Object* found = nullptr;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash < 0 || !ReadI32Raw(runtime, entry + g_layout.key, &existing) ||
            !ReadPointer(runtime, entry + g_layout.wide_value, &found) || !PlausibleObject(found))
            continue;
        key = static_cast<uint32_t>(existing);
        value = found;
        return true;
    }
    return false;
}

bool DictionaryFindObject(Context& runtime, Object* dictionary, uint32_t key, Object*& value) {
    int32_t count = 0;
    Object* entries = nullptr;
    if (!ReadI32(runtime, dictionary, "_count", count) || !ReadObject(runtime, dictionary, "_entries", entries) ||
        !PlausibleObject(entries) || count <= 0)
        return false;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return false;
    const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
    const auto entry_stride_2060 = runtime.EntryStride(entries, g_layout.wide_size);
    for (int32_t row = 0; row < limit; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_2060;
        int32_t hash = 0;
        int32_t existing = 0;
        Object* found = nullptr;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash < 0 || !ReadI32Raw(runtime, entry + g_layout.key, &existing) ||
            static_cast<uint32_t>(existing) != key ||
            !ReadPointer(runtime, entry + g_layout.wide_value, &found) || !PlausibleObject(found))
            continue;
        value = found;
        return true;
    }
    return false;
}

Object* DictionaryValue(Context& runtime, Object* container) {
    if (!PlausibleObject(container)) return nullptr;
    const auto name = ClassName(runtime, runtime.Functions().il2cpp_object_get_class(container));
    if (name.find("Dictionary") != std::string::npos && name.find("Observable") == std::string::npos) return container;
    Object* value = nullptr;
    if (ReadObject(runtime, container, "_value", value) && PlausibleObject(value)) return value;
    return nullptr;
}

bool PublishPet(Context& runtime, Object* dictionary, uint64_t guid, Object* pet, std::string& error) {
    if (!PlausibleObject(dictionary)) return false;
    if (DictionaryContains(runtime, dictionary, guid)) {
        error = Tr("trial.text-086", "GUID already exists; original kibo retained");
        SpawnNote("FAIL dict-exists");
        return false;
    }
    auto* dict_class = runtime.Functions().il2cpp_object_get_class(dictionary);
    const auto* put = runtime.FindMethod(dict_class, "Add", 2);
    if (put == nullptr) put = runtime.FindMethod(dict_class, "set_Item", 2);
    Object* exception = nullptr;
    // Reference type parameter in il2cpp_runtime_invoke must pass Object* directly, NOT &pet (stack address!).
    void* put_args[]{&guid, pet};
    if (put == nullptr || !InvokeDone(runtime, put, dictionary, put_args, &exception)) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-087", "Inventory dictionary write failed");
        SpawnNote("FAIL dict: " + error);
        return false;
    }
    return true;
}

Object* FindOwnedPetObject(Context& runtime, uint64_t guid);

Object* NewLike(Context& runtime, Object* sample) {
    if (!PlausibleObject(sample)) return nullptr;
    auto* klass = runtime.Functions().il2cpp_object_get_class(sample);
    Object* created = CallObjectNew(ObjectAllocator(runtime), klass);
    if (!PlausibleObject(created)) return nullptr;
    if (const auto* ctor = runtime.FindMethod(klass, ".ctor", 0)) {
        Object* exception = nullptr;
        if (!InvokeDone(runtime, ctor, created, nullptr, &exception)) return nullptr;
    }
    return created;
}

Object* PetRow(Context& runtime, int32_t config_id) {
    std::string error;
    auto* table = TableInstance(runtime, "TDPetTable", error);
    if (table == nullptr) {
        SpawnNote("pet-row " + error);
        return nullptr;
    }
    const auto* get_data = MethodOf(runtime, table, "GetData", 1);
    if (get_data == nullptr) get_data = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(table), "GetData", 1);
    if (get_data == nullptr) {
        SpawnNote("pet-row no GetData");
        return nullptr;
    }
    void* args[]{&config_id};
    Object* row = nullptr;
    Object* exception = nullptr;
    if (!runtime.Invoke(get_data, nullptr, args, &row, &exception) || !PlausibleObject(row)) {
        SpawnNote("pet-row miss " + std::to_string(config_id));
        return nullptr;
    }
    return row;
}

int CopyIntFloatAttrs(Context& runtime, Object* source, Object* target) {
    int32_t count = 0;
    Object* entries = nullptr;
    if (!ReadI32(runtime, source, "_count", count) || !ReadObject(runtime, source, "_entries", entries) ||
        !PlausibleObject(entries) || count <= 0)
        return 0;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return 0;
    const auto* add = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(target), "Add", 2);
    if (add == nullptr) return 0;
    const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
    int copied = 0;
    const auto entry_stride_2533 = runtime.EntryStride(entries, g_layout.narrow_size);
    for (int32_t row = 0; row < limit; ++row) {
        const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_2533;
        int32_t hash = 0;
        int32_t id = 0;
        float base = 0;
        if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash < 0 || !ReadI32Raw(runtime, entry + g_layout.key, &id) || !ReadF32Raw(runtime, entry + g_layout.narrow_value, &base))
            continue;
        struct AttrPack {
            int32_t id;
            float base_value;
            float extra_value;
            float percent;
        } pack{id, base, 0.f, 0.f};
        Object* exception = nullptr;
        void* args[]{&id, &pack};
        if (InvokeDone(runtime, add, target, args, &exception)) ++copied;
    }
    return copied;
}

int CopySkillGroups(Context& runtime, Object* groups, Object* skill_list, Object* skill_dict, Il2CppClass* info_class,
                    Il2CppClass* skill_class, uint32_t skill_type) {
    int32_t count = 0;
    Object* items = nullptr;
    if (!ReadI32(runtime, groups, "_size", count) || count <= 0 || !ReadObject(runtime, groups, "_items", items) ||
        !PlausibleObject(items))
        return 0;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return 0;
    const auto* add_info = PlausibleObject(skill_list)
                               ? runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(skill_list), "Add", 1)
                               : nullptr;
    const auto* add_skill = PlausibleObject(skill_dict)
                                ? runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(skill_dict), "Add", 2)
                                : nullptr;
    int copied = 0;
    const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(items)));
    for (int32_t index = 0; index < limit; ++index) {
        Object* inner = nullptr;
        if (!ReadPointer(runtime, reinterpret_cast<std::uintptr_t>(items) + header + static_cast<std::size_t>(index) * sizeof(void*),
                         &inner) ||
            !PlausibleObject(inner))
            continue;
        int32_t size = 0;
        Object* numbers = nullptr;
        if (!ReadI32(runtime, inner, "_size", size) || size <= 0 || !ReadObject(runtime, inner, "_items", numbers) ||
            !PlausibleObject(numbers))
            continue;
        const auto number_header = runtime.ArrayElementBase();
        if (number_header == 0) continue;
        auto read_at = [&](int32_t slot) {
            int32_t value = 0;
            ReadI32Raw(runtime, reinterpret_cast<std::uintptr_t>(numbers) + number_header + static_cast<std::size_t>(slot) * 4, &value);
            return value;
        };
        int32_t raw[8]{};
        const int32_t nraw = std::min(size, 8);
        int32_t skill_id = 0;
        int32_t skill_level = 1;
        int32_t skill_slot = index;
        for (int32_t n = 0; n < nraw; ++n) raw[n] = read_at(n);
        if (nraw >= 3 && raw[1] > 1000) {
            // Verified against live petItem.skills: tuple is [skill_slot, skill_id, skill_lv].
            skill_slot = raw[0];
            skill_id = raw[1];
            skill_level = raw[2] > 0 ? raw[2] : 1;
        } else {
            for (int32_t n = 0; n < nraw; ++n) {
                if (raw[n] > skill_id) skill_id = raw[n];
            }
            for (int32_t n = 0; n < nraw; ++n) {
                if (raw[n] == skill_id) continue;
                if (raw[n] > 0 && raw[n] < 100) skill_level = raw[n];
                else if (raw[n] >= 0 && raw[n] < 1000) skill_slot = raw[n];
            }
        }
        if (copied == 0) {
            std::string raw_text;
            for (int32_t n = 0; n < nraw; ++n) {
                if (n != 0) raw_text += ',';
                raw_text += std::to_string(raw[n]);
            }
            SpawnNote("skill-raw [" + raw_text + "] id=" + std::to_string(skill_id) +
                      " lv=" + std::to_string(skill_level) + " slot=" + std::to_string(skill_slot));
        }
        if (PlausibleObject(skill_list) && add_info != nullptr && info_class != nullptr) {
            std::string error;
            Object* info = NewObject(runtime, info_class, error);
            if (PlausibleObject(info)) {
                uint32_t id = static_cast<uint32_t>(skill_id);
                uint32_t level = static_cast<uint32_t>(skill_level < 1 ? 1 : skill_level);
                uint32_t slot = static_cast<uint32_t>(skill_slot);
                uint32_t type = skill_type;
                const auto* set_id = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillId", 1);
                const auto* set_level = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillLv", 1);
                const auto* set_slot = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillSlot", 1);
                const auto* set_type = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetType", 1);
                Object* exception = nullptr;
                void* id_args[]{&id};
                void* level_args[]{&level};
                void* slot_args[]{&slot};
                void* type_args[]{&type};
                if (set_id && set_level && set_slot &&
                    InvokeDone(runtime, set_id, info, id_args, &exception) &&
                    InvokeDone(runtime, set_level, info, level_args, &exception) &&
                    InvokeDone(runtime, set_slot, info, slot_args, &exception)) {
                    if (set_type) InvokeDone(runtime, set_type, info, type_args, &exception);
                    void* add_args[]{info};
                    if (InvokeDone(runtime, add_info, skill_list, add_args, &exception)) ++copied;
                }
            }
        }
        if (PlausibleObject(skill_dict) && add_skill != nullptr && skill_class != nullptr) {
            Object* skill = CallObjectNew(ObjectAllocator(runtime), skill_class);
            if (PlausibleObject(skill)) {
                if (const auto* ctor = runtime.FindMethod(skill_class, ".ctor", 0)) {
                    Object* exception = nullptr;
                    InvokeDone(runtime, ctor, skill, nullptr, &exception);
                }
                int32_t id = skill_id;
                int32_t level = skill_level < 1 ? 1 : skill_level;
                int32_t slot = skill_slot;
                int32_t type = static_cast<int32_t>(skill_type);
                WriteFieldRaw(runtime, skill, "skillId", &id);
                WriteFieldRaw(runtime, skill, "level", &level);
                WriteFieldRaw(runtime, skill, "skillSlot", &slot);
                WriteFieldRaw(runtime, skill, "type", &type);
                Object* exception = nullptr;
                void* add_args[]{&id, skill};
                InvokeDone(runtime, add_skill, skill_dict, add_args, &exception);
            }
        }
    }
    return copied;
}

int CollectPairs(Context& runtime, Object* source, std::unordered_map<int32_t, float>* floats,
                  std::unordered_map<int32_t, int32_t>* ints) {
    if (!PlausibleObject(source)) return 0;
    int32_t declared = 0;
    if (!ReadI32(runtime, source, "_count", declared) || declared <= 0 || declared > 48) return 0;
    const auto* get_enum = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(source), "GetEnumerator", 0);
    Object* enumerator = nullptr;
    if (get_enum == nullptr || !runtime.Invoke(get_enum, source, nullptr, &enumerator) || !PlausibleObject(enumerator))
        return 0;
    auto* enum_class = runtime.Functions().il2cpp_object_get_class(enumerator);
    auto* receiver = ValueThis(runtime, enumerator);
    const auto* move = runtime.FindMethod(enum_class, "MoveNext", 0);
    const auto* current = runtime.FindMethod(enum_class, "get_Current", 0);
    if (move == nullptr || current == nullptr) return 0;
    int copied = 0;
    for (int32_t guard = 0; guard < declared; ++guard) {
        Object* boxed = nullptr;
        if (!runtime.Invoke(move, receiver, nullptr, &boxed) || boxed == nullptr) break;
        const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
        if (flag == nullptr || *flag == 0) break;
        Object* pair = nullptr;
        if (!runtime.Invoke(current, receiver, nullptr, &pair) || !PlausibleObject(pair)) break;
        int32_t key = 0;
        if (!ReadI32(runtime, pair, "key", key)) continue;
        if (key <= 0 || key > 100000) continue;
        if (floats != nullptr) {
            float value = 0;
            if (!runtime.ReadScalar(pair, "value", value)) continue;
            if (value < 0.f || value > 1000000.f) continue;
            (*floats)[key] = value;
        }
        if (ints != nullptr) {
            int32_t value = 0;
            if (!runtime.ReadScalar(pair, "value", value)) continue;
            (*ints)[key] = value;
        }
        ++copied;
    }
    return copied;
}

int WriteAttrs(Context& runtime, Object* target, const std::unordered_map<int32_t, float>& base,
               const std::unordered_map<int32_t, float>& growth, uint32_t level, uint32_t attr_value) {
    const auto* add = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(target), "Add", 2);
    const auto* set_item = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(target), "set_Item", 2);
    if (add == nullptr && set_item == nullptr) return 0;
    std::unordered_map<int32_t, float> ids = base;
    for (const auto& item : growth) ids.emplace(item.first, 0.f);
    const float steps = level > 0 ? static_cast<float>(level - 1) : 0.f;
    int copied = 0;
    for (const auto& item : ids) {
        const float table_base = item.second;
        const float grown = growth.count(item.first) ? growth.at(item.first) : 0.f;
        const float chosen = attr_value > 0 ? static_cast<float>(attr_value) : table_base;
        struct AttrPack {
            int32_t id;
            float base_value;
            float extra_value;
            float percent;
        } pack{item.first, chosen, grown * steps, 0.f};
        int32_t id = item.first;
        Object* exception = nullptr;
        void* args[]{&id, &pack};
        if ((add != nullptr && InvokeDone(runtime, add, target, args, &exception)) ||
            (set_item != nullptr && InvokeDone(runtime, set_item, target, args, &exception)))
            ++copied;
    }
    return copied;
}

int CopyIntIntSkills(Context& runtime, const std::unordered_map<int32_t, int32_t>& pairs, Object* skill_list,
                     Object* skill_dict, Il2CppClass* info_class, Il2CppClass* skill_class, uint32_t skill_type) {
    int copied = 0;
    for (const auto& item : pairs) {
        const bool value_is_id = item.first < 1000 && item.second > 1000;
        const int32_t skill_id = value_is_id ? item.second : item.first;
        const int32_t skill_level = value_is_id ? 1 : (item.second < 1 ? 1 : item.second);
        const int32_t skill_slot = value_is_id ? item.first : static_cast<int32_t>(copied);
        if (PlausibleObject(skill_list) && info_class != nullptr) {
            std::string error;
            Object* info = NewObject(runtime, info_class, error);
            if (PlausibleObject(info)) {
                uint32_t id = static_cast<uint32_t>(skill_id);
                uint32_t level = static_cast<uint32_t>(skill_level);
                uint32_t slot = static_cast<uint32_t>(skill_slot);
                const auto* set_id = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillId", 1);
                const auto* set_level = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillLv", 1);
                const auto* set_slot = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetSkillSlot", 1);
                const auto* set_type = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(info), "SetType", 1);
                const auto* add_info = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(skill_list), "Add", 1);
                Object* exception = nullptr;
                void* id_args[]{&id};
                void* level_args[]{&level};
                void* slot_args[]{&slot};
                void* type_args[]{&skill_type};
                if (set_id && set_level && set_slot && add_info &&
                    InvokeDone(runtime, set_id, info, id_args, &exception) &&
                    InvokeDone(runtime, set_level, info, level_args, &exception) &&
                    InvokeDone(runtime, set_slot, info, slot_args, &exception)) {
                    if (set_type) InvokeDone(runtime, set_type, info, type_args, &exception);
                    void* add_args[]{info};
                    if (InvokeDone(runtime, add_info, skill_list, add_args, &exception)) ++copied;
                }
            }
        }
        if (PlausibleObject(skill_dict) && skill_class != nullptr) {
            Object* skill = CallObjectNew(ObjectAllocator(runtime), skill_class);
            if (PlausibleObject(skill)) {
                if (const auto* ctor = runtime.FindMethod(skill_class, ".ctor", 0)) {
                    Object* exception = nullptr;
                    InvokeDone(runtime, ctor, skill, nullptr, &exception);
                }
                int32_t id = skill_id;
                int32_t level = skill_level;
                int32_t slot = skill_slot;
                int32_t type = static_cast<int32_t>(skill_type);
                WriteFieldRaw(runtime, skill, "skillId", &id);
                WriteFieldRaw(runtime, skill, "level", &level);
                WriteFieldRaw(runtime, skill, "skillSlot", &slot);
                WriteFieldRaw(runtime, skill, "type", &type);
                const auto* set_item = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(skill_dict), "set_Item", 2);
                Object* exception = nullptr;
                void* args[]{&id, skill};
                if (set_item != nullptr) InvokeDone(runtime, set_item, skill_dict, args, &exception);
            }
        }
    }
    return copied;
}

bool FillSpeciesCombat(Context& runtime, Object* seed_pet, Object* pet, int32_t config_id, uint32_t level,
                       uint32_t attr_value) {
    Object* row = PetRow(runtime, config_id);
    Object* self = ValueThis(runtime, row);
    if (self == nullptr) {
        SpawnNote("combat-row-missing");
        return false;
    }
    auto call = [&](const char* name) {
        const auto* method = MethodOf(runtime, row, name, 0);
        Object* result = nullptr;
        Object* exception = nullptr;
        if (method == nullptr || !runtime.Invoke(method, self, nullptr, &result, &exception) || !PlausibleObject(result))
            return static_cast<Object*>(nullptr);
        return result;
    };
    Object* base_attrs = call("GetBaseAttribute");
    Object* kibo_attrs = call("GetKiboBaseAttribute");
    Object* growth_attrs = call("GetGrowthAttribute");
    std::unordered_map<int32_t, float> base;
    std::unordered_map<int32_t, float> growth;
    const int base_n = CollectPairs(runtime, base_attrs, &base, nullptr);
    const int kibo_n = CollectPairs(runtime, kibo_attrs, &base, nullptr);
    const int growth_n = CollectPairs(runtime, growth_attrs, &growth, nullptr);
    SpawnNote("attr-src base=" + std::to_string(base_n) + " kibo=" + std::to_string(kibo_n) +
              " growth=" + std::to_string(growth_n));
    auto read_attr_text = [&](const char* getter, std::unordered_map<int32_t, float>& dest) {
        const auto* method = MethodOf(runtime, row, getter, 0);
        Object* text = nullptr;
        Object* exception = nullptr;
        if (method == nullptr || !runtime.Invoke(method, self, nullptr, &text, &exception) || !PlausibleObject(text))
            return;
        const auto raw = runtime.ReadString(text).value_or("");
        if (raw.empty()) return;
        SpawnNote(std::string(getter) + "=" + raw.substr(0, 80));
        std::string token;
        auto flush = [&](const std::string& part) {
            const auto sep = part.find_first_of("#:=,");
            if (sep == std::string::npos || sep == 0) return;
            const int32_t id = std::atoi(part.c_str());
            char* end = nullptr;
            const float value = std::strtof(part.c_str() + sep + 1, &end);
            if (id > 0 && id < 100000 && end != part.c_str() + sep + 1) dest[id] = value;
        };
        for (char ch : raw) {
            if (ch == '|' || ch == ';' || ch == '\n') {
                if (!token.empty()) flush(token);
                token.clear();
            } else if (ch != ' ') {
                token.push_back(ch);
            }
        }
        if (!token.empty()) flush(token);
        if (!dest.empty()) return;
        std::vector<double> numbers;
        std::string piece;
        auto push_piece = [&]() {
            if (piece.empty()) return;
            char* end = nullptr;
            const double number = std::strtod(piece.c_str(), &end);
            if (end != piece.c_str()) numbers.push_back(number);
            piece.clear();
        };
        for (char ch : raw) {
            if ((ch >= '0' && ch <= '9') || ch == '.' || ch == '-') piece.push_back(ch);
            else push_piece();
        }
        push_piece();
        for (size_t i = 0; i + 1 < numbers.size(); i += 2) {
            const int32_t id = static_cast<int32_t>(numbers[i]);
            if (id > 0 && id < 100000) dest[id] = static_cast<float>(numbers[i + 1]);
        }
    };
    if (base.empty()) {
        read_attr_text("get_baseAttribute", base);
        read_attr_text("get_kiboBaseAttribute", base);
    }
    if (growth.empty()) read_attr_text("get_growthAttribute", growth);

    Object* seed_attrs = nullptr;
    Object* seed_skills = nullptr;
    Object* seed_inherent = nullptr;
    if (PlausibleObject(seed_pet)) {
        ReadObject(runtime, seed_pet, "attrDict", seed_attrs);
        ReadObject(runtime, seed_pet, "skills", seed_skills);
        ReadObject(runtime, seed_pet, "inherentSkills", seed_inherent);
    }
    Object* attr_dict = NewLike(runtime, seed_attrs);
    Object* skill_list = NewLike(runtime, seed_skills);
    Object* inherent = NewLike(runtime, seed_inherent);
    if (!PlausibleObject(attr_dict) || !PlausibleObject(skill_list) || !PlausibleObject(inherent)) {
        SpawnNote("combat-container-missing");
        return false;
    }
    WriteObjectField(runtime, pet, "attrDict", attr_dict);
    WriteObjectField(runtime, pet, "skills", skill_list);
    WriteObjectField(runtime, pet, "inherentSkills", inherent);
    for (const char* field : {"geneSkills", "mountSkills", "petSlotInfo", "geneAttrDict", "nonGeneAttrDict", "localAttrDict"}) {
        Object* sample = nullptr;
        if (PlausibleObject(seed_pet)) ReadObject(runtime, seed_pet, field, sample);
        Object* empty = NewLike(runtime, sample);
        if (PlausibleObject(empty)) WriteObjectField(runtime, pet, field, empty);
    }
    if (base.empty() && attr_value > 0 && PlausibleObject(seed_attrs)) {
        std::unordered_map<int32_t, int32_t> seed_ids;
        CollectPairs(runtime, seed_attrs, nullptr, &seed_ids);
        for (const auto& item : seed_ids) base.emplace(item.first, static_cast<float>(attr_value));
    }
    const int attrs = WriteAttrs(runtime, attr_dict, base, growth, level, attr_value);
    auto* info_class = runtime.FindClassAnyImage("Protocal.Cs", "PetSkillInfo");
    auto* skill_class = runtime.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "SkillInfo");
    if (skill_class == nullptr) skill_class = runtime.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld.InjectData", "SkillInfo");
    Object* mount = nullptr;
    ReadObject(runtime, pet, "mountSkills", mount);
    int skills = 0;
    std::string skill_note = "skills";
    auto take_groups = [&](const char* name, Object* groups, Object* dict, uint32_t type) {
        const int n = PlausibleObject(groups) ? CopySkillGroups(runtime, groups, skill_list, dict, info_class, skill_class, type) : 0;
        skill_note += std::string(" ") + name + "=" + std::to_string(n);
        skills += n;
    };
    auto take_dict = [&](const char* name, Object* source, Object* dict, uint32_t type) {
        std::unordered_map<int32_t, int32_t> pairs;
        CollectPairs(runtime, source, nullptr, &pairs);
        const int n = CopyIntIntSkills(runtime, pairs, skill_list, dict, info_class, skill_class, type);
        skill_note += std::string(" ") + name + "=" + std::to_string(n);
        skills += n;
    };
    take_groups("list", call("GetSkillList"), inherent, 0);
    take_groups("kibo", call("GetKiBoSkillList"), mount != nullptr ? mount : inherent, 1);
    take_groups("sign", call("GetSignatureSkillList"), inherent, 2);
    take_groups("blink", call("GetBlinkSkillList"), inherent, 3);
    take_groups("rprop", call("GetRPropertySkillList"), inherent, 4);
    take_dict("fixed", call("GetFixedSkillList"), inherent, 5);
    take_dict("break", call("GetBreakSkillList"), inherent, 6);
    take_dict("bprop", call("GetBPropertySkillList"), inherent, 7);
    take_dict("fprop", call("GetFPropertySkillList"), inherent, 8);
    take_dict("kibob", call("GetKiBoBPropertySkillList"), mount != nullptr ? mount : inherent, 9);
    SpawnNote(skill_note);
    SpawnNote("combat attr=" + std::to_string(attrs) + " value=" + std::to_string(attr_value) +
              " level=" + std::to_string(level) + " skill=" + std::to_string(skills));
    if (attrs > 48) {
        SpawnNote("attr-illegal");
        return false;
    }
    return attrs > 0 && skills > 0 && skills <= 64;
}

#include "native_store.hpp"
#include "native_objects.hpp"

bool RemoveFromPetStore(Context& runtime, const std::vector<uint64_t>& guids, bool uninstall_guard = false);

bool DictionaryRemoveU64(Context& runtime, Object* dictionary, uint64_t key) {
    if (!PlausibleObject(dictionary)) return false;
    auto* dict_class = runtime.Functions().il2cpp_object_get_class(dictionary);
    const auto* remove = runtime.FindMethod(dict_class, "Remove", 1);
    Object* exception = nullptr;
    void* args[]{&key};
    return remove != nullptr && InvokeDone(runtime, remove, dictionary, args, &exception);
}

bool SetFieldViaReflection(Context& runtime, Object* target, const char* field_name, Object* value) {
    if (!PlausibleObject(target) || value == nullptr) return false;
    auto* target_class = runtime.Functions().il2cpp_object_get_class(target);
    auto* type = TypeObject(runtime, target_class);
    if (!PlausibleObject(type)) return false;
    auto* type_class = runtime.Functions().il2cpp_object_get_class(type);
    const auto* get_field = runtime.FindMethod(type_class, "GetField", 2);
    if (get_field == nullptr) return false;
    Object* name = runtime.Functions().il2cpp_string_new(field_name);
    int32_t binding = 36;  // BindingFlags.Instance | NonPublic
    void* field_args[]{name, &binding};
    Object* field = nullptr;
    Object* exception = nullptr;
    if (!runtime.Invoke(get_field, type, field_args, &field, &exception) || !PlausibleObject(field)) return false;
    const auto* set_value = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(field), "SetValue", 2);
    if (set_value == nullptr) return false;
    void* set_args[]{target, value};
    return InvokeDone(runtime, set_value, field, set_args, &exception);
}

Object* FindOwnedPetObject(Context& runtime, uint64_t guid) {
    std::string error;
    auto* store = PetStore(runtime, error);
    if (store == nullptr) return nullptr;
    for (const char* dict_name : {"ownPetDic", "petDic"}) {
        Object* dictionary = nullptr;
        ReadObject(runtime, store, dict_name, dictionary);
        if (!PlausibleObject(dictionary)) continue;
        int32_t count = 0;
        Object* entries = nullptr;
        if (!ReadI32(runtime, dictionary, "_count", count) || !ReadObject(runtime, dictionary, "_entries", entries) ||
            !PlausibleObject(entries) || count <= 0 || count > 20000)
            continue;
        const auto header = runtime.ArrayElementBase();
        if (header == 0) continue;
        const auto entry_stride_3414 = runtime.EntryStride(entries, g_layout.wide_size);
        for (int32_t row = 0; row < count; ++row) {
            const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_3414;
            int32_t hash = 0;
            uint64_t key = 0;
            Object* value = nullptr;
            if (!ReadI32Raw(runtime, entry + g_layout.hash, &hash) || hash == -1 || !ReadU64Raw(runtime, entry + g_layout.key, &key) ||
                !ReadPointer(runtime, entry + g_layout.wide_value, &value) || !PlausibleObject(value))
                continue;
            if (key == guid) return value;
        }
    }
    return nullptr;
}

Object* ListFirstElement(Context& runtime, Object* list) {
    if (!PlausibleObject(list)) return nullptr;
    int32_t size = 0;
    Object* items = nullptr;
    if (!ReadI32(runtime, list, "_size", size) || size <= 0 || !ReadObject(runtime, list, "_items", items) ||
        !PlausibleObject(items))
        return nullptr;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return nullptr;
    Object* first = nullptr;
    if (!ReadPointer(runtime, reinterpret_cast<std::uintptr_t>(items) + header, &first) || !PlausibleObject(first)) return nullptr;
    return first;
}

Object* NewList(Context& runtime, Il2CppClass* element, std::string& error) {
    auto* list_def = runtime.FindClassAnyImage("System.Collections.Generic", "List`1");
    auto* array_class = runtime.FindClassAnyImage("System", "Array");
    auto* type_class = runtime.FindClassAnyImage("System", "Type");
    const auto* make = runtime.FindMethod(type_class, "MakeGenericType", 1);
    const auto* create_array = runtime.FindMethodBySignature(array_class, "CreateInstance", {"System.Type", "System.Int32"});
    if (list_def == nullptr || make == nullptr || create_array == nullptr) {
        error = Tr("trial.text-095", "Cannot create List<PetbaseInfo>");
        return nullptr;
    }
    auto* type_of_type = TypeObject(runtime, type_class);
    int32_t length = 1;
    void* array_args[]{type_of_type, &length};
    Object* array = nullptr;
    if (!runtime.Invoke(create_array, nullptr, array_args, &array) || array == nullptr) {
        error = Tr("trial.text-096", "Type array creation failed");
        return nullptr;
    }
    const auto* set_value = runtime.FindMethodBySignature(array_class, "SetValue", {"System.Object", "System.Int32"});
    auto* element_type = TypeObject(runtime, element);
    int32_t index = 0;
    void* set_args[]{element_type, &index};
    Object* exception = nullptr;
    if (set_value == nullptr || !InvokeDone(runtime, set_value, array, set_args, &exception)) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-097", "Type array write failed");
        return nullptr;
    }
    auto* list_type_obj = TypeObject(runtime, list_def);
    void* make_args[]{array};
    Object* constructed = nullptr;
    if (!runtime.Invoke(make, list_type_obj, make_args, &constructed, &exception) || constructed == nullptr) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-098", "MakeGenericType failed");
        return nullptr;
    }
    auto* activator = runtime.FindClassAnyImage("System", "Activator");
    const auto* create = runtime.FindMethodBySignature(activator, "CreateInstance", {"System.Type"});
    void* create_args[]{constructed};
    Object* list = nullptr;
    if (create == nullptr || !runtime.Invoke(create, nullptr, create_args, &list, &exception) || list == nullptr) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-099", "List creation failed");
        return nullptr;
    }
    return list;
}

bool AddGene(Context& runtime, Object* list, const Gene& gene, Object* gene_template, std::string& error) {
    auto* info_class = runtime.FindClassAnyImage("Protocal.Cs", "NewGeneInfo");
    Object* info = gene_template != nullptr ? CloneObject(runtime, gene_template) : nullptr;
    if (info == nullptr) info = NewObject(runtime, info_class, error);
    if (info == nullptr) return false;
    auto* info_type = runtime.Functions().il2cpp_object_get_class(info);
    const auto* set_id = runtime.FindMethod(info_type, "SetGeneId", 1);
    const auto* set_level = runtime.FindMethod(info_type, "SetGeneLv", 1);
    const auto* set_pos = runtime.FindMethod(info_type, "SetPos", 1);
    uint32_t id = gene.id;
    uint32_t level = gene.level;
    uint32_t pos = gene.pos;
    void* id_args[]{&id};
    void* level_args[]{&level};
    void* pos_args[]{&pos};
    Object* exception = nullptr;
    if (set_id == nullptr || set_level == nullptr || set_pos == nullptr ||
        !InvokeDone(runtime, set_id, info, id_args, &exception) ||
        !InvokeDone(runtime, set_level, info, level_args, &exception) ||
        !InvokeDone(runtime, set_pos, info, pos_args, &exception)) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-100", "Gene write failed");
        return false;
    }
    const auto* add = runtime.FindMethod(runtime.Functions().il2cpp_object_get_class(list), "Add", 1);
    void* add_args[]{info};
    if (add == nullptr || !InvokeDone(runtime, add, list, add_args, &exception)) {
        error = exception != nullptr ? ManagedText(runtime, exception) : Tr("trial.text-101", "Gene list Add failed");
        return false;
    }
    return true;
}

void SpawnNote(const std::string& text) {

    trial_kibo::DiagnosticLog out(g_files, "spawn");
    if (out) out << text << "\n" << std::flush;
}

struct SkillEntry {
    int32_t slot{};
    int32_t id{};
    int32_t level{1};
};

void CollectSpeciesSkills(Context& runtime, int32_t config_id, std::vector<SkillEntry>& out, bool verbose = true) {
    out.clear();
    Object* row = PetRow(runtime, config_id);
    Object* self = ValueThis(runtime, row);
    if (self == nullptr) return;
    const auto header = runtime.ArrayElementBase();
    if (header == 0) return;

    std::unordered_map<int32_t, bool> used_slots;
    auto push_unique = [&](int32_t slot, int32_t id, int32_t lv) {
        if (id <= 1000 || slot <= 0) return;
        if (used_slots.count(slot)) return;
        used_slots[slot] = true;
        out.push_back(SkillEntry{slot, id, lv > 0 ? lv : 1});
    };

    auto take_list = [&](const char* getter, int32_t base_slot, bool prefer_raw_slot) {
        const auto* method = MethodOf(runtime, row, getter, 0);
        Object* groups = nullptr;
        Object* exc = nullptr;
        if (method == nullptr || !runtime.Invoke(method, self, nullptr, &groups, &exc) || !PlausibleObject(groups)) return;
        int32_t count = 0;
        Object* items = nullptr;
        if (!ReadI32(runtime, groups, "_size", count) || count <= 0 || !ReadObject(runtime, groups, "_items", items) ||
            !PlausibleObject(items))
            return;
        const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(items)));
        int idx = 0;
        for (int32_t i = 0; i < limit; ++i) {
            Object* inner = nullptr;
            if (!ReadPointer(runtime, reinterpret_cast<std::uintptr_t>(items) + header + static_cast<std::size_t>(i) * sizeof(void*),
                             &inner) ||
                !PlausibleObject(inner))
                continue;
            int32_t size = 0;
            Object* numbers = nullptr;
            if (!ReadI32(runtime, inner, "_size", size) || size <= 0 || !ReadObject(runtime, inner, "_items", numbers) ||
                !PlausibleObject(numbers))
                continue;
            int32_t raw[8]{};
            const int32_t nraw = std::min(size, 8);
            for (int32_t n = 0; n < nraw; ++n) {
                ReadI32Raw(runtime, reinterpret_cast<std::uintptr_t>(numbers) + header + static_cast<std::size_t>(n) * 4, &raw[n]);
            }
            int32_t sid = 0;
            int32_t slv = 1;
            int32_t sslot = base_slot + idx;
            if (nraw >= 3 && raw[1] > 1000) {
                sid = raw[1];
                slv = raw[2] > 0 ? raw[2] : 1;
                if (prefer_raw_slot && raw[0] >= 100 && raw[0] < 1000) sslot = raw[0];
            } else {
                for (int32_t n = 0; n < nraw; ++n) {
                    if (raw[n] > sid) sid = raw[n];
                }
            }
            if (sid > 1000) {
                push_unique(sslot, sid, slv);
                ++idx;
            }
        }
    };

    // Unified slot mapping verified against TDPet.cs & live petItem.skills/skillSlotInfo:
    // col 64 signatureSkillList -> 206 (big icon 特技)
    // col 67 skillList          -> 1, 2 (普攻/技能)
    // col 65 blinkSkillList     -> 205 (闪现)
    // col 78 kiboSkillList      -> 101, 102, 103 (奇波对决技能)
    // col 69 rPropertyskillList -> 501, 502 (随机属性被动)
    take_list("GetSignatureSkillList", 206, false);
    take_list("GetSkillList", 1, false);
    take_list("GetBlinkSkillList", 205, true);
    take_list("GetKiBoSkillList", 101, false);
    take_list("GetRPropertySkillList", 501, false);

    // Dictionary<int,int> skill columns read cleanly via TDPetTable.GetVString(rowOffset, col):
    // col 71 breakSkillList        -> 601, 602, 604 (合击/破韧)
    // col 72 fixedSkillList        -> 504+
    // col 70 fPropertyskillList    -> 506+
    // col 79 bPropertyskillList    -> 507+
    std::string tbl_err;
    Object* table = TableInstance(runtime, "TDPetTable", tbl_err);
    int32_t row_offset = 0;
    if (PlausibleObject(table) && ReadI32(runtime, row, "rowOffset", row_offset) && row_offset > 0) {
        const auto* get_vstring = ClosedMethod(runtime, runtime.Functions().il2cpp_object_get_class(table), "GetVString", 2);
        auto read_vstring_dict = [&](int32_t col, int32_t default_slot) {
            if (get_vstring == nullptr) return;
            void* vargs[]{&row_offset, &col};
            Object* vs = nullptr;
            Object* exc = nullptr;
            if (!runtime.Invoke(get_vstring, table, vargs, &vs, &exc) || !PlausibleObject(vs)) return;
            Object* vs_this = ValueThis(runtime, vs);
            const auto* get_val = MethodOf(runtime, vs, "get_value", 0);
            Object* text_obj = nullptr;
            if (vs_this == nullptr || get_val == nullptr || !runtime.Invoke(get_val, vs_this, nullptr, &text_obj) ||
                !PlausibleObject(text_obj))
                return;
            const auto raw = ReadBoxedString(runtime, text_obj);
            if (raw.empty()) return;
            if (verbose) SpawnNote("skill-col" + std::to_string(col) + "=" + raw.substr(0, 80));
            std::string token;
            int idx = 0;
            auto flush = [&](const std::string& part) {
                const auto sep = part.find_first_of("#:=,");
                if (sep == std::string::npos || sep == 0) return;
                const int32_t a = std::atoi(part.c_str());
                const int32_t b = std::atoi(part.c_str() + sep + 1);
                int32_t sid = 0;
                int32_t slot = default_slot + idx;
                if (b > 1000) {
                    sid = b;
                    if (a >= 100 && a < 1000) slot = a;
                } else if (a > 1000) {
                    sid = a;
                    if (b >= 100 && b < 1000) slot = b;
                }
                if (sid > 1000) {
                    push_unique(slot, sid, 1);
                    ++idx;
                }
            };
            for (char ch : raw) {
                if (ch == '|' || ch == ';' || ch == '\n') {
                    if (!token.empty()) flush(token);
                    token.clear();
                } else if (ch != ' ') {
                    token.push_back(ch);
                }
            }
            if (!token.empty()) flush(token);
        };
        read_vstring_dict(71, 601);
        read_vstring_dict(72, 504);
        read_vstring_dict(70, 506);
        read_vstring_dict(79, 507);
    }
}

std::string AuditAllPetSkills(Context& runtime) {
    const auto pet_names = LoadNameTable("pet_names.json");
    if (pet_names.by_id.empty()) return Tr("trial.text-102", "Skill audit skipped: pet_names.json is missing");
    std::vector<std::pair<int32_t, std::string>> sorted(pet_names.by_id.begin(), pet_names.by_id.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    trial_kibo::DiagnosticLog out(g_files, "skills");
    if (!out) return Tr("trial.text-103", "Skill audit logging failed");
    out << Tr("trial.text-104", "id\tname\ttotal\tslot206(signature)\tslot1\tslot2\tslot601(combined)\tslot101(duel)\tstatus\n");
    int full4 = 0;
    int missing = 0;
    for (const auto& [id, name] : sorted) {
        std::vector<SkillEntry> sk;
        CollectSpeciesSkills(runtime, id, sk, false);
        int32_t s206 = 0, s1 = 0, s2 = 0, s601 = 0, s101 = 0;
        for (const auto& e : sk) {
            if (e.slot == 206) s206 = e.id;
            else if (e.slot == 1) s1 = e.id;
            else if (e.slot == 2) s2 = e.id;
            else if (e.slot == 601) s601 = e.id;
            else if (e.slot == 101) s101 = e.id;
        }
        std::string miss;
        if (s206 == 0) miss += Tr("trial.text-105", "Missing206 ");
        if (s1 == 0) miss += Tr("trial.text-106", "Missing1 ");
        if (s2 == 0) miss += Tr("trial.text-107", "Missing2 ");
        if (s601 == 0) miss += Tr("trial.text-108", "Missing601 ");
        if (miss.empty()) {
            ++full4;
            miss = "OK";
        } else {
            ++missing;
        }
        out << id << '\t' << name << '\t' << sk.size() << '\t' << s206 << '\t' << s1 << '\t' << s2 << '\t' << s601
            << '\t' << s101 << '\t' << miss << '\n';
    }
    return LocalizedStatus("status.skill-audit", "Audited {0} kibo: {1} complete, {2} with missing skills", {std::to_string(sorted.size()), std::to_string(full4), std::to_string(missing)});
}

void RegisterPetInCSharpPetDicOnly(Context& runtime, uint64_t guid, uint32_t config_id, const std::string& display_name,
                                   uint32_t level, uint32_t feature, uint32_t rank, uint32_t special,
                                   uint32_t attr_value, const std::vector<Gene>& genes) {
    std::string err;
    auto* store = PetStore(runtime, err);
    if (!PlausibleObject(store)) return;
    Object* all_dict = nullptr;
    ReadObject(runtime, store, "petDic", all_dict);
    if (!PlausibleObject(all_dict) || DictionaryContains(runtime, all_dict, guid)) return;

    // Borrow a real pet only for container class templates (NewLike creates fresh empty containers).
    Object* seed_pet = nullptr;
    {
        Object* owned = nullptr;
        ReadObject(runtime, store, "ownPetDic", owned);
        int32_t count = 0;
        Object* entries = nullptr;
        const auto header = runtime.ArrayElementBase();
        if (header != 0 && PlausibleObject(owned) && ReadI32(runtime, owned, "_count", count) && count > 0 &&
            ReadObject(runtime, owned, "_entries", entries) && PlausibleObject(entries)) {
            const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
            const auto entry_stride_3730 = runtime.EntryStride(entries, g_layout.wide_size);
            for (int32_t row = 0; row < limit; ++row) {
                const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_3730;
                int32_t hash = 0;
                Object* candidate = nullptr;
                if (ReadI32Raw(runtime, entry + g_layout.hash, &hash) && hash >= 0 && ReadPointer(runtime, entry + g_layout.wide_value, &candidate) && PlausibleObject(candidate)) {
                    seed_pet = candidate;
                    break;
                }
            }
        }
    }

    Object* pet = NewPetData(runtime, guid, err);
    if (!PlausibleObject(pet)) return;
    int32_t config_value = static_cast<int32_t>(config_id);
    int32_t level_value = static_cast<int32_t>(level);
    uint32_t base_lv_value = level;
    int32_t special_value = static_cast<int32_t>(special);
    uint64_t hero = 0;
    uint32_t box_id = 2001;
    uint32_t type_value = 0;
    uint32_t grade_value = 5000U + level * 50U;
    bool has_server_attr = true;
    WriteFieldRaw(runtime, pet, "guid", &guid);
    WriteFieldRaw(runtime, pet, "configId", &config_value);
    WriteFieldRaw(runtime, pet, "lv", &level_value);
    WriteFieldRaw(runtime, pet, "baseLv", &base_lv_value);
    WriteFieldRaw(runtime, pet, "feature", &feature);
    WriteFieldRaw(runtime, pet, "rank", &rank);
    WriteFieldRaw(runtime, pet, "special", &special_value);
    WriteFieldRaw(runtime, pet, "heroId", &hero);
    WriteFieldRaw(runtime, pet, "boxId", &box_id);
    WriteFieldRaw(runtime, pet, "type", &type_value);
    WriteFieldRaw(runtime, pet, "grade", &grade_value);
    WriteFieldRaw(runtime, pet, "hasServerAttr", &has_server_attr);
    if (!display_name.empty()) {
        Object* name_str = runtime.Functions().il2cpp_string_new(display_name.c_str());
        if (PlausibleObject(name_str)) WriteObjectField(runtime, pet, "petName", name_str);
    }
    Object* gene_list = nullptr;
    ReadObject(runtime, pet, "geneInfos", gene_list);
    if (PlausibleObject(gene_list)) {
        for (const auto& g : genes) AddOwnedGene(runtime, gene_list, g);
    }
    FillSpeciesCombat(runtime, seed_pet, pet, config_value, level, attr_value);
    // Insert into petDic only (never touch ownPetDic / petBoxDict) so server catch sync never collides.
    std::string pub_err;
    if (PublishPet(runtime, all_dict, guid, pet, pub_err)) {
        SpawnNote("cs-petDic=ok");
    } else {
        SpawnNote("cs-petDic-skip=" + pub_err);
    }
}

uint32_t StarSoulMaxNode(uint32_t stage) {
    static constexpr uint32_t kMaxNodes[7] = {1, 2, 3, 4, 5, 6, 1};
    return (stage >= 1 && stage <= 6) ? kMaxNodes[stage] : 1U;
}

uint32_t StarSoulSkillBonus(uint32_t stage, uint32_t node) {
    if (stage >= 6) return 5U;
    if (stage == 5) return 4U;
    if (stage == 4) return 3U;
    if (stage == 3) return 2U;
    if (stage == 2) return 1U;
    return (stage == 1 && node >= 2) ? 1U : 0U;
}

bool EnsureClonedPetInCSharpPetDic(Context& runtime, uint64_t guid, uint64_t seed_guid, uint32_t config_id,
                                   const std::string& display_name, uint32_t level, uint32_t feature, uint32_t rank,
                                   uint32_t special, uint32_t attr_value, const std::vector<Gene>& genes,
                                   std::function<void(const std::string&)> note, uint32_t favor_lv = 1,
                                   uint32_t color_mat_id = 0, uint32_t star_soul_stage = 1, uint32_t star_soul_node = 1,
                                   uint32_t wear_skin_id = 0) {
    std::string err;
    auto* store = PetStore(runtime, err);
    if (!PlausibleObject(store)) {
        note("cs-store=missing");
        return false;
    }
    Object* all_dict = nullptr;
    ReadObject(runtime, store, "petDic", all_dict);
    if (!PlausibleObject(all_dict)) {
        note("cs-petDic=missing");
        return false;
    }
    if (DictionaryContains(runtime, all_dict, guid)) {
        note("cs-petDic=already");
        return true;
    }

    // Pick a real seed pet guid from ownPetDic if seed_guid is 0.
    Object* seed_pet = seed_guid != 0 ? FindOwnedPetObject(runtime, seed_guid) : nullptr;
    if (!PlausibleObject(seed_pet)) {
        Object* owned = nullptr;
        ReadObject(runtime, store, "ownPetDic", owned);
        int32_t count = 0;
        Object* entries = nullptr;
        const auto header = runtime.ArrayElementBase();
        if (header != 0 && PlausibleObject(owned) && ReadI32(runtime, owned, "_count", count) && count > 0 &&
            ReadObject(runtime, owned, "_entries", entries) && PlausibleObject(entries)) {
            const auto limit = std::min(count, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(entries)));
            int32_t best_score = -1;
            int32_t best_lv = 0;
            uint64_t best_hero = 0;
            const auto entry_stride_3835 = runtime.EntryStride(entries, g_layout.wide_size);
            for (int32_t row = 0; row < limit; ++row) {
                const auto entry = reinterpret_cast<std::uintptr_t>(entries) + header + static_cast<std::size_t>(row) * entry_stride_3835;
                int32_t hash = 0;
                uint64_t k = 0;
                Object* candidate = nullptr;
                if (ReadI32Raw(runtime, entry + g_layout.hash, &hash) && hash >= 0 && ReadU64Raw(runtime, entry + g_layout.key, &k) &&
                    ReadPointer(runtime, entry + g_layout.wide_value, &candidate) && PlausibleObject(candidate)) {
                    int32_t clv = 0;
                    uint64_t chero = 0;
                    int32_t cattr = 0;
                    ReadI32(runtime, candidate, "lv", clv);
                    ReadU64(runtime, candidate, "heroId", chero);
                    Object* cad = nullptr;
                    if (ReadObject(runtime, candidate, "attrDict", cad) && PlausibleObject(cad)) {
                        ReadI32(runtime, cad, "_count", cattr);
                    }
                    // Strongly prefer a real pet that has populated server attrDict (equipped pets) and highest level.
                    const int32_t score = (cattr > 0 ? 100000 : 0) + (chero != 0 ? 10000 : 0) + clv;
                    if (score > best_score) {
                        best_score = score;
                        best_lv = clv;
                        best_hero = chero;
                        seed_guid = k;
                        seed_pet = candidate;
                    }
                }
            }
            if (seed_guid != 0) {
                note("cs-seed-picked guid=" + std::to_string(seed_guid) + " lv=" + std::to_string(best_lv) +
                     " hero=" + std::to_string(best_hero) + " score=" + std::to_string(best_score));
            }
        }
    }
    if (seed_guid == 0 || !PlausibleObject(seed_pet)) {
        note("cs-seed=missing");
        return false;
    }

    // Use game's own PetStore.GetClonePet(ulong) (unique RVA 0x34EA3D0) so all internal
    // objects (attrInfoCollection, attrModuleInfo, comprehension, etc.) are properly initialized.
    auto* store_cls = runtime.Functions().il2cpp_object_get_class(store);
    const auto* get_clone = runtime.FindMethodBySignature(store_cls, "GetClonePet", {"System.UInt64"});
    Object* pet = nullptr;
    Object* exc = nullptr;
    if (get_clone != nullptr) {
        uint64_t arg = seed_guid;
        void* args[]{&arg};
        if (!runtime.Invoke(get_clone, store, args, &pet, &exc)) {
            note("cs-GetClonePet-err=" + (exc != nullptr ? ManagedText(runtime, exc) : "invoke-fail"));
            pet = nullptr;
        }
    }
    if (!PlausibleObject(pet) || pet == seed_pet) {
        note(std::string("cs-GetClonePet=") + (PlausibleObject(pet) ? "same-as-seed" : "null"));
        return false;
    }
    note("cs-GetClonePet=ok");

    int32_t config_value = static_cast<int32_t>(config_id);
    int32_t level_value = static_cast<int32_t>(level);
    uint32_t base_lv_value = level;
    int32_t special_value = static_cast<int32_t>(special);
    uint64_t hero = 0;
    uint32_t box_id = 2001;
    uint32_t type_value = 0;
    uint32_t grade_value = 5000U + level * 50U;
    uint32_t flv = (favor_lv >= 1 && favor_lv <= 10) ? favor_lv : 1U;
    uint32_t fval = FavorValForLevel(flv);
    WriteFieldRaw(runtime, pet, "guid", &guid);
    WriteFieldRaw(runtime, pet, "configId", &config_value);
    WriteFieldRaw(runtime, pet, "lv", &level_value);
    WriteFieldRaw(runtime, pet, "baseLv", &base_lv_value);
    WriteFieldRaw(runtime, pet, "feature", &feature);
    WriteFieldRaw(runtime, pet, "rank", &rank);
    WriteFieldRaw(runtime, pet, "special", &special_value);
    WriteFieldRaw(runtime, pet, "favorLv", &flv);
    WriteFieldRaw(runtime, pet, "favorVal", &fval);
    if (color_mat_id >= 1001 && color_mat_id <= 1015) {
        WriteFieldRaw(runtime, pet, "colorMatId", &color_mat_id);
    }
    if (wear_skin_id > 0) {
        WriteFieldRaw(runtime, pet, "wearSkinId", &wear_skin_id);
    }
    int32_t ss_stage = (star_soul_stage >= 1 && star_soul_stage <= 6) ? static_cast<int32_t>(star_soul_stage) : 1;
    const uint32_t ss_max = StarSoulMaxNode(static_cast<uint32_t>(ss_stage));
    int32_t ss_node = (star_soul_node >= 1 && star_soul_node <= ss_max) ? static_cast<int32_t>(star_soul_node) : 1;
    WriteFieldRaw(runtime, pet, "starSoulStage", &ss_stage);
    WriteFieldRaw(runtime, pet, "starSoulNode", &ss_node);
    WriteFieldRaw(runtime, pet, "heroId", &hero);
    WriteFieldRaw(runtime, pet, "boxId", &box_id);
    WriteFieldRaw(runtime, pet, "type", &type_value);
    WriteFieldRaw(runtime, pet, "grade", &grade_value);
    // Keep GetClonePet's own intact containers (attrDict/skills/attrInfoCollection/etc.) untouched first
    // to verify zero-crash world entity spawn; only update value fields.
    (void)display_name;
    (void)attr_value;
    (void)genes;

    std::string pub_err;
    if (PublishPet(runtime, all_dict, guid, pet, pub_err)) {
        note("cs-petDic=ok");
        return true;
    }
    note("cs-petDic-fail=" + pub_err);
    return false;
}

#include "native_combat.hpp"

void SyncCSharpPetCombatAndAttrs(Context& runtime, uint64_t guid, uint32_t target_lv, const uint32_t dim_lv[6],
                                 const std::vector<SkillEntry>& skills, const std::vector<Gene>& genes,
                                 std::string_view log_channel, uint32_t star_soul_stage = 1, uint32_t star_soul_node = 1,
                                 uint32_t wear_skin_id = 0, const uint32_t* talent_ids = nullptr,
                                 const std::string& custom_name = {}) {
    native_trial::Access access(runtime);
    const auto stage=star_soul_stage>=1&&star_soul_stage<=6?star_soul_stage:1U;
    const auto max_node=StarSoulMaxNode(stage);
    const auto node=star_soul_node>=1&&star_soul_node<=max_node?star_soul_node:1U;
    native_trial::SyncCombat(access,guid,target_lv?target_lv:60U,dim_lv,skills,genes,stage,node,
                            wear_skin_id,talent_ids,custom_name);
    { trial_kibo::DiagnosticLog log(g_files, log_channel); log << "native-combat-attributes=ok\n"; }

    // Register PetSkillFailInfo{ alwaysSuccess = true } in PetManager.m_petSkillFailDic[guid]
    // so PetManager.GetCurPetSkillEnable(guid) (RVA 0x4517E20) returns true locally without
    // calling TryReqPetSkillFailVec to the server for our local trial GUID!
    auto* play_cls = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
    auto* plays = play_cls != nullptr ? StaticObject(runtime, play_cls, "m_AzurPlaysDict") : nullptr;
    Object* pet_mgr = DictionaryValueByClass(runtime, plays, "PetManager");
    Object* fail_dic = nullptr;
    if (PlausibleObject(pet_mgr) && ReadObject(runtime, pet_mgr, "m_petSkillFailDic", fail_dic) && PlausibleObject(fail_dic)) {
        Il2CppClass* info_cls = runtime.FindClassAnyImage("Azur.Gameplay.PlayerModule", "PetManager/PetSkillFailInfo");
        if (info_cls == nullptr) info_cls = runtime.FindClassAnyImage("Azur.Gameplay.PlayerModule", "PetSkillFailInfo");
        if (info_cls == nullptr) info_cls = runtime.FindClassAnyImage("", "PetSkillFailInfo");
        if (info_cls == nullptr) {
            int32_t fcnt = 0;
            Object* fentries = nullptr;
            const auto fhdr = runtime.ArrayElementBase();
            if (fhdr != 0 && ReadI32(runtime, fail_dic, "_count", fcnt) && fcnt > 0 &&
                ReadObject(runtime, fail_dic, "_entries", fentries) && PlausibleObject(fentries)) {
                const auto flim = std::min(fcnt, static_cast<int32_t>(runtime.Functions().il2cpp_array_length(fentries)));
                const auto entry_stride_4191 = runtime.EntryStride(fentries, g_layout.wide_size);
                for (int32_t r = 0; r < flim; ++r) {
                    const auto ent = reinterpret_cast<std::uintptr_t>(fentries) + fhdr + static_cast<std::size_t>(r) * entry_stride_4191;
                    int32_t h = 0;
                    Object* v = nullptr;
                    if (ReadI32Raw(runtime, ent + g_layout.hash, &h) && h >= 0 && ReadPointer(runtime, ent + g_layout.wide_value, &v) && PlausibleObject(v)) {
                        info_cls = runtime.Functions().il2cpp_object_get_class(v);
                        break;
                    }
                }
            }
        }
        bool q_ok = false;
        if (info_cls != nullptr) {
            std::string nerr;
            if (Object* info = NewObject(runtime, info_cls, nerr); PlausibleObject(info)) {
                bool always_ok = true;
                const bool initialized = WriteFieldRaw(runtime, info, "alwaysSuccess", &always_ok);
                auto* dic_cls = runtime.Functions().il2cpp_object_get_class(fail_dic);
                const auto* set_item = runtime.FindMethod(dic_cls, "set_Item", 2);
                if (initialized && set_item != nullptr) {
                    uint64_t key = guid;
                    void* sargs[]{&key, info};
                    Object* exc = nullptr;
                    q_ok = InvokeDone(runtime, set_item, fail_dic, sargs, &exc);
                }
            }
        }
        trial_kibo::DiagnosticLog app(g_files, log_channel);
        if (app) app << "q-skill-enable=" << (q_ok ? "y" : (info_cls == nullptr ? "no-cls" : "n")) << "\n";
    }
}

#include "native_formation.hpp"

bool RemoveFromPetStore(Context& runtime, const std::vector<uint64_t>& guids, bool) {
    if(guids.empty())return true;
    native_trial::Access access(runtime);native_trial::RemoveStore(access,guids);return true;
}

std::vector<std::string> EquipTrialPetToCurrentHero(Context& runtime, const Job& job, uint64_t guid) {

    constexpr std::string_view log_channel{"equip"};

    auto note = [&](const std::string& s) {
        trial_kibo::DiagnosticLog app(g_files, log_channel);
        if (app) app << s << "\n" << std::flush;
    };
    if (guid == 0 || !native_trial::Local(guid)) return {Tr("trial.text-113", "Generate a trial kibo first")};
    native_trial::Access access(runtime);
    if(const auto* reason=native_trial::LocalPublicationFailure(access,guid))throw std::runtime_error(std::string("The local kibo publication is unavailable: ")+reason);
    note("equip-start guid=" + std::to_string(guid));

    // Safety: avoid calling RefreshFormation/RecreateFormationEntity while riding a mount (can corrupt rider state).
    {
        auto* play_cls = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
        auto* plays = play_cls != nullptr ? StaticObject(runtime, play_cls, "m_AzurPlaysDict") : nullptr;
        Object* mount_mgr = DictionaryValueByClass(runtime, plays, "MountManager");
        if (PlausibleObject(mount_mgr)) {
            auto* mm_cls = runtime.Functions().il2cpp_object_get_class(mount_mgr);
            if (const auto* fn = runtime.FindMethod(mm_cls, "IsRidingAnyMount", 0)) {
                Object* boxed = nullptr;
                if (runtime.Invoke(fn, mount_mgr, nullptr, &boxed) && boxed != nullptr) {
                    if (const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed));
                        flag != nullptr && *flag != 0) {
                        return {Tr("trial.text-114", "Dismount with the plugin before equipping a kibo")};
                    }
                }
            }
        }
    }

    // Step 1: Clone a complete real C# PetData via PetStore.GetClonePet and register into petDic.
    const auto pet_names = LoadNameTable("pet_names.json");
    const auto feature_names = LoadNameTable("pet_feature.json");
    std::string err;
    int32_t species_id = static_cast<int32_t>((guid >> 32) & 0x00FFFFFFULL);
    if (job.species[0] != '\0') {
        int32_t resolved = 0;
        if (ResolveNamedId(pet_names, job.species, resolved, err, Tr("trial.text-115", "Kibo")) && resolved > 0) species_id = resolved;
    }
    std::string display_name;
    if (const auto it = pet_names.by_id.find(species_id); it != pet_names.by_id.end()) display_name = it->second;
    int32_t feature_id = 3;
    if (job.write_feature != 0 && job.feature[0] != '\0') {
        int32_t rf = 0;
        if (ResolveNamedId(feature_names, job.feature, rf, err, Tr("trial.text-116", "Feature")) && rf > 0) feature_id = rf;
    }
    const uint32_t use_lv = job.level > 0 ? job.level : 10U;
    const uint32_t special = job.write_special != 0 ? EncodeSpecial(job.color, job.flash, job.colorful) : 0U;
    const uint32_t use_cmat = (special == 4 || special == 5) && job.star_color_id >= 1001 && job.star_color_id <= 1015 ? job.star_color_id : 0U;
    const auto dna_names = LoadNameTable("pet_dna.json");
    std::vector<Gene> equip_genes;
    if (job.write_genes != 0) {
        std::string gerr;
        ParseGenes(job.genes, dna_names, equip_genes, gerr);
    }
    if (!EnsureClonedPetInCSharpPetDic(runtime, guid, 0, static_cast<uint32_t>(species_id), display_name, use_lv,
                                       static_cast<uint32_t>(feature_id), job.rank, special, job.attr_value, equip_genes,
                                       note, job.favor_lv, use_cmat, job.star_soul_stage, job.star_soul_node, job.wear_skin_id)) {
        return {Tr("trial.text-117", "Full C# PetData clone failed; formation retained. See logs")};
    }
    std::vector<SkillEntry> equip_skills;
    if (species_id > 0) CollectSpeciesSkills(runtime, species_id, equip_skills);
    SyncCSharpPetCombatAndAttrs(runtime, guid, use_lv, job.dim_lv, equip_skills, equip_genes, log_channel,
                                job.star_soul_stage, job.star_soul_node, job.wear_skin_id, job.talent_ids,
                                job.custom_name);

    // Step 2: Resolve FormationManager & bind petId on MyPlayerData.heroData.GetHero(heroGuid).
    auto* world_cls = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    Object* fm = world_cls != nullptr ? StaticObject(runtime, world_cls, "<formationMgr>k__BackingField") : nullptr;
    Object* pm = world_cls != nullptr ? StaticObject(runtime, world_cls, "<playerMgr>k__BackingField") : nullptr;
    note(std::string("world fm=") + (PlausibleObject(fm) ? "y" : "n") + " pm=" + (PlausibleObject(pm) ? "y" : "n"));
    if (!PlausibleObject(fm)) return {Tr("trial.text-118", "FormationManager not found. Enter the game world")};

    // SyncCombat publishes refresh events above. Equip checks the current
    // publication again at its own mutation boundary after those game callbacks.
    native_trial::Equip(access,job,guid);
    note("native-equip=ok");

    // Step 3: Trigger C# FormationManager.RefreshMyPlayerFormationData() & TempDispatchSwitchToFormation(true)
    auto* fm_cls = runtime.Functions().il2cpp_object_get_class(fm);
    const auto* refresh_fm = runtime.FindMethod(fm_cls, "RefreshMyPlayerFormationData", 0);
    const auto* dispatch_fm = runtime.FindMethod(fm_cls, "TempDispatchSwitchToFormation", 1);
    if (refresh_fm != nullptr) {
        Object* exc = nullptr;
        const bool ok = InvokeDone(runtime, refresh_fm, fm, nullptr, &exc);
        note(std::string("fm-RefreshMyPlayerFormationData=") + (ok ? "y" : "n") +
             (exc != nullptr ? " " + ManagedText(runtime, exc) : ""));
    }
    if (dispatch_fm != nullptr) {
        bool flag = true;
        void* dargs[]{&flag};
        Object* exc = nullptr;
        const bool ok = InvokeDone(runtime, dispatch_fm, fm, dargs, &exc);
        note(std::string("fm-TempDispatchSwitchToFormation=") + (ok ? "y" : "n") +
             (exc != nullptr ? " " + ManagedText(runtime, exc) : ""));
    }
    note("EQUIP_DONE");
    return {Tr("trial.text-120", "Equipped the trial kibo and refreshed the formation. See logs")};
}

#include "native_world.hpp"

std::vector<std::string> MountTrialPetLocally(Context& runtime, const Job& job, uint64_t guid, bool& mount_owned, bool* out_started_ride = nullptr,
                                              float* out_rescue_pos = nullptr, float* out_rescue_rot = nullptr,
                                              bool* out_rescue_valid = nullptr) {
    if (out_started_ride != nullptr) *out_started_ride = false;
    if (out_rescue_valid != nullptr) *out_rescue_valid = false;

    constexpr std::string_view log_channel{"mount"};

    auto note = [&](const std::string& s) {
        trial_kibo::DiagnosticLog app(g_files, log_channel);
        if (app) app << s << "\n" << std::flush;
    };
    if (guid == 0 || !native_trial::Local(guid)) return {Tr("trial.text-113", "Generate a trial kibo first")};
    note("mount-start guid=" + std::to_string(guid));

    const auto pet_names = LoadNameTable("pet_names.json");
    const auto feature_names = LoadNameTable("pet_feature.json");
    std::string err;
    int32_t species_id = static_cast<int32_t>((guid >> 32) & 0x00FFFFFFULL);
    if (job.species[0] != '\0') {
        int32_t resolved = 0;
        if (ResolveNamedId(pet_names, job.species, resolved, err, Tr("trial.text-115", "Kibo")) && resolved > 0) species_id = resolved;
    }
    std::string display_name;
    if (const auto it = pet_names.by_id.find(species_id); it != pet_names.by_id.end()) display_name = it->second;
    int32_t feature_id = 3;
    if (job.write_feature != 0 && job.feature[0] != '\0') {
        int32_t rf = 0;
        if (ResolveNamedId(feature_names, job.feature, rf, err, Tr("trial.text-116", "Feature")) && rf > 0) feature_id = rf;
    }
    const uint32_t use_lv = job.level > 0 ? job.level : 10U;
    const uint32_t special = job.write_special != 0 ? EncodeSpecial(job.color, job.flash, job.colorful) : 0U;
    std::vector<Gene> empty_genes;
    if (!EnsureClonedPetInCSharpPetDic(runtime, guid, 0, static_cast<uint32_t>(species_id), display_name, use_lv,
                                       static_cast<uint32_t>(feature_id), job.rank, special, job.attr_value, empty_genes,
                                       note)) {
        return {Tr("trial.text-121", "C# PetData clone failed. See logs")};
    }

    auto* play_cls = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
    auto* plays = StaticObject(runtime, play_cls, "m_AzurPlaysDict");
    Object* mount_mgr = DictionaryValueByClass(runtime, plays, "MountManager");
    if (!PlausibleObject(mount_mgr)) {
        auto* world_cls = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
        if (world_cls != nullptr) mount_mgr = StaticObject(runtime, world_cls, "<mountMgr>k__BackingField");
    }
    note(std::string("mountMgr=") + (PlausibleObject(mount_mgr) ? "y" : "n"));
    if (!PlausibleObject(mount_mgr)) {
        return {Tr("trial.text-122", "MountManager not found. Enter the game world")};
    }

    auto* mm_cls = runtime.Functions().il2cpp_object_get_class(mount_mgr);
    auto read_bool_fn = [&](const char* name) {
        if (const auto* fn = runtime.FindMethod(mm_cls, name, 0)) {
            Object* boxed = nullptr;
            if (runtime.Invoke(fn, mount_mgr, nullptr, &boxed) && boxed != nullptr) {
                if (const auto* flag = static_cast<const uint8_t*>(runtime.Functions().il2cpp_object_unbox(boxed)))
                    return *flag != 0;
            }
        }
        return false;
    };
    const bool is_local = read_bool_fn("get_IsLocalMount");
    const bool is_any = read_bool_fn("IsRidingAnyMount");
    note(std::string("isLocalMount=") + (is_local ? "true" : "false") +
         " isAnyMount=" + (is_any ? "true" : "false") + " cfg=" + std::to_string(species_id));

    if (is_local || is_any) {
        bool ok = false;
        if (is_local) {
            const auto* leave_fn = runtime.FindMethod(mm_cls, "LeaveLocalMount", 2);
            bool b_immediate = false;
            void* args[]{nullptr, &b_immediate};
            Object* exc = nullptr;
            ok = leave_fn != nullptr && InvokeDone(runtime, leave_fn, mount_mgr, args, &exc);
            note(std::string("LeaveLocalMount=") + (ok ? "y" : "n") + (exc != nullptr ? " " + ManagedText(runtime, exc) : ""));
        } else {
            const auto* leave_fn = runtime.FindMethod(mm_cls, "TempDispatchLeaveMount", 1);
            bool b_flag = true;
            void* args[]{&b_flag};
            Object* exc = nullptr;
            ok = leave_fn != nullptr && InvokeDone(runtime, leave_fn, mount_mgr, args, &exc);
            note(std::string("TempDispatchLeaveMount=") + (ok ? "y" : "n") + (exc != nullptr ? " " + ManagedText(runtime, exc) : ""));
        }
        note("MOUNT_DONE");
        if (ok) {
            mount_owned = false;
        }
        return {ok ? Tr("trial.text-123", "Dismounted") : Tr("trial.text-124", "Dismount failed. See logs")};
    } else {
        // Guard 1: Verify species_id is actually a mount in out\mount_list.json (non-mounts cause void teleport).
        bool is_valid_mount = false;
        {
            for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\mount_list.json", {"id"})) {
                if (row.at("id").get<std::int32_t>() == species_id) {
                    is_valid_mount = true;
                    break;
                }
            }
        }
        if (!is_valid_mount) {
            note("FAIL not-a-mount cfg=" + std::to_string(species_id));
            return {LocalizedStatus("status.not-mount", "Kibo ({0}) is not a mount. Filter for Flying or Rideable", {std::to_string(species_id)})};
        }

        // Capture LIVE hero world pose from the active HeroEntity's Transform FIRST (TryGetLiveControlling
        // can hold a stale fixed position from the last teleport/dismount!). Fall back to TryGetLiveControlling
        // only if the live HeroEntity transform is unavailable.
        struct Vec3 { float x, y, z; };
        struct Quat { float x, y, z, w; };
        Vec3 live_pos{0.0f, 0.0f, 0.0f};
        Quat live_rot{0.0f, 0.0f, 0.0f, 1.0f};
        bool got_live = false;
        std::string pose_src = "none";
        native_trial::Access access(runtime);
        native_trial::Vec3 native_position;native_trial::Quat native_rotation;
        got_live=native_trial::LivePose(access,native_position,native_rotation);
        if(got_live)pose_src="hero-transform";
        else if(native_trial::LedgerPose(access,native_position,native_rotation)){got_live=true;pose_src="live-controlling";}
        if(got_live) {
            live_pos={native_position.x,native_position.y,native_position.z};
            live_rot={native_rotation.x,native_rotation.y,native_rotation.z,native_rotation.w};
            native_trial::SeedPose(access,native_position,native_rotation,true);
            if(out_rescue_pos){out_rescue_pos[0]=live_pos.x;out_rescue_pos[1]=live_pos.y;out_rescue_pos[2]=live_pos.z;}
            if(out_rescue_rot){out_rescue_rot[0]=live_rot.x;out_rescue_rot[1]=live_rot.y;out_rescue_rot[2]=live_rot.z;out_rescue_rot[3]=live_rot.w;}
            if(out_rescue_valid)*out_rescue_valid=true;
        }
        note("pose-src="+pose_src);
        auto* player=native_trial::MyPlayer(access);
        note(std::string("pre-transition=")+(access.runtime.Value<bool>(native_trial::Call(access,player,"GetPlayerIsMountTransitioning","System.Boolean"))?"true":"false"));

        // RideLocalMount creates the actual mount entity cleanly; TempDispatchRideMount alone
        // switches control without spawning a mount entity (causing the character to stand still).
        auto& checked=access.runtime;
        const auto* ride_fn=checked.Method(checked.Api().v1.il2cpp_object_get_class(mount_mgr),"RideLocalMount","System.Void",
            {"System.Int32","System.Boolean","System.Action","System.Nullable<Protocal.Cs.WorldMapPlayerMountStatusType>",
             "Gameplay.Modules.BigWorld.Core.Enum.EPetCreateType","Azur.Gameplay.PlayerModule.PlayableUnitAdapter"});
        auto* nullable_class=checked.Api().il2cpp_class_from_type(checked.Api().v1.il2cpp_method_get_param(ride_fn,3));
        auto* null_status=checked.New(nullable_class,false);
        int32_t cfg_val=species_id;bool b_flag=true;
        auto create_type=checked.Enum("Gameplay.Modules.BigWorld.Core.Enum.EPetCreateType","None");
        // Record ownership before the game call; a failed or partial ride must
        // still be unwound even if the immediate pose rescue throws afterwards.
        mount_owned=true;
        checked.Invoke(ride_fn,mount_mgr,{&cfg_val,&b_flag,nullptr,checked.Payload(null_status),&create_type,nullptr});
        note("RideLocalMount=y");
        if (out_started_ride != nullptr) *out_started_ride = true;

        // If prepare still placed the mount in the void, move mount only to the captured live pose.
        // Do not write rider world pos (breaks saddle parenting -> sky/fixed drops).
        if(got_live)native_trial::Rescue(access,native_position,native_rotation);

        note("MOUNT_DONE");
        return {Tr("trial.text-127", "Mounted locally and queued appearance sync. Click again to dismount")};
    }
}

// Deferred rescue: RideLocalMount often finishes entity create a few frames later with a void pose.
// Re-seed Mount ledger and move mount entity only when still near (0,0,0).
bool RescueMountFromVoid(Context& runtime, float px, float py, float pz, float qx, float qy, float qz, float qw,
                         bool* out_still_void) {
    if(out_still_void)*out_still_void=true;
    native_trial::Access access(runtime);native_trial::Vec3 position{px,py,pz};native_trial::Quat rotation{qx,qy,qz,qw};
    native_trial::SeedPose(access,position,rotation,false);
    const bool restored=native_trial::Rescue(access,position,rotation);
    if(out_still_void)*out_still_void=!restored;return restored;
}

std::vector<std::string> ApplyMountFlashAppearance(Context& runtime, const Job& job, bool* out_applied = nullptr) {
    if(out_applied)*out_applied=false;
    const auto special=job.write_special?EncodeSpecial(job.color,job.flash,job.colorful):2U;
    const bool shiny=special==2||special==3||special==5;const bool star=special==4||special==5;
    if(!shiny&&!star)return {Tr("trial.text-129", "Current appearance is \"")+SpecialName(special)+Tr("trial.text-130", "\". Select Shiny, Star color or Shiny star color")};
    native_trial::Access access(runtime);const auto color=job.star_color_id>=1001&&job.star_color_id<=1015?job.star_color_id:1001U;
    const bool applied=native_trial::Flash(access,shiny,star,static_cast<std::int32_t>(color));
    if(out_applied)*out_applied=applied;
    return {Tr("trial.text-133", "Mount appearance requested. See logs")};
}

// C++ owns the combat energy state; all entity calls use typed native metadata.
std::vector<std::string> TickOrFillLocalTrialPetSp(Context& runtime, int mode, double dt_sec, bool write_log) {
    native_trial::Access access(runtime);const bool active=native_trial::Energy(access,mode,dt_sec);
    if(!write_log)return {};
    if(!active)return {Tr("trial.text-136", "No active trial kibo. Equip it first. See logs")};
    if(mode==2)return {Tr("trial.text-135", "Trial kibo break skill activated. Use the break icon or Q")};
    return {Tr("trial.text-138", "Local trial kibo energy filled. Press Q")};
}

std::vector<std::string> RestoreOriginalFormation(Context& runtime, bool* out_completed = nullptr) {
    if(out_completed)*out_completed=false;
    native_trial::Access access(runtime);
    const bool changed=native_trial::RestoreFormation(access);
    if(out_completed)*out_completed=true;
    return {changed?Tr("trial.text-142", "Original formation restored; trial kibo retained in the cottage. See logs"):
        Tr("trial.text-141", "No original formation has been saved")};
}

#include "native_guard.hpp"

std::vector<std::string> SpawnNative(Context& runtime, const Job& job, std::vector<uint64_t>& spawned_guids) {
    const char* operation = "prepare tables";
    try {
    SpawnNote("BEGIN");
    const auto pet_names = LoadNameTable("pet_names.json");
    const auto dna_names = LoadNameTable("pet_dna.json");
    const auto feature_names = LoadNameTable("pet_feature.json");
    if (pet_names.by_name.empty()) return {Tr("trial.text-143", "Kibo name table is missing. Export the tables first")};

    std::string error;
    int32_t species_id = 0;
    if (job.species[0] != '\0') {
        if (!ResolveNamedId(pet_names, job.species, species_id, error, Tr("trial.text-115", "Kibo"))) return {error};
        if (species_id <= 0) return {Tr("trial.text-144", "Invalid species name")};
    }
    std::string display_name;
    if (job.custom_name[0] != '\0') {
        display_name = job.custom_name;
    } else if (species_id > 0) {
        if (const auto it = pet_names.by_id.find(species_id); it != pet_names.by_id.end()) display_name = it->second;
    }

    int32_t feature_id = 0;
    if (job.write_feature != 0) {
        if (!ResolveNamedId(feature_names, job.feature, feature_id, error, Tr("trial.text-116", "Feature"))) return {error};
        if (feature_id <= 0 && job.feature[0] != '\0') return {Tr("trial.text-145", "Invalid feature name")};
    }

    std::vector<Gene> genes;
    if (job.write_genes != 0 && !ParseGenes(job.genes, dna_names, genes, error)) {
        SpawnNote("FAIL parse-genes: " + error);
        return {error};
    }

    operation = "read owned kibo";
    native_trial::Access access(runtime);auto& values=access.values;
    auto* ui_store=native_trial::PetStore(access);auto* list=native_trial::PetList(access,ui_store);
    Object* seed{};std::uint32_t seed_index{};
    for(auto* key:values.Keys(list)) {
        auto* candidate=values.Get(list,key);if(!values.IsTable(candidate))continue;
        const auto id=values.Integer(values.Get(candidate,"guid"));if(!id||native_trial::Local(id))continue;
        if(!seed)seed=candidate;if(seed_index++==job.seed_index){seed=candidate;break;}
    }
    if(!seed)return {Tr("status.no-owned", "No owned kibo is available. Catch one first")};
    const auto seed_guid=values.Integer(values.Get(seed,"guid"));
    if(species_id<=0)species_id=static_cast<std::int32_t>(values.Integer(values.Get(seed,"id")));
    if(species_id<=0)species_id=static_cast<std::int32_t>(values.Integer(values.Get(seed,"petId")));
    if(species_id<=0)throw std::runtime_error("The selected kibo species is unavailable");
    if(display_name.empty())display_name=values.Text(values.Get(seed,"pet_name"));
    const auto level=job.level?job.level:static_cast<std::uint32_t>(values.Integer(values.Get(seed,"lv")));
    const auto rank=job.rank?job.rank:static_cast<std::uint32_t>(values.Integer(values.Get(seed,"rank")));
    const auto feature=job.write_feature&&feature_id>0?static_cast<std::uint32_t>(feature_id):static_cast<std::uint32_t>(values.Integer(values.Get(seed,"feature"),3));
    const auto special=job.write_special?EncodeSpecial(job.color,job.flash,job.colorful):static_cast<std::uint32_t>(values.Integer(values.Get(seed,"special")));
    std::string store_error;auto* cs_store=PetStore(runtime,store_error);Object* own{},*all{};
    if(!cs_store||!ReadObject(runtime,cs_store,"ownPetDic",own)||!ReadObject(runtime,cs_store,"petDic",all))throw std::runtime_error("The native kibo store is unavailable");
    std::uint64_t guid{};const auto base=TrialGuid(seed_guid,static_cast<std::uint32_t>(species_id));
    for(std::uint64_t salt{};salt<256;++salt){const auto candidate=base^salt;
        if(candidate&&!native_trial::GetNumeric(values,list,candidate)&&!DictionaryContains(runtime,own,candidate)&&!DictionaryContains(runtime,all,candidate)){guid=candidate;break;}}
    if(!guid)return {Tr("status.spawn-guid-exhausted", "No free trial GUID is available. Clear trial kibo before generating more")};
    operation = "select cottage slot";
    auto* data=values.Get(ui_store,"data");auto* boxes=values.Get(data,"petBoxList");
    std::vector<std::uint32_t> box_ids;
    for(auto* key:values.Keys(boxes)){const auto id=values.Integer(key);if(id&&id<=20)box_ids.push_back(static_cast<std::uint32_t>(id));}
    std::sort(box_ids.begin(),box_ids.end(),std::greater<>());
    std::uint32_t box{},slot{};
    auto try_slot=[&](std::uint32_t b,std::uint32_t s,bool recycle){auto* row=native_trial::GetNumeric(values,boxes,b);if(!row)return false;
        const auto current=values.Integer(native_trial::GetNumeric(values,row,s));if(current&&!(recycle&&native_trial::Recyclable(access,current)))return false;box=b;slot=s;return true;};
    if(job.target_box>=1&&job.target_box<=20&&job.target_slot>=1&&job.target_slot<=30)try_slot(job.target_box,job.target_slot,true);
    if(!box&&job.target_box>=1&&job.target_box<=20)for(std::uint32_t s=1;s<=30&&!box;++s)try_slot(job.target_box,s,false);
    for(const bool recycle:{false,true}){if(box)break;for(const auto b:box_ids){for(std::uint32_t s=1;s<=30&&!box;++s)try_slot(b,s,recycle);if(box)break;}}
    if(!box)return {Tr("status.spawn-full", "The cottage is full of owned kibo. Free a slot before generating a trial kibo")};
    // Guard admission precedes every publication. Pending/failed construction is
    // retained in the cleanup journal, so partial models are never abandoned.
    operation = "install local request guard";
    native_trial::EnsureGuard(runtime);
    operation = "retain local publication";
    native_trial::BeginLocalPet(access,guid,all,own,ui_store,list);
    spawned_guids.push_back(guid);native_trial::local_guids.push_back(guid);
    SpawnNote("guid="+std::to_string(guid)+" cfg="+std::to_string(species_id));
    const auto favor=job.favor_lv>=1&&job.favor_lv<=10?job.favor_lv:1U;
    const auto stage=job.star_soul_stage>=1&&job.star_soul_stage<=6?job.star_soul_stage:1U;
    const auto node=job.star_soul_node>=1&&job.star_soul_node<=StarSoulMaxNode(stage)?job.star_soul_node:1U;
    const auto color=(special==4||special==5)&&job.star_color_id>=1001&&job.star_color_id<=1015?job.star_color_id:0U;
    operation = "clone native kibo";
    bool cloned{};
    try {cloned=EnsureClonedPetInCSharpPetDic(runtime,guid,seed_guid,static_cast<std::uint32_t>(species_id),display_name,level,feature,rank,special,
        job.attr_value,genes,SpawnNote,favor,color,stage,node,job.wear_skin_id);}
    catch(...){native_trial::CaptureNativePet(access,guid);throw;}
    native_trial::CaptureNativePet(access,guid);
    if(!cloned)throw std::runtime_error("A complete native kibo clone is unavailable");
    operation = "collect species skills";
    std::vector<SkillEntry> species_skills;CollectSpeciesSkills(runtime,species_id,species_skills);
    auto customize=[&](native_trial::Values& v,Object* item){
        auto* comprehension=native_trial::Comprehension(v,job.dim_lv);v.Set(item,"comprehension",comprehension);v.Set(item,"kibo_comprehension",comprehension);
        native_trial::Number(v,item,"favor_lv",favor);native_trial::Number(v,item,"favor_val",FavorValForLevel(favor));
        for(const auto name:{"stage","star_soul_stage","starSoulStage"})native_trial::Number(v,item,name,stage);
        for(const auto name:{"node","star_soul_node","starSoulNode"})native_trial::Number(v,item,name,node);
        native_trial::Number(v,item,"color_mat_id",color);native_trial::Number(v,item,"colorMatId",color);native_trial::Number(v,item,"wear_skin_id",job.wear_skin_id);
        std::uint32_t sum{};for(const auto dim:job.dim_lv)sum+=dim>=1&&dim<=10?dim:6U;native_trial::Number(v,item,"grade",3000U+sum*180U+level*30U);
        auto* talents=v.NewTable();std::size_t ti{};for(const auto id:job.talent_ids)if(id)native_trial::SetNumeric(v,talents,++ti,v.Box<std::uint32_t>(id));v.Set(item,"talent_ids",talents);
        auto* skills=v.NewTable();auto* slots=v.NewTable();std::size_t index{};
        for(const auto& skill:species_skills){auto* entry=v.NewTable();native_trial::Number(v,entry,"skill_id",skill.id);native_trial::Number(v,entry,"skill_lv",skill.level);
            native_trial::Number(v,entry,"skill_slot",skill.slot);native_trial::Number(v,entry,"type",0U);native_trial::SetNumeric(v,skills,++index,entry);
            if(skill.slot==1||skill.slot==2||skill.slot==206||skill.slot==601)native_trial::SetNumeric(v,slots,skill.slot,entry);}
        v.Set(item,"skills",skills);v.Set(item,"skillSlotInfo",slots);
    };
    operation = "synchronize cottage model";
    auto* replaced=native_trial::GetNumeric(values,native_trial::GetNumeric(values,boxes,box),slot);const auto replaced_guid=values.Integer(replaced);
    if(replaced_guid&&native_trial::Recyclable(access,replaced_guid)){
        native_trial::SetNumeric(values,list,replaced_guid,nullptr);if(auto* index=values.Get(data,"petBoxIndex"))native_trial::SetNumeric(values,index,replaced_guid,nullptr);
    }
    try {native_trial::Synchronize(access,guid,seed_guid,static_cast<std::uint32_t>(species_id),display_name,level,rank,feature,special,box,slot,genes,customize);}
    catch(...){native_trial::CaptureUiPet(access,guid);throw;}
    native_trial::CaptureUiPet(access,guid);
    native_trial::SetNumber(access,native_trial::CsPet(access,guid),"boxId",box*100U+slot);
    operation = "synchronize combat attributes";
    SyncCSharpPetCombatAndAttrs(runtime,guid,level,job.dim_lv,species_skills,genes,"spawn",stage,node,job.wear_skin_id,job.talent_ids,display_name);
    operation = "refresh cottage page";
    try {
    if(auto* ui=values.GetGlobal("L_UI"))if(values.Get(ui,"getPage"))if(auto* page=native_trial::First(values.CallMethod(ui,"getPage",{values.String("pagePetBox")})))
        if(values.Get(page,"jumpToPetBoxIndex"))values.CallMethod(page,"jumpToPetBoxIndex",{values.Box<std::uint32_t>(box)});
    } catch(const std::exception& error) {native_trial::LogOptionalFailure("Open cottage box",error);}
    SpawnNote("DONE");
    return {LocalizedStatus("status.spawned", "Generated trial kibo with six attributes and {0} skills. See logs", {std::to_string(species_skills.size())})};
    } catch (const std::exception& error) {
        const auto detail = std::string("Generate trial kibo / ") + operation + ": " + error.what();
        SpawnNote("FAIL " + detail);
        throw std::runtime_error(detail);
    }
}

void MergeOwnedNamesIntoPetFile(const std::vector<Owned>& pets) {
    const std::string pet_path = std::string(kOutDir) + "\\pet.json";
    const std::string names_path = std::string(kOutDir) + "\\pet_names.json";
    auto rows = g_files.ReadTable(pet_path, {"id"}, {"name"});
    if (rows.empty()) return;
    std::unordered_map<int32_t, std::string> owned_names;
    for (const auto& pet : pets) {
        if (pet.config_id != 0 && !pet.name.empty()) owned_names.emplace(pet.config_id, pet.name);
    }
    for (auto& row : rows) {
        const auto id = row.at("id").get<std::int32_t>();
        auto name = row.at("name").get<std::string>();
        if (!UsableDisplayName(name)) {
            if (const auto it = owned_names.find(id); it != owned_names.end()) name = it->second;
        }
        row["name"] = std::move(name);
    }
    g_files.WriteTable(pet_path, rows);
    g_files.WriteTable(names_path, rows);
}

std::vector<std::string> Dump(Context& runtime) {

    std::vector<Owned> pets;
    std::string error;
    std::vector<std::string> lines;
    if (LoadOwned(runtime, pets, error)) {
        WriteOwned(pets);
        lines.push_back(LocalizedStatus("status.owned-exported", "owned_pets.json: {0} kibo {1}", {std::to_string(pets.size()), error}));
        error.clear();
    } else {
        lines.push_back(error);
    }
    std::string dna;
    std::string feature;
    std::string species;
    DumpTable(runtime, "TDPetTable", "pet.json", false, species);
    DumpTable(runtime, "TDPetDnaTable", "pet_dna.json", false, dna);
    DumpTable(runtime, "TDPetFeatureTable", "pet_feature.json", true, feature);
    MergeOwnedNamesIntoPetFile(pets);
    WriteSpecialTable();
    lines.push_back(species);
    lines.push_back(dna);
    lines.push_back(feature);
    lines.push_back(AuditAllPetSkills(runtime));
    lines.push_back(Tr("trial.text-152", "special.json wrote appearance types 0-5"));
    lines.push_back(std::string(Tr("trial.text-153", "Directory ")) + kOutDir);
    lines.push_back(Tr("trial.text-154", "Enter species, feature and genes as name:level:position"));
    return lines;
}

std::string DiagnosticValue(native_trial::Access& access,Object* value,int depth=2) {
    auto& v=access.values;if(!value)return "nil";const auto type=v.Type(value);
    if(type=="System.String")return v.Text(value);
    if(type=="System.Boolean")return v.Boolean(value)?"true":"false";
    if(type=="System.UInt64"||type=="System.UInt32")return std::to_string(v.Integer(value));
    if(type=="System.Int64")return std::to_string(access.runtime.Value<std::int64_t>(value));
    if(type=="System.Int32")return std::to_string(access.runtime.Value<std::int32_t>(value));
    if(type=="System.Double"||type=="System.Single"){std::ostringstream text;text<<v.Number(value);return text.str();}
    if(v.IsTable(value)){
        if(depth<=0)return "{...}";std::vector<std::string> rows;std::size_t count{};
        for(auto* key:v.Keys(value)){if(++count>16){rows.emplace_back("...");break;}rows.push_back(DiagnosticValue(access,key,0)+"="+DiagnosticValue(access,v.Get(value,key),depth-1));}
        std::sort(rows.begin(),rows.end());std::string result="{";for(const auto& row:rows){if(result.size()>1)result+=", ";result+=row;}return result+"}";
    }
    return type;
}

std::vector<std::string> ProbePetData(Context& runtime) {
    trial_kibo::DiagnosticLog out(g_files, "pet");
    if(!out)return {Tr("status.probe-write-failed", "Kibo diagnostic logging failed")};
    std::vector<Owned> owned;std::string error;
    if(!LoadOwned(runtime,owned,error))throw std::runtime_error(error);
    native_trial::Access access(runtime);auto& values=access.values;auto* store=native_trial::PetStore(access);auto* list=native_trial::PetList(access,store);
    out<<"owned-count="<<owned.size()<<" local-count="<<native_trial::local_guids.size()<<"\n";
    std::vector<std::uint64_t> targets;if(!owned.empty())targets.push_back(owned.front().guid);if(!native_trial::local_guids.empty())targets.push_back(native_trial::local_guids.back());
    for(const auto guid:targets){
        out<<"guid="<<guid<<" local="<<(native_trial::Local(guid)?"y":"n")<<"\n";
        if(auto* pet=native_trial::GetNumeric(values,list,guid)){
            out<<"skills="<<DiagnosticValue(access,values.Get(pet,"skills"))<<"\n";
            out<<"skillSlotInfo="<<DiagnosticValue(access,values.Get(pet,"skillSlotInfo"))<<"\n";
        }
        try {
            if(auto* pet=native_trial::First(values.CallMethod(store,"getCsPetData",{values.Box<std::uint64_t>(guid)}))) {
                out<<"native";
                for(const auto name:{"configId","lv","baseLv","boxId","type","grade","feature"})
                    out<<" "<<name<<"="<<DiagnosticValue(access,native_trial::Get(access,pet,name));
                out<<" attrs="<<access.runtime.Keys(native_trial::Get(access,pet,"attrDict")).size()<<"\n";
            }
        } catch(const std::exception& failure){out<<"native -> ERR: "<<failure.what()<<"\n";}
        for(const auto name:{"getPetSkills","getNewSkillSlotInfo","getPetPropertyInherentSkills","getPetPropertyMap","getPetProperty","getCsPetData"}){
            if(!values.Get(store,name))continue;
            try{const auto results=values.CallMethod(store,name,{values.Box<std::uint64_t>(guid)});out<<name<<" -> ";for(auto* result:results)out<<DiagnosticValue(access,result)<<" | ";out<<"\n";}
            catch(const std::exception& failure){out<<name<<" -> ERR: "<<failure.what()<<"\n";}
        }
    }
    return {Tr("status.probe-saved", "Kibo diagnostics written to logs")};
}

bool ClearTrialPets(Context& runtime, Plugin& plugin, bool uninstall_guard) {
    const char* operation = "leave local mount";
    try {
    {native_trial::Access access(runtime);native_trial::RestoreDetached(access);}
    if (plugin.local_mount_owned) {
        auto* play = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
        auto* plays = StaticObject(runtime, play, "m_AzurPlaysDict");
        Object* mount = DictionaryValueByClass(runtime, plays, "MountManager");
        if (!PlausibleObject(mount)) {
            auto* world = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
            mount = StaticObject(runtime, world, "<mountMgr>k__BackingField");
        }
        if (!PlausibleObject(mount)) return false;
        auto* klass = runtime.Functions().il2cpp_object_get_class(mount);
        const auto* leave = runtime.FindMethod(klass, "LeaveLocalMount", 2);
        bool immediate = true;
        void* args[]{nullptr, &immediate};
        Object* exception{};
        if (!leave || !InvokeDone(runtime, leave, mount, args, &exception)) return false;
        plugin.local_mount_owned = false;
    }
    operation = "restore formation";
    bool restored = false;
    RestoreOriginalFormation(runtime, &restored);
    if (!restored) return false;
    operation = "remove cottage model";
    if (!RemoveFromPetStore(runtime, plugin.spawned_guids, uninstall_guard)) return false;
    operation = "remove native kibo";
    {native_trial::Access access(runtime);native_trial::RemoveNativePets(access);}
    plugin.spawned_guids.clear();
    native_trial::local_guids.clear();
    operation = "restore local request guard";
    if(uninstall_guard){native_trial::Access access(runtime);native_trial::RestoreGuard(access);}
    plugin.auto_mount_appearance = false;
    plugin.mount_void_rescue = false;
    if (uninstall_guard) plugin.game_state_touched = false;
    return true;
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("Clear trial kibo / ") + operation + ": " + error.what());
    }
}

void LogRuntimeFailure(const Plugin& plugin, const char* message, int action_kind = 0) noexcept {
    try {
        auto detail = std::string("TrialKibo: ");
        if (action_kind) detail += "Action " + std::to_string(action_kind) + ": ";
        detail += message;
        if (plugin.core && plugin.core->log)
            plugin.core->log(plugin.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        if (!RuntimeAvailable(api))
            return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        Context runtime(*api, g_layout);
        return ClearTrialPets(runtime, *static_cast<Plugin*>(raw), true) ? Ok() : Fail(CABBIRD_STATUS_V1_FAILED);
    } catch (const std::exception& error) {
        const auto& plugin = *static_cast<Plugin*>(raw);
        LogRuntimeFailure(plugin, error.what());
        return Fail(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Fail(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        if (!plugin.hotkeys.ReleaseHolds()) return Fail(CABBIRD_STATUS_V1_FAILED);
        plugin.pending = {};
        plugin.auto_mount_appearance = false;
        plugin.mount_void_rescue = false;
        if (!plugin.game_state_touched && plugin.spawned_guids.empty() && !plugin.local_mount_owned && !native_trial::HasGuard()) return Ok();
        return plugin.il2cpp->with_runtime_v2(plugin.il2cpp->user, CleanupRuntime, &plugin);
    } catch (...) { return Fail(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL OnRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    struct ExportAfter { ~ExportAfter() { g_files.ScheduleFlush(); } } export_after;
    int action_kind{};
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        if (!RuntimeAvailable(api)) return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        Context runtime(*api, g_layout);
        Job job;
        {
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            job = plugin.pending;
            action_kind = job.kind;
            plugin.pending.kind = 0;
            if (job.kind == 2 || job.kind == 5 || job.kind == 6 || job.kind == 7)
                plugin.game_state_touched = true;
        }
        if (job.kind == 1) {
            SetLines(plugin, Dump(runtime));
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            plugin.catalog_loaded = 0;
        } else if (job.kind == 2) {
            SetLines(plugin, SpawnNative(runtime, job, plugin.spawned_guids));
        } else if (job.kind == 3) {
            const size_t n = plugin.spawned_guids.size();
            if (!ClearTrialPets(runtime, plugin, false)) {
                SetLines(plugin, {Tr("status.clear-failed", "Trial kibo cleanup failed. See logs")});
                return Ok();
            }
            SetLines(plugin, {LocalizedStatus("status.formation-cleared", "Cleared {0} trial kibo and restored the original kibo", {std::to_string(n)})});
        } else if (job.kind == 4) {
            SetLines(plugin, ProbePetData(runtime));
        } else if (job.kind == 5) {
            const uint64_t target_guid = plugin.spawned_guids.empty() ? 0 : plugin.spawned_guids.back();
            SetLines(plugin, EquipTrialPetToCurrentHero(runtime, job, target_guid));
        } else if (job.kind == 6) {
            const uint64_t target_guid = plugin.spawned_guids.empty() ? 0 : plugin.spawned_guids.back();
            bool started_ride = false;
            bool rescue_valid = false;
            float rescue_pos[3]{};
            float rescue_rot[4]{0.f, 0.f, 0.f, 1.f};
            SetLines(plugin, MountTrialPetLocally(runtime, job, target_guid, plugin.local_mount_owned, &started_ride, rescue_pos, rescue_rot,
                                                  &rescue_valid));
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            if (started_ride) {
                if (rescue_valid) {
                    plugin.mount_rescue_valid = true;
                    for (int i = 0; i < 3; ++i) plugin.mount_rescue_pos[i] = rescue_pos[i];
                    for (int i = 0; i < 4; ++i) plugin.mount_rescue_rot[i] = rescue_rot[i];
                    // Fast-poll rescue (every 20ms, up to ~0.6s) so async mount entity is relocated on the very first frame it spawns.
                    plugin.mount_void_rescue = true;
                    plugin.mount_void_retries = 30;
                    plugin.mount_void_timer = 0.02;  // check immediately next tick
                }
                const uint32_t sp = job.write_special != 0 ? EncodeSpecial(job.color, job.flash, job.colorful) : 0U;
                if (sp == 2 || sp == 3 || sp == 4 || sp == 5) {
                    plugin.auto_mount_appearance = true;
                    plugin.auto_mount_retries = 48;
                    plugin.auto_mount_timer = -0.85;  // wait ~1.0s so mount pose settles before flash detach/reattach
                    plugin.auto_mount_job = job;
                } else {
                    plugin.auto_mount_appearance = false;
                }
            } else {
                plugin.auto_mount_appearance = false;
                plugin.mount_void_rescue = false;
            }
        } else if (job.kind == 7) {
            SetLines(plugin, ApplyMountFlashAppearance(runtime, job));
        } else if (job.kind == 8) {
            bool applied = false;
            ApplyMountFlashAppearance(runtime, job, &applied);
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            if (applied) {
                plugin.auto_mount_appearance = false;
                plugin.lines = {Tr("trial.text-160", "Mount ready with appearance synced. Click again to dismount")};
            }
        } else if (job.kind == 9) {
            bool still_void = true;
            float px = 0, py = 0, pz = 0, qx = 0, qy = 0, qz = 0, qw = 1;
            bool valid = false;
            {
                std::lock_guard<std::recursive_mutex> lock(plugin.gate);
                valid = plugin.mount_rescue_valid;
                px = plugin.mount_rescue_pos[0];
                py = plugin.mount_rescue_pos[1];
                pz = plugin.mount_rescue_pos[2];
                qx = plugin.mount_rescue_rot[0];
                qy = plugin.mount_rescue_rot[1];
                qz = plugin.mount_rescue_rot[2];
                qw = plugin.mount_rescue_rot[3];
            }
            std::exception_ptr rescue_error;
            try {
                if (valid) RescueMountFromVoid(runtime, px, py, pz, qx, qy, qz, qw, &still_void);
            } catch (...) { rescue_error = std::current_exception(); }
            bool give_up_rollback = false;
            {
                std::lock_guard<std::recursive_mutex> lock(plugin.gate);
                if (!still_void || plugin.mount_void_retries <= 0) {
                    plugin.mount_void_rescue = false;
                    if (!still_void) {
                        plugin.lines = {Tr("trial.text-161", "Mount position recovered. Click again to dismount")};
                    } else {
                        give_up_rollback = true;
                        plugin.auto_mount_appearance = false;
                    }
                }
            }
            if (give_up_rollback) {
                // Mount entity never spawned (mid==0) after retries -> call LeaveLocalMount to restore hero cleanly!
                auto* play_cls = runtime.FindClassAnyImage("Azur.Gameplay.Core.Play", "AzurPlay");
                auto* plays = play_cls != nullptr ? StaticObject(runtime, play_cls, "m_AzurPlaysDict") : nullptr;
                Object* mm = DictionaryValueByClass(runtime, plays, "MountManager");
                if (PlausibleObject(mm)) {
                    auto* mm_cls = runtime.Functions().il2cpp_object_get_class(mm);
                    if (const auto* leave_fn = runtime.FindMethod(mm_cls, "LeaveLocalMount", 2)) {
                        bool imm = true;
                        void* largs[]{nullptr, &imm};
                        Object* exc = nullptr;
                        if (InvokeDone(runtime, leave_fn, mm, largs, &exc)) plugin.local_mount_owned = false;
                    }
                }
                SetLines(plugin, {Tr("trial.text-162", "Mount has no entity (mid=0); dismounted to recover the character. See logs")});
            }
            if (rescue_error) std::rethrow_exception(rescue_error);
        } else if (job.kind == 10) {
            SetLines(plugin, TickOrFillLocalTrialPetSp(runtime, 1, 0.0, true));
        } else if (job.kind == 11) {
            TickOrFillLocalTrialPetSp(runtime, 0, 0.25, false);
        } else if (job.kind == 12) {
            SetLines(plugin, TickOrFillLocalTrialPetSp(runtime, 2, 0.0, true));
        } else if (job.kind == 13) {
            SetLines(plugin, RestoreOriginalFormation(runtime));
        }
        return Ok();
    } catch (const std::exception& error) {
        const auto& plugin = *static_cast<Plugin*>(raw);
        LogRuntimeFailure(plugin, error.what(), action_kind);
        return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        return Fail(CABBIRD_STATUS_V1_FAILED);
    }
}

void Queue(Plugin& plugin, int kind, bool from_picker, uint32_t equip_slot);

CabbirdStatusV1 BindHotkeys(Plugin& plugin, const CabbirdHostApiV1* host) {
    using Hotkeys = cabbird::plugins::FeatureHotkeys;
    const auto action = [&plugin](int kind) {
        return [&plugin, kind] {
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            if (plugin.ui_state.enable_hotkeys != 0 && !plugin.busy && plugin.pending.kind == 0)
                Queue(plugin, kind, true, 0);
        };
    };
    return plugin.hotkeys.Bind(host, g_text, {
        {"mount", "hotkeys.mount", "Mount / Dismount", {}, {}, action(6), {VK_F6}},
        {"energy", "hotkeys.energy", "Fill energy (Q)", {}, {}, action(10), {VK_F7}},
        {"break", "hotkeys.break", "Activate break skill (Boss)", {}, {}, action(12), {VK_F8}}});
}

void CABBIRD_CALL Update(void* raw, double dt) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        CabbirdWindowStateV1 window_state{sizeof(window_state)};
        if (plugin.window.id == 0 || !Succeeded(plugin.windows->state(plugin.windows->user, plugin.window, &window_state)) ||
            window_state.open == 0) plugin.hotkeys.CancelCapture();
        static_cast<void>(plugin.hotkeys.Update());
        if(native_trial::guard.hook.handle.id&&!native_trial::local_guids.empty()) {
            const auto status=native_trial::guard.hooks->refresh(native_trial::guard.hooks->user,native_trial::guard.hook.handle);
            if(!Succeeded(status)&&!native_trial::guard.coverage_reported) {
                native_trial::guard.coverage_reported=true;
                LogRuntimeFailure(plugin,"The native trial request guard lost dispatch coverage");
            }
        }
        Job job;
        {
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            if (plugin.busy) return;
            if (plugin.pending.kind == 0) {
                const double step = (dt > 0.0 && dt < 1.0) ? dt : 0.016;
                if (plugin.mount_void_rescue && plugin.mount_rescue_valid) {
                    plugin.mount_void_timer += step;
                    if (plugin.mount_void_timer >= 0.02) {
                        plugin.mount_void_timer = 0.0;
                        plugin.pending = {};
                        plugin.pending.kind = 9;
                    } else {
                        return;
                    }
                } else if (plugin.auto_mount_appearance) {
                    plugin.auto_mount_timer += step;
                    if (plugin.auto_mount_timer < 0.15) return;
                    plugin.auto_mount_timer = 0.0;
                    plugin.pending = plugin.auto_mount_job;
                    plugin.pending.kind = 8;
                } else if (plugin.ui_state.auto_local_sp != 0 && !plugin.spawned_guids.empty()) {
                    plugin.local_sp_timer += step;
                    if (plugin.local_sp_timer < 0.25) return;
                    plugin.local_sp_timer = 0.0;
                    plugin.pending = {};
                    plugin.pending.kind = 11;
                } else {
                    return;
                }
            }
            job = plugin.pending;
            // Consume an attempt even when the runtime service cannot enter
            // OnRuntime. Failed callbacks must not turn bounded work into a loop.
            if (job.kind == 8 && --plugin.auto_mount_retries <= 0) plugin.auto_mount_appearance = false;
            if (job.kind == 9 && --plugin.mount_void_retries <= 0) plugin.mount_void_rescue = false;
            plugin.busy = true;
        }
        const auto status = plugin.il2cpp->with_runtime_v2(plugin.il2cpp->user, OnRuntime, &plugin);
        if (!Succeeded(status)) SetLines(plugin, {Tr("status.operation-unavailable", "The requested operation is unavailable. See the log")});
        std::lock_guard<std::recursive_mutex> lock(plugin.gate);
        if (!Succeeded(status)) plugin.pending.kind = 0;
        plugin.busy = false;
    } catch (...) {
        auto& plugin = *static_cast<Plugin*>(raw);
        std::lock_guard<std::recursive_mutex> lock(plugin.gate);
        plugin.busy = false;
    }
}

void SyncManualFields(UiState& form) {
    // Picker selections use authoritative numeric IDs directly so duplicate names
    // (e.g. 531053 vs 531159 鲁莽) never collide on reverse lookup.
    if (form.species_id > 0) {
        CopyText(form.species, sizeof(form.species), std::to_string(form.species_id));
    } else {
        form.species[0] = '\0';
    }
    if (form.feature_id > 0) {
        form.write_feature = 1;
        CopyText(form.feature, sizeof(form.feature), std::to_string(form.feature_id));
    } else {
        form.write_feature = 0;
        form.feature[0] = '\0';
    }
    if (!form.selected_genes.empty()) {
        std::string built;
        for (size_t i = 0; i < form.selected_genes.size(); ++i) {
            const auto& gene = form.selected_genes[i];
            if (i != 0) built += ',';
            // Real pets store 1-based pos (1..4).
            built += std::to_string(gene.id) + ':' + std::to_string(gene.level) + ':' + std::to_string(i + 1);
        }
        CopyText(form.genes, sizeof(form.genes), built);
        form.write_genes = 1;
    } else {
        form.write_genes = 0;
        form.genes[0] = '\0';
    }
    if (form.special_mode >= 0) {
        form.write_special = 1;
        form.flash = (form.special_mode == 2 || form.special_mode == 3 || form.special_mode == 5) ? 1 : 0;
        form.color = (form.special_mode == 1 || form.special_mode == 3) ? 1 : 0;
        form.colorful = (form.special_mode == 4 || form.special_mode == 5) ? 1 : 0;
    } else {
        form.write_special = 0;
    }
}

void Queue(Plugin& plugin, int kind, bool from_picker = true, uint32_t equip_slot = 0) {
    std::lock_guard<std::recursive_mutex> lock(plugin.gate);
    if (plugin.busy) return;
    auto& form = plugin.ui_state;
    if (from_picker && (kind == 2 || kind == 5 || kind == 6 || kind == 7)) SyncManualFields(form);
    Job job{};
    job.kind = kind;
    job.seed_index = 0;
    job.level = (form.level >= 1 && form.level <= 90) ? form.level : 10U;
    job.rank = 0;
    job.favor_lv = (form.favor_lv >= 1 && form.favor_lv <= 10) ? form.favor_lv : 1U;
    job.star_soul_stage = (form.star_soul_stage >= 1 && form.star_soul_stage <= 6) ? form.star_soul_stage : 1U;
    const uint32_t ss_max = StarSoulMaxNode(job.star_soul_stage);
    job.star_soul_node = (form.star_soul_node >= 1 && form.star_soul_node <= ss_max) ? form.star_soul_node : 1U;
    job.wear_skin_id = form.wear_skin_id;
    for (int i = 0; i < 3; ++i) job.talent_ids[i] = form.talent_ids[i];
    job.attr_value = 0;
    job.star_color_id = form.star_color_id;
    job.equip_slot = equip_slot;
    job.target_box = form.target_box <= 20 ? form.target_box : 0U;
    job.target_slot = form.target_slot <= 30 ? form.target_slot : 0U;
    for (int i = 0; i < 6; ++i) job.dim_lv[i] = form.dim_lv[i];
    job.write_feature = form.write_feature;
    job.write_genes = form.write_genes;
    job.write_special = form.write_special;
    job.flash = form.flash;
    job.color = form.color;
    job.colorful = form.colorful;
    job.auto_local_sp = form.auto_local_sp;
    job.enable_hotkeys = form.enable_hotkeys;
    job.special = EncodeSpecial(job.color, job.flash, job.colorful);
    std::memcpy(job.species, form.species, sizeof(job.species));
    std::memcpy(job.feature, form.feature, sizeof(job.feature));
    std::memcpy(job.genes, form.genes, sizeof(job.genes));
    std::memcpy(job.custom_name, form.custom_name, sizeof(job.custom_name));
    plugin.pending = job;
}

bool PickButton(const CabbirdUiServiceV1* ui, const std::string& label, float width, bool selected) {
    if (ui == nullptr) return false;
    if (Has(ui, offsetof(CabbirdUiServiceV1, button_selected), sizeof(ui->button_selected)) && ui->button_selected != nullptr)
        return ui->button_selected(ui->user, StringView(label), width, 0.0f, selected ? 1 : 0, 1) != 0;
    return ui->button != nullptr && ui->button(ui->user, StringView(label), width, 0.0f) != 0;
}

void SameLine(const CabbirdUiServiceV1* ui) {
    if (ui != nullptr && Has(ui, offsetof(CabbirdUiServiceV1, same_line), sizeof(ui->same_line)) && ui->same_line != nullptr)
        ui->same_line(ui->user, 0.0f, 6.0f);
}

void EnsureCatalog(Plugin& plugin) {
    if (plugin.catalog_loaded != 0) return;
    plugin.catalog_loaded = 1;
    plugin.pet_catalog = LoadCatalogFile("pet_names.json", false);
    if (plugin.pet_catalog.empty()) plugin.pet_catalog = LoadCatalogFile("pet.json", false);
    {
        std::unordered_map<int32_t, int32_t> mount_tags;
        for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\mount_list.json", {"id", "air"})) {
            const auto id = row.at("id").get<std::int32_t>();
            const auto air = row.at("air").get<std::int32_t>();
            if (id > 0) mount_tags[id] = (air == 2 || air == 6) ? 2 : 1;
        }
        for (auto& entry : plugin.pet_catalog) {
            if (const auto it = mount_tags.find(entry.id); it != mount_tags.end()) entry.mount_tag = it->second;
        }
    }
    {
        struct MetaRow { int32_t elem; int32_t tag; int32_t show; };
        std::unordered_map<int32_t, MetaRow> meta;
        for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\pet_meta.json", {"id", "elem", "tag", "show"})) {
            const auto id = row.at("id").get<std::int32_t>();
            if (id > 0) meta[id] = {row.at("elem").get<std::int32_t>(),
                row.at("tag").get<std::int32_t>(), row.at("show").get<std::int32_t>()};
        }
        if (!meta.empty()) {
            std::vector<CatalogEntry> filtered;
            filtered.reserve(plugin.pet_catalog.size());
            for (auto& entry : plugin.pet_catalog) {
                if (const auto it = meta.find(entry.id); it != meta.end()) {
                    if (it->second.show == 0) continue;
                    entry.elem = it->second.elem;
                    entry.battle_tag = it->second.tag;
                }
                filtered.push_back(std::move(entry));
            }
            plugin.pet_catalog = std::move(filtered);
        }
    }
    plugin.dna_catalog = LoadCatalogFile("pet_dna.json", true);
    std::sort(plugin.dna_catalog.begin(), plugin.dna_catalog.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
        if (a.rarity != b.rarity) return a.rarity > b.rarity;
        return a.id < b.id;
    });
    plugin.feature_catalog = LoadCatalogFile("pet_feature.json", false);
    plugin.skin_catalog.clear();
    for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\pet_skins.json",
            {"id", "kiboId", "isNormal"}, {"name"})) {
        SkinEntry entry{};
        entry.id = row.at("id").get<std::int32_t>();
        entry.kibo_id = row.at("kiboId").get<std::int32_t>();
        entry.is_normal = row.at("isNormal").get<std::int32_t>();
        entry.name = row.at("name").get<std::string>();
        if (entry.id > 0) plugin.skin_catalog.push_back(std::move(entry));
    }
    plugin.talent_catalog.clear();
    for (const auto& row : g_files.ReadTable(std::string(kOutDir) + "\\home_talents.json", {"id", "lv"}, {"name"})) {
        TalentEntry entry{};
        entry.id = row.at("id").get<std::int32_t>();
        entry.lv = row.at("lv").get<std::int32_t>();
        entry.name = row.at("name").get<std::string>();
        if (entry.id > 0) plugin.talent_catalog.push_back(std::move(entry));
    }
    SyncPicker(plugin, plugin.ui_state);
}

void SyncPicker(Plugin& plugin, UiState& form) {
    if (form.picker_synced != 0) return;
    form.picker_synced = 1;
    if (form.species[0] != '\0') {
        char* end = nullptr;
        const auto id = std::strtol(form.species, &end, 10);
        if (*end == '\0' && id > 0) form.species_id = id;
        else for (const auto& entry : plugin.pet_catalog) {
            if (entry.name != form.species) continue;
            form.species_id = entry.id;
            break;
        }
    }
    if (form.species_id == 0 && !plugin.pet_catalog.empty()) {
        form.species_id = plugin.pet_catalog.front().id;
        CopyText(form.species, sizeof(form.species), plugin.pet_catalog.front().name);
    }
    if (form.feature[0] != '\0') {
        char* end = nullptr;
        const auto id = std::strtol(form.feature, &end, 10);
        if (*end == '\0' && id > 0) form.feature_id = id;
        else for (const auto& entry : plugin.feature_catalog) {
            if (entry.name != form.feature) continue;
            form.feature_id = entry.id;
            break;
        }
    }
    if (form.feature_id == 0 && !plugin.feature_catalog.empty()) {
        form.feature_id = plugin.feature_catalog.front().id;
        CopyText(form.feature, sizeof(form.feature), plugin.feature_catalog.front().name);
    }
    if (form.genes[0] != '\0' && form.selected_genes.empty()) {
        std::vector<Gene> parsed;
        std::string error;
        if (ParseGenes(form.genes, LoadNameTable("pet_dna.json"), parsed, error)) {
            for (const auto& gene : parsed) {
                if (form.selected_genes.size() == 12) break;
                form.selected_genes.push_back(SelectedGeneState{static_cast<int32_t>(gene.id), std::min(gene.level, 10U)});
            }
        }
    }
}

void SyncLegacyPreset(Plugin& plugin, UiState& form) {
    // Legacy files retain the exact manual inputs, including gene positions.
    UiState picker = form;
    picker.species_id = 0;
    picker.feature_id = 0;
    picker.selected_genes.clear();
    picker.picker_synced = 0;
    SyncPicker(plugin, picker);
    form.species_id = picker.species_id;
    form.feature_id = form.write_feature != 0 ? picker.feature_id : 0;
    form.selected_genes = std::move(picker.selected_genes);
    form.picker_synced = 1;
}

void CABBIRD_CALL RefreshTables(void* raw, CabbirdGenerationHandleV1) noexcept {
    try {
        auto overrides = g_files.ReadTableOverrides();
        auto& plugin = *static_cast<Plugin*>(raw);
        std::lock_guard lock(plugin.gate);
        g_files.PublishTableOverrides(std::move(overrides));
        plugin.catalog_loaded = 0;
    } catch (...) {}
}

void CABBIRD_CALL LoadPreset(void* raw, CabbirdGenerationHandleV1 task) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        size_t slot;
        UiState preset;
        bool stored;
        {
            std::lock_guard lock(plugin.gate);
            if (plugin.preset_load.id != task.id) return;
            slot = plugin.preset_load_slot;
            stored = !plugin.presets[slot].is_null();
            if (stored) preset = DecodeState(plugin.presets[slot]);
        }
        const bool imported = LoadCfgFromPath(PresetPath(slot), preset);
        std::lock_guard lock(plugin.gate);
        if (plugin.preset_load.id != task.id) return;
        plugin.preset_load = {};
        if (imported) {
            EnsureCatalog(plugin);
            SyncLegacyPreset(plugin, preset);
            plugin.presets[slot] = EncodeState(preset);
            plugin.presets_dirty = true;
        }
        if (imported || stored) {
            plugin.ui_state = std::move(preset);
            SaveSettings(plugin);
        } else {
            SetLines(plugin, {LocalizedStatus("preset.empty", "Preset {0} is empty", {std::to_string(slot + 1)})});
        }
    } catch (...) {}
}

std::string CatalogLabel(const std::vector<CatalogEntry>& catalog, int32_t id, const std::string& fallback) {
    if (const auto* entry = FindCatalog(catalog, id)) return entry->name;
    return fallback;
}

void DrawPicker(Plugin& plugin) {
    const auto* ui = plugin.ui;
    auto& form = plugin.ui_state;
    const bool numbers = ui->input_uint32 != nullptr;
    const bool text = ui->input_text != nullptr;
    const bool child = ui->begin_child && ui->end_child;
    if (form.special_mode < -1 || form.special_mode > 5) form.special_mode = 0;
    if (form.wear_skin_id && std::none_of(plugin.skin_catalog.begin(), plugin.skin_catalog.end(), [&](const SkinEntry& skin) {
        return skin.kibo_id == form.species_id && static_cast<uint32_t>(skin.id) == form.wear_skin_id;
    })) form.wear_skin_id = 0;
    const auto species_name = form.species_id > 0 ? CatalogLabel(plugin.pet_catalog, form.species_id, Tr("trial.text-164", "Not selected")) : Tr("trial.text-164", "Not selected");
    ui->text(ui->user, StringView(species_name));
    if (plugin.pet_catalog.empty())
        ui->text(ui->user, StringView(Tr("trial.text-173", "The list is empty; export and refresh the tables in Presets")));
    if (!ui->begin_tab_bar(ui->user, StringView("trial-kibo.picker"), 0)) return;
    {
    struct EndBar { const CabbirdUiServiceV1* ui; ~EndBar() { ui->end_tab_bar(ui->user); } } bar{ui};
    const auto tab = [&](const char* key, const char* label, auto&& body) {
        if (!ui->begin_tab_item(ui->user, StringView(Tr(key, label)), nullptr, 0, 1)) return;
        struct EndItem { const CabbirdUiServiceV1* ui; ~EndItem() { ui->end_tab_item(ui->user); } } item{ui};
        body();
    };
    tab("picker.species", "Kibo", [&] {
        if (text) ui->input_text(ui->user, StringView(Tr("trial.text-197", "Search kibo")), form.species_filter, sizeof(form.species_filter), 0);
        if (PickButton(ui, Tr("trial.text-198", "All##mflt"), 0.0f, form.species_mount_filter == 0)) form.species_mount_filter = 0;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-199", "Flying##mflt"), 0.0f, form.species_mount_filter == 2)) form.species_mount_filter = 2;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-200", "Rideable##mflt"), 0.0f, form.species_mount_filter == 1)) form.species_mount_filter = 1;
        // Cottage-style main element filter
        {
            static const int32_t kElems[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
            const std::string kElemLabels[10] = {Tr("trial.text-202", "All elements"), Tr("trial.text-029", "Fire"), Tr("trial.text-030", "Wind"), Tr("trial.text-031", "Earth"), Tr("trial.text-032", "Wood"), Tr("trial.text-033", "Ice"), Tr("trial.text-034", "Water"), Tr("trial.text-035", "Thunder"), Tr("trial.text-036", "Light"), Tr("trial.text-037", "Dark")};
            for (int i = 0; i < 10; ++i) {
                if (i != 0 && i != 5) SameLine(ui);
                if (PickButton(ui, std::string(kElemLabels[i]) + "##eflt" + std::to_string(i), 0.0f,
                               form.species_elem_filter == kElems[i]))
                    form.species_elem_filter = kElems[i];
            }
        }
        // Cottage-style battle role filter
        {
            static const int32_t kRoles[5] = {0, 2001, 2002, 2003, 2004};
            const std::string kRoleLabels[5] = {Tr("trial.text-203", "All roles"), Tr("trial.text-038", "Damage"), Tr("trial.text-039", "Break"), Tr("trial.text-040", "Support"), Tr("trial.text-041", "Healing")};
            for (int i = 0; i < 5; ++i) {
                if (i != 0) SameLine(ui);
                if (PickButton(ui, std::string(kRoleLabels[i]) + "##rrole" + std::to_string(i), 0.0f,
                               form.species_role_filter == kRoles[i]))
                    form.species_role_filter = kRoles[i];
            }
        }
        if (child) {
            ui->begin_child(ui->user, StringView("trial-kibo.pet-list"), 0.0f, 260.0f, 0);
            int shown = 0;
            for (const auto& entry : plugin.pet_catalog) {
                if (form.species_mount_filter == 2 && entry.mount_tag != 2) continue;
                if (form.species_mount_filter == 1 && entry.mount_tag != 1) continue;
                if (form.species_elem_filter != 0 && entry.elem != form.species_elem_filter) continue;
                if (form.species_role_filter != 0 && entry.battle_tag != form.species_role_filter) continue;
                if (!FilterHit(entry, form.species_filter)) continue;
                ++shown;
                auto label = entry.name;
                const auto en = ElemName(entry.elem);
                const auto rn = RoleName(entry.battle_tag);
                if (en[0] != '\0' || rn[0] != '\0') {
                    label += " [";
                    if (en[0] != '\0') label += en;
                    if (en[0] != '\0' && rn[0] != '\0') label += "/";
                    if (rn[0] != '\0') label += rn;
                    label += "]";
                }
                if (entry.mount_tag == 2) label += Tr("trial.text-204", " [Flying]");
                else if (entry.mount_tag == 1) label += Tr("trial.text-205", " [Rideable]");
                label += " (" + std::to_string(entry.id) + ")";
                if (PickButton(ui, label, -1.0f, entry.id == form.species_id)) {
                    form.species_id = entry.id;
                    CopyText(form.species, sizeof(form.species), entry.name);
                }
            }
            if (shown == 0) ui->text(ui->user, StringView(Tr("trial.text-206", "No matching kibo")));
            ui->end_child(ui->user);
        }
    });
    tab("picker.attributes", "Attributes", [&] {
        if (numbers) {
            ui->input_uint32(ui->user, StringView(Tr("trial.text-184", "Level (1-90)")), &form.level, 1, 10);
            if (form.level < 1) form.level = 1;
            if (form.level > 90) form.level = 90;
            ui->input_uint32(ui->user, StringView(Tr("trial.text-185", "Favor level (1-10)")), &form.favor_lv, 1, 1);
            if (form.favor_lv < 1) form.favor_lv = 1;
            if (form.favor_lv > 10) form.favor_lv = 10;
            if (ui->button(ui->user, StringView(Tr("settings.favor-one", "Lv1##favor")), 0.0f, 0.0f) != 0) form.favor_lv = 1;
            SameLine(ui);
            if (ui->button(ui->user, StringView(Tr("settings.favor-five", "Lv5##favor")), 0.0f, 0.0f) != 0) form.favor_lv = 5;
            SameLine(ui);
            if (ui->button(ui->user, StringView(Tr("trial.text-186", "Max favor (10)##favor")), 0.0f, 0.0f) != 0) form.favor_lv = 10;
            SameLine(ui);
            ui->text(ui->user, StringView(LocalizedStatus("settings.favor-value", "Favor value {0}", {std::to_string(FavorValForLevel(form.favor_lv))})));
            ui->input_uint32(ui->user, StringView(Tr("trial.text-188", "Star soul stage (1-5 evolution, 6 max)")), &form.star_soul_stage, 1, 1);
            if (form.star_soul_stage < 1) form.star_soul_stage = 1;
            if (form.star_soul_stage > 6) form.star_soul_stage = 6;
            const uint32_t max_ss_node = StarSoulMaxNode(form.star_soul_stage);
            ui->input_uint32(ui->user, StringView(LocalizedStatus("settings.soul-node", "Star soul node (1-{0})", {std::to_string(max_ss_node)})), &form.star_soul_node, 1, 1);
            if (form.star_soul_node < 1) form.star_soul_node = 1;
            if (form.star_soul_node > max_ss_node) form.star_soul_node = max_ss_node;
            if (ui->button(ui->user, StringView(Tr("trial.text-190", "Initial (1-1)##ss")), 0.0f, 0.0f) != 0) {
                form.star_soul_stage = 1;
                form.star_soul_node = 1;
            }
            SameLine(ui);
            if (ui->button(ui->user, StringView(Tr("trial.text-191", "Evolution 1 (1-2)##ss")), 0.0f, 0.0f) != 0) {
                form.star_soul_stage = 1;
                form.star_soul_node = 2;
            }
            SameLine(ui);
            if (ui->button(ui->user, StringView(Tr("trial.text-192", "Max star soul (6-1)##ss")), 0.0f, 0.0f) != 0) {
                form.star_soul_stage = 6;
                form.star_soul_node = 1;
            }
            SameLine(ui);
            ui->text(ui->user, StringView(LocalizedStatus("settings.skill-bonus", "Skill+{0}", {std::to_string(StarSoulSkillBonus(form.star_soul_stage, form.star_soul_node))})));
            ui->input_uint32(ui->user, StringView(Tr("trial.text-194", "Box (0=last, 1-20)")), &form.target_box, 1, 1);
            if (form.target_box > 20) form.target_box = 20;
            ui->input_uint32(ui->user, StringView(Tr("trial.text-195", "Slot (0=free, 1-30)")), &form.target_slot, 1, 1);
            if (form.target_slot > 30) form.target_slot = 30;
        }
        ui->separator(ui->user);
        ui->text(ui->user, StringView(Tr("trial.text-221", "Aptitudes")));
        if (ui->button(ui->user, StringView(Tr("trial.text-222", "All A (6)##dim")), 0.0f, 0.0f) != 0) { for (int i = 0; i < 6; ++i) form.dim_lv[i] = 6; }
        SameLine(ui);
        if (ui->button(ui->user, StringView(Tr("trial.text-223", "All S (7)##dim")), 0.0f, 0.0f) != 0) { for (int i = 0; i < 6; ++i) form.dim_lv[i] = 7; }
        SameLine(ui);
        if (ui->button(ui->user, StringView(Tr("trial.text-224", "All SS (8)##dim")), 0.0f, 0.0f) != 0) { for (int i = 0; i < 6; ++i) form.dim_lv[i] = 8; }
        SameLine(ui);
        if (ui->button(ui->user, StringView(Tr("trial.text-225", "All SSS (9)##dim")), 0.0f, 0.0f) != 0) { for (int i = 0; i < 6; ++i) form.dim_lv[i] = 9; }
        if (numbers) {
            const std::string kDimLabels[6] = {
                Tr("trial.text-226", "HP aptitude##dim0"), Tr("trial.text-227", "Attack aptitude##dim1"), Tr("trial.text-228", "Defense aptitude##dim2"),
                Tr("trial.text-229", "Break aptitude##dim3"), Tr("trial.text-230", "Critical aptitude##dim4"), Tr("trial.text-231", "Speed aptitude##dim5")
            };
            for (int i = 0; i < 6; ++i) {
                ui->input_uint32(ui->user, StringView(kDimLabels[i]), &form.dim_lv[i], 1, 1);
                if (form.dim_lv[i] < 1) form.dim_lv[i] = 1;
                if (form.dim_lv[i] > 10) form.dim_lv[i] = 10;
            }
        }
        ui->separator(ui->user);
        ui->text(ui->user, StringView(Tr("trial.text-207", "Feature")));
        {
            int col = 0;
            auto feature_button = [&](const std::string& label, int32_t id, bool selected) {
                if (col != 0) SameLine(ui);
                if (PickButton(ui, label, 0.0f, selected)) {
                    form.feature_id = id;
                    form.write_feature = id > 0 ? 1 : 0;
                    if (id > 0) {
                        if (const auto* entry = FindCatalog(plugin.feature_catalog, id))
                            CopyText(form.feature, sizeof(form.feature), entry->name);
                    } else {
                        form.feature[0] = '\0';
                    }
                }
                col = (col + 1) % 2;
            };
            for (const auto& entry : plugin.feature_catalog) feature_button(entry.name, entry.id, entry.id == form.feature_id);
        }
    });
    tab("picker.genes", "Genes", [&] {
        if (text) ui->input_text(ui->user, StringView(Tr("trial.text-210", "Search genes")), form.dna_filter, sizeof(form.dna_filter), 0);
        if (PickButton(ui, Tr("trial.text-211", "All##rflt"), 0.0f, form.dna_rarity_filter == 0)) form.dna_rarity_filter = 0;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-212", "Rainbow 6##rflt"), 0.0f, form.dna_rarity_filter == 6)) form.dna_rarity_filter = 6;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-213", "Gold 5##rflt"), 0.0f, form.dna_rarity_filter == 5)) form.dna_rarity_filter = 5;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-214", "Purple 4##rflt"), 0.0f, form.dna_rarity_filter == 4)) form.dna_rarity_filter = 4;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-215", "Blue 3##rflt"), 0.0f, form.dna_rarity_filter == 3)) form.dna_rarity_filter = 3;
        SameLine(ui);
        if (PickButton(ui, Tr("trial.text-216", "Negative##rflt"), 0.0f, form.dna_rarity_filter == -1)) form.dna_rarity_filter = -1;
        if (child) {
            ui->begin_child(ui->user, StringView("trial-kibo.dna-list"), 0.0f, 220.0f, 0);
            int shown = 0;
            for (const auto& entry : plugin.dna_catalog) {
                if (form.dna_rarity_filter > 0 && entry.rarity != form.dna_rarity_filter) continue;
                if (form.dna_rarity_filter == -1 && entry.rarity > 2) continue;
                if (!FilterHit(entry, form.dna_filter)) continue;
                ++shown;
                bool selected = false;
                for (const auto& gene : form.selected_genes) selected = selected || gene.id == entry.id;
                std::string label = DnaRarityTag(entry.rarity);
                if (!label.empty()) label += " ";
                label += entry.name + " (" + std::to_string(entry.id) + ")";
                if (PickButton(ui, label, -1.0f, selected)) {
                    const auto it = std::find_if(form.selected_genes.begin(), form.selected_genes.end(),
                                                 [&](const SelectedGeneState& gene) { return gene.id == entry.id; });
                    if (it != form.selected_genes.end())
                        form.selected_genes.erase(it);
                    else if (form.selected_genes.size() < 12)
                        form.selected_genes.push_back(SelectedGeneState{entry.id, 0});
                }
            }
            if (shown == 0) ui->text(ui->user, StringView(Tr("trial.text-217", "No matching genes")));
            ui->end_child(ui->user);
        }
        if (!form.selected_genes.empty()) {
            int remove_index = -1;
            for (size_t i = 0; i < form.selected_genes.size(); ++i) {
                auto& gene = form.selected_genes[i];
                const auto name = CatalogLabel(plugin.dna_catalog, gene.id, std::to_string(gene.id).c_str());
                const auto tag = "##gene_" + std::to_string(i);
                ui->text(ui->user, StringView(LocalizedStatus("settings.gene", "{0}. {1} ({2}) Lv{3}",
                    {std::to_string(i + 1), name, std::to_string(gene.id), std::to_string(gene.level)})));
                if (ui->button(ui->user, StringView(Tr("settings.gene-down", "Lv-") + tag), 0.0f, 0.0f) != 0 && gene.level > 0) --gene.level;
                SameLine(ui);
                if (ui->button(ui->user, StringView(Tr("settings.gene-up", "Lv+") + tag), 0.0f, 0.0f) != 0 && gene.level < 10) ++gene.level;
                SameLine(ui);
                if (ui->button(ui->user, StringView(Tr("trial.text-219", "Remove") + tag), 0.0f, 0.0f) != 0) remove_index = static_cast<int>(i);
            }
            if (remove_index >= 0) form.selected_genes.erase(form.selected_genes.begin() + remove_index);
            if (ui->button(ui->user, StringView(Tr("trial.text-220", "Clear genes")), 0.0f, 0.0f) != 0) form.selected_genes.clear();
        }
    });
    tab("picker.appearance", "Appearance", [&] {
        if (text) {
            ui->input_text(ui->user, StringView(Tr("trial.text-181", "Custom name (blank for default)")), form.custom_name, sizeof(form.custom_name), 0);
        }
        // Skin picker (shown when selected species has skins in pet_skins.json)
        if (form.species_id > 0 && !plugin.skin_catalog.empty()) {
            std::vector<const SkinEntry*> matching;
            for (const auto& sk : plugin.skin_catalog) {
                if (sk.kibo_id == form.species_id) {
                    matching.push_back(&sk);
                }
            }
            if (!matching.empty()) {
                ui->text(ui->user, StringView(Tr("trial.text-182", "Kibo skin")));
                if (PickButton(ui, Tr("trial.text-183", "Default##skin0"), 0.0f, form.wear_skin_id == 0)) form.wear_skin_id = 0;
                for (const auto* sk : matching) {
                    if (PickButton(ui, sk->name + "##sk" + std::to_string(sk->id), 0.0f,
                                   form.wear_skin_id == static_cast<uint32_t>(sk->id))) {
                        form.wear_skin_id = static_cast<uint32_t>(sk->id);
                    }
                }
            }
        }
        ui->separator(ui->user);
        {
            static const int32_t kRarityOrder[6] = {5, 4, 3, 2, 1, 0};
            int col = 0;
            for (int i = 0; i < 6; ++i) {
                const int32_t mode = kRarityOrder[i];
                if (col != 0) SameLine(ui);
                if (PickButton(ui, SpecialName(static_cast<uint32_t>(mode)), 0.0f, form.special_mode == mode))
                    form.special_mode = mode;
                col = (col + 1) % 3;
            }
        }
        ui->separator(ui->user);
        ui->text(ui->user, StringView(LocalizedStatus("settings.star-material", "Star color material: {0} ({1})", {StarColorName(form.star_color_id), std::to_string(form.star_color_id)})));
        {
            int col = 0;
            auto star_btn = [&](uint32_t id, const std::string& label) {
                if (col != 0) SameLine(ui);
                if (PickButton(ui, label + "##sc" + std::to_string(id), 0.0f, form.star_color_id == id))
                    form.star_color_id = id;
                col = (col + 1) % 3;
            };
            star_btn(0, Tr("trial.text-233", "Off"));
            for (uint32_t id = 1001; id <= 1015; ++id) {
                star_btn(id, std::to_string(id) + " " + StarColorName(id));
            }
        }
    });
    tab("picker.talents", "Home talents", [&] {
        if (!plugin.talent_catalog.empty()) {
            std::string tsum;
            for (int i = 0; i < 3; ++i) {
                if (form.talent_ids[i] == 0) continue;
                if (!tsum.empty()) tsum += " / ";
                std::string nm = std::to_string(form.talent_ids[i]);
                for (const auto& te : plugin.talent_catalog) {
                    if (static_cast<uint32_t>(te.id) == form.talent_ids[i]) {
                        nm = LocalizedStatus("settings.talent-level", "{0} Lv{1}", {te.name, std::to_string(te.lv)});
                        break;
                    }
                }
                tsum += nm;
            }
            ui->text(ui->user, StringView(LocalizedStatus("settings.talents", "Home talents (up to 3): {0}", {tsum.empty() ? Tr("trial.text-235", "None") : tsum})));
            if (text) ui->input_text(ui->user, StringView(Tr("trial.text-236", "Search home talents")), form.talent_filter, sizeof(form.talent_filter), 0);
            SameLine(ui);
            if (ui->button(ui->user, StringView(Tr("trial.text-237", "Clear talents##tclr")), 0.0f, 0.0f) != 0)
                form.talent_ids[0] = form.talent_ids[1] = form.talent_ids[2] = 0;
            const bool in_tchild = child && ui->begin_child(ui->user, StringView("##talent_list"), 0.0f, 230.0f, 1) != 0;
            if (!child || in_tchild) {
                int tcol = 0;
                for (const auto& te : plugin.talent_catalog) {
                    if (!FilterHit(CatalogEntry{te.id, te.name}, form.talent_filter)) continue;
                    bool sel = false;
                    int sel_idx = -1;
                    for (int i = 0; i < 3; ++i) {
                        if (form.talent_ids[i] == static_cast<uint32_t>(te.id)) { sel = true; sel_idx = i; break; }
                    }
                    if (tcol != 0) SameLine(ui);
                    if (PickButton(ui, LocalizedStatus("settings.talent-level", "{0} Lv{1}", {te.name, std::to_string(te.lv)}) + "##tal" + std::to_string(te.id), 0.0f, sel)) {
                        if (sel && sel_idx >= 0) {
                            form.talent_ids[sel_idx] = 0;
                        } else {
                            for (int i = 0; i < 3; ++i) {
                                if (form.talent_ids[i] == 0) { form.talent_ids[i] = static_cast<uint32_t>(te.id); break; }
                            }
                        }
                    }
                    tcol = (tcol + 1) % 2;
                }
            }
            if (child) ui->end_child(ui->user);
        }
    });
    tab("picker.use", "Use", [&] {
        const auto action = [&](const char* key, const char* label, int kind, uint32_t slot = 0) {
            if (ui->button(ui->user, StringView(Tr(key, label)), 0, 0)) Queue(plugin, kind, true, slot);
        };
        action("trial.text-239", "Equip on current character##picker", 5);
        SameLine(ui);
        action("trial.text-240", "Mount / Dismount##picker", 6);
        action("trial.text-241", "Apply mount appearance##picker", 7);
        SameLine(ui);
        action("trial.text-244", "Restore formation##restore", 13);
        action("trial.text-242", "Fill energy (Q)##sp", 10);
        SameLine(ui);
        action("trial.text-243", "Activate break skill (Boss)##brk", 12);
        if (ui->checkbox) ui->checkbox(ui->user, StringView(Tr("trial.text-245", "Auto energy / break (trial only)##sp")), &form.auto_local_sp);
        action("trial.text-247", "Equip slot 1##slot1", 5, 1);
        SameLine(ui);
        action("trial.text-248", "Equip slot 2##slot2", 5, 2);
        SameLine(ui);
        action("trial.text-249", "Equip slot 3##slot3", 5, 3);
    });
    tab("picker.presets", "Presets", [&] {
        for (size_t slot = 0; slot < plugin.presets.size(); ++slot) {
            const std::array<std::string, 1> number{std::to_string(slot + 1)};
            const std::array<std::string_view, 1> args{number[0]};
            const auto load = g_text.Format("preset.load", "Load {0}", args) + "##prl" + number[0];
            if (ui->button(ui->user, StringView(load), 0.0f, 0.0f)) {
                CabbirdGenerationHandleV1 task{};
                if (g_files.Schedule(LoadPreset, &plugin, task)) {
                    plugin.preset_load = task;
                    plugin.preset_load_slot = slot;
                }
            }
            SameLine(ui);
            const auto save = g_text.Format("preset.save", "Save {0}", args) + "##prs" + number[0];
            if (ui->button(ui->user, StringView(save), 0.0f, 0.0f)) {
                if (plugin.preset_load_slot == slot) plugin.preset_load = {};
                UiState preset = form;
                SyncManualFields(preset);
                plugin.presets[slot] = EncodeState(preset);
                plugin.presets_dirty = true;
                g_files.Replace(PresetPath(slot), EncodeLegacyPreset(preset));
                g_files.ScheduleFlush();
            }
        }
        ui->separator(ui->user);
        if (ui->button(ui->user, StringView(Tr("trial.text-251", "Export tables##picker")), 0, 0)) Queue(plugin, 1, true);
        SameLine(ui);
        if (ui->button(ui->user, StringView(Tr("trial.text-252", "Refresh list##picker")), 0, 0)) {
            CabbirdGenerationHandleV1 task{};
            g_files.Schedule(RefreshTables, &plugin, task);
        }
        SameLine(ui);
        if (ui->button(ui->user, StringView(Tr("trial.text-253", "Kibo diagnostics##picker")), 0, 0)) Queue(plugin, 4, true);
    });
    }
    ui->separator(ui->user);
    if (ui->button(ui->user, StringView(Tr("trial.text-238", "Generate trial kibo##picker")), 0, 0)) Queue(plugin, 2, true);
    SameLine(ui);
    if (ui->button(ui->user, StringView(Tr("trial.text-250", "Clear trial kibo##picker")), 0, 0)) Queue(plugin, 3, true);
}

void DrawManual(Plugin& plugin) {
    const auto* ui = plugin.ui;
    auto& form = plugin.ui_state;
    const bool numbers = Has(ui, offsetof(CabbirdUiServiceV1, input_uint32), sizeof(ui->input_uint32)) && ui->input_uint32 != nullptr;
    const bool text = Has(ui, offsetof(CabbirdUiServiceV1, input_text), sizeof(ui->input_text)) && ui->input_text != nullptr;
    if (numbers) {
        ui->input_uint32(ui->user, StringView(Tr("trial.text-254", "Level (1-90)##man")), &form.level, 1, 10);
        if (form.level < 1) form.level = 1;
        if (form.level > 90) form.level = 90;
        ui->input_uint32(ui->user, StringView(Tr("trial.text-255", "Favor level (1-10)##man")), &form.favor_lv, 1, 1);
        if (form.favor_lv < 1) form.favor_lv = 1;
        if (form.favor_lv > 10) form.favor_lv = 10;
        ui->input_uint32(ui->user, StringView(Tr("trial.text-256", "Star color material ID (1001-1015)##man")), &form.star_color_id, 1, 1);
    }
    if (text) {
        ui->input_text(ui->user, StringView(Tr("trial.text-257", "Species name or ID")), form.species, sizeof(form.species), 0);
        ui->input_text(ui->user, StringView(Tr("trial.text-258", "Feature name")), form.feature, sizeof(form.feature), 0);
        ui->input_text(ui->user, StringView(Tr("trial.text-259", "Genes name:level:position")), form.genes, sizeof(form.genes), 0);
    }
    if (ui->checkbox != nullptr) {
        ui->checkbox(ui->user, StringView(Tr("trial.text-260", "Override feature")), &form.write_feature);
        ui->checkbox(ui->user, StringView(Tr("trial.text-261", "Override genes")), &form.write_genes);
        ui->checkbox(ui->user, StringView(Tr("trial.text-262", "Override appearance")), &form.write_special);
        ui->checkbox(ui->user, StringView(Tr("trial.text-002", "Shiny")), &form.flash);
        ui->checkbox(ui->user, StringView(Tr("trial.text-001", "Alternate color")), &form.color);
        ui->checkbox(ui->user, StringView(Tr("trial.text-004", "Star color")), &form.colorful);
    }
    if (!numbers || !text) ui->text(ui->user, StringView(Tr("trial.text-263", "This host does not support the required input fields")));
    if (ui->button(ui->user, StringView(Tr("trial.text-264", "Export tables##manual")), 0.0f, 0.0f) != 0) Queue(plugin, 1, false);
    SameLine(ui);
    if (ui->button(ui->user, StringView(Tr("trial.text-265", "Generate trial kibo##manual")), 0.0f, 0.0f) != 0) Queue(plugin, 2, false);
    SameLine(ui);
    if (ui->button(ui->user, StringView(Tr("trial.text-266", "Clear trial kibo##manual")), 0.0f, 0.0f) != 0) Queue(plugin, 3, false);
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        std::lock_guard<std::recursive_mutex> editor_lock(plugin.gate);
        CabbirdWindowStateV1 state{};
        state.struct_size = sizeof(state);
        if (plugin.window.id == 0 || !Succeeded(plugin.windows->state(plugin.windows->user, plugin.window, &state)) || state.open == 0) {
            plugin.hotkeys.CancelCapture();
            return;
        }
        int32_t visible = 0;
        if (!Succeeded(plugin.windows->begin(plugin.windows->user, plugin.window, 0, &visible))) {
            plugin.hotkeys.CancelCapture();
            return;
        }
        struct End {
            Plugin& plugin;
            ~End() { static_cast<void>(plugin.windows->end(plugin.windows->user, plugin.window)); }
        } end{plugin};
        if (visible == 0) {
            plugin.hotkeys.CancelCapture();
            return;
        }
        const auto* ui = plugin.ui;
        bool hotkeys_drawn{};
        struct Capture {
            Plugin& plugin; bool& drawn;
            ~Capture() { if (!drawn) plugin.hotkeys.CancelCapture(); }
        } capture{plugin, hotkeys_drawn};
        std::vector<std::string> lines;
        {
            std::lock_guard<std::recursive_mutex> lock(plugin.gate);
            lines = plugin.lines;
        }
        for (const auto& line : lines) {
            if (ui->text_wrapped) ui->text_wrapped(ui->user, StringView(line));
            else ui->text(ui->user, StringView(line));
        }
        ui->separator(ui->user);
        EnsureCatalog(plugin);
        const bool tabs = Has(ui, offsetof(CabbirdUiServiceV1, begin_tab_bar), sizeof(ui->begin_tab_bar)) && ui->begin_tab_bar != nullptr &&
                          Has(ui, offsetof(CabbirdUiServiceV1, begin_tab_item), sizeof(ui->begin_tab_item)) && ui->begin_tab_item != nullptr &&
                          Has(ui, offsetof(CabbirdUiServiceV1, end_tab_item), sizeof(ui->end_tab_item)) && ui->end_tab_item != nullptr &&
                          Has(ui, offsetof(CabbirdUiServiceV1, end_tab_bar), sizeof(ui->end_tab_bar)) && ui->end_tab_bar != nullptr;
        if (tabs && ui->begin_tab_bar(ui->user, StringView("trial-kibo.tabs"), 0) != 0) {
            if (ui->begin_tab_item(ui->user, StringView(Tr("trial.text-267", "Picker")), nullptr, 0, 1) != 0) {
                DrawPicker(plugin);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(Tr("trial.text-268", "Manual")), nullptr, 0, 1) != 0) {
                DrawManual(plugin);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(Tr("hotkeys.title", "Hotkeys")), nullptr, 0, 1) != 0) {
                hotkeys_drawn = true;
                if (ui->checkbox) ui->checkbox(ui->user, StringView(Tr("trial.text-246", "Enable hotkeys##hk")), &plugin.ui_state.enable_hotkeys);
                plugin.hotkeys.Draw(ui, false);
                ui->end_tab_item(ui->user);
            }
            ui->end_tab_bar(ui->user);
        } else {
            DrawPicker(plugin);
            ui->separator(ui->user);
            DrawManual(plugin);
            if (ui->checkbox) ui->checkbox(ui->user, StringView(Tr("trial.text-246", "Enable hotkeys##hk")), &plugin.ui_state.enable_hotkeys);
            hotkeys_drawn = true;
            plugin.hotkeys.Draw(ui);
        }
        SaveSettings(plugin);
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (host == nullptr || output == nullptr) return Fail(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto plugin = std::make_unique<Plugin>();
        const cabbird::sdk::Host services(host);
        g_text = cabbird::sdk::Localizer(host);
        InitPluginPaths(services);
        plugin->ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        plugin->windows = services.Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        plugin->il2cpp = services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V1_ID, 2).get();
        plugin->lifecycle = services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        native_trial::guard.hooks=services.Query<CabbirdUnityMethodHookServiceV1>(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID).get();
        if (plugin->ui == nullptr || plugin->ui->struct_size < sizeof(*plugin->ui) ||
            !plugin->ui->begin_tab_bar || !plugin->ui->end_tab_bar || !plugin->ui->begin_tab_item || !plugin->ui->end_tab_item ||
            plugin->ui->text == nullptr || plugin->ui->button == nullptr || plugin->ui->separator == nullptr ||
            plugin->windows == nullptr || plugin->windows->register_window == nullptr || plugin->windows->begin == nullptr ||
            plugin->windows->end == nullptr || plugin->windows->state == nullptr ||
            plugin->il2cpp == nullptr || plugin->il2cpp->struct_size < sizeof(*plugin->il2cpp) ||
            plugin->il2cpp->with_runtime_v2 == nullptr ||
            !plugin->lifecycle || plugin->lifecycle->struct_size < sizeof(*plugin->lifecycle) ||
            !plugin->lifecycle->register_stop_cleanup || !plugin->lifecycle->unregister_stop_cleanup ||
            !native_trial::guard.hooks || native_trial::guard.hooks->struct_size<sizeof(*native_trial::guard.hooks) ||
            !native_trial::guard.hooks->create || !native_trial::guard.hooks->refresh || !native_trial::guard.hooks->release ||
            !native_trial::guard.hooks->begin_callback || !native_trial::guard.hooks->end_callback || !native_trial::guard.hooks->with_runtime)
            return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        plugin->config = services.Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        plugin->core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        const auto* scheduler = services.Query<CabbirdSchedulerServiceV1>(CABBIRD_SCHEDULER_SERVICE_V1_ID).get();
        if (!plugin->config || plugin->config->struct_size < sizeof(*plugin->config) ||
            !plugin->config->register_schema || !plugin->config->read || !plugin->config->write_atomic ||
            !scheduler || scheduler->struct_size < sizeof(*scheduler) || !scheduler->schedule)
            return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        std::string profile_error;
        if (!LoadLayout(services, profile_error)) {
            if (plugin->core && plugin->core->log) plugin->core->log(plugin->core->user,
                CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(profile_error));
            return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        g_files.Bind(host);
        g_files.Load(OutDir(), PluginDir() + "\\assets");
        if (!LoadSettings(*plugin, host)) return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto hotkeys = BindHotkeys(*plugin, host);
        if (!Succeeded(hotkeys)) return hotkeys;
        EnsureCatalog(*plugin);
        *output = plugin.release();
        return Ok();
    } catch (...) {
        return Fail(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        const auto cleanup = plugin.lifecycle->register_stop_cleanup(plugin.lifecycle->user, Cleanup, &plugin, &plugin.cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("trial-kibo");
        const auto title = Tr("window.title", "Trial Kibo");
        spec.title = StringView(title);
        spec.initial_width = 800;
        spec.initial_height = 720;
        spec.minimum_width = 640;
        spec.minimum_height = 420;
        spec.maximum_width = 1200;
        spec.maximum_height = 900;
        spec.default_open = 1;
        return plugin.windows->register_window(plugin.windows->user, &spec, &plugin.window);
    } catch (...) {
        return Fail(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, uint32_t) noexcept {
    try {
        auto& plugin = *static_cast<Plugin*>(raw);
        if(native_trial::HasGuard()||!native_trial::local_pets.empty()||!native_trial::formation_changes.empty()||!native_trial::formation_heroes.empty()||
            native_trial::formation_refresh_pending||!native_trial::detached.empty()||!plugin.spawned_guids.empty()||plugin.local_mount_owned)return Fail(CABBIRD_STATUS_V1_FAILED);
        if (plugin.cleanup.id != 0) {
            const auto status = plugin.lifecycle->unregister_stop_cleanup(plugin.lifecycle->user, plugin.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            plugin.cleanup = {};
        }
        SaveSettings(plugin);
        const bool saved = plugin.save.Flush();
        const bool exported = g_files.Flush();
        const bool hotkeys_saved = plugin.hotkeys.Stop();
        if (plugin.window.id != 0) {
            const auto status = plugin.windows->release_window(plugin.windows->user, plugin.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) plugin.window = {};
        }
        return saved && exported && hotkeys_saved ? Ok() : Fail(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return Fail(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Plugin*>(raw); } catch (...) {}
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (descriptor == nullptr || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Fail(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {
        sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("wz.trial-kibo"), StringView("Trial Kibo"), StringView("W//Z"), StringView("1.0.1"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
