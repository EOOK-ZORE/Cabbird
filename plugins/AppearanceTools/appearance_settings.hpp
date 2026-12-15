#pragma once
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <nlohmann/json.hpp>

namespace cabbird::plugins::appearance::settings {
using Json = nlohmann::json;
inline constexpr std::uint32_t kMaxLevel = 100, kMaxRank = 12, kMaxGrade = 6;
inline constexpr std::uint32_t kDefaultLevel = 80, kDefaultRank = 7, kDefaultGrade = 6;
inline constexpr std::array<const char*, 11> kKeys{
    "unlockWardrobe", "unlockHeroSkins", "unlockPetSkins", "unlockDormSkins", "unlockAllHeroes",
    "heroLevel", "heroRank", "heroGrade", "heroMaxLevel", "heroMaxRank", "heroMaxTuning"};
inline constexpr std::array<const char*, 11> kLabelKeys{
    "wardrobe", "hero-skins", "pet-skins", "dorm", "trial-heroes", "level", "rank", "grade", "max-level", "max-rank", "max-tuning"};
inline constexpr std::array<const char*, 11> kLabels{
    "Player wardrobe", "Character skins", "Kibo skins", "Dorm backgrounds", "Trial all characters",
    "Level", "Talent rank", "Tuning", "Max character level (affects attributes; safety not guaranteed)",
    "Max character talent rank", "Max character tuning (visual only, no effects)"};
inline constexpr std::array<std::uint32_t, 11> kMinimum{0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0};
inline constexpr std::array<std::uint32_t, 11> kMaximum{1, 1, 1, 1, 1, kMaxLevel, kMaxRank, kMaxGrade, 1, 1, 1};
inline constexpr const char* kConfigId = "appearance-settings-v1";
inline constexpr std::uint32_t kConfigVersion = 3;
inline constexpr bool IsTrialSetting(std::size_t index) { return index >= 5 && index <= 7; }

struct Settings {
    std::array<std::uint32_t, kKeys.size()> values{0, 0, 0, 0, 0, kDefaultLevel, kDefaultRank, kDefaultGrade, 0, 0, 0};
    std::string records;
    std::string file{"skins.cfg"};
    bool operator==(const Settings&) const = default;
};
inline Json Encode(const Settings& settings) {
    return {{"values", settings.values}, {"records", settings.records}, {"file", settings.file}};
}
inline Settings Decode(const Json& document, std::uint32_t version = kConfigVersion) {
    const auto& values = document.at("values");
    const bool legacy = version == 1;
    if (version < 1 || version > kConfigVersion || !values.is_array() || values.size() != (version == 2 ? 10 : kKeys.size()))
        throw std::runtime_error("Invalid appearance settings version or size");
    Settings result;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto minimum = legacy ? (i == 5 ? 1u : 0u) : kMinimum[i];
        const auto maximum = legacy ? (i == 5 ? kMaxLevel : i >= 6 && i <= 8 ? 6u : 1u) : kMaximum[i];
        if (!values[i].is_number_integer() || values[i] < minimum || values[i] > maximum)
            throw std::runtime_error("Invalid appearance setting");
        if (legacy && i == 7) continue; // Remove only the retired heroStar slot.
        auto target = legacy && i > 7 ? i - 1 : i;
        if (version < kConfigVersion && target == 9) ++target; // New max-rank toggle defaults to off.
        result.values[target] = values[i].get<std::uint32_t>();
    }
    // Native talent rows start at one; older releases allowed an unset zero.
    if (legacy && result.values[6] == 0) result.values[6] = 1;
    result.records = document.at("records").get<std::string>();
    result.file = document.at("file").get<std::string>();
    if (result.file.empty() || result.file.size() >= 128 || result.file.find('\0') != std::string::npos || result.records.size() > 524288)
        throw std::runtime_error("Invalid appearance record settings");
    return result;
}
inline Json Schema() {
    Json values = Json::array();
    for (std::size_t i = 0; i < kKeys.size(); ++i)
        values.push_back({{"type", "integer"}, {"minimum", kMinimum[i]}, {"maximum", kMaximum[i]}});
    return {{"type", "object"}, {"properties", {
        {"values", {{"type", "array"}, {"items", values}, {"minItems", kKeys.size()}, {"maxItems", kKeys.size()}, {"additionalItems", false}}},
        {"records", {{"type", "string"}, {"maxLength", 524288}}},
        {"file", {{"type", "string"}, {"minLength", 1}, {"maxLength", 127}}}}},
        {"required", {"values", "records", "file"}}, {"additionalProperties", false}};
}
} // namespace cabbird::plugins::appearance::settings
