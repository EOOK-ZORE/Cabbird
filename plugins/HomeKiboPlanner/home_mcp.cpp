#include "home_mcp.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace home_kibo {
namespace {

using json = nlohmann::json;

constexpr const char* kProtocolVersion = "2025-06-18";
constexpr std::size_t kDefaultRowLimit = 40;
constexpr std::size_t kMaximumRowLimit = 200;

std::string Dump(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

json Envelope(const json& id, json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json Failure(const json& id, int code, std::string message) {
    return {{"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", code}, {"message", std::move(message)}}}};
}

// Tool results carry one JSON document as text: the content block is the only
// shape every MCP client renders, and the game data does not need an output schema.
json ToolResult(std::string text, bool is_error) {
    json content = json::array();
    content.push_back({{"type", "text"}, {"text", std::move(text)}});
    json result = {{"content", std::move(content)}};
    if (is_error) result["isError"] = true;
    return result;
}

json ObjectSchema(json properties, json required = json::array()) {
    json schema = {{"type", "object"},
                   {"properties", std::move(properties)},
                   {"additionalProperties", false}};
    if (!required.empty()) schema["required"] = std::move(required);
    return schema;
}

json LimitProperty() {
    return {{"type", "integer"},
            {"minimum", 1},
            {"maximum", kMaximumRowLimit},
            {"default", kDefaultRowLimit}};
}

json ToolList() {
    json tools = json::array();
    tools.push_back({{"name", "home_status"},
                     {"description",
                      "Read the planner state: scan phase, last failure, dispatch "
                      "progress, and home capacity."},
                     {"inputSchema", ObjectSchema(json::object())}});
    tools.push_back({{"name", "home_plan"},
                     {"description",
                      "List the recommended station assignments from the latest scan. "
                      "gain is the relative throughput improvement over the current "
                      "Kibo; optimal means the recommended Kibo is already there."},
                     {"inputSchema", ObjectSchema({{"limit", LimitProperty()}})}});
    tools.push_back({{"name", "home_pets"},
                     {"description",
                      "List Kibo from the latest scan with status, level and labor "
                      "grades. status is the game's pet status code."},
                     {"inputSchema",
                      ObjectSchema({{"status",
                                     {{"type", "integer"},
                                      {"minimum", 0},
                                      {"maximum", 32}}},
                                    {"limit", LimitProperty()}})}});
    tools.push_back({{"name", "home_scan"},
                     {"description",
                      "Start a homestead scan. Returns immediately; poll home_status "
                      "until phase is ready or failed."},
                     {"inputSchema", ObjectSchema(json::object())}});
    tools.push_back({{"name", "home_apply"},
                     {"description",
                      "Apply the recommendations, moving Kibo between homestead "
                      "stations. Changes the game and runs serially, so it can take "
                      "minutes. Requires confirm=true; poll home_status while "
                      "dispatch.state is running."},
                     {"inputSchema",
                      ObjectSchema({{"confirm",
                                     {{"type", "boolean"},
                                      {"description", "Must be true; the tool refuses "
                                                      "to move Kibo otherwise."}}}},
                                   json::array({"confirm"}))}});
    tools.push_back({{"name", "home_clear"},
                     {"description",
                      "Withdraw all Kibo stationed in the home hub and ranches. "
                      "Requires confirm=true. Poll home_status for dispatch.remaining "
                      "after the final scan."},
                     {"inputSchema", ObjectSchema({{"confirm", {{"type", "boolean"}}}},
                                                   json::array({"confirm"}))}});
    tools.push_back({{"name", "home_schedule"},
                     {"description", "Set the schedule options and refresh recommendations."},
                     {"inputSchema", ObjectSchema({
                          {"lean", {{"type", "boolean"}}},
                          {"mill", {{"type", "boolean"}}},
                          {"hatch", {{"type", "boolean"}}},
                          {"preferRefund", {{"type", "boolean"}}},
                          {"preserveRanch", {{"type", "boolean"},
                                             {"description", "Keep current Kibo in grazing slots."}}}},
                          json::array({"lean", "mill", "hatch"}))}});
    return tools;
}

json PhaseName(int phase) {
    switch (phase) {
        case 1: return "scanning";
        case 2: return "parsing";
        case 3: return "ready";
        case 4: return "failed";
        default: return "idle";
    }
}

json DispatchName(int state) {
    switch (state) {
        case 1: return "running";
        case 2: return "done";
        case 3: return "failed";
        case 4: return "unchanged";
        case 5: return "manual";
        case 6: return "queued";
        default: return "idle";
    }
}

json SnapshotSummary(const std::shared_ptr<const Snapshot>& snapshot) {
    if (!snapshot || !snapshot->ok) return {{"available", false}};
    return {{"available", true},
            {"pets", snapshot->pets.size()},
            {"buildings", snapshot->builds.size()},
            {"matchedBuildings", snapshot->matchedBuilds},
            {"rows", snapshot->rows.size()},
            {"stationed", snapshot->stationed},
            {"limit", snapshot->limit}};
}

json StatusJson(const PlannerView& view) {
    json dispatch = {{"state", view.reconcile_pending &&
                               (view.dispatch_state == 2 || view.dispatch_state == 3)
                               ? json("reconciling") : DispatchName(view.dispatch_state)},
                     {"index", view.dispatch_index},
                     {"total", view.dispatch_total},
                     {"placed", view.dispatch_ok},
                     {"skipped", view.dispatch_skipped},
                     {"reconciling", view.reconcile_pending},
                     {"error", view.dispatch_error}};
    if (view.clearing) {
        dispatch["operation"] = "clear";
        dispatch["remaining"] = view.clear_remaining >= 0 && !view.reconcile_pending
            ? json(view.clear_remaining) : json(nullptr);
    }
    return {{"phase", PhaseName(view.phase)},
            {"failure", view.failure},
            {"snapshot", SnapshotSummary(view.snapshot)},
            {"schedule", {{"lean", view.options.lean != 0}, {"mill", view.options.mill != 0},
                          {"hatch", view.options.hatch != 0}, {"preferRefund", view.options.preferRefund != 0},
                          {"preserveRanch", view.options.preserveRanch != 0}}},
            {"dispatch", std::move(dispatch)}};
}

json PlanRowJson(const PlanRow& row) {
    const double currentEfficiency = row.currentNames.empty() ? 0.0 : row.currentEfficiency;
    const double gain = (1.0 + row.bestEfficiency) / (1.0 + currentEfficiency) - 1.0;
    std::string building;
    if (!row.buildName.empty()) building = row.buildName;
    else if (row.buildId > 0) building = "#" + std::to_string(row.buildId);
    else building = "Ranch";
    return {{"building", std::move(building)},
            {"station", row.slot.empty() ? "station" : row.slot},
            {"current", row.currentNames},
            {"recommended", row.bestName},
            {"recommendedRefundPercent", row.bestRefundPercent},
            {"currentRefundPercent", row.currentRefundPercent},
            {"gain", gain},
            {"preserved", row.preserved},
            {"optimal", IsOptimal(row)}};
}

json PetJson(const Pet& pet) {
    json labor = json::array();
    for (const auto& entry : pet.labor)
        labor.push_back({{"id", entry.id}, {"grade", entry.grade}});
    return {{"name", pet.name},
            {"guid", pet.guid},
            {"level", pet.lv},
            {"status", pet.status},
            {"satiety", pet.satiety},
            {"building", pet.buildGuid},
            {"labor", std::move(labor)}};
}

std::size_t LimitFrom(const json& arguments, std::size_t fallback) {
    if (!arguments.is_object() || !arguments.contains("limit")) return fallback;
    const auto& value = arguments["limit"];
    if (!value.is_number_integer()) return fallback;
    const auto requested = value.get<long long>();
    if (requested < 1) return 1;
    return static_cast<std::size_t>(
        std::min<long long>(requested, static_cast<long long>(kMaximumRowLimit)));
}

json CallTool(std::string_view name, const json& arguments, PlannerControl& control) {
    if (name == "home_status") {
        return ToolResult(Dump(StatusJson(control.Read())), false);
    }
    if (name == "home_plan") {
        const auto view = control.Read();
        if (!view.snapshot || !view.snapshot->ok)
            return ToolResult("no scan yet; call home_scan and wait for phase=ready", true);
        const auto limit = LimitFrom(arguments, kDefaultRowLimit);
        const auto& rows = view.snapshot->rows;
        const auto count = std::min(limit, rows.size());
        json listed = json::array();
        for (std::size_t index = 0; index < count; ++index)
            listed.push_back(PlanRowJson(rows[index]));
        json result = {{"rows", std::move(listed)},
                       {"total", rows.size()},
                       {"truncated", rows.size() > count},
                       {"stationed", view.snapshot->stationed},
                       {"limit", view.snapshot->limit}};
        return ToolResult(Dump(result), false);
    }
    if (name == "home_pets") {
        const auto view = control.Read();
        if (!view.snapshot || !view.snapshot->ok)
            return ToolResult("no scan yet; call home_scan and wait for phase=ready", true);
        long long status_filter = -1;
        if (arguments.is_object() && arguments.contains("status") &&
            arguments["status"].is_number_integer())
            status_filter = arguments["status"].get<long long>();
        const auto limit = LimitFrom(arguments, kDefaultRowLimit);
        json listed = json::array();
        std::size_t total{};
        for (const auto& pet : view.snapshot->pets) {
            if (status_filter >= 0 && pet.status != status_filter) continue;
            ++total;
            if (listed.size() < limit) listed.push_back(PetJson(pet));
        }
        const bool truncated = total > listed.size();
        json result = {{"pets", std::move(listed)},
                       {"total", total},
                       {"truncated", truncated}};
        return ToolResult(Dump(result), false);
    }
    if (name == "home_schedule") {
        for (const auto* key : {"lean", "mill", "hatch"}) {
            if (!arguments.contains(key) || !arguments[key].is_boolean())
                return ToolResult("home_schedule requires boolean lean, mill, and hatch", true);
        }
        if (arguments.contains("preferRefund") && !arguments["preferRefund"].is_boolean())
            return ToolResult("preferRefund must be a boolean", true);
        if (arguments.contains("preserveRanch") && !arguments["preserveRanch"].is_boolean())
            return ToolResult("preserveRanch must be a boolean", true);
        const auto current = control.Read().options;
        const PlanOptions options{arguments["lean"].get<bool>(), arguments["mill"].get<bool>(),
                                  arguments["hatch"].get<bool>(),
                                  arguments.value("preferRefund", current.preferRefund != 0),
                                  arguments.value("preserveRanch", current.preserveRanch != 0)};
        return control.Configure(options)
            ? ToolResult("accepted; poll home_status for the refreshed schedule", false)
            : ToolResult("schedule change rejected", true);
    }
    if (name == "home_scan") {
        if (!control.RequestScan()) {
            const auto view = control.Read();
            const auto reason = view.dispatch_state == 1
                ? std::string("a placement run is in progress")
                : std::string("a scan is already running");
            return ToolResult("scan rejected: " + reason, true);
        }
        return ToolResult("accepted; poll home_status until phase is ready or failed", false);
    }
    if (name == "home_apply" || name == "home_clear") {
        const bool confirmed = arguments.is_object() && arguments.contains("confirm") &&
            arguments["confirm"].is_boolean() && arguments["confirm"].get<bool>();
        if (!confirmed) return ToolResult(std::string(name) + " requires confirm=true", true);
        if (name == "home_clear") {
            if (!control.RequestClear())
                return ToolResult("clear rejected: wait for a ready scan and any pending work to finish", true);
            return ToolResult("accepted; poll home_status until dispatch.state is done or failed", false);
        }
        if (!control.RequestApply()) {
            const auto view = control.Read();
            std::string reason;
            if (view.dispatch_state == 1) reason = "a placement run is already in progress";
            else if (view.phase != 3) reason = "scan first and wait for phase=ready";
            else reason = "there is nothing to apply";
            return ToolResult("apply rejected: " + reason, true);
        }
        return ToolResult(
            "accepted; poll home_status until dispatch.state is done, failed, unchanged, or manual",
            false);
    }
    return ToolResult("unknown tool: " + std::string(name), true);
}

bool KnownTool(std::string_view name) {
    return name == "home_status" || name == "home_plan" || name == "home_pets" ||
        name == "home_scan" || name == "home_apply" || name == "home_clear" ||
        name == "home_schedule";
}

}  // namespace

