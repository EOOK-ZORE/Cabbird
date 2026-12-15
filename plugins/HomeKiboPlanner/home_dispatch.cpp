#include "home_dispatch.hpp"

#include "home_data.hpp"
#include "home_scan.hpp"

#include <charconv>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace home_kibo {
namespace {
std::string Expand(std::string_view source, std::string_view token, std::string_view value) {
    std::string out(source);
    std::size_t position = 0;
    while ((position = out.find(token, position)) != std::string::npos) {
        out.replace(position, token.size(), value);
        position += value.size();
    }
    return out;
}

std::string Number(unsigned value) {
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "%u", value);
    return buffer;
}

std::string FarmProductKey(const Pet& pet) {
    auto products = pet.farmProducts;
    std::sort(products.begin(), products.end());
    products.erase(std::unique(products.begin(), products.end()), products.end());
    std::string key;
    for (const auto& product : products) {
        if (!key.empty()) key.push_back('|');
        key += product;
    }
    return key;
}

bool ValidGuid(std::string_view guid) {
    std::uint64_t value{};
    if (guid.empty()) return false;
    const auto end = guid.data() + guid.size();
    const auto parsed = std::from_chars(guid.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value != 0;
}

bool ReadReply(const std::string& output, std::string& error, const char* fallback) {
    const auto reply = nlohmann::json::parse(output, nullptr, false);
    if (reply.is_object()) {
        if (const auto ok = reply.find("ok"); ok != reply.end() && *ok == true) return true;
        if (const auto reason = reply.find("error"); reason != reply.end() && reason->is_string()) {
            error = reason->get<std::string>();
            return false;
        }
    }
    error = fallback;
    return false;
}

}  // namespace

std::optional<std::vector<DispatchStep>> BuildClearSteps(const Snapshot& snapshot) {
    if (!snapshot.ok || !snapshot.hubMembers || !snapshot.ranchesKnown) return std::nullopt;

    std::vector<DispatchStep> steps;
    const auto addRanchSlot = [&](const Ranch& ranch, int slot, const std::string& guid) {
        if (guid == "0") return;
        DispatchStep step;
        step.petGuid = guid;
        step.expectedGuid = guid;
        step.slot = slot == 0 ? "ranch-manager" : "pasture";
        step.ranch = true;
        step.ranchBlock = ranch.block;
        step.ranchSlot = slot;
        step.sourceRanchBlock = ranch.block;
        step.sourceRanchSlot = slot;
        step.releaseRanch = true;
        step.ranchReleaseOnly = true;
        steps.push_back(std::move(step));
    };
    for (const auto& ranch : snapshot.ranches) {
        if (ranch.block <= 0 || !ranch.slotsKnown || ranch.harvest.empty())
            return std::nullopt;
        for (const auto& slot : ranch.slots) {
            if (slot.pet.empty()) return std::nullopt;
            addRanchSlot(ranch, slot.index, slot.pet);
        }
    }

    std::unordered_set<std::string> queued;
    for (const auto& guid : *snapshot.hubMembers) {
        if (!queued.insert(guid).second) continue;
        DispatchStep step;
        step.petGuid = guid;
        step.slot = "hub";
        step.exitHubOnly = true;
        steps.push_back(std::move(step));
    }
    // Check the manager slots after the hub exits. A slot that the hub exit
    // already emptied is skipped by the slot read-back before writing.
    for (const auto& ranch : snapshot.ranches)
        addRanchSlot(ranch, 0, ranch.harvest);
    return steps;
}

