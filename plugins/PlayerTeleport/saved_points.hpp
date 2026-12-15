#pragma once

#include "cabbird/plugin_support/spatial.hpp"

#include <charconv>
#include <sstream>
#include <locale>
#include <stdexcept>

namespace player_teleport {
using cabbird::plugins::Json;

struct SavedPoint {
    std::string name;
    std::array<double, 3> position{};
    std::int32_t scene{}; // Game world ID; never the host generation counter.
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SavedPoint, name, position, scene)

inline void ValidatePoint(const SavedPoint& point) {
    if (point.name.empty() || point.name.find_first_not_of(" \t\r\n") == std::string::npos ||
        point.name.size() > 160 || point.name.find('\0') != std::string::npos)
        throw std::runtime_error("Point name must contain 1-160 UTF-8 bytes");
    if (!cabbird::plugins::InRange(point.position, -1e6, 1e6))
        throw std::runtime_error("Point requires finite x, y and z within +/-1e6");
}

// Accept Kibo .tp files, a single JSON point, a point array, and {"points":[...]}.
inline std::vector<SavedPoint> ParsePoints(std::string text, const std::string& fallback_name) {
    if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) throw std::runtime_error("Point file is empty");
    std::vector<SavedPoint> result;
    if (text[first] == '{' || text[first] == '[') {
        auto document = Json::parse(text);
        Json list;
        if (document.is_array()) list = std::move(document);
        else if (document.is_object() && document.contains("points")) list = document.at("points");
        else list = Json::array({std::move(document)});
        if (!list.is_array() || list.empty() || list.size() > 10000)
            throw std::runtime_error("Point list must contain 1-10000 entries");
        for (const auto& value : list) {
            if (!value.is_object()) throw std::runtime_error("Each point must be a JSON object");
            SavedPoint point;
            if (value.contains("name") && !value.at("name").is_string())
                throw std::runtime_error("Point name must be text");
            point.name = value.value("name", list.size() == 1 ? fallback_name :
                fallback_name + " " + std::to_string(result.size() + 1));
            const auto& coordinates = value.contains("position") ? value.at("position") :
                value.contains("pos") ? value.at("pos") : value;
            if (coordinates.is_array() && coordinates.size() == 3) {
                for (std::size_t i = 0; i < 3; ++i) {
                    if (!coordinates[i].is_number()) throw std::runtime_error("Point coordinates must be numbers");
                    point.position[i] = coordinates[i].get<double>();
                }
            } else if (coordinates.is_object()) {
                const std::array<const char*, 3> keys{"x", "y", "z"};
                for (std::size_t i = 0; i < 3; ++i) {
                    if (!coordinates.contains(keys[i]) || !coordinates[keys[i]].is_number())
                        throw std::runtime_error("Point requires numeric x, y and z");
                    point.position[i] = coordinates[keys[i]].get<double>();
                }
            } else throw std::runtime_error("Point position must have three coordinates");
            const Json* scene = value.contains("scene") ? &value.at("scene") :
                value.contains("sceneId") ? &value.at("sceneId") : nullptr;
            if (scene) {
                if (!scene->is_number_integer() || *scene < INT32_MIN || *scene > INT32_MAX)
                    throw std::runtime_error("Point scene must be an int32");
                point.scene = scene->get<std::int32_t>();
            }
            ValidatePoint(point);
            result.push_back(std::move(point));
        }
    } else {
        SavedPoint point{fallback_name};
        std::array<bool, 3> found{};
        std::istringstream input(text);
        std::string line;
        while (std::getline(input, line)) {
            const auto equals = line.find('=');
            if (equals == std::string::npos) continue;
            auto key = line.substr(0, equals), value = line.substr(equals + 1);
            const auto trim = [](std::string& s) {
                const auto begin = s.find_first_not_of(" \t\r\n");
                s = begin == std::string::npos ? std::string{} :
                    s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
            };
            trim(key); trim(value);
            if (key == "scene") {
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), point.scene);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                    throw std::runtime_error("Point scene must be an int32");
            } else if (key == "x" || key == "y" || key == "z") {
                const auto axis = key == "x" ? 0 : key == "y" ? 1 : 2;
                std::istringstream number(value);
                number.imbue(std::locale::classic());
                number >> point.position[axis];
                if (!number || (number >> std::ws, !number.eof()))
                    throw std::runtime_error("Point coordinate is not a complete number");
                found[axis] = true;
            }
        }
        if (!found[0] || !found[1] || !found[2]) throw std::runtime_error("Point file requires x, y and z");
        ValidatePoint(point);
        result.push_back(std::move(point));
    }
    return result;
}

