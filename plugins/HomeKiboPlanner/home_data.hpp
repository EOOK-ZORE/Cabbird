#pragma once
#include <nlohmann/json.hpp>
#include <map>
#include <array>
#include <optional>
#include <string>
#include <vector>

namespace home_kibo {

// Game-domain Lua. Returns one JSON string; every game call is guarded because
// the homestead stores can be absent outside the home scene or before login.
// C# objects expose fields through dot access only, so every field is read
// through its own pcall instead of a dynamic index.
//
// The script is stored as two literals because MSVC caps a single string literal
// at 16KB. Both halves are concatenated and run as one chunk, and only the last
// one carries the return statement.
// Stored assignments confirm success. The displayed Kibo also blocks
// placement when a building already shows a worker.
inline constexpr char kBuildingOccupancyLua[] = R"LUA(
local function buildingOccupancy(b)
  local assigned = {}
  local function add(value)
    if value == nil then return end
    local guid = tostring(value)
    if guid ~= "" and guid ~= "0" then assigned[guid] = true end
  end
  local stored = pcall(function()
    local list = b.stationedPetGuidList
    if list == nil then list = b:GetStationedPetGuidList() end
    for i = 0, list.Count - 1 do add(list[i]) end
  end)
  local direct = pcall(function()
    local pet = b.petGuid
    if pet == nil then error("pet-guid") end
    add(pet)
  end)
  local production = pcall(function()
    local products = b.products
    if products then
      for i = 0, products.Count - 1 do add(products[i].petGuid) end
    end
  end)
  local shown, display = pcall(function() return b.showPetGuid end)
  local vacant = stored and direct and production and (not shown or display == nil or tostring(display) == "0") and
                 next(assigned) == nil
  return assigned, vacant
end
)LUA";

inline constexpr char kHomeReadLua[] = R"LUA(
local function pget(f)
  local ok, v = pcall(f)
  if ok then return v end
  return nil
end
local function esc(v)
  local s = tostring(v or "")
  s = s:gsub("\\", "\\\\"):gsub('"', '\\"'):gsub("\r", "\\r"):gsub("\n", "\\n"):gsub("\t", "\\t")
  return '"' .. s .. '"'
end
local function cropGuid(auto, slot)
  local value
  if slot == "plant" then
    value = pget(function() return auto.plant_pet end)
      or pget(function() return auto.plantPet end)
      or pget(function() return auto.plantPetGuid end)
  elseif slot == "water" then
    value = pget(function() return auto.water_pet end)
      or pget(function() return auto.waterPet end)
      or pget(function() return auto.waterPetGuid end)
  elseif slot == "harvest" then
    value = pget(function() return auto.harvest_pet end)
      or pget(function() return auto.harvestPet end)
      or pget(function() return auto.harvestPetGuid end)
  end
  if value == nil then return nil end
  local guid = tostring(value)
  return guid:match('^"(%d+)"$') or guid:match("^%d+$")
end
)LUA";

inline constexpr char kScanLuaA[] = R"LUA(
local function num(v)
  local n = tonumber(v)
  if not n or n ~= n then return 0 end
  return math.floor(n)
end
local function as_table(v)
  if type(v) == "table" then return v end
  return nil
end

if type(L_PetStore) ~= "table" or type(L_HomeStore) ~= "table" then
  return '{"ok":false,"error":"stores"}'
end

local building_tpl = nil
local ok_bt, bt = pcall(function() return L_GameTpl.getHomeBuildingTpl end)
if ok_bt and type(bt) == "function" then
  local ok_tpl, tpl = pcall(bt, L_GameTpl)
  if ok_tpl and tpl then building_tpl = tpl end
end
local function build_name(id)
  if not building_tpl then return "" end
  local ok_row, row = pcall(function() return building_tpl:getTplById(id) end)
  if not ok_row or not row then return "" end
  for _, fn in ipairs({
    pget(function() return building_tpl.getName end),
    pget(function() return building_tpl.getBuildName end)
  }) do
    if type(fn) == "function" then
      local ok_v, v = pcall(fn, building_tpl, row)
      if ok_v and type(v) == "string" and #v > 0 then return v end
    end
  end
  return ""
end

