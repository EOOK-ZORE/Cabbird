#pragma once

namespace native_trial {
struct GuardSlot {
    std::string key;
    CabbirdIl2CppGCHandleV1 table{},original{},proxy{};
};
struct GuardState {
    const CabbirdUnityMethodHookServiceV1* hooks{};
    CabbirdUnityMethodHookInfoV1 hook{sizeof(hook)};
    const CabbirdMethodInfoV1* method{};
    std::uintptr_t passthrough{};
    bool admitted{};
    bool coverage_reported{};
    std::uint64_t observed{};
    std::vector<GuardSlot> slots;
};
inline GuardState guard;
inline bool HasGuard(){return guard.hook.handle.id!=0||!guard.slots.empty();}
inline Object* RequestDelegate(Access& access) {
    auto& r=access.runtime;
    // A unique target keeps XLua's delegate identities separate. Equals is
    // present in shipped metadata and has no mutable sink if a call falls
    // through outside the Game lease; Queue.Synchronized is stripped.
    auto* target=r.New("System.Object");
    r.Method("System.Object","Equals","System.Boolean",{"System.Object"});
    auto* type=r.Invoke(r.Method("System.Type","GetType","System.Type",{"System.String"},true),nullptr,{r.String("System.Func`2[System.Object,System.Boolean]")});
    managed::Require(type!=nullptr,"The managed request sink delegate type is unavailable");
    auto* result=r.Invoke(r.Method("System.Delegate","CreateDelegate","System.Delegate",{"System.Type","System.Object","System.String"},true),
        nullptr,{type,target,r.String("Equals")});
    managed::Require(result!=nullptr,"The managed request sink delegate is unavailable");
    r.Method(r.Api().v1.il2cpp_object_get_class(result),"Invoke","System.Boolean",{"System.Object"});
    return result;
}
inline Object* Translator(Access& access,std::uintptr_t state) {
    auto& r=access.runtime;
    auto* pool=r.Invoke(r.Method("XLua.ObjectTranslatorPool","get_Instance","XLua.ObjectTranslatorPool",{},true));
    return r.Invoke(r.Method("XLua.ObjectTranslatorPool","Find","XLua.ObjectTranslator",{"System.IntPtr"}),pool,{&state});
}
inline Object* StackObject(Access& access,Object* translator,std::uintptr_t state,std::int32_t index,bool managed_only=false) {
    return Call(access,translator,managed_only?"FastGetCSObj":"GetObject","System.Object",{"System.IntPtr","System.Int32"},{&state,&index});
}
inline std::int32_t StackTop(Access& access,std::uintptr_t state) {
    auto& r=access.runtime;return r.Value<std::int32_t>(r.Invoke(r.Method("XLua.LuaDLL.LuaRef","lua_gettop","System.Int32",{"System.IntPtr"},true),nullptr,{&state}));
}
inline bool LocalValue(Access& access,Object* value) {
    if(!value)return false;auto& v=access.values;const auto type=v.Type(value);
    if(type=="System.UInt64"||type=="System.UInt32")return Local(v.Integer(value));
    if(type=="System.Int64") {const auto id=access.runtime.Value<std::int64_t>(value);return id>0&&Local(static_cast<std::uint64_t>(id));}
    if(type=="System.Int32") {const auto id=access.runtime.Value<std::int32_t>(value);return id>0&&Local(static_cast<std::uint64_t>(id));}
    if(type=="System.Double"||type=="System.Single") {
        const auto id=v.Number(value);return std::isfinite(id)&&id>0&&id<=9007199254740991.0&&std::floor(id)==id&&Local(static_cast<std::uint64_t>(id));
    }
    return false;
}
inline bool ContainsGuid(Access& access,Object* value,unsigned depth=0) {
    if(!value||depth>3)return false;if(LocalValue(access,value))return true;auto& v=access.values;
    // The original request contract checks every table's numeric keys directly;
    // only values consume a recursion level, including at the deepest table.
    if(v.IsTable(value))for(auto* key:v.Keys(value))if(LocalValue(access,key)||ContainsGuid(access,v.Get(value,key),depth+1))return true;
    return false;
}
inline std::int32_t ForwardRequest(Access& access,const GuardSlot& slot,Object* translator,std::uintptr_t state) {
    auto& r=access.runtime;const auto count=StackTop(access,state);
    managed::Require(count>=1,"The request delegate stack is empty");
    // Keep the VM's argument count and raw values. In particular nil arguments,
    // UInt64 userdata, self, and every return value retain their original shape.
    Call(access,translator,"PushAny","System.Void",{"System.IntPtr","System.Object"},{&state,Target(access,slot.original)});
    std::int32_t first=1,delegate_index=2;
    r.Invoke(r.Method("XLua.LuaDLL.LuaRef","lua_insert","System.Void",{"System.IntPtr","System.Int32"},true),nullptr,{&state,&first});
    r.Invoke(r.Method("XLua.LuaDLL.LuaRef","lua_remove","System.Void",{"System.IntPtr","System.Int32"},true),nullptr,{&state,&delegate_index});
    auto arguments=count-1;std::int32_t multiple=-1,error_handler=0; // LUA_MULTRET is a stable Lua C API constant.
    const auto status=r.Value<std::int32_t>(r.Invoke(r.Method("XLua.LuaDLL.LuaRef","lua_pcall","System.Int32",
        {"System.IntPtr","System.Int32","System.Int32","System.Int32"},true),nullptr,{&state,&arguments,&multiple,&error_handler}));
    if(status) {
        // XLua records an error flag, then raises from its own C wrapper AFTER
        // this callback returns. No longjmp crosses a plugin GC/Scope lease.
        r.Invoke(r.Method("XLua.LuaDLL.LuaRef","xlua_csharp_error","System.Int32",{"System.IntPtr"},true),nullptr,{&state});
        return 0;
    }
    return StackTop(access,state);
}
struct GuardInvocation {
    std::uintptr_t state{};const CabbirdMethodInfoV1* method{};
    bool owned{};std::int32_t result{};
};
inline void GuardError(Access& access,std::uintptr_t state) noexcept {
    try {
        auto& r=access.runtime;std::int32_t empty=0;
        r.Invoke(r.Method("XLua.LuaDLL.LuaRef","lua_settop","System.Void",{"System.IntPtr","System.Int32"},true),nullptr,{&state,&empty});
        auto* translator=Translator(access,state);
        Call(access,translator,"PushAny","System.Void",{"System.IntPtr","System.Object"},
            {&state,r.String(g_text.Text("status.guard-failed", "The local trial request guard failed"))});
        r.Invoke(r.Method("XLua.LuaDLL.LuaRef","xlua_csharp_error","System.Int32",{"System.IntPtr"},true),nullptr,{&state});
    } catch(...) {}
}
inline CabbirdStatusV1 CABBIRD_CALL GuardRuntime(void* raw,const CabbirdIl2CppApiV2* api) noexcept {
    auto& call=*static_cast<GuardInvocation*>(raw);
    try {
        if(!RuntimeAvailable(api))return Fail(CABBIRD_STATUS_V1_UNAVAILABLE);
        if((guard.hook.flags&CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED)&&call.method!=guard.method)return Ok();
        Context borrowed(*api,g_layout);Access access(borrowed);auto* translator=Translator(access,call.state);
        if(!translator)return Ok();
        auto* object=StackObject(access,translator,call.state,1,true);
        const GuardSlot* slot{};
        for(const auto& row:guard.slots)if(object&&object==Target(access,row.proxy)){slot=&row;break;}
        // Foreign calls have not had their arguments read or their VM changed.
        if(!slot)return Ok();call.owned=true;++guard.observed;
        try {
            const auto top=StackTop(access,call.state);
            for(std::int32_t index=3;index<=top;++index)if(ContainsGuid(access,StackObject(access,translator,call.state,index))) {
                auto* messages=access.values.GetGlobal("L_FlyMsgManager");
                if(messages&&access.values.Get(messages,"showNormalMsg"))access.values.CallMethod(messages,"showNormalMsg",
                    {access.values.String(g_text.Text("status.trial-controls", "Use the plugin buttons for local trial kibo"))});
                call.result=0;return Ok();
            }
            call.result=ForwardRequest(access,*slot,translator,call.state);return Ok();
        } catch(...) {GuardError(access,call.state);return Fail(CABBIRD_STATUS_V1_FAILED);}
    } catch(...) {return Fail(CABBIRD_STATUS_V1_FAILED);}
}
using DelegateCallFn=std::int32_t(CABBIRD_CALL*)(std::uintptr_t,const CabbirdMethodInfoV1*);
inline std::int32_t CABBIRD_CALL GuardDetour(std::uintptr_t state,const CabbirdMethodInfoV1* method) noexcept {
    const auto original=reinterpret_cast<DelegateCallFn>(guard.passthrough);
    CabbirdGenerationHandleV1 lease{};
    if(!guard.hooks||!Succeeded(guard.hooks->begin_callback(guard.hooks->user,guard.hook.handle,&lease)))return original?original(state,method):0;
    struct End {const CabbirdUnityMethodHookServiceV1* service;CabbirdGenerationHandleV1 lease;~End(){service->end_callback(service->user,lease);}}end{guard.hooks,lease};
    GuardInvocation call{state,method};
    guard.hooks->with_runtime(guard.hooks->user,lease,GuardRuntime,&call);
    if(call.owned)return call.result;
    return original?original(state,method):0;
}
inline void FreeSlot(Access& access,GuardSlot& slot) {
    Release(access,slot.table);Release(access,slot.original);Release(access,slot.proxy);
}
inline void RestoreGuard(Access& access) {
    while(!guard.slots.empty()) {
        auto& row=guard.slots.back();
        if(auto* table=Target(access,row.table))if(Same(access,access.values.Get(table,row.key),Target(access,row.proxy)))
            access.values.Set(table,row.key,Target(access,row.original));
        FreeSlot(access,row);guard.slots.pop_back();
    }
    guard.admitted=false;
    if(guard.hook.handle.id) {
        const auto status=guard.hooks->release(guard.hooks->user,guard.hook.handle);
        managed::Require(Succeeded(status)||status.code==CABBIRD_STATUS_V1_NOT_FOUND,"The native request guard did not drain");
        guard.hook={sizeof(guard.hook)};guard.method=nullptr;guard.passthrough=0;guard.coverage_reported=false;
    }
}
inline void VerifyGuard(Access& access) {
    auto& v=access.values;auto* proxy=RequestDelegate(access);GuardSlot probe;
    try{probe.proxy=Retain(access,proxy);probe.original=Retain(access,v.GetGlobal("tostring"));guard.slots.push_back(probe);}
    catch(...){FreeSlot(access,probe);throw;}
    const char* operation="forward a request";
    try {
        auto* protected_call=v.GetGlobal("pcall");auto* token=v.String("cabbird-native-request-admission");
        auto first=v.Call(protected_call,{proxy,token});
        managed::Require(first.size()==2&&v.Boolean(first[0])&&v.Text(first[1])==v.Text(token),"The actual XLua delegate bridge is unavailable");
        operation="preserve arguments and results";
        auto& row=guard.slots.back();Release(access,row.original);row.original=Retain(access,v.GetGlobal("select"));
        auto* self=v.NewTable();auto* integer=v.Box<std::uint64_t>(9007199254740993ULL);
        auto multiple=v.Call(protected_call,{proxy,v.Box<std::int32_t>(1),self,nullptr,integer});
        managed::Require(multiple.size()==4&&v.Boolean(multiple[0])&&v.Same(multiple[1],self)&&multiple[2]==nullptr&&
            v.Integer(multiple[3])==9007199254740993ULL,"The native request guard lost arguments or multiple results");
        // The game can replace global error with a logger. Use an existing
        // native numeric operation's argument error, then compare its actual
        // protected result instead of assuming that error(token, 0) throws token.
        operation="read the original numeric error";
        auto* numeric=v.Get(v.GetGlobal("math"),"abs");
        managed::Require(v.IsFunction(numeric),"The native numeric error operation is unavailable");
        auto* invalid=v.NewTable();
        const auto baseline=v.Call(protected_call,{numeric,invalid});
        const auto describe=[&](const std::vector<Object*>& result) {
            auto detail="count="+std::to_string(result.size());
            for(std::size_t i{};i<result.size();++i) {
                const auto type=v.Type(result[i]);detail+=" ["+std::to_string(i)+"]="+type;
                if(type=="System.Boolean")detail+=v.Boolean(result[i])?":true":":false";
                else if(type=="System.String")detail+=":"+v.Text(result[i]);
            }
            return detail;
        };
        const bool rejected=baseline.size()==2&&v.Type(baseline[0])=="System.Boolean"&&!v.Boolean(baseline[0])&&v.Type(baseline[1])=="System.String";
        if(!rejected)throw std::runtime_error("The native numeric argument error was not raised: "+describe(baseline));
        operation="preserve the original numeric error";
        Release(access,row.original);row.original=Retain(access,numeric);
        const auto observed=guard.observed;
        const auto failure=v.Call(protected_call,{proxy,invalid});
        const bool shape=failure.size()==2&&v.Type(failure[0])=="System.Boolean"&&!v.Boolean(failure[0])&&v.Type(failure[1])==v.Type(baseline[1]);
        const bool same_error=shape&&v.Text(failure[1])==v.Text(baseline[1]);
        const bool dispatched=guard.observed==observed+1;
        if(!shape||!same_error||!dispatched)throw std::runtime_error(
            "The native request guard did not preserve the original error: shape="+std::to_string(shape)+
            " value="+std::to_string(same_error)+" dispatch="+std::to_string(dispatched)+
            " baseline{"+describe(baseline)+"} proxy{"+describe(failure)+"} observed="+std::to_string(guard.observed-observed));
    } catch(const std::exception& error) {
        FreeSlot(access,guard.slots.back());guard.slots.pop_back();
        throw std::runtime_error(std::string("Verify request guard / ")+operation+": "+error.what());
    } catch(...) {FreeSlot(access,guard.slots.back());guard.slots.pop_back();throw;}
    FreeSlot(access,guard.slots.back());guard.slots.pop_back();guard.admitted=true;
}
inline void ProtectStore(Access& access,std::string_view name) {
    auto& v=access.values;auto* store=v.GetGlobal(name);if(!v.IsTable(store))return;
    std::vector<Object*> targets{store};auto* meta=v.MetaTable(store);auto* index=meta?v.Get(meta,"__index"):nullptr;if(v.IsTable(index))targets.push_back(index);
    for(auto* table:targets)for(auto* key:v.Keys(table)) {
        if(v.Type(key)!="System.String")continue;const auto text=v.Text(key);if(!text.starts_with("req_"))continue;
        auto* original=v.Get(table,key);if(!v.IsFunction(original))continue;
        GuardSlot row;row.key=text;
        try{row.table=Retain(access,table);row.original=Retain(access,original);row.proxy=Retain(access,RequestDelegate(access));guard.slots.push_back(row);}
        catch(...){FreeSlot(access,row);throw;}
        try {v.Set(table,text,Target(access,guard.slots.back().proxy));}
        catch(const std::exception& error) {throw std::runtime_error("Protect request "+std::string(name)+"."+text+": "+error.what());}
    }
}
inline void EnsureGuard(Context& borrowed) {
    Access access(borrowed);managed::Require(guard.hooks!=nullptr,"The native request guard service is unavailable");
    access.runtime.Method("XLua.LuaDLL.LuaRef","lua_settop","System.Void",{"System.IntPtr","System.Int32"},true);
    if(!guard.hook.handle.id) {
        guard.method=access.runtime.Method("XLua.StaticLuaCallbacks","DelegateCall","System.Int32",{"System.IntPtr"},true);
        CabbirdStringViewV1 parameter=StringView("System.IntPtr");CabbirdUnityMethodHookRequestV1 request{};
        request.struct_size=sizeof(request);request.detour=reinterpret_cast<void*>(&GuardDetour);request.passthrough=&guard.passthrough;
        request.label=StringView("trial-kibo-local-requests");
        request.method={sizeof(request.method),static_cast<std::uint32_t>(CABBIRD_UNITY_METHOD_V1_STATIC),StringView("GameAssembly.dll"),
            StringView("XLua.StaticLuaCallbacks"),StringView("DelegateCall"),StringView("System.Int32"),&parameter,1};
        const auto status=guard.hooks->create(guard.hooks->user,&request,&guard.hook);
        managed::Require(Succeeded(status),"The scoped XLua request guard is unavailable");
    }
    managed::Require(Succeeded(guard.hooks->refresh(guard.hooks->user,guard.hook.handle)),"The scoped XLua request guard lost coverage");
    if(!guard.admitted)VerifyGuard(access);
    for(const auto name:{"L_PetStore","L_FormationStore","L_HeroStore"})ProtectStore(access,name);
    managed::Require(!guard.slots.empty(),"The game request functions are unavailable");
}
}
