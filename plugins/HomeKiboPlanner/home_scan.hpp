#pragma once

#include "cabbird/sdk/services/il2cpp.h"

#include <string>

namespace home_kibo {
// Game domain only: runs the scan script through the game Lua manager.
bool Scan(const CabbirdIl2CppApiV1& api, std::string& output, std::string& error);
// Game domain only: runs one Lua source through the game Lua manager. The
// dispatch and verify scripts are parameterised, so they go through here.
bool RunScript(const CabbirdIl2CppApiV1& api, const char* source, std::string& output,
               std::string& error);
}  // namespace home_kibo
