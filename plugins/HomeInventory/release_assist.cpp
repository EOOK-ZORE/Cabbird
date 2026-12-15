// release_assist.cpp -- the rules of the release assistant.

#include "release_assist.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>

namespace homeinventory::release {
namespace {

// The work of the home, by the first four digits of the talent.
const std::map<int, int> kLaborOfTalentPrefix = {
    {1001, 5},  // 耕作
    {1002, 6},  // 浇水
    {2001, 3},  // 伐木
    {2003, 7},  // 采矿
    {2004, 9},  // 照料（投食点 / 狩猎）
    {2005, 4},  // 元素（元素祭坛）
    {3003, 1},  // 燃火（熔炉 / 熔炼铺）
    {3004, 2},  // 手工（制革）
    {3005, 4},  // 元素（元素石炉）
    {3006, 2},  // 手工（纺织）
    {3007, 2},  // 手工（磨坊）
    {8008, 11}, // 锻造
};

// The talents that do a work of their own and are no sign of a work that
// suits the pet.
// The name of the talent is the data of the game, so it is written as
// the numbers of its characters and not as the characters themselves.
const std::map<int, std::string> kFunctionTalents = {
    {5001, "\u4fc3\u8fdb\u5b75\u5316"}};

template <class T>
const T* Find(const std::vector<std::pair<T, T>>& table, T key) {
    for (const auto& row : table)
        if (row.first == key) return &row.second;
    return nullptr;
}

template <class T>
const std::string* FindName(const std::vector<std::pair<T, std::string>>& table, T key) {
    for (const auto& row : table)
        if (row.first == key) return &row.second;
    return nullptr;
}

// The mark of the work of the pet, by the work it does.
int LaborGrade(const Pet& pet, int laborId) {
    for (const auto& row : pet.laborInfo)
        if (row.first == laborId) return row.second;
    return 0;
}

// The words of gold of the pet: the words that are not of the first place,
// for the first place is the one the pet was born with.
std::vector<std::pair<int, int>> GoldGenes(const Pet& pet, const Tables& tables) {
    std::vector<std::pair<int, int>> gold;
    for (const auto& gene : pet.genes) {
        if (gene.second == 1) continue;
        const auto* rarity = Find(tables.geneRarity, gene.first);
        if (rarity && *rarity >= 5) gold.push_back(gene);
    }
    return gold;
}

// Whether the house of the pet is one whose pets are never given away.
bool ExemptHouse(const std::string& name, const Config& config) {
    if (name.empty()) return false;
    if (!config.exemptBoxes.empty()) {
        for (const auto& box : config.exemptBoxes)
            if (box == name) return true;
        return false;
    }
    if (!config.exemptByKeyword) return false;
    for (const auto& keyword : config.exemptKeywords)
        if (!keyword.empty() && name.find(keyword) != std::string::npos) return true;
    return false;
}

// The mark of the best of the warehouse for every work.
std::map<int, int> LaborThresholds(const std::vector<Pet>& pets, int topN) {
    std::map<int, std::vector<int>> marks;
    for (const auto& pet : pets)
        for (const auto& row : pet.laborInfo) marks[row.first].push_back(row.second);
    std::map<int, int> thresholds;
    for (auto& entry : marks) {
        auto& list = entry.second;
        std::sort(list.begin(), list.end(), std::greater<int>());
        const auto count = std::max(1, topN);
        const auto at = std::min(static_cast<int>(list.size()), count) - 1;
        thresholds[entry.first] = list[static_cast<std::size_t>(at)];
    }
    return thresholds;
}

// The fastest mount of every species.
std::map<int, const Pet*> FastestMounts(const std::vector<Pet>& pets) {
    std::map<int, const Pet*> fastest;
    for (const auto& pet : pets) {
        if (pet.mountSpeed <= 0) continue;
        const auto found = fastest.find(pet.petId);
        if (found == fastest.end() || pet.mountSpeed > found->second->mountSpeed ||
            (pet.mountSpeed == found->second->mountSpeed && pet.grade > found->second->grade))
            fastest[pet.petId] = &pet;
    }
    return fastest;
}

// The forms of the first pets of the game.
//
// The first pets are the seeds of the lines of the evolution, and the whole
// line of a seed is kept.  The lines are the ones of the wiki of the game,
// and the forms of a line are one after the other.
const std::set<int>& StarterForms() {
    static const std::set<int> kForms = {
        500020, 500021, 500022,   // the little snow wolf
        500244, 500245, 500246,   // the fire ox
        500258, 500259, 500260,   // the sprout fox
        500261, 500262, 500263,   // the beaver
        500072,                   // the wolf, which has no line of its own
        500356,                   // the wolf that came down, which has none either
    };
    return kForms;
}

// Whether the pet is of a line of the first pets of the game.
bool IsStarter(const Pet& pet) {
    return StarterForms().count(pet.petId) > 0;
}

}  // namespace

std::string_view TierKey(Tier tier) {
    switch (tier) {
        case Tier::HardProtect: return "release.tier.hard_protect";
        case Tier::ValueProtect: return "release.tier.value_protect";
        case Tier::FodderOptional: return "release.tier.fodder_optional";
        case Tier::SafeRelease: return "release.tier.safe_release";
    }
    return "release.tier.safe_release";
}

std::string_view TierName(Tier tier) {
    switch (tier) {
        case Tier::HardProtect: return "hard_protect";
        case Tier::ValueProtect: return "value_protect";
        case Tier::FodderOptional: return "fodder_optional";
        case Tier::SafeRelease: return "safe_release";
    }
    return "safe_release";
}

int LaborOfTalent(int talentId) {
    const auto found = kLaborOfTalentPrefix.find(talentId / 10000);
    return found == kLaborOfTalentPrefix.end() ? 0 : found->second;
}

const int kStarterIds[] = {500258, 500244, 500261, 500020, 500072, 500356};
const std::size_t kStarterCount = sizeof(kStarterIds) / sizeof(kStarterIds[0]);

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Config,
    exemptBoxes, exemptByKeyword, exemptKeywords, protectStarters, minGradeRank,
    protectSSDim, protectDoubleS, minNonInnateGoldGenes, laborTopN,
    protectMatchedLv3Talent, matchedTalentLaborTopN, minMountSpeedCoeff,
    protectFastestPerMount, keepOnePerSpecies, whitelistSpeciesIds, protectedPetIds)