std::string HandleRequest(std::string_view body, PlannerControl& control) {
    json request = json::parse(body.begin(), body.end(), nullptr, false);
    if (request.is_discarded())
        return Dump(Failure(json(nullptr), -32700, "invalid JSON"));
    if (!request.is_object())
        return Dump(Failure(json(nullptr), -32600, "invalid request"));

    const bool has_id = request.contains("id");
    const json id = has_id ? request["id"] : json(nullptr);
    if (!request.contains("jsonrpc") || request["jsonrpc"] != "2.0" ||
        (has_id && !id.is_string() && !id.is_number_integer()) ||
        !request.contains("method") || !request["method"].is_string())
        return Dump(Failure(json(nullptr), -32600, "invalid request"));
    if (request.contains("params") && !request["params"].is_object())
        return has_id ? Dump(Failure(id, -32602, "params must be an object")) : std::string{};
    const std::string method = request["method"].get<std::string>();
    // Notifications (initialized, cancelled) have no response in JSON-RPC.
    if (!has_id) return {};

    if (method == "initialize") {
        const json params = request.value("params", json::object());
        std::string version = params.is_object() && params.contains("protocolVersion") &&
                params["protocolVersion"].is_string()
            ? params["protocolVersion"].get<std::string>()
            : std::string{};
        if (version != "2024-11-05" && version != "2025-03-26" && version != "2025-06-18")
            version = kProtocolVersion;
        return Dump(Envelope(id,
            {{"protocolVersion", version},
             {"capabilities", {{"tools", {{"listChanged", false}}}}},
             {"serverInfo", {{"name", "cabbird.home-kibo-planner"}, {"version", "1.1.1"}}},
             {"instructions",
              "Call home_status first. home_scan, home_apply and home_clear only queue work; the "
              "game applies it on its own tick, so poll home_status afterwards."}}));
    }
    if (method == "ping") return Dump(Envelope(id, json::object()));
    if (method == "tools/list") return Dump(Envelope(id, {{"tools", ToolList()}}));
    if (method == "tools/call") {
        const json params = request.value("params", json::object());
        if (!params.is_object() || !params.contains("name") || !params["name"].is_string())
            return Dump(Failure(id, -32602, "tools/call requires a tool name"));
        const std::string name = params["name"].get<std::string>();
        if (!KnownTool(name)) return Dump(Failure(id, -32602, "unknown tool: " + name));
        const json arguments = params.value("arguments", json::object());
        if (!arguments.is_object())
            return Dump(Failure(id, -32602, "arguments must be an object"));
        if (arguments.contains("limit") &&
            (!arguments["limit"].is_number_integer() || arguments["limit"] < 1 ||
             arguments["limit"] > kMaximumRowLimit))
            return Dump(Failure(id, -32602, "limit must be between 1 and 200"));
        if (arguments.contains("status") &&
            (!arguments["status"].is_number_integer() || arguments["status"] < 0 ||
             arguments["status"] > 32))
            return Dump(Failure(id, -32602, "status must be between 0 and 32"));
        return Dump(Envelope(id, CallTool(name, arguments, control)));
    }
    return Dump(Failure(id, -32601, "method not found"));
}

}  // namespace home_kibo
