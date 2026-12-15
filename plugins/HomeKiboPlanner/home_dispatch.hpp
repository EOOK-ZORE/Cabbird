#pragma once

#include <optional>

#include "cabbird/sdk/services/il2cpp.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace home_kibo {

struct Snapshot;
inline constexpr std::size_t kIndependentWithdrawal = static_cast<std::size_t>(-1);

// One station request: which Kibo, which labor, which building.
struct DispatchStep {
    std::string petGuid;
    std::string expectedGuid;
    std::string petName;
    std::string buildGuid;
    unsigned buildGuidValue{};
    int labor{};
    int petStatus{-1};
    int homeLimit{};
    std::string slot;
    std::string buildName;
    // A ranch slot: the request goes through ReqSetProductPet(block, slot, pet).
    // `ranchSlot` is 0 for the manager slot and the grazing slot number
    // otherwise. Re-sending a Kibo to the slot it already holds is the game's
    // release path, so a step is only ever built for a vacant slot.
    bool ranch{};
    bool gather{};
    int ranchSlot{};
    bool preserveRanch{};
    bool ranchReleaseOnly{};
    bool releaseCurrentOnly{};
    bool leaveVacant{};
    bool exitHubOnly{};
    // Ranch requests address the block, not a building guid.
    int ranchBlock{};
    bool releaseRanch{};
    int sourceRanchSlot{};
    int sourceRanchBlock{};
    // A farmhouse (planting hut) slot. The game has no facility request for it:
    // the submission goes through the same object the farmhouse panel uses,
    // HomeBuildAutoData's ChoseAutoWorkPet sender, and its wire work type is
    // 1001 plant / 1002 water / 1003 harvest.
    bool crop{};
    bool hubOnly{};
    bool replace{};
    int cropLabor{};
    // For a withdrawal, the index of the placement that needs it.
    std::size_t placementIndex{};
};
std::vector<DispatchStep> BuildDispatchSteps(const Snapshot& snapshot);
std::optional<std::vector<DispatchStep>> BuildClearSteps(const Snapshot& snapshot);

// Game domain only: sends one placement request through the real
// Azur.Gameplay.PlayerModule.PetManager instance held by AzurWorld, and reports
// what the game did with it. `output` is the script's JSON result.
bool Dispatch(const CabbirdIl2CppApiV1& api, const DispatchStep& step,
              std::string& output, std::string& error);
// Game domain only: reads back whether `petGuid` now occupies `build`. `output`
// is the script's JSON read-back, kept for the diagnostic file.
bool Verify(const CabbirdIl2CppApiV1& api, unsigned build, const std::string& petGuid, bool& found,
            bool& vacant, std::string& output, std::string& error);

// Game domain only: brings `petGuid` into the home hub when it is still in the
// warehouse. A Kibo has to be stationed in the hub before it can be assigned to
// a facility, which is why a direct facility request for a warehouse Kibo is
// answered with "invalid argument". `output` reports the work status seen and
// whether a hub request was sent.
bool HomeHub(const CabbirdIl2CppApiV1& api, const DispatchStep& step, std::string& output,
             std::string& error);
bool HomeExit(const CabbirdIl2CppApiV1& api, const std::string& petGuid,
              std::string& output, std::string& error);
// Game domain only: reads one Kibo's work status. 7 means stationed in the home
// hub, which is the precondition for a facility request.
bool PetStatus(const CabbirdIl2CppApiV1& api, const std::string& petGuid, std::string& output,
               std::string& error);
// Game domain only: places one Kibo on a ranch slot. `slot` 0 is the manager
// slot, a positive number is a grazing slot. The server treats a request that
// repeats the current occupant as a release, so callers must only target a slot
// the Kibo does not already hold.
bool RanchPlace(const CabbirdIl2CppApiV1& api, unsigned block, int slot, const std::string& petGuid,
                std::string& output, std::string& error, bool preserveRanch = false);
