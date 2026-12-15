#pragma once
#include "world_runtime.hpp"

namespace cabbird::plugins::world {
struct FunctionSlot {
    Handle table{}, original_raw{}, original{}, replacement{};
    std::string key;
    bool written{};
    void Install(Runtime& r, xlua::Values& v, Object* owner, std::string_view name, Object* value) {
        Require(!table, "Fishing callback is already owned");
        auto* raw = RawGet(v, owner, name);
        auto* resolved = raw ? raw : v.Get(owner, name);
        Require(v.IsFunction(resolved), "Fishing state handler is unavailable");
        key = name;
        Retain(r, table, owner); Retain(r, original_raw, raw);
        Retain(r, original, resolved); Retain(r, replacement, value);
        written = true;
        RawSet(v, owner, key, value);
    }
    void Restore(Runtime& r, xlua::Values& v) {
        if (written) {
            auto* owner = Target(r, table);
            Require(owner != nullptr, "Owned fishing class is unavailable");
            if (Same(r, RawGet(v, owner, key), Target(r, replacement)))
                RawSet(v, owner, key, Target(r, original_raw));
            written = false;
        }
        Retain(r, table); Retain(r, original_raw); Retain(r, original); Retain(r, replacement);
        key.clear();
    }
};

struct Fishing {
    FunctionSlot wait, loop;
    Inbox wait_events, loop_events, reply;
    Handle page{}, point{};
    Clock::time_point cast_at{};
    bool wanted{}, pending_cast{}, awaiting_reply{};
    std::uint32_t caught{};
    std::string note;

