// release_scan.hpp -- the reading of the scan of the release assistant.

#pragma once

#include "release_assist.hpp"

#include <string>
#include <vector>

namespace cabbird::plugins::kibo_release {

// Reads what the script of the scan gave back.
//
// The script gives the pets of the warehouse and the tables the rules need.
bool ParseScan(const std::string& json, std::vector<Pet>& pets, Tables& tables,
               std::string& playerUid, std::string& error);

// The number of the pets that the scan found.
std::size_t ScanCount(const std::vector<Pet>& pets);

}  // namespace cabbird::plugins::kibo_release