std::string Config::to_json() const { return nlohmann::json(*this).dump(); }

void Config::from_json(const std::string& text) {
    auto restored = nlohmann::json::parse(text).get<Config>();
    restored.minGradeRank = std::clamp(restored.minGradeRank, 1, 9);
    restored.minNonInnateGoldGenes = std::clamp(restored.minNonInnateGoldGenes, 1, 6);
    restored.laborTopN = std::clamp(restored.laborTopN, 1, 50);
    restored.matchedTalentLaborTopN = std::clamp(restored.matchedTalentLaborTopN, 1, 50);
    restored.minMountSpeedCoeff = std::clamp(restored.minMountSpeedCoeff, 100, 20000);
    *this = std::move(restored);
}

namespace {

Verdict JudgeOne(const Config& config, const Tables& tables, const Pet& pet,
                 const std::map<int, int>& topLabor, const std::map<int, int>& topTalent,
                 const std::map<int, const Pet*>& fastest,
                 const std::unordered_set<int>& whitelist) {
    Verdict verdict;
    auto& reasons = verdict.reasons;

    // The first level: the pet is in use, or the player has put something
    // into it.
    if (ExemptHouse(pet.boxName, config)) reasons.push_back({"release.reason.exempt_box", {}});
    if (pet.ranchBlockId > 0) reasons.push_back({"release.reason.ranch", {}});
    if (pet.inHomeHub || pet.workBuildId > 0) reasons.push_back({"release.reason.home", {}});
    if (pet.showBuildGuid > 0) reasons.push_back({"release.reason.show", {}});
    if (pet.heroId != 0) reasons.push_back({"release.reason.hero", {}});
    if (pet.mountRoulettePos > 0) reasons.push_back({"release.reason.roulette", {}});
    if (pet.isLock) reasons.push_back({"release.reason.locked", {}});
    if (pet.special > 0 || pet.isColor || pet.isFlash || pet.isSpecial)
        reasons.push_back({"release.reason.special", {}});
    // A pet that was caught in the wild and grew has a rank of its own, and
    // the rank does not prove that the player has put anything into it.
    if (pet.favorLv >= 2) reasons.push_back({"release.reason.favor", {std::to_string(pet.favorLv)}});
    for (const auto fed : pet.comprehensionFed)
        if (fed) { reasons.push_back({"release.reason.fed", {}}); break; }
    if ((pet.catchLv > 0 && pet.lv - pet.catchLv >= 10) || (pet.catchLv == 0 && pet.lv >= 30)) {
        reasons.push_back({"release.reason.raised", {}});
    }
    // The game itself says that the pet cannot be given away, and the game
    // is the one who knows.
    if (pet.canNotRelease) reasons.push_back({"release.reason.game_says_no", {}});
    if (std::find(config.protectedPetIds.begin(), config.protectedPetIds.end(), pet.petId) !=
        config.protectedPetIds.end())
        reasons.push_back({"release.reason.protected_name", {}});
    if (config.protectStarters && IsStarter(pet))
        reasons.push_back({"release.reason.starter", {}});
    if (whitelist.count(pet.petId)) reasons.push_back({"release.reason.whitelist", {}});
    if (!reasons.empty()) {
        verdict.tier = Tier::HardProtect;
        return verdict;
    }

    // The second level: the pet is worth keeping.
    if (pet.gradeRank >= config.minGradeRank) {
        const auto* name = FindName(tables.rankNames, pet.gradeRank);
        reasons.push_back({"release.reason.grade",
                           {name && !name->empty() ? *name : std::to_string(pet.gradeRank)}});
    }
    int strong = 0;
    int good = 0;
    for (const auto level : pet.comprehensionLevels) {
        if (level >= 8) ++strong;
        if (level >= 7) ++good;
    }
    if (config.protectSSDim && strong > 0) reasons.push_back({"release.reason.ss", {}});
    if (config.protectDoubleS && good >= 2) reasons.push_back({"release.reason.doubles", {}});
    const auto gold = GoldGenes(pet, tables);
    if (static_cast<int>(gold.size()) >= config.minNonInnateGoldGenes)
        reasons.push_back({"release.reason.gold", {std::to_string(gold.size())}});
    for (const auto& row : pet.laborInfo) {
        const auto found = topLabor.find(row.first);
        if (found == topLabor.end()) continue;
        if (row.second < found->second) continue;
        const auto* name = FindName(tables.laborNames, row.first);
        reasons.push_back({"release.reason.labor",
                           {name && !name->empty() ? *name : std::to_string(row.first),
                            std::to_string(config.laborTopN), std::to_string(row.second)}});
    }
    // The talents that suit the work of the pet.  The ones that do not are
    // not a reason to keep the pet, and they are kept for the third level.
    std::vector<Reason> optional;
    for (const auto talentId : pet.talentIds) {
        const auto* level = Find(tables.talentLevel, talentId);
        if (!level || *level < 3) continue;
        const auto* name = FindName(tables.talentNames, talentId);
        const auto label = name && !name->empty() ? *name : std::to_string(talentId);
        const auto function = kFunctionTalents.find(talentId / 10000);
        if (function != kFunctionTalents.end()) {
            optional.push_back({"release.reason.talent_function", {label}});
            continue;
        }
        const auto laborId = LaborOfTalent(talentId);
        const auto found = topTalent.find(laborId);
        if (found == topTalent.end()) continue;
        const auto grade = LaborGrade(pet, laborId);
        if (grade < found->second)
            optional.push_back({"release.reason.talent_weak",
                                {std::to_string(config.matchedTalentLaborTopN), label}});
        else if (config.protectMatchedLv3Talent)
            reasons.push_back({"release.reason.talent", {label}});
    }
    if (pet.mountSpeed > 0) {
        if (pet.speed >= config.minMountSpeedCoeff)
            reasons.push_back({"release.reason.mount_speed", {std::to_string(pet.speed / 100)}});
        if (config.protectFastestPerMount) {
            const auto found = fastest.find(pet.petId);
            if (found != fastest.end() && found->second->guid == pet.guid)
                reasons.push_back({"release.reason.fastest", {}});
        }
    }
    if (!reasons.empty()) {
        verdict.tier = Tier::ValueProtect;
        return verdict;
    }

    // The third level: the pet may be given away, but it is of some use.
    if (gold.size() == 1) reasons.push_back({"release.reason.one_gold", {}});
    for (const auto level : pet.comprehensionLevels)
        if (level == 7) { reasons.push_back({"release.reason.one_s", {}}); break; }
    for (const auto& text : optional) reasons.emplace_back(text);
    if (!reasons.empty()) {
        verdict.tier = Tier::FodderOptional;
        return verdict;
    }

    verdict.tier = Tier::SafeRelease;
    return verdict;
}

}  // namespace