    Object* FindClass(xlua::Values& v) {
        auto* result = v.GetGlobal("C_PageFishing");
        if (!v.IsTable(result))
            result = First(v.Call(v.GetGlobal("require"), {v.String("ui.pages.fishing.pageFishing")}));
        Require(v.IsTable(result), "Fishing page class is unavailable");
        auto* actual = RawGet(v, result, "class");
        return v.IsTable(actual) ? actual : result;
    }
    Object* CurrentPage(Runtime& r) {
        auto* name = r.String("pageFishing");
        if (!r.Value<bool>(r.Invoke(r.Method(UiManager, "IsPageOpeningOrOpened", "System.Boolean", {"System.String"}, true), nullptr, {name})))
            return nullptr;
        auto* current = r.Invoke(r.Method(UiManager, "GetPage", "Azur.Gameplay.UI.Page", {"System.String"}, true), nullptr, {name});
        if (!current || !r.Is(current, r.Class("Azur.Gameplay.UI.LuaPage"))) return nullptr;
        return r.Ref(current, "scriptObject", "XLua.LuaTable");
    }
    void ClearCast(Runtime& r) {
        pending_cast = awaiting_reply = false;
        Retain(r, page); Retain(r, point); reply.Reset(r);
    }
    void Stop(Runtime& r, xlua::Values& v) {
        wanted = false;
        std::exception_ptr failure;
        const auto attempt = [&](auto&& work) {
            try { work(); } catch (...) { if (!failure) failure = std::current_exception(); }
        };
        Object* current{};
        if (wait_events.queue || loop_events.queue) attempt([&] { current = CurrentPage(r); });
        // A handler queued immediately before disabling still owes the game's
        // original state-entry work; otherwise manual fishing could be stranded.
        attempt([&] {
            for (auto* event = wait_events.Pop(r); event; event = wait_events.Pop(r))
                attempt([&] { if (Same(r, event, current) && wait.original) v.Call(Target(r, wait.original), {event}); });
        });
        attempt([&] {
            for (auto* event = loop_events.Pop(r); event; event = loop_events.Pop(r))
                attempt([&] { if (Same(r, event, current) && loop.original) v.Call(Target(r, loop.original), {event}); });
        });
        // Restore both independent slots even if one of them fails.
        attempt([&] { wait.Restore(r, v); });
        attempt([&] { loop.Restore(r, v); });
        if (!wait.table) wait_events.Reset(r);
        if (!loop.table) loop_events.Reset(r);
        ClearCast(r);
        note.clear();
        if (failure) std::rethrow_exception(failure);
    }
    void Switch(xlua::Values& v, Object* current, std::string_view state) {
        auto* constants = v.Path(v.GetGlobal("L_FishingConst"), {"State", state});
        Require(constants != nullptr, "Fishing state constants are unavailable");
        v.CallMethod(current, "switchFishingState", {constants});
    }
    void CompleteLoops(Runtime& r, xlua::Values& v, Object* current) {
        for (auto* event = loop_events.Pop(r); event; event = loop_events.Pop(r)) {
            if (!Same(r, event, current)) continue;
            ClearCast(r);
            ++caught;
            note.clear();
            Switch(v, event, "Success");
        }
    }
    void Bind(Runtime& r, xlua::Values& v) {
        auto* target = FindClass(v);
        if (wait.table && Same(r, Target(r, wait.table), target) && wait.written && loop.written) {
            // Another owner replacing a handler is not silently overwritten.
            Require(Same(r, RawGet(v, target, wait.key), Target(r, wait.replacement)) &&
                Same(r, RawGet(v, target, loop.key), Target(r, loop.replacement)),
                "Fishing state handlers were replaced by another owner");
            return;
        }
        if (wait.table || loop.table) Stop(r, v);
        wait_events.Create(r); loop_events.Create(r);
        wait.Install(r, v, target, "handleWaitState", Target(r, wait_events.callback));
        loop.Install(r, v, target, "handleLoopState", Target(r, loop_events.callback));
        wanted = true;
    }
    void Tick(Runtime& r, xlua::Values& v, bool enabled, Clock::time_point now) {
        if (!enabled) { if (wanted || wait.table || loop.table || wait_events.queue || loop_events.queue) Stop(r, v); return; }
        if (!wanted) { caught = 0; note.clear(); }
        Bind(r, v);
        wanted = true;
        auto* current = CurrentPage(r);
        // Both the event and the current managed page must name the same Lua
        // object. Closing/reopening a page invalidates old waits and responses.
        if (page && (!Same(r, current, Target(r, page)) ||
            v.Integer(v.Get(current, "_pointId")) != v.Integer(Target(r, point)))) ClearCast(r);
        for (auto* event = wait_events.Pop(r); event; event = wait_events.Pop(r)) {
            if (!Same(r, event, current)) continue;
            v.Call(Target(r, wait.original), {event});
            ClearCast(r);
            auto* id = v.Get(event, "_pointId");
            Require(id != nullptr, "Fishing point is unavailable");
            Retain(r, page, event); Retain(r, point, id);
            cast_at = now + std::chrono::milliseconds(150);
            pending_cast = true;
        }
        CompleteLoops(r, v, current);
        if (pending_cast && now >= cast_at) {
            auto* active = Target(r, page);
            auto* store = v.GetGlobal("L_FishingStore");
            auto* bait_value = First(v.CallMethod(store, "getCurBaitId"));
            const auto bait = v.Integer(bait_value);
            bool has_bait = bait != 0 && bait <= INT32_MAX;
            if (has_bait) {
                auto* bag = r.Invoke(r.Method(AzurWorld, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager", {}, true));
                Require(bag != nullptr, "Fishing inventory is unavailable");
                auto item_id = static_cast<std::int32_t>(bait);
                has_bait = r.Value<std::int32_t>(r.Invoke(r.Method("Azur.Gameplay.PlayerModule.BagManager", "getItemNumByItemId",
                    "System.Int32", {"System.Int32"}), bag, {&item_id})) > 0;
            }
            if (!has_bait) {
                note = "no_bait"; Switch(v, active, "Cancel"); ClearCast(r); return;
            }
            auto* valid = First(v.CallMethod(v.GetGlobal("L_FishingManager"), "checkBait", {Target(r, point)}));
            if (!v.Boolean(valid)) {
                note = "bait_mismatch"; Switch(v, active, "Cancel"); ClearCast(r); return;
            }
            reply.Create(r);
            pending_cast = false;
            awaiting_reply = true;
            note.clear();
            // The stock request owns protocol encoding and stock response
            // handling. Our callback only queues the resulting fish identity.
            v.CallMethod(store, "req_CSProtoFishStart", {Target(r, point), Target(r, reply.callback)});
        }
        if (awaiting_reply) {
            if (auto* fish = reply.Pop(r)) {
                auto* active = Target(r, page);
                Require(v.Integer(fish) != 0, "Fishing response has no fish identity");
                if (Same(r, active, current) && v.Integer(v.Get(active, "_pointId")) == v.Integer(Target(r, point))) {
                    v.Set(active, "_getFishId", fish);
                    Switch(v, active, "Loop");
                    // The stock state entry calls our managed loop delegate
                    // synchronously. Consume it in the same Game callback so a
                    // later point change cannot complete this old response.
                    CompleteLoops(r, v, current);
                }
                ClearCast(r);
            }
        }
    }
};
} // namespace cabbird::plugins::world
