#include "runtime.hpp"
#include <vector>
#include <cstdint>
#pragma once
#include <string>
#include <string_view>
namespace cabbird::plugins::appearance {
class Il2cpp;

} // namespace kibo
namespace cabbird::plugins::appearance::world_dorm {
struct StatusSnapshot {
    bool available{}, active{}, counts_known{};
    unsigned selection_count{}, hero_count{}, background_count{};
    std::string error;
};
// Game thread only; copies the current native catalog and saved selection counts.
StatusSnapshot ReadSnapshot();
bool Initialize(Il2cpp &, std::string &);
bool Owns(std::string_view);
bool Set(std::string_view, double, std::string &);
bool Action(std::string_view, std::string &);
void Tick();
// Render only: consumes a native snapshot and queues Game-owned selection intents.
struct Choice { std::uint32_t item{}; std::string label; };
struct ChoiceRow { int hero{}; std::string label; std::uint32_t selected{}; std::vector<Choice> options; };
std::vector<ChoiceRow> ReadOptions();
void Select(int hero, std::uint32_t item);
bool Stop(std::string &);
bool Available(std::string_view);
std::string Reason(std::string_view);
bool NeedsPacketHook();
bool HandlePacket(ManagedObject *, ManagedObject *, std::string &);
std::string SaveSelections();
bool LoadSelections(std::string_view, std::string &);
// Game-owned legacy bridge. Dorm keys are config IDs; signed remove intents
// remain native until a real owned GUID can be resolved. Export emits {dorm:...}.
bool ValidateSkinRecords(std::string_view, std::string& error);
bool ImportSkinRecords(std::string_view, std::string& error);
bool ExportSkinRecords(std::string& document, std::string& error);
bool ClearSelections(std::string& error);
} // namespace cabbird::plugins::appearance::world_dorm