local pets = {}
local used_talents = {}
-- Home size gate: the server refuses a placement with "invalid argument" when
-- the Kibo's pet_home_talent.sizeType is not in the station's petSize set, so
-- both sides are read here and the ranking filters on them.
local talent_tpl = nil
pcall(function() talent_tpl = L_GameTpl:getPetHomeTalentTpl() end)
-- The server reads the station's allowed sizes from home_building_production,
-- so the client side is taken from the matching template rather than from the
-- building instance.
local production_tpl = nil
pcall(function() production_tpl = L_GameTpl:getHomeBuildingProductionTpl() end)
local function build_pet_size(build_id)
  if not production_tpl then return "" end
  local ok_row, row = pcall(function() return production_tpl:getTplById(build_id) end)
  if not ok_row or not row then return "" end
  local v = pget(function() return row.petSize end)
  if v == nil then v = pget(function() return row.pet_size end) end
  if v == nil then return "" end
  -- The template exposes the sizes as an array while the wire form is "1|2".
  if type(v) == "table" then
    local parts = {}
    for _, x in ipairs(v) do parts[#parts + 1] = tostring(x) end
    return table.concat(parts, "|")
  end
  return tostring(v)
end
local function pet_size(row)
  if not row then return 0 end
  local v = pget(function() return row.sizeType end)
  if v == nil then v = pget(function() return row.size_type end) end
  return num(v)
end
-- The ranch drop ids of a species. A Kibo can graze only when this list is
-- non-empty, and the ids are what decides which items it produces.
local function pet_farm_products(row)
  if not row then return "" end
  local v = pget(function() return row.farmProducts end)
  if v == nil then v = pget(function() return row.farm_products end) end
  if v == nil then return "" end
  if type(v) == "table" then
    local parts = {}
    for _, x in ipairs(v) do parts[#parts + 1] = tostring(x) end
    return table.concat(parts, "|")
  end
  return tostring(v)
end
local ok_list, list = pcall(function() return L_PetStore:getPetList() end)
if ok_list and type(list) == "table" then
  for _, p in pairs(list) do
    if type(p) == "table" then
      local labor = {}
      local info = as_table(pget(function() return p.laborInfoList end))
      if not info then
        info = as_table(pget(function() return L_PetStore:getPetLaborInfoList(p) end))
      end
      for _, l in pairs(info or {}) do
        if type(l) == "table" then
          labor[#labor + 1] = string.format('{"i":%d,"g":%d}',
            num(pget(function() return l.laborId end)),
            num(pget(function() return l.laborGrade end)))
        end
      end
      local talents = {}
      local talent_ids = as_table(pget(function() return p.talent_id end))
      if not talent_ids then
        talent_ids = as_table(pget(function() return L_PetStore:getPetTalentIdList(p) end))
      end
      for _, t in pairs(talent_ids or {}) do
        local n = tonumber(t)
        if n and n > 0 then
          talents[#talents + 1] = string.format("%d", n)
          used_talents[n] = true
        end
      end
      local pet_id = num(pget(function() return p.pet_id end))
      if pet_id == 0 then pet_id = num(pget(function() return p.petId end)) end
      local home_template = pget(function()
        return talent_tpl and talent_tpl:getTplById(pet_id)
      end)
      pets[#pets + 1] = table.concat({
        '{"g":', esc(pget(function() return p.guid end)),
        ',"id":', tostring(pet_id),
        ',"n":', esc(pget(function() return p.pet_name end)),
        ',"lv":', tostring(num(pget(function() return p.lv end))),
        ',"st":', tostring(tonumber(pget(function() return p.work_status end)) or -1),
        ',"l":[', table.concat(labor, ","), ']',
        ',"sz":', tostring(pet_size(home_template)),
        ',"b":', esc(pget(function() return p.build_guid end)),
        ',"fp":', esc(pet_farm_products(home_template)),
        ',"t":[', table.concat(talents, ","), ']}'
      })
    end
  end
end

local builds = {}
local ok_cs, cs = pcall(function() return L_HomeStore:getCsHomeStore() end)
if ok_cs and cs then
  local ok_dict, dict = pcall(function() return cs:GetBuildDatas() end)
  if ok_dict and dict then
    local ok_e, e = pcall(function() return dict:GetEnumerator() end)
    if ok_e and e then
      local guard = 0
      while guard < 800 and e:MoveNext() do
        guard = guard + 1
        local ok_b, b = pcall(function() return e.Current.Value end)
        if ok_b and b then
          local assigned, vacant = buildingOccupancy(b)
          local stationed = {}
          for guid in pairs(assigned) do stationed[#stationed + 1] = esc(guid) end
          local build_id = num(pget(function() return b.buildId end))
          -- The four placement channels are kept apart on purpose: showPetGuid
          -- is the Kibo the building displays (which also covers a
          -- free-placement auto-assignment), while petGuid / stationed lists /
          -- product slots are the stored assignments.
          local pet_guid = pget(function() return b.petGuid end)
          local show_guid = pget(function() return b.showPetGuid end)
          local build_cfg = pget(function() return b:GetBuildConfig() end)
          local allowed_size = build_pet_size(build_id)
          if allowed_size == "" and build_cfg ~= nil then
            local v = pget(function() return build_cfg.petSize end)
            if v == nil then v = pget(function() return build_cfg.pet_size end) end
            if v ~= nil then allowed_size = tostring(v) end
          end
          local products = {}
          local ok_p, plist = pcall(function() return b.products end)
          if ok_p and plist then
            local ok_n, n = pcall(function() return plist.Count end)
            if ok_n and n then
              for i = 0, n - 1 do
                local item = nil
                pcall(function() item = plist[i] end)
                if item ~= nil then
                  local slot_pet = pget(function() return item.petGuid end)
                  if slot_pet ~= nil and tostring(slot_pet) ~= "0" then
                    products[#products + 1] = esc(tostring(slot_pet))
                  end
                end
              end
            end
          end
          -- The planting hut keeps its three slots in auto_info; the occupied
          -- list alone cannot say which Kibo sits on which of them.
          local auto_plant, auto_water, auto_harvest = nil, nil, nil
          local auto = pget(function() return b.auto end)
          local auto_probe = "nil"
          if auto ~= nil then
            auto_probe = tostring(type(auto))
            auto_plant = cropGuid(auto, "plant")
            auto_water = cropGuid(auto, "water")
            auto_harvest = cropGuid(auto, "harvest")
            auto_probe = auto_probe .. ":" ..
              tostring(auto_plant ~= nil) .. tostring(auto_water ~= nil) .. tostring(auto_harvest ~= nil)
          end
          builds[#builds + 1] = table.concat({
            '{"g":', esc(pget(function() return b.guid end)),
            ',"b":', tostring(build_id),
            ',"blk":', tostring(num(pget(function() return b.blockId end))),
            ',"n":', esc(build_name(build_id)),
            ',"p":[', table.concat(stationed, ","), ']',
            ',"vacant":', tostring(vacant),
            ',"ap":', esc(auto_plant),
            ',"aw":', esc(auto_water),
            ',"ah":', esc(auto_harvest),
            ',"ak":[', tostring(auto_plant ~= nil), ',', tostring(auto_water ~= nil), ',',
              tostring(auto_harvest ~= nil), ']',
            ',"autoProbe":', esc(auto_probe),
            ',"pg":', esc(pet_guid),
            ',"spg":', esc(show_guid),
            ',"ps":', esc(allowed_size),
            ',"pt":', esc(pget(function()
              local production = production_tpl and production_tpl:getTplById(build_id)
              return production and production.type
            end)),
            ',"prod":[', table.concat(products, ","), ']}'
          })
        end
      end
      pcall(function() e:Dispose() end)
    end
  end
end
)LUA";

inline constexpr char kScanLuaB[] = R"LUA(
local ranches = {}
local ranches_known = false
if ok_cs and cs then
  local ok_rd, rdict = pcall(function() return cs.HomeRanchDataDic end)
  if ok_rd and rdict then
    local ok_re, re = pcall(function() return rdict:GetEnumerator() end)
    if ok_re and re then
      ranches_known = pcall(function()
        local count = tonumber(rdict.Count)
        for _ = 1, count do
          if not re:MoveNext() then error("ranch-count") end
          local rd = re.Current.Value
          local harvest = pget(function() return rd.harvestPetGuid end)
          local products = {}
          -- The ranch keeps its workers in one entry per slot; the key is the slot
          -- number a placement request has to name, so empty slots are reported
          -- too and the caller can see the numbering and where the room is.
          local slots = {}
          local slots_known = false
          local ok_pp, pp = pcall(function() return rd.productPets end)
          if ok_pp and pp then
            local ok_pe, pe = pcall(function() return pp:GetEnumerator() end)
            if ok_pe and pe then
              slots_known = pcall(function()
                for _ = 1, tonumber(pp.Count) do
                  if not pe:MoveNext() then error("ranch-slot-count") end
                  local g = pe.Current.Value.petGuid
                  local index = pe.Current.Key
                  if g == nil then error("ranch-pet") end
                  slots[#slots + 1] = table.concat({
                    '{"i":', tostring(num(index)),
                    ',"pet":', esc(g), '}'
                  })
                  if tostring(g) ~= "0" then products[#products + 1] = esc(g) end
                end
              end)
              pcall(function() pe:Dispose() end)
            end
          end
          ranches[#ranches + 1] = table.concat({
            '{"block":', tostring(num(re.Current.Key)),
            ',"harvest":', esc(harvest or ""),
            ',"products":[', table.concat(products, ","), ']',
            ',"slotsKnown":', tostring(slots_known),
            ',"slots":[', table.concat(slots, ","), ']}'
          })
        end
      end)
      pcall(function() re:Dispose() end)
    end
  end
end

local scores = {}
local ok_eff, eff = pcall(function() return L_GameTpl:getHomeLaborEfficiencyTpl() end)
if ok_eff and eff then
  for grade = 1, 120 do
    local ok_row, row = pcall(function() return eff:getTplById(grade) end)
    if ok_row and row then
      local f = {}
      local function put(k, ok_v, v)
        if ok_v and type(v) == "number" and v > 0 then
          f[#f + 1] = '"' .. k .. '":' .. tostring(math.floor(v))
        end
      end
      local ok_v, v
      ok_v, v = pcall(function() return row.TimeReduct end); put("t", ok_v, v)
      ok_v, v = pcall(function() return row.GatherTimeReduct end); put("g", ok_v, v)
      ok_v, v = pcall(function() return row.WaterTimeReduct end); put("w", ok_v, v)
      ok_v, v = pcall(function() return row.SeedRecycle end); put("sr", ok_v, v)
      ok_v, v = pcall(function() return row.SeedHarvest end); put("sh", ok_v, v)
      ok_v, v = pcall(function() return row.PastureTimeReduct end); put("p", ok_v, v)
      ok_v, v = pcall(function() return row.EggTimeReduct end); put("egg", ok_v, v)
      if #f > 0 then scores[#scores + 1] = '"' .. grade .. '":{' .. table.concat(f, ",") .. '}' end
    end
  end
end

local talent_effects = {}
local talent_tpl = nil
local ok_t, tt = pcall(function() return L_GameTpl:getHomeTalentTpl() end)
if ok_t and tt then talent_tpl = tt end
if talent_tpl then
  for tid in pairs(used_talents) do
    local ok_row, row = pcall(function() return talent_tpl:getTplById(tid) end)
    if ok_row and row then
      local b = pget(function() return row.buffId end)
      if b == nil then b = pget(function() return row.buff_id end) end
      if type(b) == "table" then b = b[1] or b[0] end
      if b ~= nil then
        -- The talent's own name identifies what it specialises in (the client
        -- names it after the product it speeds up), which is what decides
        -- whether a Kibo belongs on a leather or a textile station.
        local nm = ""
        for _, fn in ipairs({ "getTalentName", "getName", "getBuffName", "getTitle" }) do
          local okF, f = pcall(function() return talent_tpl[fn] end)
          if okF and type(f) == "function" then
            local okN, name = pcall(f, talent_tpl, row)
            if okN and type(name) == "string" and #name > 0 then nm = name; break end
          end
        end
        local lv = pget(function() return row.talentLevel end)
        if type(lv) == "table" then lv = lv[1] or lv[0] end
        lv = tonumber(lv) or 0
        talent_effects[#talent_effects + 1] = table.concat({
          '"', tostring(tid), '":{"b":', tostring(num(b)),
          ',"n":', esc(nm), ',"lv":', tostring(lv), '}'
        })
      end
    end
  end
