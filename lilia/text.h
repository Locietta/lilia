#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include <lighter/encoding/utf8.h>
#include <lighter/types.hpp>

namespace lilia {

inline std::string bounded_utf8(std::string_view text, lighter::types::usize maximum_bytes) {
    auto result = lighter::encoding::utf8::sanitize(text);
    if (result.size() <= maximum_bytes) return result;
    const auto complete = lighter::encoding::utf8::complete_prefix_len(std::string_view(result).substr(0, maximum_bytes));
    result.resize(complete);
    return result;
}

/// Byte length of the prefix of valid UTF-8 `text` covering at most `maximum_chars` code points.
inline lighter::types::usize utf8_prefix_bytes(std::string_view text, lighter::types::usize maximum_chars) {
    using lighter::types::u8;
    using lighter::types::usize;
    usize count = 0;
    usize i = 0;
    while (i < text.size()) {
        if ((static_cast<u8>(text[i]) & 0xC0u) != 0x80u) {
            if (count == maximum_chars) break;
            ++count;
        }
        ++i;
    }
    return i;
}

/// `text` without the ASCII spaces, tabs and line breaks around it.
inline std::string_view trim(std::string_view text) {
    constexpr std::string_view k_space = " \t\r\n";
    const auto first = text.find_first_not_of(k_space);
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(k_space) - first + 1);
}

inline std::string_view trim_trailing_newlines(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

inline std::string_view strip_trailing_slash(std::string_view text) {
    while (!text.empty() && text.back() == '/') text.remove_suffix(1);
    return text;
}

inline std::string to_lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

inline bool equals_ignore_case(std::string_view left, std::string_view right) {
    return std::ranges::equal(left, right, [](char a, char b) {
        const auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
        return lower(a) == lower(b);
    });
}

inline bool is_han(char32_t cp) noexcept { return cp >= U'\u4E00' && cp <= U'\u9FFF'; }

inline void append_utf8(std::string &out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline std::string_view embedded_text(std::span<const std::byte> data) noexcept {
    return {reinterpret_cast<const char *>(data.data()), data.size()};
}

} // namespace lilia