// Checks the protected ranch assignment before any dependent withdrawal.
bool RanchPlacementPreflight(const CabbirdIl2CppApiV1& api, const DispatchStep& step,
                             std::string& error);
// Game domain only: reads back one ranch block's manager and grazing slots.
bool RanchVerify(const CabbirdIl2CppApiV1& api, unsigned block, int slot,
                 const std::string& petGuid, bool& found, bool& vacant, std::string& output, std::string& error);

// Game domain only: swaps one Kibo on a planting-hut slot. The panel's own
// submission path is ModuleHomeCropBoxPet.ChoosePet -> HomeBuildAutoData's
// ChoseAutoWorkPet sender, which fills CSChoseAutoWorkPet and sends protocol
// 0x180C (6156). ReqPetStation and the ranch requests never reach this slot.
// The method is found by its IL2CPP parameter shape rather than a hardcoded
// address, so the call survives a game update that moves code.
bool CropPlace(const CabbirdIl2CppApiV1& api, const DispatchStep& step, std::string& output,
               std::string& error);
// Game domain only: reads one planting-hut slot's occupant from
// HomeBuildData.auto (plant_pet / water_pet / harvest_pet).
bool CropVerify(const CabbirdIl2CppApiV1& api, unsigned build, std::string_view slot,
                const std::string& petGuid, bool& found, bool& vacant, std::string& output,
                std::string& error);

// One placement request through the game's own network layer, with no UI
// involvement at all.
//
// The class `CS.Lens.Gameplay.PetModule.PetManager` that the handoff named is an
// unresolved xLua FQN proxy — calling it runs import_generic_type and silently
// does nothing. The real type is Azur.Gameplay.PlayerModule.PetManager, owned by
// AzurWorld as the static property `petMgr` (confirmed from live metadata:
// `<petMgr>k__BackingField`). ReqPetStation's shape is:
//   void ReqPetStation(UInt64 petGuid, UInt32 type, UInt32 buildGuid,
//                      UInt32 sourceBuild, Boolean isOutHomeHub,
//                      OnNetMsgCallback callback)
// `type` is the labor id (the handoff's one successful manual case was fire
// labor 1 on a cooking stall).
//
// The callback is built in Lua because a null one crashes the game. The server
// replies asynchronously, so it never fires inside this chunk: the reply is kept
// in a Lua global that kVerifyLua reports, which is what distinguishes "the
// server refused the request" from "the request never left".
//
// The call itself is supplied as {CALL} by home_dispatch.cpp. The argument
// shape there is not a guess: GameAssembly's ModuleStationInfo.OpenStationPage
// builds the callback that calls PetManager.ReqPetStation, and its production
// branch passes (pet_guid, 1, build_guid, source_build, out_hub, callback) — the
// build_type is the literal 1 that InitBuilding stores at field 0x4C0, the
// build_guid is the building id, source_build is 0, and out_hub is the page's
// bool argument. ReqPetStation has no local rejection path at all: it only fills
// CSPetStationed and sends protocol 0x1984.
inline constexpr char kDispatchLua[] = R"LUA(
local petText = "{PET}"
-- A pet guid is larger than 2^53, so it must not cross the Lua/C# boundary as a
-- Lua number: xLua converts those through double and the server receives a pet
-- that does not exist, answering "invalid argument". A boxed UInt64 is built
-- from the decimal text instead and passed as-is. `petExact` records which form
-- reached the request.
local petTyped = nil
pcall(function() petTyped = CS.System.UInt64.Parse(petText) end)
if petTyped == nil then return '{"ok":false,"error":"pet"}' end
local petArg = petTyped
local build = {BUILD}
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local CB = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
           and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.OnNetMsgCallback
if type(CB) ~= "table" then
  return '{"ok":false,"error":"no-callback-type"}'
end
local state = { called = false, code = -1 }
_G.__cabbird_kibo_dispatch = state
local okCb, cb = pcall(function()
  return CB(function(c, m) state.called = true; state.code = c end)
end)
if not okCb or cb == nil then
  return '{"ok":false,"error":"no-callback"}'