end

local stationed_now, stationed_max, unlocked_num = -1, 0, 0
local hub_members = {}
local hub_known = pcall(function()
  local pet_list = ok_list and type(list) == "table" and list or nil
  local list = cs:GetHomeHubStationedPetGuidList()
  local count = tonumber(list.Count)
  -- Some bindings only expose Contains. Accept the indexed path only when
  -- each value is a lossless, unique decimal GUID.
  local indexed = pcall(function()
    local seen = {}
    for index = 0, count - 1 do
      local guid = tostring(list[index])
      if guid == "0" or not guid:match("^%d+$") or seen[guid] then error("hub-guid") end
      seen[guid] = true
      hub_members[#hub_members + 1] = esc(guid)
    end
  end)
  if not indexed then
    hub_members = {}
    for _, pet in pairs(pet_list or {}) do
      if list:Contains(pet.guid) then
        hub_members[#hub_members + 1] = esc(pet.guid)
      end
    end
  end
  if #hub_members ~= count then error("hub-member") end
  stationed_now = count
end)
pcall(function() unlocked_num = num(L_HomeStore:getUnlockedPetStationedNum()) end)
stationed_max = unlocked_num
-- The real cap is not getUnlockedPetStationedNum (it answers 0 here): the level
-- screen computes it from the WorkerMax / PastureWokerMax rows of
-- HomeLevelUtil, which is also where the client itself takes it from. Every row
-- is kept in levelRows so the cap can be checked against the property the game
-- actually reports instead of the first prefix that happened to match.
local labor_limit, pasture_limit, home_level = 0, 0, 0
local level_rows = {}
pcall(function()
  local bi = L_PlayerStore and L_PlayerStore:getPlayerBaseInfo()
  if type(bi) == "table" and type(bi.home_lv) == "number" then
    home_level = math.floor(bi.home_lv)
  end
  local U = CS and CS.Lens and CS.Lens.Gameplay and CS.Lens.Gameplay.UI
            and CS.Lens.Gameplay.UI.HomeLevelUtil
  if U == nil then return end
  local list = U.CalculateScrollRendererCount(1, math.max(home_level, 2))
  if list == nil then return end
  local cnt = 0
  pcall(function() cnt = list.Count end)
  for ci = 0, cnt - 1 do
    local item = nil
    pcall(function() item = list[ci] end)
    if item ~= nil then
      local pt = tostring(pget(function() return item.PropertyType end))
      local ov = tonumber(pget(function() return item.OldValue end)) or 0
      local nv = tonumber(pget(function() return item.LatestValue end)) or 0
      level_rows[#level_rows + 1] = string.format('{"pt":%s,"ov":%d,"nv":%d}',
        esc(pt), num(ov), num(nv))
      if pt:find("^WorkerMax") then
        labor_limit = (home_level <= 1) and ov or nv
      elseif pt:find("PastureWokerMax") then
        pasture_limit = (home_level <= 1) and ov or nv
      end
    end
  end
end)
if labor_limit > 0 then stationed_max = labor_limit end

return table.concat({
  '{"ok":true,"pets":[', table.concat(pets, ","),
  '],"builds":[', table.concat(builds, ","),
  '],"ranches":[', table.concat(ranches, ","),
  '],"ranchesKnown":', tostring(ranches_known),
  ',"hubMembers":', hub_known and ('[' .. table.concat(hub_members, ",") .. ']') or 'null',
  ',"scores":{', table.concat(scores, ","), '}',
  ',"talents":{', table.concat(talent_effects, ","), '}',
  ',"stationed":', tostring(stationed_now),
  ',"limit":', tostring(stationed_max),
  ',"unlockedNum":', tostring(unlocked_num),
  ',"pastureLimit":', tostring(pasture_limit),
  ',"homeLevel":', tostring(home_level),
  ',"levelRows":[', table.concat(level_rows, ","), ']}'
})
)LUA";
enum class Field { Time, Gather, Water, SeedRecycle, SeedHarvest, Pasture, Hatch };

struct SlotSpec {
    const char* key;
    int labor;
    Field field;
};
struct BuildSpec {
    int buildId;
    std::array<SlotSpec, 3> slots;
};

struct Labor {
    int id{};
    int grade{};
};
struct TalentEffect {
    int id{};
    int buff{};
    std::string name;
    double percent{};
    double seconds{};
};
struct Pet {
    std::string guid;
    int petId{};
    std::string name;
    int lv{};
    int status{-1};
    int satiety{};
    std::string buildGuid;
    std::vector<Labor> labor;
    std::vector<int> talents;
    std::vector<std::string> farmProducts;
    // The Kibo's home size type (1..4). A facility only accepts the sizes its
    // own template lists, and the server refuses the placement otherwise.
    int sizeType{};
};
struct Build {
    std::string guid;
    int buildId{};
    std::string name;
    std::vector<std::string> pets;
    bool vacant{};
    // The game keeps each station's occupant in a different field.
    std::string plant;
    std::string water;
    std::string harvest;
    bool plantKnown{};
    bool waterKnown{};
    bool harvestKnown{};
    std::string collect;
    int buildType{};
    std::string ranchHarvest;
    std::vector<std::string> ranchProducts;
    // Home size types this building accepts, parsed from its template (for
    // example "1|2"). Empty means the scan carried no size restriction.
    std::vector<int> petSizes;
    // The production channel of the building template (熔炼铺 5, 制革铺 10,
    // 纺织铺 11, 磨坊 19 ...). Unused by the client request, kept because it is
    // the building's own statement of what it produces.
    int productType{};
};
struct RanchSlot {
    int index{};
    std::string pet;
};
struct Ranch {
    int block{};
    // The ranch has one manager slot (harvest) plus one slot per grazing Kibo.
    std::string harvest;
    std::vector<std::string> products;
    bool slotsKnown{};
    // An absent grazing slot is vacant when the slot map was read successfully.
    std::vector<RanchSlot> slots;
};
struct ScoreRow {
    int time{};
    int gather{};
    int water{};
    int seedRecycle{};
    int seedHarvest{};
    int pasture{};
    int eggTime{};
};
struct PlanRow {
    int buildId{};
    int block{};
    // 0 for a manager slot, the grazing slot number otherwise.
    int ranchSlot{};
    std::string buildName;
    std::string slot;
    int labor{};
    std::string currentNames;
    std::string bestName;
    double bestEfficiency{};
    double currentEfficiency{};
    double bestRefundPercent{};
    double currentRefundPercent{};
    bool refundPriority{};
    bool empty{};
    bool vacancyConfirmed{};
    bool preserved{};
    // Dispatchable rows carry the identifiers the game request needs: the
    // building guid as the game reports it (a 32-bit id) and the Kibo guid as an
    // exact decimal string, because 64-bit ids do not survive a double.
    std::string buildGuid;
    unsigned buildGuidValue{};
    std::string bestGuid;
    std::string fillGuid;
    std::string fillName;
    std::string currentGuid;
    std::string bestFarmProducts;
    std::string currentFarmProducts;
    // The weighted score the assignment solved for, kept so the recommendation
    // can be checked against the number it was chosen by.
    double bestScore{};
    // The talent's product keyword and the station name it was matched against.
    std::string specialty;
    std::string product;
};

inline bool SamePastureOutput(const PlanRow& row) {
    return row.slot == "pasture" && !row.currentGuid.empty() &&
           !row.currentFarmProducts.empty() && row.currentFarmProducts == row.bestFarmProducts;
}

inline constexpr double kEfficiencyTolerance = 1e-9;

inline bool IsOptimal(const PlanRow& row) {
    if (row.preserved) return false;
    return (!row.currentGuid.empty() && row.currentGuid == row.bestGuid) || SamePastureOutput(row);
}

struct PlanOptions {
    int lean{};
    int mill{};
    int hatch{};
    int preferRefund{};
    int preserveRanch{1};
    bool operator==(const PlanOptions&) const = default;
};

struct SlotWithdrawal {
    std::string petGuid;
    std::string buildGuid;
    unsigned buildGuidValue{};
    std::string slot;
};

struct Snapshot {
    bool ok{};
    std::string error;
    std::vector<Pet> pets;
    std::vector<Build> builds;
    std::vector<Ranch> ranches;
    bool ranchesKnown{};
    std::optional<std::vector<std::string>> hubMembers;
    std::map<int, ScoreRow> scores;
    std::map<int, TalentEffect> talents;
    int stationed{-1};
    int limit{};
    // Grazing slots the home level unlocks; the manager slot is separate.
    int pastureLimit{};
    bool preserveRanch{};
    std::vector<PlanRow> rows;
    std::vector<SlotWithdrawal> withdrawals;
    int matchedBuilds{};
};

// Facility template IDs whose gathering requests and stored occupants were
// confirmed in the client. The altar and feeding point use other paths.
constexpr bool HasGatherPlacement(int buildId) {
    return buildId == 130011 || buildId == 130021 || buildId == 130031 ||
           buildId == 130111 || buildId == 130121 || buildId == 130131;
}

Snapshot Parse(const std::string& json);
void Plan(Snapshot& snapshot, PlanOptions options = {});

}  // namespace home_kibo
