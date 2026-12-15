#include <limits>

#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "entity_details.hpp"

namespace {
using namespace cabbird::plugins;
constexpr std::size_t kEntityLimit = 512;
constexpr std::size_t kRowLimit = kEntityLimit + 256;
struct Settings {
    int enabled{1}, boxes{1}, labels{1}, hideUnnamed{1}, showLocal{};
    int distance{1}, lines{}, health{}, toughness{}, shiny{}, mapMarkers{}, radar{};
    std::array<int, 3> worldKinds{1, 1, 1};
    std::string radarSearch;
    float radarWidth{480}, radarHeight{620};
    std::array<int, 5> categories{1, 1, 1, 1, 1};
    float minimumDistance{}, maximumDistance{}, thickness{1.5f}, labelScale{1.6f};
    std::array<std::array<float, 4>, 5> colors{{{0.3f, 0.85f, 1, 1},
                                                {0.25f, 1, 0.35f, 1},
                                                {1, 0.25f, 0.25f, 1},
                                                {1, 0.85f, 0.25f, 1},
                                                {0.65f, 0.65f, 0.7f, 1}}};
    std::array<float, 4> labelColor{1, 1, 1, 1};
    float width{520}, height{640};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, enabled, boxes, labels, hideUnnamed, showLocal, categories,
                                   minimumDistance, maximumDistance, thickness, labelScale, colors,
                                   labelColor, width, height, distance, lines, health, toughness, shiny,
                                   mapMarkers, radar, worldKinds, radarSearch, radarWidth, radarHeight)
Json Schema() {
    auto schema = ObjectSchema({{"enabled", ToggleSchema()},
                         {"boxes", ToggleSchema()},
                         {"labels", ToggleSchema()},
                         {"hideUnnamed", ToggleSchema()},
                         {"showLocal", ToggleSchema()},
                         {"categories", ArraySchema(5, ToggleSchema())},
                         {"minimumDistance", NumberSchema(0, 10000)},
                         {"maximumDistance", NumberSchema(0, 10000)},
                         {"thickness", NumberSchema(1, 6)},
                         {"labelScale", NumberSchema(0.6, 2)},
                         {"colors", ArraySchema(5, ArraySchema(4, NumberSchema(0, 1)))},
                         {"labelColor", ArraySchema(4, NumberSchema(0, 1))},
                         {"width", NumberSchema(100, 8192)},
                         {"height", NumberSchema(100, 8192)},
                         {"distance", ToggleSchema()}, {"lines", ToggleSchema()}, {"health", ToggleSchema()},
                         {"toughness", ToggleSchema()}, {"shiny", ToggleSchema()}, {"mapMarkers", ToggleSchema()},
                         {"radar", ToggleSchema()}, {"worldKinds", ArraySchema(3, ToggleSchema())},
                         {"radarSearch", {{"type", "string"}, {"maxLength", 127}}},
                         {"radarWidth", NumberSchema(100, 8192)}, {"radarHeight", NumberSchema(100, 8192)}});
    // Older documents keep their existing settings and use defaults for added fields
    schema.erase("required");
    return schema;
}
bool Valid(const Settings& s) {
    if (!Toggle(s.enabled) || !Toggle(s.boxes) || !Toggle(s.labels) || !Toggle(s.hideUnnamed) ||
        !Toggle(s.showLocal) || !std::all_of(s.categories.begin(), s.categories.end(), Toggle) ||
        !Range(s.minimumDistance, 0, 10000) || !Range(s.maximumDistance, 0, 10000) ||
        !Range(s.thickness, 1, 6) || !Range(s.labelScale, 0.6, 2) || !Range(s.width, 100, 8192) ||
        !Range(s.height, 100, 8192) || !InRange(s.labelColor, 0, 1) ||
        !Toggle(s.distance) || !Toggle(s.lines) || !Toggle(s.health) || !Toggle(s.toughness) ||
        !Toggle(s.shiny) || !Toggle(s.mapMarkers) || !Toggle(s.radar) ||
        !std::all_of(s.worldKinds.begin(), s.worldKinds.end(), Toggle) || s.radarSearch.size() > 127 ||
        !Range(s.radarWidth, 100, 8192) || !Range(s.radarHeight, 100, 8192))
        return false;
    return std::all_of(s.colors.begin(), s.colors.end(),
                       [](const auto& color) { return InRange(color, 0, 1); });
}
struct Row {
    CabbirdUnityEntityV1 entity{sizeof(entity)};
    std::array<char, 256> label{};
    std::string caption, radarText;
    entity_overlay::Detail detail;
    bool point{};
};
struct Snapshot {
    std::vector<Row> rows;
    bool cameraValid{};
};
struct LabelMeasure {
    std::string text;
    float fontSize{}, width{}, height{};
};
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    cabbird::sdk::Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdUnityEntitiesServiceV1* entities{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    entity_overlay::Details details;
    struct CachedDetail {
        entity_overlay::Detail value;
        std::chrono::steady_clock::time_point refreshed;
    };
    std::map<std::uint64_t, CachedDetail> detailCache;
    std::size_t detailCursor{};
    std::string detailError;
    std::mutex settingsMutex;
    Settings settings, effective;
    std::atomic<std::shared_ptr<const Settings>> display;
    std::atomic<std::shared_ptr<const Snapshot>> snapshot;
    std::array<LabelMeasure, kRowLimit> measurements;
    bool windowInitialized{}, radarInitialized{};
    std::size_t radarPage{};
    std::array<char, 128> radarSearch{};
    std::uint32_t readFailure{};
};
void LogFailure(Context& c, std::string_view message) noexcept {
    try {
        if (c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(message));
    } catch (...) {}
}
void DetailFailure(Context& c, std::string_view message) noexcept {
    try {
        if (c.detailError != message) {
            c.detailError = message;
            LogFailure(c, std::string("EntityOverlay: ") + c.detailError);
        }
    } catch (...) {}
}
CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    std::vector<FeatureHotkeys::Entry> entries;
    const auto toggle = [&](const char* id, const char* label, const char* english, int Settings::* member) {
        entries.push_back({id, label, english,
            [&c, member] { std::scoped_lock lock(c.settingsMutex); return (c.settings.*member) != 0; },
            [&c, member](bool value, bool transient) {
                std::scoped_lock lock(c.settingsMutex);
                c.effective.*member = value;
                if (!transient) {
                    c.settings.*member = value;
                    if (!c.config.Queue(Json(c.settings)))
                        LogFailure(c, c.text.Text("error.save", "Could not save overlay settings"));
                }
            }});
    };
    toggle("enabled", "settings.enabled", "Enable overlay", &Settings::enabled);
    toggle("boxes", "settings.boxes", "Draw boxes", &Settings::boxes);
    toggle("names", "settings.labels", "Draw names", &Settings::labels);
    toggle("distance", "settings.distance", "Draw distances", &Settings::distance);
    toggle("lines", "settings.lines", "Draw direction lines", &Settings::lines);
    toggle("health", "settings.health", "Draw health", &Settings::health);
    toggle("toughness", "settings.toughness", "Draw toughness", &Settings::toughness);
    toggle("shiny", "settings.shiny", "Highlight shiny kibo", &Settings::shiny);
    toggle("map-objects", "settings.map", "Draw map objects", &Settings::mapMarkers);
    toggle("radar", "settings.radar", "Show radar list", &Settings::radar);
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
        std::scoped_lock lock(c.settingsMutex);
        c.effective = c.settings;
        c.display.store(std::make_shared<Settings>(c.effective));
        return cabbird::sdk::Ok();
    }
    catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