std::vector<DispatchStep> BuildDispatchSteps(const Snapshot& snapshot) {
    std::vector<DispatchStep> steps;
    if (!snapshot.ok || snapshot.stationed < 0) return steps;
    std::unordered_set<std::string> available;
    for (const auto& pet : snapshot.pets)
        if (!pet.guid.empty()) available.insert(pet.guid);

    std::unordered_set<std::string> plannedHomeWorkers;
    for (const auto& row : snapshot.rows)
        if (row.slot != "pasture" && !row.bestGuid.empty())
            plannedHomeWorkers.insert(row.bestGuid);

    std::unordered_set<std::string> ranchReleased;
    std::unordered_set<std::string> currentReleased;
    std::unordered_set<std::string> targetReleased;
    for (const auto& withdrawal : snapshot.withdrawals) {
        if (withdrawal.buildGuidValue == 0 ||
            !targetReleased.insert(withdrawal.petGuid).second) continue;
        DispatchStep step;
        step.petGuid = withdrawal.petGuid;
        step.buildGuid = withdrawal.buildGuid;
        step.buildGuidValue = withdrawal.buildGuidValue;
        step.slot = withdrawal.slot;
        step.releaseCurrentOnly = true;
        step.leaveVacant = true;
        step.placementIndex = kIndependentWithdrawal;
        steps.push_back(std::move(step));
    }
    std::vector<DispatchStep> ranchReleases;
    std::vector<DispatchStep> workSteps;
    std::vector<DispatchStep> currentReleases;
    std::vector<DispatchStep> currentExits;
    std::vector<DispatchStep> pastureSteps;
    std::vector<const PlanRow*> orderedRows;
    for (const auto& row : snapshot.rows)
        if (row.slot != "pasture") orderedRows.push_back(&row);
    for (const auto& row : snapshot.rows)
        if (row.slot == "pasture") orderedRows.push_back(&row);
    for (const auto* rowPointer : orderedRows) {
        const auto& row = *rowPointer;
        if ((row.slot != "pasture" && row.slot != "ranch-manager") || row.currentGuid.empty() ||
            row.bestGuid.empty() || row.currentGuid == row.bestGuid || SamePastureOutput(row) ||
            ranchReleased.contains(row.currentGuid))
            continue;
        const auto current = std::find_if(snapshot.pets.begin(), snapshot.pets.end(),
            [&](const Pet& pet) { return pet.guid == row.currentGuid; });
        if (current == snapshot.pets.end() || current->status != 6) continue;
        for (const auto& ranch : snapshot.ranches) {
            if (ranch.harvest == row.currentGuid) {
                DispatchStep release;
                release.petGuid = current->guid;
                release.expectedGuid = current->guid;
                release.petName = current->name;
                release.petStatus = current->status;
                release.slot = "ranch-manager";
                release.ranch = true;
                release.ranchBlock = ranch.block;
                release.ranchSlot = 0;
                release.releaseRanch = true;
                release.ranchReleaseOnly = true;
                release.sourceRanchBlock = ranch.block;
                release.sourceRanchSlot = 0;
                ranchReleases.push_back(std::move(release));
                ranchReleased.insert(row.currentGuid);
                break;
            }
            const auto source = std::find_if(ranch.slots.begin(), ranch.slots.end(),
                [&](const RanchSlot& slot) { return slot.pet == row.currentGuid; });
            if (source == ranch.slots.end()) continue;
            DispatchStep release;
            release.petGuid = current->guid;
            release.expectedGuid = current->guid;
            release.petName = current->name;
            release.petStatus = current->status;
            release.slot = "pasture";
            release.ranch = true;
            release.ranchBlock = ranch.block;
            release.ranchSlot = source->index;
            release.releaseRanch = true;
            release.ranchReleaseOnly = true;
            release.sourceRanchBlock = ranch.block;
            release.sourceRanchSlot = source->index;
            ranchReleases.push_back(std::move(release));
            ranchReleased.insert(row.currentGuid);
            break;
        }
    }

    // Reserve the globally matched home workers before consuming any Kibo for
    // grazing. The final request order alone is insufficient because target
    // GUIDs are removed from `available` while this list is being built.
    for (const auto* rowPointer : orderedRows) {
        const auto& row = *rowPointer;
        if (row.preserved || row.labor <= 0 || row.bestGuid.empty() || IsOptimal(row)) continue;
        const bool ranch = row.slot == "ranch-manager" || row.slot == "pasture";
        const bool gather = row.slot == "collect" && HasGatherPlacement(row.buildId);
        const bool crop = row.slot == "plant" || row.slot == "water" || row.slot == "harvest";
        const bool hubOnly = false;
        const bool collect = row.slot == "collect";
        if (!ranch && !gather && !crop && !collect && row.slot != "station" &&
            row.slot != "hatch") continue;
        if (ranch ? row.block <= 0 : row.buildGuidValue == 0) continue;
        const bool replace = !row.currentGuid.empty();
        if (!replace && !row.vacancyConfirmed) continue;
        const std::string& targetGuid = replace ? row.bestGuid : row.fillGuid;
        if (targetGuid.empty() || available.erase(targetGuid) == 0) continue;
        const auto pet = std::find_if(snapshot.pets.begin(), snapshot.pets.end(),
                                      [&](const Pet& item) { return item.guid == targetGuid; });
        if (pet == snapshot.pets.end()) continue;
        const bool releasedFirst = ranchReleased.contains(targetGuid);
        const bool releaseRanch = pet->status == 6 && !releasedFirst;
        if (pet->status != 0 && pet->status != 1 && pet->status != 2 &&
            pet->status != 5 && pet->status != 6 && pet->status != 7) continue;
        int sourceRanchBlock = 0;
        int sourceRanchSlot = 0;
        if (releaseRanch) {
            for (const auto& source : snapshot.ranches) {
                if (source.harvest == targetGuid) {
                    sourceRanchBlock = source.block;
                    sourceRanchSlot = 0;
                    break;
                }
                const auto found = std::find_if(source.slots.begin(), source.slots.end(),
                    [&](const RanchSlot& slot) { return slot.pet == targetGuid; });
                if (found == source.slots.end()) continue;
                sourceRanchBlock = source.block;
                sourceRanchSlot = found->index;
                break;
            }
            if (sourceRanchBlock <= 0) continue;
        }
        const bool releaseTarget = row.slot != "pasture" &&
                                   (pet->status == 1 || pet->status == 2 || pet->status == 5);
        if (releaseTarget && targetReleased.insert(targetGuid).second) {
            DispatchStep exit;
            exit.petGuid = targetGuid;
            exit.petName = pet->name;
            exit.petStatus = pet->status;
            exit.slot = row.slot;
            exit.buildGuid = row.buildGuid;
            exit.buildGuidValue = row.buildGuidValue;
            exit.exitHubOnly = true;
            currentExits.push_back(std::move(exit));
        }
        DispatchStep step;
        step.petGuid = targetGuid;
        step.expectedGuid = row.currentGuid;
        step.petName = row.bestName;
        step.homeLimit = snapshot.limit;
        step.buildGuid = row.buildGuid;
        step.buildGuidValue = row.buildGuidValue;
        step.labor = row.labor;
        step.petStatus = (releasedFirst || targetReleased.contains(targetGuid)) ? 0 : pet->status;
        step.slot = row.slot;
        step.buildName = row.buildName;
        step.ranch = ranch;
        step.gather = gather;
        step.crop = crop;
        step.hubOnly = hubOnly;
        step.releaseRanch = releaseRanch;
        step.sourceRanchBlock = sourceRanchBlock;
        step.sourceRanchSlot = sourceRanchSlot;
        step.ranchSlot = row.ranchSlot;
        step.preserveRanch = snapshot.preserveRanch;
        step.ranchBlock = row.block;
        step.replace = replace;
        step.cropLabor = row.slot == "plant" ? 1001 : row.slot == "water" ? 1002
                        : row.slot == "harvest" ? 1003 : 0;
        if (ranch && row.ranchSlot == 0) step.buildGuidValue = static_cast<unsigned>(row.block);
        if (replace && !ranch &&
            currentReleased.insert(row.currentGuid).second) {
            const auto old = std::find_if(snapshot.pets.begin(), snapshot.pets.end(),
                [&](const Pet& item) { return item.guid == row.currentGuid; });
            if (old != snapshot.pets.end() &&
                (old->status == 1 || old->status == 2 || old->status == 5)) {
                DispatchStep releaseCurrent;
                releaseCurrent.petGuid = old->guid;
                releaseCurrent.expectedGuid = old->guid;
                releaseCurrent.petName = old->name;
                releaseCurrent.homeLimit = snapshot.limit;
                releaseCurrent.buildGuid = row.buildGuid;
                releaseCurrent.buildGuidValue = row.buildGuidValue;
                releaseCurrent.petStatus = old->status;
                releaseCurrent.slot = row.slot;
                releaseCurrent.buildName = row.buildName;
                releaseCurrent.crop = crop;
                releaseCurrent.releaseCurrentOnly = true;
                currentReleases.push_back(std::move(releaseCurrent));
            } else if (old != snapshot.pets.end() && old->status == 7 &&
                       !plannedHomeWorkers.contains(old->guid)) {
                DispatchStep exit;
                exit.petGuid = old->guid;
                exit.petName = old->name;
                exit.petStatus = 7;
                exit.slot = row.slot;
                exit.buildGuid = row.buildGuid;
                exit.buildGuidValue = row.buildGuidValue;
                exit.exitHubOnly = true;
                currentExits.push_back(std::move(exit));
            }
        }
        if (ranch && row.ranchSlot > 0)
            pastureSteps.push_back(std::move(step));
        else
            workSteps.push_back(std::move(step));
    }
    // A swap can identify the same Kibo as both an old occupant and an
    // incoming worker. The source-slot withdrawal already verifies storage.
    std::erase_if(currentExits, [&](const DispatchStep& exit) {
        return std::any_of(currentReleases.begin(), currentReleases.end(),
                           [&](const DispatchStep& release) { return release.petGuid == exit.petGuid; });
    });
    const auto releaseUnplanned = [&](auto& releases) {
        for (auto& release : releases) {
            if (release.petGuid.empty() || plannedHomeWorkers.contains(release.petGuid)) continue;
            release.placementIndex = kIndependentWithdrawal;
            steps.push_back(std::move(release));
            release.petGuid.clear();
        }
    };
    // Earlier warehouse placements may consume capacity even when the hub
    // starts below its limit.
    releaseUnplanned(currentReleases);
    releaseUnplanned(currentExits);
    auto appendPlacement = [&](DispatchStep& place) {
        const auto firstRelease = steps.size();
        const auto appendReleases = [&](auto& releases) {
            for (auto& release : releases) {
                if (release.petGuid.empty() ||
                    (release.petGuid != place.petGuid && release.petGuid != place.expectedGuid))
                    continue;
                steps.push_back(std::move(release));
                release.petGuid.clear();
            }
        };
        appendReleases(ranchReleases);
        appendReleases(currentReleases);
        appendReleases(currentExits);
        for (auto index = firstRelease; index < steps.size(); ++index)
            steps[index].placementIndex = steps.size();
        steps.push_back(std::move(place));
    };
    for (auto& work : workSteps) appendPlacement(work);
    for (auto& pasture : pastureSteps) appendPlacement(pasture);
    return steps;
}

