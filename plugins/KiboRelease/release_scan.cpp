// release_scan.cpp -- the reading of the scan of the release assistant.

#include "release_scan.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>

namespace cabbird::plugins::kibo_release {
namespace {

using Json = nlohmann::json;

// The text of a name of the game is not always the name the plugin knows.
std::string Text(const Json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number()) return std::to_string(value.get<std::int64_t>());
    if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
    return {};
}

std::uint64_t Number(const Json& value) {
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) return static_cast<std::uint64_t>(value.get<std::int64_t>());
    if (value.is_number_float()) return static_cast<std::uint64_t>(value.get<double>());
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        return text.empty() ? 0 : std::strtoull(text.c_str(), nullptr, 10);
    }
    return 0;
}

int Int(const Json& value) { return static_cast<int>(Number(value)); }

bool Bool(const Json& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return value.get<double>() != 0;
    if (value.is_string()) return value.get<std::string>() == "true";
    return false;
}

// The hero of a pet is a number of sixty-four bits, and it comes as a text.
std::uint64_t Hero(const Json& value) {
    if (value.is_number()) return Number(value);
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        return text.empty() ? 0 : std::strtoull(text.c_str(), nullptr, 10);
    }
    return 0;
}

void ReadNumberMap(const Json& value, std::vector<std::pair<int, int>>& out) {
    if (!value.is_object()) return;
    for (const auto& entry : value.items()) {
        out.emplace_back(std::atoi(entry.key().c_str()), Int(entry.value()));
    }
}

void ReadNameMap(const Json& value, std::vector<std::pair<int, std::string>>& out) {
    if (!value.is_object()) return;
    for (const auto& entry : value.items()) {
        out.emplace_back(std::atoi(entry.key().c_str()), Text(entry.value()));
    }
}

}  // namespace

bool ParseScan(const std::string& json, std::vector<Pet>& pets, Tables& tables,
               std::string& playerUid, std::string& error) {
    pets.clear();
    tables = Tables{};
    playerUid.clear();
    error.clear();
    Json document;
    try {
        document = Json::parse(json);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    if (!document.is_object()) {
        error = "the scan is not an object";
        return false;
    }
    const auto uid = document.find("player_uid");
    if (uid == document.end() || !uid->is_string()) {
        error = "the scan has no account identity";
        return false;
    }
    playerUid = uid->get<std::string>();
    if (playerUid.empty() || playerUid.size() > 20 || playerUid == "0" ||
        !std::all_of(playerUid.begin(), playerUid.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        error = "the scan account identity is invalid";
        return false;
    }
    const auto list = document.find("pets");
    if (list == document.end() || !list->is_array()) {
        error = "the scan has no pets";
        return false;
    }
    for (const auto& row : *list) {
        if (!row.is_object()) continue;
        Pet pet;
        pet.guid = Number(row.value("guid", Json(0)));
        pet.petId = Int(row.value("pet_id", Json(0)));
        pet.name = Text(row.value("name", Json("")));
        pet.lv = Int(row.value("lv", Json(0)));
        pet.grade = Int(row.value("grade", Json(0)));
        pet.gradeRank = Int(row.value("grade_rank", Json(0)));
        pet.catchLv = Int(row.value("catch_lv", Json(0)));
        pet.favorLv = Int(row.value("favor_lv", Json(0)));
        pet.heroId = Hero(row.value("hero_id", Json("0")));
        pet.isLock = Bool(row.value("is_lock", Json(false)));
        pet.isColor = Bool(row.value("is_color", Json(false)));
        pet.isFlash = Bool(row.value("is_flash", Json(false)));
        pet.isSpecial = Bool(row.value("is_special", Json(false)));
        pet.canNotRelease = Bool(row.value("can_not_release", Json(false)));
        // The scan says when it could not tell everything about a pet.
        pet.uncertain = Bool(row.value("uncertain", Json(false)));
        const auto reasons = row.find("uncertain_reasons");
        if (reasons != row.end() && reasons->is_array()) {
            for (const auto& item : *reasons)
                if (item.is_string()) pet.uncertainReasons.push_back(item.get<std::string>());
        }
        pet.special = Int(row.value("special", Json(0)));
        pet.mountSpeed = Int(row.value("mount_speed", Json(0)));
        pet.speed = Int(row.value("speed", Json(0)));
        pet.mountRoulettePos = Int(row.value("mount_roulette_pos", Json(0)));
        pet.boxName = Text(row.value("box_name", Json("")));
        pet.ranchBlockId = Int(row.value("ranch_block_id", Json(0)));
        pet.workBuildId = Int(row.value("work_build_id", Json(0)));
        // The id of a building is sixty-four bits, for it is the id of
        // a building of the game, and it must not be cut down.
        pet.showBuildGuid = Number(row.value("show_build_guid", Json(0)));
        pet.inHomeHub = Bool(row.value("in_home_hub", Json(false)));
        pet.petTalentId = Int(row.value("pet_talent_id", Json(0)));
        const auto comprehension = row.find("comprehension");
        if (comprehension != row.end() && comprehension->is_array()) {
            for (const auto& item : *comprehension) {
                if (!item.is_object()) continue;
                pet.comprehensionLevels.push_back(Int(item.value("level", Json(0))));
                pet.comprehensionFed.push_back(Bool(item.value("feed_fruit", Json(false))));
            }
        }
        const auto labor = row.find("labor_info");
        if (labor != row.end() && labor->is_array()) {
            for (const auto& item : *labor) {
                if (!item.is_object()) continue;
                pet.laborInfo.emplace_back(Int(item.value("laborId", Json(0))),
                                           Int(item.value("laborGrade", Json(0))));
            }
        }
        const auto genes = row.find("genes");
        if (genes != row.end() && genes->is_array()) {
            for (const auto& item : *genes) {
                if (!item.is_object()) continue;
                pet.genes.emplace_back(Int(item.value("gene_id", Json(0))),
                                       Int(item.value("pos", Json(0))));
            }
        }
        const auto talents = row.find("talent_ids");
        if (talents != row.end() && talents->is_array()) {
            for (const auto& item : *talents) pet.talentIds.push_back(Int(item));
        }
        pets.push_back(std::move(pet));
    }
    const auto rarity = document.find("gene_rarity");
    if (rarity != document.end()) ReadNumberMap(*rarity, tables.geneRarity);
    const auto talentLevel = document.find("talent_level");
    if (talentLevel != document.end()) ReadNumberMap(*talentLevel, tables.talentLevel);
    const auto talentNames = document.find("talent_names");
    if (talentNames != document.end()) ReadNameMap(*talentNames, tables.talentNames);
    const auto laborNames = document.find("labor_names");
    if (laborNames != document.end()) ReadNameMap(*laborNames, tables.laborNames);
    const auto rankNames = document.find("rank_names");
    if (rankNames != document.end()) ReadNameMap(*rankNames, tables.rankNames);
    return true;
}

std::size_t ScanCount(const std::vector<Pet>& pets) { return pets.size(); }

}  // namespace cabbird::plugins::kibo_release
