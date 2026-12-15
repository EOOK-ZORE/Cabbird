// MCP (JSON-RPC 2.0) surface for the planner.
//
// The host runtime owns the loopback HTTP listener; this file only turns one
// authenticated POST body into one JSON-RPC response. Tools that change the game
// are requests, not commands: the Game domain still decides when to act, which is
// why action requests share the window buttons' queue.
#pragma once

#include "home_data.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace home_kibo {

// A copied view of the planner state. Reading it never touches the Game domain.
struct PlannerView {
    int phase{};              // 0 idle, 1 scanning, 2 parsing, 3 ready, 4 failed
    std::string failure;      // empty unless the last scan failed
    int dispatch_state{};     // 0 idle, 1 running, 2 done, 3 failed, 4 unchanged, 5 manual, 6 queued
    std::size_t dispatch_index{};
    std::size_t dispatch_total{};
    int dispatch_ok{};
    int dispatch_skipped{};
    bool reconcile_pending{};
    bool clearing{};
    int clear_remaining{-1};
    std::string dispatch_error;
    PlanOptions options;
    std::shared_ptr<const Snapshot> snapshot;
};

// Operations the MCP surface may request. Return true when the request was
// accepted; the Game domain consumes the flag on its next tick.
class PlannerControl {
public:
    virtual ~PlannerControl() = default;
    virtual PlannerView Read() = 0;
    virtual bool RequestScan() = 0;
    virtual bool RequestApply() = 0;
    virtual bool RequestClear() = 0;
    virtual bool Configure(PlanOptions options) = 0;
};

// Handles one JSON-RPC request body. Returns the response body, or an empty string
// for a notification; the HTTP layer answers 202 without a body for those.
std::string HandleRequest(std::string_view body, PlannerControl& control);

}  // namespace home_kibo