bool Dispatch(const CabbirdIl2CppApiV1& api, const DispatchStep& step,
              std::string& output, std::string& error) {
    if (!ValidGuid(step.petGuid) || step.buildGuidValue == 0) {
        error = "step";
        return false;
    }
    // Argument shape taken from the client, not from the metadata types. The
    // callback that ModuleStationInfo.OpenStationPage hands to PageStationReplace
    // calls PetManager.ReqPetStation as
    // (pet_guid, type, build_guid, source_build, out_hub, callback). The regular
    // facility branch uses type 1, while resource gathering buildings require
    // type 2. build_guid is the building id, source_build is 0, and out_hub is
    // the page bool. ReqPetStation
    // itself has no rejection path: it fills CSPetStationed and sends 0x1984.
    // The existing facility route is also used for the elemental altar and
    // feeding point. HasGatherPlacement identifies the resource stations.
    const std::string call = step.gather
        ? "petMgr:ReqPetStation(petArg, 2, build, 0, false, cb)"
        : "petMgr:ReqPetStation(petArg, 1, build, 0, false, cb)";
    auto script = Expand(kDispatchLua, "{PET}", step.petGuid);
    script = Expand(script, "{BUILD}", Number(step.buildGuidValue));
    script = Expand(script, "{CALL}", call);
    return RunScript(api, script.c_str(), output, error) && ReadReply(output, error, "dispatch");
}

