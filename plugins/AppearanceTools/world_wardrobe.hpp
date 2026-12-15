#include "runtime.hpp"
#include <vector>
#include <cstdint>
#pragma once
#include <string>
#include <string_view>
namespace cabbird::plugins::appearance { class Il2cpp;  }
namespace cabbird::plugins::appearance::world_wardrobe {
struct StatusSnapshot {
    bool available{}, active{}, counts_known{};
    unsigned selection_count{}, clothing_count{}, unlocked_count{};
    std::string error;
};
// Game thread only; reads local selection and the active player's managed wardrobe.
StatusSnapshot ReadSnapshot();
bool Initialize(Il2cpp&, std::string& error);
bool Owns(std::string_view key);
bool Set(std::string_view key, double value, std::string& error);
bool Action(std::string_view key, std::string& error);
void Tick();
bool Stop(std::string& error);
bool Available(std::string_view key);
std::string Reason(std::string_view key);
bool NeedsPacketHook();
bool HandlePacket(ManagedObject* packet, ManagedObject* proto, std::string& error);
std::string SaveSelections();
bool LoadSelections(std::string_view json, std::string& error);
// Game-owned legacy skins.cfg bridge. Validation is native-only; import keeps
// records pending until metadata/player context is available. Export emits {player:...}.
bool ValidateSkinRecords(std::string_view document, std::string& error);
bool ImportSkinRecords(std::string_view document, std::string& error);
bool ExportSkinRecords(std::string& document, std::string& error);
bool ClearSelections(std::string& error);
}