end
local world = CS and CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.Modules
              and CS.Lens.Gameplay.Modules.Azur and CS.Lens.Gameplay.Modules.Azur.AzurWorld
local petMgr = nil
if world ~= nil then
  pcall(function() petMgr = world.petMgr end)
end
if petMgr == nil then
  return '{"ok":false,"error":"no-pet-manager"}'
end
-- work_status 7 means the Kibo is waiting in the home hub; the request is
-- accepted for it without an explicit hub exit, but the state is reported so a
-- refusal can be told from a bad argument.
local hub = false
pcall(function()
  local list = L_PetStore:getPetList()
  if type(list) == "table" then
    for _, p in pairs(list) do
      if tostring(p.guid) == petText then
        hub = (tonumber(p.work_status) == 7)
        break
      end
    end
  end
end)
local pageCallback = nil
pcall(function() pageCallback = script and script._callback end)
local okCall, err = pcall(function()
  {CALL}
end)
return '{"ok":' .. tostring(okCall) ..
  ',"error":' .. esc(okCall and "" or err) ..
  ',"called":' .. tostring(state.called) ..
  ',"code":' .. tostring(state.code) ..
  ',"hub":' .. tostring(hub) ..
  ',"pageCallback":' .. tostring(pageCallback ~= nil) ..
  ',"petExact":true' ..
  ',"call":"petMgr:ReqPetStation-type-build-source-outHub-cb"}'
)LUA";

// Read back one building's occupants. Any of the three fields this build keeps
// the assignment in is accepted; a building that cannot be read is reported as
// unknown rather than as "not assigned". The assigned list and the Kibo's own
// work status are included so a refused request can be told from a slow one.
inline constexpr char kVerifyLua[] = R"LUA(
local build = {BUILD}
local pet = "{PET}"
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local okStore, cs = pcall(function() return L_HomeStore:getCsHomeStore() end)
if not okStore or cs == nil then
  return '{"ok":false,"error":"no-store"}'
end
local okB, b = pcall(function() return cs:GetBuildData(build) end)
if not okB or b == nil then
  return '{"ok":false,"error":"no-build"}'
end
local occupants, vacant = buildingOccupancy(b)
local found = occupants[pet] == true
local assigned = {}
for guid in pairs(occupants) do assigned[#assigned + 1] = esc(guid) end
local petStatus, petBuild = nil, nil
pcall(function()
  local list = L_PetStore:getPetList()
  if type(list) == "table" then
    for _, p in pairs(list) do
      if tostring(p.guid) == pet then
        petStatus = p.work_status
        petBuild = p.build_guid
        break
      end
    end
  end
end)
-- The request's reply arrives after the dispatch chunk returned, so it is read
-- back here: `called` false with a code of -1 means the request produced no
-- reply so far, while a real code means the server answered.
local reply = _G.__cabbird_kibo_dispatch
local replyCalled, replyCode = "null", "null"
if type(reply) == "table" then
  replyCalled = tostring(reply.called)
  replyCode = tostring(reply.code)
end
return '{"ok":true,"found":' .. tostring(found) ..
  ',"vacant":' .. tostring(vacant) ..
  ',"assigned":[' .. table.concat(assigned, ",") .. ']' ..
  ',"petStatus":' .. esc(petStatus) ..
  ',"petBuild":' .. esc(petBuild) ..
  ',"called":' .. replyCalled ..
  ',"code":' .. replyCode .. '}'
)LUA";

// Game domain only: moves a warehouse or working Kibo into the home hub. The
// script reads the work status and sends only when the Kibo is outside the hub.
inline constexpr char kHomeHubLua[] = R"LUA(
local petText = "{PET}"
local petTyped = nil
pcall(function() petTyped = CS.System.UInt64.Parse(petText) end)
if petTyped == nil then return '{"ok":false,"error":"pet"}' end
local petArg = petTyped
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local function petStatus()
  local st = nil
  pcall(function()
    local list = L_PetStore:getPetList()
    if type(list) == "table" then
      for _, p in pairs(list) do
        if tostring(p.guid) == petText then st = tonumber(p.work_status); break end
      end
    end
  end)
  return st
