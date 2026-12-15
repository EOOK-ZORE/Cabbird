#include "runtime.hpp"
#pragma once
#include <string>
#include <cstdint>
#include <string_view>
namespace cabbird::plugins::appearance { class Il2cpp;   }
namespace cabbird::plugins::appearance::world {
// All calls, including availability queries, run on the bound Game thread.
bool Initialize(Il2cpp& api, std::string& error);
bool Set(std::string_view key, double value, std::string& error);
bool Action(std::string_view key, std::string& error);
void Tick();
bool Stop(std::string& error);
bool Available(std::string_view key);
std::string Reason(std::string_view key);
std::string SaveSelections();
// Capture on the Game thread; the returned JSON contains only native values.
// Actual unique pet-skin catalog count; unknown counts are omitted.
std::string SkinSnapshot();
// Current hero store, original owned GUID snapshot, and injected virtual records.
std::string HeroSnapshot();
// Game-thread bridge to the native kibo.skins.cfg document; performs no IO.
bool ExportSkinRecords(std::string& document, std::string& error);
bool ImportSkinRecords(std::string_view document, std::string& error);
bool LoadSelections(std::string_view json, std::string& error);
bool CompletePacket(ManagedObject* packet, ManagedObject* response, int code, std::string& error);
std::uint32_t ResolveHeroConfigId(std::uint64_t guid, std::string& error);
}