bool Verify(const CabbirdIl2CppApiV1& api, unsigned build, const std::string& petGuid, bool& found,
            bool& vacant, std::string& output, std::string& error) {
    found = vacant = false;
    output.clear();
    if (build == 0 || !ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    std::string script(kBuildingOccupancyLua);
    script += Expand(kVerifyLua, "{BUILD}", Number(build));
    script = Expand(script, "{PET}", petGuid);
    if (!RunScript(api, script.c_str(), output, error)) return false;
    if (!ReadReply(output, error, "verify")) return false;
    found = output.find("\"found\":true") != std::string::npos;
    vacant = output.find("\"vacant\":true") != std::string::npos;
    return true;
}

bool HomeHub(const CabbirdIl2CppApiV1& api, const DispatchStep& step, std::string& output,
             std::string& error) {
    if (!ValidGuid(step.petGuid)) {
        error = "step";
        return false;
    }
    auto script = Expand(kHomeHubLua, "{PET}", step.petGuid);
    script = Expand(script, "{LIMIT}", std::to_string(step.homeLimit));
    return RunScript(api, script.c_str(), output, error) && ReadReply(output, error, "hub");
}

bool HomeExit(const CabbirdIl2CppApiV1& api, const std::string& petGuid,
              std::string& output, std::string& error) {
    if (!ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    const auto script = Expand(kHomeExitLua, "{PET}", petGuid);
    return RunScript(api, script.c_str(), output, error) && ReadReply(output, error, "hub-exit");
}

bool PetStatus(const CabbirdIl2CppApiV1& api, const std::string& petGuid, std::string& output,
               std::string& error) {
    if (!ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    auto script = Expand(kPetStatusLua, "{PET}", petGuid);
    return RunScript(api, script.c_str(), output, error) && ReadReply(output, error, "hub-status");
}

static bool RunRanchPlacement(const CabbirdIl2CppApiV1& api, unsigned block, int slot,
                              const std::string& petGuid, bool preserveRanch, bool preflightOnly,
                              std::string& output, std::string& error) {
    if (block == 0 || slot < 0 || !ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    auto script = Expand(kRanchPlaceLua, "{BLOCK}", Number(block));
    script = Expand(script, "{SLOT}", std::to_string(slot));
    script = Expand(script, "{PET}", petGuid);
    script = Expand(script, "{PRESERVE_RANCH}", preserveRanch ? "true" : "false");
    script = Expand(script, "{PREFLIGHT_ONLY}", preflightOnly ? "true" : "false");
    return RunScript(api, script.c_str(), output, error) && ReadReply(output, error, "ranch");
}

bool RanchPlace(const CabbirdIl2CppApiV1& api, unsigned block, int slot, const std::string& petGuid,
                std::string& output, std::string& error, bool preserveRanch) {
    return RunRanchPlacement(api, block, slot, petGuid, preserveRanch, false, output, error);
}

bool RanchPlacementPreflight(const CabbirdIl2CppApiV1& api, const DispatchStep& step,
                             std::string& error) {
    std::string output;
    return RunRanchPlacement(api, static_cast<unsigned>(step.ranchBlock), step.ranchSlot,
                             step.petGuid, true, true, output, error);
}

bool RanchVerify(const CabbirdIl2CppApiV1& api, unsigned block, int slot,
                 const std::string& petGuid, bool& found, bool& vacant, std::string& output,
                 std::string& error) {
    found = vacant = false;
    output.clear();
    if (block == 0 || slot < 0 || !ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    auto script = Expand(kRanchVerifyLua, "{BLOCK}", Number(block));
    script = Expand(script, "{SLOT}", std::to_string(slot));
    if (!RunScript(api, script.c_str(), output, error)) return false;
    if (!ReadReply(output, error, "ranch-read")) return false;
    // The script writes the slot list itself, so the exact entry it produces is
    // the receipt: the Kibo must sit on the slot this step targeted.
    const std::string want = slot == 0 ? "\"manager\":\"" + petGuid + "\""
                                       : "{\"i\":" + std::to_string(slot) + ",\"pet\":\"" +
                                             petGuid + "\"}";
    found = output.find(want) != std::string::npos;
    vacant = output.find("\"vacant\":true") != std::string::npos;
    return true;
}

bool CropPlace(const CabbirdIl2CppApiV1& api, const DispatchStep& step, std::string& output,
               std::string& error) {
    output.clear();
    error.clear();
    std::uint64_t petGuid{};
    const auto parsed = std::from_chars(step.petGuid.data(),
                                        step.petGuid.data() + step.petGuid.size(), petGuid);
    std::uint32_t labor = step.slot == "plant" ? 1001
                        : step.slot == "water" ? 1002
                        : step.slot == "harvest" ? 1003 : 0;
    if (parsed.ec != std::errc{} || parsed.ptr != step.petGuid.data() + step.petGuid.size() ||
        petGuid == 0 || step.buildGuidValue == 0 || labor == 0 ||
        step.cropLabor != static_cast<int>(labor)) {
        error = "crop-step";
        return false;
    }

    auto script = Expand(kCropRequestLua, "{BUILD}", Number(step.buildGuidValue));
    script = Expand(script, "{PET}", step.petGuid);
    script = Expand(script, "{LABOR}", std::to_string(labor));
    if (!RunScript(api, script.c_str(), output, error)) return false;
    return ReadReply(output, error, "crop-call");
}

bool CropVerify(const CabbirdIl2CppApiV1& api, unsigned build, std::string_view slot,
                const std::string& petGuid, bool& found, bool& vacant, std::string& output,
                std::string& error) {
    found = vacant = false;
    output.clear();
    if (build == 0 || slot.empty() || !ValidGuid(petGuid)) {
        error = "step";
        return false;
    }
    std::string script(kHomeReadLua);
    script += Expand(kCropVerifyLua, "{BUILD}", Number(build));
    script = Expand(script, "{SLOT}", std::string(slot));
    script = Expand(script, "{PET}", petGuid);
    if (!RunScript(api, script.c_str(), output, error)) return false;
    if (!ReadReply(output, error, "crop-read")) return false;
    found = output.find("\"found\":true") != std::string::npos;
    vacant = output.find("\"vacant\":true") != std::string::npos;
    return true;
}

}  // namespace home_kibo