std::uint32_t Color(const std::array<float, 4>& color) {
    return CABBIRD_RGBA_V1(static_cast<unsigned>(color[0] * 255), static_cast<unsigned>(color[1] * 255),
                           static_cast<unsigned>(color[2] * 255), static_cast<unsigned>(color[3] * 255));
}
bool Allowed(const Settings& s, const Snapshot& snapshot, const Row& row) {
    const auto& e = row.entity;
    if (!(e.flags & CABBIRD_UNITY_ENTITY_V1_VALID) || (e.flags & CABBIRD_UNITY_ENTITY_V1_STALE) ||
        (!s.showLocal && (e.flags & CABBIRD_UNITY_ENTITY_V1_LOCAL_PLAYER)) ||
        (s.hideUnnamed && e.label_size == 0) || !s.categories[e.kind < 5 ? e.kind : 0]) return false;
    const auto detail = static_cast<unsigned>(row.detail.kind);
    if (detail && !s.worldKinds[detail - 1]) return false;
    if (s.minimumDistance > 0 || s.maximumDistance > 0) {
        if (!snapshot.cameraValid || !std::isfinite(e.distance_meters) || e.distance_meters < s.minimumDistance ||
            (s.maximumDistance > 0 && e.distance_meters > s.maximumDistance)) return false;
    }
    return true;
}
std::string Rounded(double value) {
    char result[48]{};
    std::snprintf(result, sizeof(result), "%.0f", value);
    return result;
}
std::string Caption(Context& c, const Settings& s, const Row& row, bool radar) {
    std::string caption;
    const auto append = [&](std::string value) {
        if (!caption.empty()) caption += " / ";
        caption += value;
    };
    if ((s.labels || radar) && row.entity.label_size) caption.assign(row.label.data(), row.entity.label_size);
    if (s.shiny && row.detail.shiny) append("*");
    if (s.health && row.detail.hasHp)
        append(Format(c.text, "label.hp", "HP {0}", {Rounded(row.detail.hp)}));
    if (s.toughness && row.detail.hasWeakness)
        append(Format(c.text, "label.weakness", "W {0}", {Rounded(row.detail.weakness)}));
    if ((s.distance || radar) && std::isfinite(row.entity.distance_meters))
        append(Format(c.text, "label.distance", "{0} m", {Rounded(row.entity.distance_meters)}));
    return caption;
}
struct DetailWork {
    Context& context;
    Snapshot& snapshot;
    const Settings& settings;
    const double* camera;
};
CabbirdStatusV1 CABBIRD_CALL ReadDetails(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& work = *static_cast<DetailWork*>(raw);
    auto& c = work.context;
    const auto& s = work.settings;
    try {
        using namespace cabbird::plugins::automation;
        Require(ApiAvailable(api), "Entity detail invocation API is unavailable");
        const Runtime runtime(*api);
        const auto now = std::chrono::steady_clock::now();
        bool detailFailed{};
        std::set<std::uint64_t> live;
        for (const auto& row : work.snapshot.rows) live.insert(row.entity.entity_id);
        std::erase_if(c.detailCache, [&](const auto& item) { return !live.contains(item.first); });
        const auto count = work.snapshot.rows.size();
        for (std::size_t step{}; step < std::min<std::size_t>(count, 16); ++step) {
            auto& row = work.snapshot.rows[c.detailCursor++ % count];
            if ((row.entity.flags & CABBIRD_UNITY_ENTITY_V1_STALE) || !row.entity.entity_data) continue;
            auto& cached = c.detailCache[row.entity.entity_id];
            if (now - cached.refreshed < std::chrono::milliseconds(150)) continue;
            try {
                Root data(runtime, reinterpret_cast<Object*>(static_cast<std::uintptr_t>(row.entity.entity_data)));
                if (!data.get()) continue;
                cached.value = c.details.Inspect(runtime, data.get(), s.health != 0, s.toughness != 0, s.shiny != 0);
            } catch (const std::exception& error) {
                detailFailed = true;
                DetailFailure(c, error.what());
            }
            cached.refreshed = now;
        }
        for (auto& row : work.snapshot.rows) {
            if (const auto found = c.detailCache.find(row.entity.entity_id); found != c.detailCache.end())
                row.detail = found->second.value;
        }
        if (s.mapMarkers && work.snapshot.cameraValid) {
            c.details.ScanMap(runtime);
            auto marks = c.details.ProjectMap(runtime, work.camera, s.maximumDistance,
                s.worldKinds[0] != 0, s.worldKinds[1] != 0, s.categories[2] != 0, s.worldKinds[2] != 0);
            for (const auto& mark : marks) {
                Row row;
                auto& e = row.entity;
                e.flags = CABBIRD_UNITY_ENTITY_V1_VALID;
                e.entity_id = static_cast<std::uint64_t>(mark.mark.id);
                e.kind = mark.mark.group == 5 ? CABBIRD_UNITY_ENTITY_V1_KIND_MONSTER : CABBIRD_UNITY_ENTITY_V1_KIND_WORLD;
                row.detail.kind = mark.mark.group <= 2 ? entity_overlay::DetailKind::Chest :
                    mark.mark.group == 6 ? entity_overlay::DetailKind::Teleport : entity_overlay::DetailKind::Collectible;
                if (mark.mark.group == 5) row.detail.kind = entity_overlay::DetailKind::Other;
                const auto name = !mark.mark.label.empty() ? mark.mark.label :
                    mark.mark.group <= 2 ? c.text.Text("kind.chest", "Chests and puzzles") :
                    mark.mark.group == 6 ? c.text.Text("kind.teleport", "Teleport points") :
                    mark.mark.group == 5 ? c.text.Text("kind.monster", "Monsters") : c.text.Text("kind.collectible", "Collectibles");
                const auto label = Format(c.text, "label.map_id", "{0} #{1}", {name, std::to_string(mark.mark.id)});
                auto bytes = std::min(label.size(), row.label.size() - 1);
                if (bytes < label.size()) while (bytes && (static_cast<unsigned char>(label[bytes]) & 0xc0) == 0x80) --bytes;
                std::memcpy(row.label.data(), label.data(), bytes);
                e.label_size = static_cast<std::uint32_t>(bytes);
                const double p[]{mark.mark.position.x, mark.mark.position.y, mark.mark.position.z};
                double squared{};
                for (int axis{}; axis < 3; ++axis) {
                    e.bounds_center[axis] = p[axis];
                    const auto difference = p[axis] - work.camera[axis];
                    squared += difference * difference;
                }
                e.distance_meters = std::sqrt(squared);
                row.point = true;
                if (mark.screen.z > 0) {
                    const float x = mark.screen.x, y = mark.screenHeight - mark.screen.y;
                    for (unsigned corner{}; corner < 8; ++corner) {
                        e.screen_points[corner][0] = x + ((corner & 1) ? 4 : -4);
                        e.screen_points[corner][1] = y + ((corner & 2) ? 4 : -4);
                    }
                    e.flags |= CABBIRD_UNITY_ENTITY_V1_SCREEN_POINTS;
                    e.screen_point_mask = 0xff;
                }
                work.snapshot.rows.push_back(std::move(row));
            }
        } else c.details.ResetMap();
        if (!detailFailed) c.detailError.clear();
        return cabbird::sdk::Ok();
    } catch (const std::exception& error) {
        DetailFailure(c, error.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void DrawOverlay(Context& c) noexcept {
    try {
        // on_draw runs in both the embedded renderer and the JP platform window.
        // The legacy Unity overlay subscription is only pumped by the former.
        const auto* ui = c.ui;
        const auto settings = c.display.load();
        const auto snapshot = c.snapshot.load();
        if (!settings || !snapshot || !settings->enabled)
            return;
        const auto& s = *settings;
        float viewportWidth{}, viewportHeight{};
        ui->overlay_viewport_size(ui->user, &viewportWidth, &viewportHeight);
        if (viewportWidth <= 0 || viewportHeight <= 0) return;
        float fontWidth{}, fontHeight{};
        ui->overlay_measure_text(ui->user, StringView("M"), 0, &fontWidth, &fontHeight);
        const float fontSize = fontHeight * s.labelScale;
        for (std::size_t index = 0; index < snapshot->rows.size(); ++index) {
            const auto& row = snapshot->rows[index];
            const auto& e = row.entity;
            if (!Allowed(s, *snapshot, row)) continue;
            const auto kind = e.kind < 5 ? e.kind : 0;
            if (!(e.flags & CABBIRD_UNITY_ENTITY_V1_SCREEN_POINTS) || e.screen_point_mask != 0xff)
                continue;
            float left = std::numeric_limits<float>::max(), right = -left, top = left, bottom = -left;
            bool finite = true;
            for (const auto& p : e.screen_points) {
                finite = finite && std::isfinite(p[0]) && std::isfinite(p[1]);
                left = std::min(left, static_cast<float>(p[0]));
                right = std::max(right, static_cast<float>(p[0]));
                top = std::min(top, static_cast<float>(p[1]));
                bottom = std::max(bottom, static_cast<float>(p[1]));
            }
            if (!finite || right - left < 1 || bottom - top < 1 || right < 0 || bottom < 0 ||
                left > viewportWidth || top > viewportHeight)
                continue;
            if (s.boxes) {
                const auto color = s.shiny && row.detail.shiny ? CABBIRD_RGBA_V1(255, 210, 70, 255) : Color(s.colors[kind]);
                ui->overlay_line(ui->user, left, top, right, top, color, s.thickness);
                ui->overlay_line(ui->user, right, top, right, bottom, color, s.thickness);
                ui->overlay_line(ui->user, right, bottom, left, bottom, color, s.thickness);
                ui->overlay_line(ui->user, left, bottom, left, top, color, s.thickness);
            }
            if (s.lines) ui->overlay_line(ui->user, viewportWidth * 0.5f, viewportHeight,
                (left + right) * 0.5f, bottom, Color(s.colors[kind]), s.thickness);
            if (!row.caption.empty()) {
                auto& measure = c.measurements[index];
                if (measure.fontSize != fontSize || measure.text != row.caption) {
                    ui->overlay_measure_text(ui->user, StringView(row.caption), fontSize,
                                             &measure.width, &measure.height);
                    measure.text = row.caption;
                    measure.fontSize = fontSize;
                }
                ui->overlay_text(ui->user, (left + right - measure.width) * 0.5f, top - measure.height - 2,
                                 StringView(row.caption), s.shiny && row.detail.shiny ?
                                     CABBIRD_RGBA_V1(255, 210, 70, 255) : Color(s.labelColor), fontSize);
            }
        }
    } catch (...) {
    }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        { std::scoped_lock lock(c.settingsMutex); c.effective = c.settings; }
        c.hotkeys.Update();
        std::shared_ptr<const Settings> settings;
        {
            std::scoped_lock lock(c.settingsMutex);
            settings = std::make_shared<Settings>(c.effective);
            c.display.store(settings);
        }
        if (!settings || !c.entities)
            return;
        std::uint32_t failure{};
        const int want = settings->enabled && (settings->labels || settings->hideUnnamed || settings->radar);
        if (c.entities->set_want_labels) {
            const auto status = c.entities->set_want_labels(c.entities->user, want);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_UNAVAILABLE &&
                status.code != CABBIRD_STATUS_V1_NOT_FOUND)
                failure = status.code;
        }
        if (!settings->enabled) {
            c.snapshot.store({});
            return;
        }
        auto next = std::make_shared<Snapshot>();
        double camera[3]{};
        next->cameraValid =
            c.entities->camera_position && Succeeded(c.entities->camera_position(c.entities->user, camera));
        const auto count = std::min<std::size_t>(c.entities->entity_count(c.entities->user), kEntityLimit);
        next->rows.reserve(kRowLimit);
        for (std::size_t index = 0; index < count; ++index) {
            Row row;
            const auto status = c.entities->entity_at(c.entities->user, static_cast<std::uint32_t>(index), &row.entity);
            if (!Succeeded(status)) {
                if (status.code != CABBIRD_STATUS_V1_UNAVAILABLE && status.code != CABBIRD_STATUS_V1_NOT_FOUND)
                    failure = status.code;
                continue;
            }
            const auto size = std::min<std::size_t>(row.entity.label_size, row.label.size() - 1);
            std::size_t copied = row.entity.label ? size : 0;
            // A bounded label must end at a UTF-8 character boundary.
            if (copied < row.entity.label_size && row.entity.label)
                while (copied > 0 && (static_cast<unsigned char>(row.entity.label[copied]) & 0xc0) == 0x80)
                    --copied;
            if (copied)
                std::memcpy(row.label.data(), row.entity.label, copied);
            row.entity.label = nullptr;
            row.entity.label_size = static_cast<std::uint32_t>(copied);
            if (!next->cameraValid) row.entity.distance_meters = std::numeric_limits<double>::quiet_NaN();
            next->rows.push_back(row);
        }
        if (c.il2cpp && (settings->health || settings->toughness || settings->shiny || settings->mapMarkers ||
                        !std::all_of(settings->worldKinds.begin(), settings->worldKinds.end(), [](int v) { return v != 0; }))) {
            DetailWork work{c, *next, *settings, camera};
            static_cast<void>(c.il2cpp->with_runtime(c.il2cpp->user, ReadDetails, &work));
        }
        for (auto& row : next->rows) {
            // The Render snapshot owns plain text and numbers only
            row.entity.entity_data = 0;
            row.caption = Caption(c, *settings, row, false);
            row.radarText = Caption(c, *settings, row, true);
        }
        if (failure && failure != c.readFailure)
            LogFailure(c, Format(c.text, "error.snapshot", "Entity snapshot failed (status {0})", {std::to_string(failure)}));
        c.readFailure = failure;
        c.snapshot.store(std::move(next));
    } catch (...) {
    }
}
void DrawContent(Context& c) {
    auto& s = c.settings;
    const auto* ui = c.ui;
    Window window(ui, c.text.Label("window.title", "Entity Overlay", "entity-overlay"), s.width, s.height,
                  c.windowInitialized);
    if (!window) {
        c.hotkeys.CancelCapture();
        return;
    }
    auto check = [&](const char* key, const char* english, int& value) {
        ui->checkbox(ui->user, StringView(c.text.Text(key, english)), &value);
    };
    check("settings.enabled", "Enable overlay", s.enabled);
    check("settings.boxes", "Draw boxes", s.boxes);
    check("settings.labels", "Draw names", s.labels);
    check("settings.distance", "Draw distances", s.distance);
    check("settings.lines", "Draw direction lines", s.lines);
    check("settings.health", "Draw health", s.health);
    check("settings.toughness", "Draw toughness", s.toughness);
    check("settings.shiny", "Highlight shiny kibo", s.shiny);
    check("settings.map", "Draw map objects", s.mapMarkers);
    check("settings.radar", "Show radar list", s.radar);
    check("settings.hide_unnamed", "Hide unnamed entities", s.hideUnnamed);
    check("settings.show_local", "Show controlled player", s.showLocal);
    ui->separator(ui->user);
    check("kind.unknown", "Unclassified", s.categories[0]);
    check("kind.player", "Players and roles", s.categories[1]);
    check("kind.monster", "Monsters", s.categories[2]);
    check("kind.npc", "NPCs", s.categories[3]);
    check("kind.world", "World objects", s.categories[4]);
    check("kind.chest", "Chests and puzzles", s.worldKinds[0]);
    check("kind.collectible", "Collectibles", s.worldKinds[1]);
    check("kind.teleport", "Teleport points", s.worldKinds[2]);
    ui->slider_float(ui->user,
                     StringView(c.text.Text("settings.minimum_distance", "Minimum camera distance (m)")),
                     &s.minimumDistance, 0, 10000);
    ui->slider_float(
        ui->user,
        StringView(c.text.Text("settings.maximum_distance", "Maximum camera distance (0 = unlimited)")),
        &s.maximumDistance, 0, 10000);
    ui->slider_float(ui->user, StringView(c.text.Text("settings.thickness", "Box thickness")), &s.thickness,
                     1, 6);
    ui->slider_float(ui->user, StringView(c.text.Text("settings.label_scale", "Name scale")), &s.labelScale,
                     0.6f, 2);
    if (ui->color_edit4) {
        ui->color_edit4(ui->user, StringView(c.text.Text("color.unknown", "Unclassified color")),
                        s.colors[0].data());
        ui->color_edit4(ui->user, StringView(c.text.Text("color.player", "Player and role color")),
                        s.colors[1].data());
        ui->color_edit4(ui->user, StringView(c.text.Text("color.monster", "Monster color")),
                        s.colors[2].data());
        ui->color_edit4(ui->user, StringView(c.text.Text("color.npc", "NPC color")), s.colors[3].data());
        ui->color_edit4(ui->user, StringView(c.text.Text("color.world", "World object color")),
                        s.colors[4].data());
        ui->color_edit4(ui->user, StringView(c.text.Text("color.label", "Name color")), s.labelColor.data());
    }
    c.hotkeys.Draw(ui);
}
void DrawRadar(Context& c) {
    auto& s = c.settings;
    const auto effective = c.display.load();
    if (!effective || !effective->radar) return;
    const auto* ui = c.ui;
    Window window(ui, c.text.Label("radar.title", "Entity Radar", "entity-radar"), s.radarWidth, s.radarHeight,
                  c.radarInitialized);
    if (!window) return;
    if (ui->input_text && ui->input_text(ui->user, StringView(c.text.Text("radar.search", "Search")),
        c.radarSearch.data(), c.radarSearch.size(), 0)) {
        s.radarSearch = c.radarSearch.data();
        c.radarPage = 0;
    }
    const auto snapshot = c.snapshot.load();
    if (!snapshot) return;
    std::vector<const Row*> rows;
    for (const auto& row : snapshot->rows) {
        if (Allowed(*effective, *snapshot, row) && (s.radarSearch.empty() ||
            row.radarText.find(s.radarSearch) != std::string::npos)) rows.push_back(&row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row* first, const Row* second) {
        const auto distance = [](const Row* row) {
            return std::isfinite(row->entity.distance_meters) ? row->entity.distance_meters : std::numeric_limits<double>::infinity();
        };
        return distance(first) < distance(second);
    });
    constexpr std::size_t pageSize = 64;
    const auto pages = std::max<std::size_t>(1, (rows.size() + pageSize - 1) / pageSize);
    c.radarPage = std::min(c.radarPage, pages - 1);
    if (pages > 1 && ui->button_enabled) {
        if (ui->button_enabled(ui->user, StringView(c.text.Text("radar.previous", "Previous")), 0, 0, c.radarPage > 0)) --c.radarPage;
        if (ui->button_enabled(ui->user, StringView(c.text.Text("radar.next", "Next")), 0, 0, c.radarPage + 1 < pages)) ++c.radarPage;
    }
    ui->text(ui->user, StringView(Format(c.text, "radar.count", "{0} targets / Page {1} of {2}",
        {std::to_string(rows.size()), std::to_string(c.radarPage + 1), std::to_string(pages)})));
    const auto end = std::min(rows.size(), (c.radarPage + 1) * pageSize);
    for (auto index = c.radarPage * pageSize; index < end; ++index)
        ui->text(ui->user, StringView(rows[index]->radarText));
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        {
            std::scoped_lock lock(c.settingsMutex);
            const auto before = c.settings;
            DrawContent(c);
            DrawRadar(c);
            if (c.settings != before) {
                if (!c.config.Queue(Json(c.settings)))
                    LogFailure(c, c.text.Text("error.save", "Could not save overlay settings"));
            }
        }
        DrawOverlay(c);
    } catch (...) {
    }
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        if (!UiAvailable(c->ui) || !c->ui->overlay_viewport_size || !c->ui->overlay_line ||
            !c->ui->overlay_measure_text || !c->ui->overlay_text)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto bound = c->config.Bind(host, "entity-overlay-settings", Schema());
        if (!Succeeded(bound))
            return bound;
        try {
            if (const auto json = c->config.Read()) {
                const auto loaded = json->get<Settings>();
                if (Valid(loaded))
                    c->settings = loaded;
            }
        } catch (...) {
        }
        c->entities = Query<CabbirdUnityEntitiesServiceV1>(host, CABBIRD_UNITY_ENTITIES_SERVICE_V1_ID);
        if (c->entities && (!c->entities->entity_count || !c->entities->entity_at))
            c->entities = nullptr;
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        if (c->il2cpp && !c->il2cpp->with_runtime) c->il2cpp = nullptr;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        c->effective = c->settings;
        auto status = BindHotkeys(*c, host);
        if (!Succeeded(status)) return status;
        status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        std::copy(c->settings.radarSearch.begin(), c->settings.radarSearch.end(), c->radarSearch.begin());
        c->display.store(std::make_shared<Settings>(c->settings));
        *output = c.release();
        return cabbird::sdk::Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.entities) {
            LogFailure(c, c.text.Text("error.services", "Entity overlay services unavailable"));
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        return cabbird::sdk::Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool saved = c.config.Stop();
        if (!saved)
            LogFailure(c, c.text.Text("error.save", "Could not save overlay settings"));
        if (!saved || !hotkeysSaved) return Status(CABBIRD_STATUS_V1_FAILED);
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        return cabbird::sdk::Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {
    }
}
}  // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor),
                   CABBIRD_PLUGIN_API_V1_MAJOR,
                   CABBIRD_PLUGIN_API_V1_MINOR,
                   cabbird::sdk::StringView("cabbird.entity-overlay"),
                   cabbird::sdk::StringView("Entity Overlay"),
                   cabbird::sdk::StringView("Cabbird / CarolBicsi"),
                   cabbird::sdk::StringView("1.0.0"),
                   Load,
                   Start,
                   Stop,
                   Unload,
                   Update,
                   Draw};
    return cabbird::sdk::Ok();
}
