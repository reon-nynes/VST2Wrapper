#pragma once
#include <cstdint>
#include <string>
namespace nytera { int runHelperServer(const std::wstring& endpoint, const std::string& token, uint32_t hostPid = 0, bool shareArchitecture = false); }
