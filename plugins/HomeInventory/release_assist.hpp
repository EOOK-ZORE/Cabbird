// release_assist.hpp -- the release assistant of the pets of the player.
// Cabbird plugin implementation by CarolBicsi (CarolBcsi/Cabbird 3c8a79d)
//
// The rules are the ones of the "release assistant" of KiboBox, a program of
// another author: a pet of the warehouse is put into one of four tiers, and
// the tier says whether it may be given away.
//
//   hard_protect    it is in use, or the player has put something into it
//   value_protect   it is worth keeping
//   fodder_optional it may be given away, but it is of some use
//   safe_release    it may be given away
//
// The rules are written out here as they were measured, and the code is ours.
// The game says of every pet whether it may be given away at all, and that
// answer has the last word: a pet the game protects is never given away.
//
// DOMAIN: the pets are read in the game domain, through the runtime callback
// of the host.  The window is another thread and it reads the list the scan
// left, which is held under a lock.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace homeinventory::release {

// What the rules say of a pet.
enum class Tier {
    HardProtect,
    ValueProtect,
    FodderOptional,
    SafeRelease,
};

// The name of a tier, as it is shown.
std::string_view TierName(Tier tier);

// The key of the text of a tier.
std::string_view TierKey(Tier tier);

// The knobs of the rules.  The defaults are the ones of the program the
// rules were measured on.
struct Config final {
    // The names of the houses whose pets are never given away.  When the list
    // is empty the names are matched by the keywords below.
    std::vector<std::string> exemptBoxes;
    // Whether the names of the houses are matched by the keywords.  It is the
    // way the names are found when the player has not chosen any.
    bool exemptByKeyword{true};
    // The names of the houses of the game, matched as they are written.
    // They are the data of the game and not a text of the plugin, so they
    // are written as the numbers of their characters.
    std::vector<std::string> exemptKeywords{"\u4e3b\u529b", "\u5bb6\u56ed",
                                           "\u7267\u573a", "\u7279\u6b8a"};
    // The first pets of the game and the whole line of their evolution.
    bool protectStarters{true};
    // The tier of the grade that is kept.
    int minGradeRank{6};
    // A pet with a comprehension of SS or SSS is kept.
    bool protectSSDim{true};
    // A pet with two comprehensions of S or better is kept.
    bool protectDoubleS{true};
    // How many gold words a pet must have.
    int minNonInnateGoldGenes{2};
    // How many of the best of the warehouse are kept for their work.
    int laborTopN{5};
    // A pet with a talent of the third level that suits its work is kept.
    bool protectMatchedLv3Talent{true};
    // How many of the best of the warehouse are kept for that talent.
    int matchedTalentLaborTopN{15};
    // The smallest speed of a mount that is kept, in hundredths of a percent.
    int minMountSpeedCoeff{10300};
    // The fastest mount of every species is kept.
    bool protectFastestPerMount{true};
    // One pet of every species is kept.
    bool keepOnePerSpecies{true};
    // The species that are never given away.
    std::vector<int> whitelistSpeciesIds;
    std::vector<int> protectedPetIds{
        500258, 500259, 500260, 500244, 500245, 500246, 500261, 500262,
        500263, 500020, 500021, 500022, 500319, 500320, 500321, 500167,
        500168, 500069, 500070, 500079, 500080, 500081, 500609, 500610,
        500611, 500054, 500055, 500056, 500110, 500111, 500026, 500764,
        500765, 500766, 500537, 500364, 500871, 500220, 500313
    };

    std::string to_json() const;
    void from_json(const std::string& text);
};

// One pet of the warehouse, as the rules need to see it.
struct Pet final {
    std::uint64_t guid{};
    int petId{};
    std::string name;
    int lv{};
    int grade{};
    int gradeRank{};
    int catchLv{};
    int favorLv{};
    std::uint64_t heroId{};
    bool isLock{};
    bool isColor{};
    bool isFlash{};
    bool isSpecial{};
    // The game itself says that the pet cannot be given away.
    bool canNotRelease{};
    int special{};
    int mountSpeed{};
    int speed{};
    int mountRoulettePos{};
    std::string boxName;
    int ranchBlockId{};
    int workBuildId{};
    std::uint64_t showBuildGuid{};
    bool inHomeHub{};
    // The level of every comprehension of the pet.
    std::vector<int> comprehensionLevels;
    // Whether a fruit was given for every comprehension of the pet.
    std::vector<bool> comprehensionFed;
    // The work of the pet and the mark of it: (the work, the mark).
    std::vector<std::pair<int, int>> laborInfo;
    // The words of the pet and the place of the word: (the word, the place).
    std::vector<std::pair<int, int>> genes;
    // The talents of the pet.
    std::vector<int> talentIds;
    int petTalentId{};
};

// One reason of a tier.
//
// The text of a reason is a text of the game and not a text of the plugin, so
// it is named by a key and the numbers that go into it are given beside it.
struct Reason final {
    std::string key;
    std::vector<std::string> arguments;
};

// What the rules say of one pet.
struct Verdict final {
    Tier tier{Tier::SafeRelease};
    std::vector<Reason> reasons;
};

// The tables of the game the rules need.
struct Tables final {
    // The rarity of every word of a gene: five and more is gold.
    std::vector<std::pair<int, int>> geneRarity;
    // The level of every talent of the home.
    std::vector<std::pair<int, int>> talentLevel;
    // The name of every talent of the home.
    std::vector<std::pair<int, std::string>> talentNames;
    // The name of every work of the home.
    std::vector<std::pair<int, std::string>> laborNames;
    // The name of every tier of the grade.
    std::vector<std::pair<int, std::string>> rankNames;
    // The species every pet belongs to, and the stage of it in the line of
    // its evolution: (the pet, the species).
    std::vector<std::pair<int, int>> speciesOf;
};

// The work of a talent: the first four digits of the talent tell it.  The
// game does not say it, and the names of the talents cannot be read for it,
// for they hold a mistake and a letter that is twice.
int LaborOfTalent(int talentId);

// The first pets of the game.  The lines of their evolution are protected as
// well, and the lines are found in the table of the game.
extern const int kStarterIds[];
extern const std::size_t kStarterCount;

// Puts every pet into its tier.  The verdict of every pet is returned in
// the order of the pets: the pets of the lines of the first pets of the game
// are protected, and the last one of every species is kept when no other of
// the species is.
std::vector<Verdict> JudgeAll(const Config& config, const Tables& tables,
                              const std::vector<Pet>& pets);

}  // namespace homeinventory::release