std::vector<Verdict> JudgeAll(const Config& config, const Tables& tables,
                              const std::vector<Pet>& pets) {
    const auto topLabor = LaborThresholds(pets, config.laborTopN);
    const auto topTalent = LaborThresholds(pets, config.matchedTalentLaborTopN);
    const auto fastest = FastestMounts(pets);
    std::unordered_set<int> whitelist;
    for (const auto id : config.whitelistSpeciesIds) whitelist.insert(id);
    std::vector<Verdict> verdicts;
    verdicts.reserve(pets.size());
    for (const auto& pet : pets)
        verdicts.push_back(JudgeOne(config, tables, pet, topLabor, topTalent, fastest, whitelist));

    if (config.keepOnePerSpecies) {
        std::map<int, std::vector<std::size_t>> bySpecies;
        for (std::size_t index = 0; index < pets.size(); ++index)
            bySpecies[pets[index].petId].push_back(index);
        for (const auto& group : bySpecies) {
            bool kept = false;
            for (const auto index : group.second)
                if (verdicts[index].tier == Tier::HardProtect ||
                    verdicts[index].tier == Tier::ValueProtect) { kept = true; break; }
            if (kept) continue;
            const auto better = [](const Pet& left, const Pet& right) {
                if (left.petTalentId != right.petTalentId)
                    return left.petTalentId > right.petTalentId;
                if (left.grade != right.grade) return left.grade > right.grade;
                return left.lv > right.lv;
            };
            std::size_t best = group.second.front();
            for (const auto index : group.second)
                if (better(pets[index], pets[best])) best = index;
            verdicts[best].tier = Tier::HardProtect;
            verdicts[best].reasons.push_back({"release.reason.last_of_species", {}});
        }
    }
    return verdicts;
}

}  // namespace homeinventory::release
