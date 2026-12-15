// release_assist.cpp -- the rules of the release assistant.

#include "release_assist.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace cabbird::plugins::kibo_release {
namespace {

// The work of the home, by the first four digits of the talent.
const std::map<int, int> kLaborOfTalentPrefix = {
    {1001, 5},  // tilling
    {1002, 6},  // watering
    {2001, 3},  // logging
    {2003, 7},  // mining
    {2004, 9},  // feeding and hunting
    {2005, 4},  // element at the altar
    {3003, 1},  // fire at the forge
    {3004, 2},  // work of leather
    {3005, 4},  // element at the stone oven
    {3006, 2},  // work of weaving
    {3007, 2},  // work of the mill
    {8008, 11}, // smithing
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
//
// The list is a constant of the program and not a thing that is made the
// first time it is asked for, for the program is made without the guard of
// the threads and a thing that is made then is made twice at once.
constexpr std::array<int, 14> kStarterForms = {
    500020, 500021, 500022,   // the little snow wolf
    500244, 500245, 500246,   // the fire ox
    500258, 500259, 500260,   // the sprout fox
    500261, 500262, 500263,   // the beaver
    500072,                   // the wolf, which has no line of its own
    500356,                   // the wolf that came down, which has none either
};

// Whether the pet is of a line of the first pets of the game.
bool IsStarter(const Pet& pet) {
    for (const auto form : kStarterForms)
        if (form == pet.petId) return true;
    return false;
}

// Which one of a species is the one to keep.
bool Better(const Pet& left, const Pet& right) {
    if (left.petTalentId != right.petTalentId) return left.petTalentId > right.petTalentId;
    if (left.grade != right.grade) return left.grade > right.grade;
    return left.lv > right.lv;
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

std::string Config::to_json() const {
    nlohmann::json document;
    document["exemptBoxes"] = exemptBoxes;
    document["exemptByKeyword"] = exemptByKeyword;
    document["exemptKeywords"] = exemptKeywords;
    document["protectStarters"] = protectStarters;
    document["minGradeRank"] = minGradeRank;
    document["protectSSDim"] = protectSSDim;
    document["protectDoubleS"] = protectDoubleS;
    document["minNonInnateGoldGenes"] = minNonInnateGoldGenes;
    document["laborTopN"] = laborTopN;
    document["protectMatchedLv3Talent"] = protectMatchedLv3Talent;
    document["matchedTalentLaborTopN"] = matchedTalentLaborTopN;
    document["minMountSpeedCoeff"] = minMountSpeedCoeff;
    document["protectFastestPerMount"] = protectFastestPerMount;
    document["keepOnePerSpecies"] = keepOnePerSpecies;
    document["whitelistSpeciesIds"] = whitelistSpeciesIds;
    document["protectedPetIds"] = protectedPetIds;
    return document.dump();
}

void Config::from_json(const std::string& text) {
    // The document is small and of a known shape, so a document that is not
    // of that shape leaves the rules as they are.
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(text);
    } catch (...) {
        return;
    }
    if (!document.is_object()) return;
    const auto readList = [&document](const char* key, auto& out) {
        const auto found = document.find(key);
        if (found == document.end() || !found->is_array()) return;
        out.clear();
        for (const auto& item : *found) {
            if (item.is_string()) out.push_back(item.get<std::string>());
            else if (item.is_number_integer()) out.push_back(std::to_string(item.get<int>()));
        }
    };
    const auto readNumbers = [&document](const char* key, auto& out) {
        const auto found = document.find(key);
        if (found == document.end() || !found->is_array()) return;
        out.clear();
        for (const auto& item : *found)
            if (item.is_number_integer()) out.push_back(item.get<int>());
    };
    const auto readNumber = [&document](const char* key, int& out, int minimum, int maximum) {
        const auto found = document.find(key);
        if (found == document.end() || !found->is_number_integer()) return;
        if (found->is_number_unsigned())
            out = static_cast<int>(std::clamp(found->get<std::uint64_t>(),
                static_cast<std::uint64_t>(minimum), static_cast<std::uint64_t>(maximum)));
        else
            out = static_cast<int>(std::clamp(found->get<std::int64_t>(),
                static_cast<std::int64_t>(minimum), static_cast<std::int64_t>(maximum)));
    };
    const auto readBool = [&document](const char* key, bool& out) {
        const auto found = document.find(key);
        if (found == document.end() || !found->is_boolean()) return;
        out = found->get<bool>();
    };
    readList("exemptBoxes", exemptBoxes);
    readBool("exemptByKeyword", exemptByKeyword);
    readList("exemptKeywords", exemptKeywords);
    readBool("protectStarters", protectStarters);
    readNumber("minGradeRank", minGradeRank, 1, 9);
    readBool("protectSSDim", protectSSDim);
    readBool("protectDoubleS", protectDoubleS);
    readNumber("minNonInnateGoldGenes", minNonInnateGoldGenes, 1, 50);
    readNumber("laborTopN", laborTopN, 1, 50);
    readBool("protectMatchedLv3Talent", protectMatchedLv3Talent);
    readNumber("matchedTalentLaborTopN", matchedTalentLaborTopN, 1, 50);
    readNumber("minMountSpeedCoeff", minMountSpeedCoeff, 100, 20000);
    readBool("protectFastestPerMount", protectFastestPerMount);
    readBool("keepOnePerSpecies", keepOnePerSpecies);
    readNumbers("whitelistSpeciesIds", whitelistSpeciesIds);
    readNumbers("protectedPetIds", protectedPetIds);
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
    // Something about the pet could not be read.  A pet that may be in use
    // or may be of a rare kind is not given away, for the game is the one
    // that lets a rare kind go and nothing brings it back.
    if (pet.uncertain) reasons.push_back({"release.reason.uncertain", {}});
    // The forms the player has said to keep.  The number of the form is
    // the one that tells, for the name of a pet of the game is written with
    // the mark of its quality before it, and the same form is the same
    // number whatever quality it is of.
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
        else
            // The protection of the talent is off: the pet is not free of
            // the talent, it is still a good fodder, and it goes to the
            // fodder and not to the pets that are free to go away.
            optional.push_back({"release.reason.talent_unprotected",
                                {std::to_string(config.matchedTalentLaborTopN), label}});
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
    for (const auto level : pet.comprehensionLevels)
        if (level == 7) { reasons.push_back({"release.reason.one_s", {}}); break; }
    for (const auto& text : optional) reasons.emplace_back(text);
    if (!reasons.empty()) {
        verdict.tier = Tier::FodderOptional;
        return verdict;
    }

    // The fourth level: the pet is of no use and may be given away.
    //
    // A pet with a single gold word is of no use, for the words that are
    // worth keeping come in more than one, and one is not worth keeping.
    // The note of it is kept, for the player is to see why the pet is here.
    if (gold.size() == 1) reasons.push_back({"release.reason.one_gold", {}});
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
            // The best one of the species is the one that is kept, so the
            // one that is better than the one that is kept takes its place.
            std::size_t best = group.second.front();
            for (const auto index : group.second)
                if (Better(pets[index], pets[best])) best = index;
            verdicts[best].tier = Tier::HardProtect;
            verdicts[best].reasons.push_back({"release.reason.last_of_species", {}});
        }
    }
    return verdicts;
}

