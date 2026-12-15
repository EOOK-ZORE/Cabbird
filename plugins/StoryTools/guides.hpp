#pragma once
#include "game_values.hpp"
#include "cabbird/sdk/cpp.hpp"
#include <set>

namespace story_extension::guides {
using Object = game::Object;
namespace n = game::n;

// The asynchronous destination contains only BCL objects, so a late reply
// after cancellation never calls unloaded plugin code.
struct BoolInbox {
    CabbirdIl2CppGCHandleV1 queue{}, callback{};
    void Create(n::Runtime& r) {
        n::Require(!queue && !callback, "A guide reply is already pending");
        auto* storage = r.NewGeneric("System.Collections.Concurrent.ConcurrentQueue`1, mscorlib", {"System.Boolean"});
        auto* cls = r.Api().v1.il2cpp_object_get_class(storage);
        r.Method(cls, "Enqueue", "System.Void", {"System.Boolean"});
        auto* action = r.GenericType("System.Action`1", {"System.Boolean"});
        auto* target = r.Invoke(r.Method("System.Delegate", "CreateDelegate", "System.Delegate", {"System.Type", "System.Object", "System.String"}, true),
            nullptr, {action, storage, r.String("Enqueue")});
        n::Require(target && r.TypeName(target) == "System.Action<System.Boolean>", "Guide callback delegate type mismatch");
        auto q = r.Api().v1.il2cpp_gchandle_new(storage, false); n::Require(q != nullptr, "Guide reply storage could not be retained");
        auto cb = r.Api().v1.il2cpp_gchandle_new(target, false);
        if (!cb) { r.Api().v1.il2cpp_gchandle_free(q); throw std::runtime_error("Guide reply delegate could not be retained"); }
        queue = q; callback = cb;
    }
    Object* Callback(n::Runtime& r) { n::Require(callback != nullptr, "Guide callback is unavailable"); return r.Api().v1.il2cpp_gchandle_get_target(callback); }
    std::optional<bool> Poll(n::Runtime& r) {
        if (!queue) return {};
        auto* object = r.Api().v1.il2cpp_gchandle_get_target(queue); bool value{};
        n::Require(object != nullptr, "Guide reply storage was released");
        const auto* pop = r.Method(r.Api().v1.il2cpp_object_get_class(object), "TryDequeue", "System.Boolean", {"System.Boolean&"});
        if (r.Value<bool>(r.Invoke(pop, object, {&value}))) return value;
        return {};
    }
    void Reset(n::Runtime& r) noexcept { if (queue) r.Api().v1.il2cpp_gchandle_free(std::exchange(queue, nullptr)); if (callback) r.Api().v1.il2cpp_gchandle_free(std::exchange(callback, nullptr)); }
};

class Controls final {
public:
    enum TutorialState { None, Closing, Closed };
    bool Pending() const noexcept { return manager_ != nullptr; }
    TutorialState Tutorial(game::Values& v) {
        auto* ui = v.NeedGlobal("L_UI"); Object* page{};
        for (auto name : {"pageGuideInfoWindow", "pageGuideBossInfo"})
            if (v.Bool(v.Call(ui, "checkPageOpen", {v.r.String(name)}))) { page = v.Call(ui, "getPage", {v.r.String(name)}); if (page) break; }
        if (!page) { const bool previous = tutorial_ != nullptr; Replace(v.r, tutorial_, nullptr); Replace(v.r, finish_, nullptr); attempts_ = 0; return previous ? Closed : None; }
        auto* callback = v.Get(page, "finishCallback");
        const bool same = v.Same(Get(v.r, tutorial_), page) && v.Same(Get(v.r, finish_), callback);
        if (!same) { Replace(v.r, tutorial_, page); Replace(v.r, finish_, callback); attempts_ = 0; }
        if (v.Bool(v.Get(page, "guideClosing"))) return Closing;
        auto* methods = v.Get(page, "methods");
        if (!v.Has(methods, "onClick_closeBtn", 1)) return None;
        const bool gated = v.Has(page, "requestGuideClose");
        if ((!gated && same && attempts_) || (gated && attempts_ >= 180)) return Closing;
        ++attempts_; v.Function(methods, "onClick_closeBtn", {page}); return Closing;
    }
    bool Start(game::Values& v, std::uint64_t now) {
        StopGuide(v.r);
        auto* manager = v.NeedGlobal("L_GuideManager"); auto* trees = v.Call(manager, "getGuideBevData"); std::set<int> ids;
        for (auto* value : v.Sequence(v.Call(manager, "getRunningGuideIds"))) { const int id = v.Int(value); if (id > 0 && v.Index(trees, v.Box(id))) ids.insert(id); }
        if (ids.empty()) { CloseSkip(v, manager, 0); return false; }
        Replace(v.r, manager_, manager);
        try { for (int id : ids) { if (tokens_.size() == 64) break; auto* tree = v.Index(trees, v.Box(id)); auto root = v.r.Api().v1.il2cpp_gchandle_new(tree, false); n::Require(root != nullptr, "Guide identity could not be retained"); try { tokens_.push_back({id, root}); } catch (...) { v.r.Api().v1.il2cpp_gchandle_free(root); throw; } } }
        catch (...) { StopGuide(v.r); throw; }
        step_ = now;
        try { return Poll(v, now); }
        catch (...) { StopGuide(v.r); throw; }
    }
    bool Poll(game::Values& v, std::uint64_t now) {
        if (!manager_) return false;
        auto* manager = v.NeedGlobal("L_GuideManager");
        if (!v.Same(Get(v.r, manager_), manager)) { StopGuide(v.r); return false; }
        while (index_ < tokens_.size()) {
            const auto& token = tokens_[index_]; auto* trees = v.Call(manager, "getGuideBevData");
            const bool same = v.Same(v.Index(trees, v.Box(token.id)), Get(v.r, token.tree));
            if (!same) { Next(v.r, now); continue; }
            if (!requested_) {
                auto* store = v.NeedGlobal("L_GuideStore"); auto* config = v.Call(v.NeedGlobal("L_GameTpl"), "getGuideGroupTpl");
                auto* row = v.Call(config, "getTplById", {v.Box(token.id)});
                accepted_ = (v.Has(manager, "isOnDebugMode") && v.Bool(v.Call(manager, "isOnDebugMode"))) ||
                    (row && v.Has(config, "getIsRepeat", 1) && v.Bool(v.Call(config, "getIsRepeat", {row}))) ||
                    v.Bool(v.Call(store, "isGuideComplete", {v.Box(token.id), v.Box(true)}));
                requested_ = true; step_ = now;
                if (!accepted_) { reply_.Create(v.r); v.Call(store, "req_updateGuideData", {v.Box(token.id), v.Box(0), reply_.Callback(v.r)}); }
            }
            if (!accepted_) {
                const auto reply = reply_.Poll(v.r);
                if (reply) { n::Require(*reply, "Server refused the guide skip"); accepted_ = true; }
                else { n::Require(now - step_ < 8000, "Guide confirmation timed out"); return true; }
            }
            if (!ended_ || now - step_ >= 1000) {
                v.Call(manager, "clearAllControl"); v.Call(manager, "forceEndGuide", {v.Box(token.id)}); CloseSkip(v, manager, token.id);
                if (ended_) { Next(v.r, now); continue; } ended_ = true; step_ = now;
            }
            return true;
        }
        StopGuide(v.r); return false;
    }
    void Dismiss(game::Values& v, std::uint64_t now) {
        auto* ui = v.NeedGlobal("L_UI");
        for (auto name : {"pageGuideInfoWindow", "pageGuideBossInfo"}) if (v.Bool(v.Call(ui, "checkPageOpen", {v.r.String(name)}))) {
            auto* page = v.Call(ui, "getPage", {v.r.String(name)}); auto* methods = v.Get(page, "methods");
            if (v.Has(methods, "onClick_closeBtn", 1)) v.Function(methods, "onClick_closeBtn", {page});
            if (v.Bool(v.Call(ui, "checkPageOpen", {v.r.String(name)}))) v.Call(ui, "close", {v.r.String(name)});
        }
        Start(v, now); // Save guide completion before releasing its controls.
    }
    void StopGuide(n::Runtime& r) noexcept {
        reply_.Reset(r); for (auto& token : tokens_) if (token.tree) r.Api().v1.il2cpp_gchandle_free(token.tree);
        tokens_.clear(); index_ = 0; requested_ = accepted_ = ended_ = false; ReplaceNoThrow(r, manager_);
    }
    void Stop(n::Runtime& r) noexcept { StopGuide(r); ReplaceNoThrow(r, tutorial_); ReplaceNoThrow(r, finish_); attempts_ = 0; }
    bool Release(const CabbirdIl2CppServiceV2* service) noexcept {
        try {
            std::array<CabbirdIl2CppGCHandleV1, 69> handles{}; std::size_t size{};
            for (auto handle : {manager_, tutorial_, finish_, reply_.queue, reply_.callback}) if (handle) handles[size++] = handle;
            for (const auto& token : tokens_) if (token.tree) handles[size++] = token.tree;
            if (size && (!service || !service->release_handles || !cabbird::sdk::Succeeded(service->release_handles(service->user, handles.data(), size)))) return false;
            manager_ = tutorial_ = finish_ = reply_.queue = reply_.callback = nullptr; tokens_.clear(); index_ = 0; return true;
        } catch (...) { return false; }
    }
private:
    struct Token { int id{}; CabbirdIl2CppGCHandleV1 tree{}; };
    CabbirdIl2CppGCHandleV1 manager_{}, tutorial_{}, finish_{};
    BoolInbox reply_; std::vector<Token> tokens_; std::size_t index_{}; int attempts_{};
    bool requested_{}, accepted_{}, ended_{}; std::uint64_t step_{};
    static Object* Get(n::Runtime& r, CabbirdIl2CppGCHandleV1 h) { return h ? r.Api().v1.il2cpp_gchandle_get_target(h) : nullptr; }
    static void Replace(n::Runtime& r, CabbirdIl2CppGCHandleV1& h, Object* value) {
        const auto next = value ? r.Api().v1.il2cpp_gchandle_new(value, false) : nullptr; n::Require(!value || next, "Guide object could not be retained");
        if (h) r.Api().v1.il2cpp_gchandle_free(h); h = next;
    }
    static void ReplaceNoThrow(n::Runtime& r, CabbirdIl2CppGCHandleV1& h) noexcept { if (h) r.Api().v1.il2cpp_gchandle_free(std::exchange(h, nullptr)); }
    void Next(n::Runtime& r, std::uint64_t now) { reply_.Reset(r); ++index_; requested_ = accepted_ = ended_ = false; step_ = now; }
    void CloseSkip(game::Values& v, Object* manager, int token) {
        auto* ui = v.NeedGlobal("L_UI");
        if (!v.Bool(v.Call(ui, "checkPageOpen", {v.r.String("pageGuideSkip")})) || v.Bool(v.Call(manager, "isGuideOnRunning"))) return;
        auto* page = v.Call(ui, "getPage", {v.r.String("pageGuideSkip")}); auto* id = v.Get(page, "guideId");
        if (id && token && v.Int(id) != token) return;
        if (auto* bind = v.Get(page, "bind")) v.Set(bind, "maskActive", v.Box(false));
        v.Call(ui, "close", {v.r.String("pageGuideSkip")});
    }
};
} // namespace story_extension::guides
