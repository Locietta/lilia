#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/types.hpp>

namespace lilia::chat {

using namespace lighter::types;

/// One outgoing bubble, with optional typo correction quoting its predecessor.
struct Segment {
    std::string text;
    std::string separator;
    bool quote_previous = false;
    std::string clean_text; ///< Pre-typo bubble; empty for correction-only bubbles.
    bool operator==(const Segment &) const = default;
};

/// Removes the spaces models put between Chinese and Latin letters or digits
/// ("PK 输了" -> "PK输了"); people rarely type them.
std::string tighten_spacing(std::string_view text);

/// The first `count` non-blank lines of `text`. Each line is a complete
/// message, so this drops add-on messages without cutting anything short.
std::string first_lines(std::string_view text, usize count);

/// Keeps whole sentences (ending in "。！？!?" or a newline) from the start of
/// `text` while they fit in `max_code_points`. A sentence is never cut: the
/// first one is kept even when it alone is longer. This is a safety net
/// behind the style budget in the prompt, not a way to shorten replies.
std::string fit_length(std::string_view text, usize max_code_points);

/// Strict casual budget: cut at the last comma, space or sentence end that fits,
/// or at a UTF-8 character boundary when no separator fits.
std::string fit_budget(std::string_view text, usize max_code_points);

/// Characters (UTF-8 code points) in `text`.
usize count_code_points(std::string_view text);

/// Pictographic emoji in `text` (with their variation selectors and
/// joiners), except those in `kept`; each removed one is appended to
/// `removed`. People in QQ groups rarely type emoji unless one is a meme of
/// its own, while models sprinkle them.
std::string strip_emoji(std::string_view text, const std::vector<char32_t> &kept, std::vector<char32_t> &removed);

/// Emoji appearing in `texts` (e.g. learned expressions): the ones people
/// actually use.
std::vector<char32_t> emoji_in(const std::vector<std::string> &texts);

/// MaiBot's calculate_typing_time, the pause before the second and later
/// messages of a reply: 0.3s per Han character and 0.15s per other
/// character (1.2s for a lone Han character), divided by `speed`; 0 for
/// speed 0.
std::chrono::milliseconds typing_delay(std::string_view bubble, double speed);

/// Remaining typing time, capped at six seconds; callers supply the clock.
std::chrono::milliseconds typing_wait(std::string_view bubble, double speed, std::chrono::steady_clock::time_point started,
                                      std::chrono::steady_clock::time_point now);

} // namespace lilia::chat
