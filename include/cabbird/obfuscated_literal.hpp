#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#ifndef CABBIRD_LITERAL_KEY
#define CABBIRD_LITERAL_KEY 0x2545f4914f6cdd1dULL
#endif

namespace cabbird::literal {
namespace detail {

constexpr std::uint64_t Mix(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

template <typename Char, std::size_t N, std::uint64_t Key>
class Encoded final {
public:
    constexpr Encoded(const Char (&text)[N]) noexcept : size_(N) {
        for (std::size_t index = 0; index < N; ++index) {
            data_[index] = static_cast<Char>(text[index] ^ Mask(index));
        }
    }

    [[nodiscard]] std::basic_string<Char> Decode() const {
        std::basic_string<Char> text(size_, Char{});
        for (std::size_t index = 0; index < size_; ++index) {
            text[index] = static_cast<Char>(data_[index] ^ Mask(index));
        }
        if (!text.empty() && text.back() == Char{}) text.pop_back();
        return text;
    }

private:
    static constexpr std::uint64_t Mask(std::size_t index) noexcept {
        return Mix(Key + static_cast<std::uint64_t>(index) * 0x100000001b3ULL);
    }

    std::array<Char, N> data_{};
    std::size_t size_{};
};

}  // namespace detail

template <std::uint64_t Key, std::size_t N>
consteval auto Make(const char (&text)[N]) noexcept {
    return detail::Encoded<char, N, Key>(text);
}

template <std::uint64_t Key, std::size_t N>
consteval auto Make(const wchar_t (&text)[N]) noexcept {
    return detail::Encoded<wchar_t, N, Key>(text);
}

}  // namespace cabbird::literal

#define CABBIRD_TEXT(text)                                                       \
    ([] {                                                                        \
        constexpr auto cabbird_encoded =                                         \
            ::cabbird::literal::Make<CABBIRD_LITERAL_KEY>(text);                 \
        return cabbird_encoded.Decode();                                         \
    }())
