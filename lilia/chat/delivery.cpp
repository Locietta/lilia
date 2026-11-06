#include "delivery.h"

#include <algorithm>
#include <array>

#include <lilia/learn/segment.h>
#include <lilia/text.h>

namespace lilia::chat {

std::string fit_length(std::string_view text, usize max_code_points) {
    // Whole sentences only: cutting into one leaves her trailing off
    // ("其实我想说的是"), which reads worse than a reply that runs long.
    static constexpr std::array<std::string_view, 6> k_ends{"。", "！", "？", "!", "?", "\n"};
    std::string out;
    usize used = 0;
    usize start = 0;
    for (usize i = 0; i <= text.size();) {
        usize width = 0;
        if (i < text.size()) {
            for (const auto mark : k_ends) {
                if (text.substr(i).starts_with(mark)) {
                    width = mark.size();
                    break;
                }
            }
            if (width == 0) {
                ++i;
                continue;
            }
            // Keep runs like "？？" with their sentence.
            for (bool more = true; more;) {
                more = false;
                for (const auto mark : k_ends) {
                    if (mark != "\n" && text.substr(i + width).starts_with(mark)) {
                        width += mark.size();
                        more = true;
                    }
                }
            }
        }
        const auto sentence = text.substr(start, i + width - start);
        const auto size = count_code_points(sentence);
        if (!out.empty() && used + size > max_code_points) break;
        out += sentence;
        used += size;
        if (i >= text.size() || used >= max_code_points) break;
        i += width;
        start = i;
    }
    while (out.ends_with("\n") || out.ends_with(" ")) out.pop_back();
    return out;
}

std::string fit_budget(std::string_view text, usize max_code_points) {
    const auto chars = learn::utf8_chars(text);
    if (chars.size() <= max_code_points) return std::string(trim(text));
    if (max_code_points == 0) return {};
    usize end = chars[max_code_points - 1].end;
    for (usize i = 0; i < max_code_points; ++i) {
        const auto c = chars[i].cp;
        if (c == U'，' || c == U',' || c == U' ' || c == U'\n') {
            if (!trim(text.substr(0, chars[i].begin)).empty()) end = chars[i].begin;
        } else if (c == U'。' || c == U'！' || c == U'？' || c == U'!' || c == U'?') {
            end = chars[i].end;
        }
    }
    return std::string(trim(text.substr(0, end)));
}

usize count_code_points(std::string_view text) {
    return static_cast<usize>(std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

std::string first_lines(std::string_view text, usize count) {
    std::string out;
    usize kept = 0;
    while (!text.empty() && kept < count) {
        const auto newline = text.find('\n');
        const auto line = trim(text.substr(0, newline));
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        if (line.empty()) continue;
        if (!out.empty()) out += '\n';
        out += line;
        ++kept;
    }
    return out;
}

namespace {

bool is_emoji(char32_t c) { return (c >= 0x1F000 && c <= 0x1FAFF) || c == 0x2764 || c == 0x263A || c == 0x2639; }

} // namespace

std::string strip_emoji(std::string_view text, const std::vector<char32_t> &kept, std::vector<char32_t> &removed) {
    const auto chars = learn::utf8_chars(text);
    std::string out;
    bool dropping = false; // right after a removed emoji: its selectors and joiners go too
    for (const auto &c : chars) {
        if (is_emoji(c.cp) && !std::ranges::contains(kept, c.cp)) {
            removed.push_back(c.cp);
            dropping = true;
            continue;
        }
        if (dropping && (c.cp == 0xFE0F || c.cp == 0x200D)) continue;
        dropping = false;
        out += text.substr(c.begin, c.end - c.begin);
    }
    if (removed.empty()) return std::string(text);
    // Tidy the gaps an emoji leaves ("好耶 😂 真的" -> "好耶 真的").
    std::string tidy;
    for (const char ch : out) {
        if (ch == ' ' && (tidy.empty() || tidy.back() == ' ' || tidy.back() == '\n')) continue;
        if (ch == '\n' && !tidy.empty() && tidy.back() == ' ') tidy.pop_back();
        tidy += ch;
    }
    while (!tidy.empty() && (tidy.back() == ' ' || tidy.back() == '\n')) tidy.pop_back();
    return tidy;
}

std::vector<char32_t> emoji_in(const std::vector<std::string> &texts) {
    std::vector<char32_t> found;
    for (const auto &text : texts) {
        for (const auto &c : learn::utf8_chars(text)) {
            if (is_emoji(c.cp) && !std::ranges::contains(found, c.cp)) found.push_back(c.cp);
        }
    }
    return found;
}

std::string tighten_spacing(std::string_view text) {
    const auto chars = learn::utf8_chars(text);
    // "+" and "#" end words like C++ and C#.
    const auto latin = [](char32_t c) {
        return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z') || (c >= U'0' && c <= U'9') || c == U'+' || c == U'#';
    };
    const auto wide = [](char32_t c) { return c >= 0x2E80; }; // CJK and full-width punctuation
    std::string out;
    for (usize i = 0; i < chars.size(); ++i) {
        if (chars[i].cp == U' ' && i > 0 && i + 1 < chars.size()) {
            const auto prev = chars[i - 1].cp;
            const auto next = chars[i + 1].cp;
            if ((wide(prev) && latin(next)) || (latin(prev) && wide(next))) continue;
        }
        out += text.substr(chars[i].begin, chars[i].end - chars[i].begin);
    }
    return out;
}

std::chrono::milliseconds typing_delay(std::string_view bubble, double speed) {
    if (speed <= 0) return std::chrono::milliseconds(0);
    const auto chars = learn::utf8_chars(bubble);
    const auto han = [](char32_t c) { return c >= 0x4E00 && c <= 0x9FFF; };
    const auto han_count = std::ranges::count_if(chars, [&](const learn::Utf8Char &c) { return han(c.cp); });
    double seconds = 0;
    if (han_count == 1 && count_code_points(trim(bubble)) == 1) {
        seconds = 0.3 * 3 + 0.3;
    } else {
        for (const auto &c : chars) seconds += han(c.cp) ? 0.3 : 0.15;
    }
    return std::chrono::milliseconds(static_cast<i64>(seconds / speed * 1000));
}

std::chrono::milliseconds typing_wait(std::string_view bubble, double speed, std::chrono::steady_clock::time_point started,
                                      std::chrono::steady_clock::time_point now) {
    using namespace std::chrono;
    return std::clamp(typing_delay(bubble, speed) - duration_cast<milliseconds>(now - started), milliseconds(0), milliseconds(6000));
}

} // namespace lilia::chat
