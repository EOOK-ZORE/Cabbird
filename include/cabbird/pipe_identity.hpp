#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace cabbird {

inline std::wstring PipeTokenFromImagePath(std::wstring_view image_path) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const wchar_t character : image_path) {
        std::uint32_t value = static_cast<std::uint32_t>(character);
        if (value >= L'A' && value <= L'Z') value += L'a' - L'A';
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    static constexpr wchar_t kDigits[] = L"0123456789abcdef";
    std::wstring token(8, L'0');
    for (std::size_t index = 0; index < token.size(); ++index) {
        token[token.size() - 1 - index] = kDigits[(hash >> (index * 4)) & 0xfu];
    }
    return token;
}

inline std::wstring BuildDerivedPipeName(
    std::wstring_view image_path, unsigned long process_id) {
    return L"\\\\.\\pipe\\LOCAL\\" + PipeTokenFromImagePath(image_path) + L"-" +
        std::to_wstring(process_id);
}

}  // namespace cabbird
