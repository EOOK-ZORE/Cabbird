// release_scan.hpp -- the reading of the scan of the release assistant.

#pragma once

#include "release_assist.hpp"

#include <string>
#include <vector>

namespace homeinventory::release {

// Reads the native scan document.
//
// The document contains the owned pets and the authoritative rule tables.
bool ParseScan(const std::string& json, std::vector<Pet>& pets, Tables& tables,
               std::string& error);

// The number of the pets that the scan found.
std::size_t ScanCount(const std::vector<Pet>& pets);

}  // namespace homeinventory::release
