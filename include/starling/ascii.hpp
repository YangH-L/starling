#pragma once
#include <cstddef>
#include <string_view>

namespace starling::ascii {
// Byte operations are deliberately locale independent. Non-ASCII bytes pass
// through unchanged; never feed signed char to the C locale functions.
constexpr char lower(char value) noexcept {
    return value >= 'A' && value <= 'Z'
        ? static_cast<char>(value + ('a' - 'A')) : value;
}
constexpr bool space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\n' ||
           value == '\r' || value == '\v' || value == '\f';
}
// On valid UTF-8 input, return the longest prefix within the byte budget.
constexpr std::size_t utf8_prefix_size(std::string_view text, std::size_t budget) noexcept {
    if (budget >= text.size()) { return text.size(); }
    while (budget > 0 && (static_cast<unsigned char>(text[budget]) & 0xc0U) == 0x80U) {
        --budget;
    }
    return budget;
}
}  // namespace starling::ascii