class SavedPoints final {
public:
    using List = std::vector<SavedPoint>;
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host) {
        using namespace cabbird::plugins;
        config_ = Query<CabbirdConfigServiceV1>(host, CABBIRD_CONFIG_SERVICE_V1_ID);
        if (!config_ || !config_->register_schema || !config_->read || !config_->write_atomic)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Json point = ObjectSchema({{"name", {{"type", "string"}, {"minLength", 1}, {"maxLength", 160}}},
            {"position", ArraySchema(3, NumberSchema(-1e6, 1e6))},
            {"scene", {{"type", "integer"}, {"minimum", INT32_MIN}, {"maximum", INT32_MAX}}}});
        const auto schema = ObjectSchema({{"points", {{"type", "array"}, {"maxItems", 10000}, {"items", point}}}}).dump();
        CabbirdGenerationHandleV1 handle{};
        const auto status = config_->register_schema(config_->user, StringView(kId), 1,
            {reinterpret_cast<const std::uint8_t*>(schema.data()), schema.size()}, &handle);
        if (!Succeeded(status)) return status;
        queue_.Bind(host, config_, kId, 1);
        std::uint32_t version{};
        std::size_t size{};
        if (Succeeded(config_->read(config_->user, StringView(kId), &version, {nullptr, 0}, &size))) {
            if (version != 1 || size > 1024 * 1024) throw std::runtime_error("Saved point document is incompatible");
            std::string text(size, '\0');
            if (!Succeeded(config_->read(config_->user, StringView(kId), &version,
                {reinterpret_cast<std::uint8_t*>(text.data()), text.size()}, &size)) || size > text.size())
                throw std::runtime_error("Could not read saved points");
            const auto document = Json::parse(text);
            auto points = document.at("points").get<List>();
            for (const auto& point_value : points) ValidatePoint(point_value);
            snapshot_.store(std::make_shared<const List>(std::move(points)));
        }
        return cabbird::sdk::Ok();
    }
    std::shared_ptr<const List> Snapshot() const { return snapshot_.load(); }
    void Merge(const List& additions) {
        std::scoped_lock lock(mutex_);
        auto next = *snapshot_.load();
        for (const auto& point : additions) {
            ValidatePoint(point);
            const auto found = std::find_if(next.begin(), next.end(), [&](const auto& old) {
                return old.name == point.name && old.scene == point.scene;
            });
            if (found == next.end()) next.push_back(point);
            else *found = point;
        }
        Commit(std::move(next));
    }
    void Remove(const SavedPoint& point) {
        std::scoped_lock lock(mutex_);
        auto next = *snapshot_.load();
        std::erase_if(next, [&](const auto& old) { return old.name == point.name && old.scene == point.scene; });
        Commit(std::move(next));
    }
    bool Stop() noexcept { return queue_.Flush(); }

private:
    void Commit(List next) {
        const auto document = Json{{"points", next}}.dump();
        if (next.size() > 10000 || document.size() > 1024 * 1024)
            throw std::runtime_error("Saved points exceed the host 1 MiB document limit");
        if (!queue_.Queue(document)) throw std::runtime_error("Could not queue saved points");
        snapshot_.store(std::make_shared<const List>(std::move(next)));
    }
    static constexpr std::string_view kId = "player-teleport-points";
    const CabbirdConfigServiceV1* config_{};
    cabbird::sdk::ConfigSaveQueue queue_;
    std::mutex mutex_;
    std::atomic<std::shared_ptr<const List>> snapshot_{std::make_shared<const List>()};
};
} // namespace player_teleport