end
local st = petStatus()
if st == nil then return '{"ok":false,"error":"pet-status"}' end
if st == 7 then return '{"ok":true,"inHub":true,"sent":false,"status":7}' end
if st ~= 0 and st ~= 1 and st ~= 2 and st ~= 5 then
  return '{"ok":false,"error":"pet-status"}'
end
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then
  return '{"ok":false,"error":"no-store"}'
end
-- getCurPetStationedNum includes ranch producers on some client builds. The
-- hub list is the authoritative capacity domain for PetStationInHomeHub.
local counted, stationed = pcall(function()
  local list = store:GetHomeHubStationedPetGuidList()
  if list == nil then return nil end
  return tonumber(list.Count)
end)
if not counted or stationed == nil or stationed < 0 or {LIMIT} <= 0 then
  return '{"ok":false,"error":"capacity-unavailable"}'
end
if st == 0 and stationed >= {LIMIT} then return '{"ok":false,"error":"capacity-full"}' end
local CB = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
           and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.OnNetMsgCallback
if type(CB) ~= "table" then
  return '{"ok":false,"error":"no-callback-type"}'
end
local state = { called = false, code = -1, message = "" }
local okCb, cb = pcall(function()
  return CB(function(c, m)
    state.called = true
    state.code = tonumber(c) or -1
    state.message = tostring(m or "")
  end)
end)
if not okCb or cb == nil then
  return '{"ok":false,"error":"no-callback"}'
end
local okCall, err = pcall(function()
  store:ReqPetStationHomeHub(petArg, cb)
end)
return '{"ok":' .. tostring(okCall) ..
  ',"sent":' .. tostring(okCall) ..
  ',"status":' .. tostring(st == nil and "null" or st) ..
  ',"callbackCalled":' .. tostring(state.called or false) ..
  ',"callbackCode":' .. tostring(state.code or -1) ..
  ',"callbackMessage":' .. esc(state.message or "") ..
  ',"error":' .. esc(okCall and "" or err) .. '}'
)LUA";

inline constexpr char kHomeExitLua[] = R"LUA(
local petText = "{PET}"
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local pet = nil
pcall(function() pet = CS.System.UInt64.Parse(petText) end)
if pet == nil then return '{"ok":false,"error":"pet"}' end
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then return '{"ok":false,"error":"no-store"}' end
local CB = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
           and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.OnNetMsgCallback
if type(CB) ~= "table" then return '{"ok":false,"error":"no-callback-type"}' end
local state = { called = false, code = -1, message = "" }
local okCb, cb = pcall(function()
  return CB(function(c, m)
    state.called = true
    state.code = tonumber(c) or -1
    state.message = tostring(m or "")
  end)
end)
if not okCb or cb == nil then return '{"ok":false,"error":"no-callback"}' end
local okCall, err = pcall(function() store:ReqPetExitHomeHub(pet, cb) end)
return '{"ok":' .. tostring(okCall) ..
  ',"callbackCalled":' .. tostring(state.called or false) ..
  ',"callbackCode":' .. tostring(state.code or -1) ..
  ',"callbackMessage":' .. esc(state.message or "") ..
  ',"error":' .. esc(okCall and "" or err) .. '}'
)LUA";