std::vector<std::uint64_t> LeaveOnePerSpecies(
    const std::vector<Pet>& pets,
    const std::vector<std::pair<std::uint64_t, int>>& warehouse,
    const std::vector<std::uint64_t>& chosen) {
    const std::unordered_set<std::uint64_t> leaving(chosen.begin(), chosen.end());
    std::unordered_map<std::uint64_t, const Pet*> scanned;
    for (const auto& pet : pets) scanned.emplace(pet.guid, &pet);
    std::unordered_set<int> stays;
    std::unordered_map<std::uint64_t, int> species;
    for (const auto& [guid, id] : warehouse) {
        if (leaving.count(guid)) species.emplace(guid, id);
        else stays.insert(id);
    }
    // The best one of every species that nothing stays of.
    const Pet unknown;
    const auto look = [&](std::uint64_t guid) -> const Pet& {
        const auto found = scanned.find(guid);
        return found == scanned.end() ? unknown : *found->second;
    };
    std::unordered_map<int, std::uint64_t> keep;
    for (const auto guid : chosen) {
        const auto found = species.find(guid);
        if (found == species.end() || stays.count(found->second)) continue;
        const auto [kept, fresh] = keep.emplace(found->second, guid);
        if (!fresh && Better(look(guid), look(kept->second))) kept->second = guid;
    }
    std::vector<std::uint64_t> result;
    for (const auto guid : chosen) {
        const auto found = species.find(guid);
        if (found != species.end()) {
            const auto kept = keep.find(found->second);
            if (kept != keep.end() && kept->second == guid) continue;
        }
        result.push_back(guid);
    }
    return result;
}

}  // namespace cabbird::plugins::kibo_release