// Game domain only: reads one Kibo's work status. 7 is "stationed in the home
// hub", the state a facility request needs.
inline constexpr char kPetStatusLua[] = R"LUA(
local petText = "{PET}"
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local st, build = nil, nil
pcall(function()
  local list = L_PetStore:getPetList()
  if type(list) == "table" then
    for _, p in pairs(list) do
      if tostring(p.guid) == petText then
        st = p.work_status
        build = p.build_guid
        break
      end
    end
  end
end)
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then return '{"ok":false,"error":"no-store"}' end
local inHub = false
pcall(function()
  local pet = CS.System.UInt64.Parse(petText)
  inHub = store:GetHomeHubStationedPetGuidList():Contains(pet)
end)
return '{"ok":true,"status":' .. esc(st) .. ',"build":' .. esc(build) ..
  ',"inHub":' .. tostring(inHub) .. '}'
)LUA";

// Game domain only: places one Kibo on a ranch slot through
// HomeStore.ReqSetProductPet(block, slot, pet, cb). `slot` 0 addresses the
// manager slot, a positive number a grazing slot. The server answers a request
// that repeats the slot's current Kibo by releasing it, so a caller must only
// target a slot this Kibo does not already hold.
inline constexpr char kRanchPlaceLua[] = R"LUA(
local block = {BLOCK}
local slot = {SLOT}
local petText = "{PET}"
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local pet = nil
pcall(function() pet = CS.System.UInt64.Parse(petText) end)
if pet == nil then
  return '{"ok":false,"error":"pet"}'
end
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then
  return '{"ok":false,"error":"no-store"}'
end
if {PRESERVE_RANCH} then
  local fillingPasture = slot > 0
  local source, target
  local read = pcall(function()
    local ranches = store.HomeRanchDataDic:GetEnumerator()
    while ranches:MoveNext() do
      local isTarget = fillingPasture and tonumber(ranches.Current.Key) == block
      local slots = ranches.Current.Value.productPets:GetEnumerator()
      if isTarget then target = "0" end
      while slots:MoveNext() do
        local guid = slots.Current.Value.petGuid
        if guid == nil then error("ranch-pet") end
        guid = tostring(guid)
        if isTarget and tonumber(slots.Current.Key) == slot then
          target = guid
        elseif guid == petText then
          source = true
        end
      end
      slots:Dispose()
    end
    ranches:Dispose()
  end)
  if not read or (fillingPasture and target == nil) then return '{"ok":false,"error":"ranch-read"}' end
  if fillingPasture and target == petText then return '{"ok":true}' end
  if source then return '{"ok":false,"error":"already-grazing"}' end
  if fillingPasture and target ~= "0" then return '{"ok":false,"error":"vacancy"}' end
end
if {PREFLIGHT_ONLY} then return '{"ok":true}' end
local CB = CS and CS.Azur and CS.Azur.Gameplay and CS.Azur.Gameplay.Core
           and CS.Azur.Gameplay.Core.Net and CS.Azur.Gameplay.Core.Net.OnNetMsgCallback
if type(CB) ~= "table" then
  return '{"ok":false,"error":"no-callback-type"}'
end
local okCb, cb = pcall(function() return CB(function(c, m) end) end)
if not okCb or cb == nil then
  return '{"ok":false,"error":"no-callback"}'
end
local okCall, err = pcall(function()
  if slot == 0 then
    store:ReqSetGatherPet(block, pet, cb, false)
  else
    store:ReqSetProductPet(block, slot, pet, cb)
  end
end)
return '{"ok":' .. tostring(okCall) ..
  ',"block":' .. tostring(block) ..
  ',"slot":' .. tostring(slot) ..
  ',"pet":"' .. petText .. '"' ..
  ',"error":' .. esc(okCall and "" or err) .. '}'
)LUA";

// Read back one ranch block: the manager Kibo and every taken grazing slot.
// A slot that is absent from the list is free, which is what makes the next
// placement target computable.
inline constexpr char kRanchVerifyLua[] = R"LUA(
local block = {BLOCK}
local target = {SLOT}
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then
  return '{"ok":false,"error":"no-store"}'
end
local ranch = nil
pcall(function()
  local dict = store.HomeRanchDataDic
  if dict == nil then return end
  local e = dict:GetEnumerator()
  while e:MoveNext() do
    if tonumber(e.Current.Key) == block then ranch = e.Current.Value break end
  end
  e:Dispose()
end)
if ranch == nil then
  return '{"ok":false,"error":"no-ranch"}'
end
local manager = nil
pcall(function() manager = tostring(ranch.harvestPetGuid) end)
local slots = {}
local occupant = "0"
local complete = pcall(function()
  local e = ranch.productPets:GetEnumerator()
  while e:MoveNext() do
    if tonumber(e.Current.Key) == target then occupant = tostring(e.Current.Value.petGuid) end
    slots[#slots + 1] = '{"i":' .. tostring(tonumber(e.Current.Key)) ..
      ',"pet":"' .. tostring(e.Current.Value.petGuid) .. '"}'
  end
  e:Dispose()
end)
local vacant = (target == 0 and manager == "0") or
               (target > 0 and complete and occupant == "0")
return '{"ok":true,"vacant":' .. tostring(vacant) .. ',"manager":' .. esc(manager) .. ',"slots":[' .. table.concat(slots, ",") .. ']}'
)LUA";

// Read the exact planting-hut slot from the same fields used by the scan.
inline constexpr char kCropVerifyLua[] = R"LUA(
local build = {BUILD}
local slot = "{SLOT}"
local pet = "{PET}"
local store = pget(function() return L_HomeStore:getCsHomeStore() end)
if store == nil then
  return '{"ok":false,"error":"no-store"}'
end
local b = pget(function() return store:GetBuildData(build) end)
if b == nil then
  return '{"ok":false,"error":"no-build"}'
end
local auto = pget(function() return b.auto end)
if auto == nil then
  return '{"ok":false,"error":"no-auto"}'
end
if slot == "any" then
  local plant = cropGuid(auto, "plant")
  local water = cropGuid(auto, "water")
  local harvest = cropGuid(auto, "harvest")
  if plant == nil or water == nil or harvest == nil then
    return '{"ok":false,"error":"no-crop-slot"}'
  end
  local found = plant == pet or water == pet or harvest == pet
  local vacant = plant == "0" and water == "0" and harvest == "0"
  return '{"ok":true,"found":' .. tostring(found) .. ',"vacant":' .. tostring(vacant) .. '}'
end
local guid = cropGuid(auto, slot)
if guid == nil then return '{"ok":false,"error":"no-crop-slot"}' end
return '{"ok":true,"slot":"' .. slot .. '","pet":' .. esc(guid) ..
  ',"found":' .. tostring(guid == pet) ..
  ',"vacant":' .. tostring(guid == "0") .. '}'
)LUA";

// Submit the crop request through the game's generated xLua binding. This is
// the same managed path the crop UI uses and keeps all argument marshalling in
// the game's own binding layer.
inline constexpr char kCropRequestLua[] = R"LUA(
local build = {BUILD}
local petText = "{PET}"
local labor = {LABOR}
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local store = nil
pcall(function() store = L_HomeStore:getCsHomeStore() end)
if store == nil then return '{"ok":false,"error":"no-store"}' end
local data = nil
pcall(function() data = store:GetBuildData(build) end)
if data == nil then return '{"ok":false,"error":"no-build"}' end
local auto = nil
pcall(function() auto = data.auto end)
if auto == nil then return '{"ok":false,"error":"no-auto"}' end
local pet = nil
pcall(function() pet = CS.System.UInt64.Parse(petText) end)
if pet == nil then return '{"ok":false,"error":"pet-guid"}' end
local okCall, callError = pcall(function()
  auto:Req_ChoosePet(pet, labor, nil, false, 0)
end)
return '{"ok":' .. tostring(okCall) .. ',"build":' .. tostring(build) ..
  ',"labor":' .. tostring(labor) .. ',"pet":' .. esc(petText) ..
  ',"error":' .. esc(okCall and "" or callError) .. '}'
)LUA";



}  // namespace home_kibo
