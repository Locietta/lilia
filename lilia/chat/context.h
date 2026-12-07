#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <lilia/provider/common.h>
#include <lilia/provider/history.h>
#include <lilia/search/search.h>
#include <lilia/store/store.h>

namespace lilia::chat {

struct ChatInfo {
    store::ChatKey chat;
    std::string chat_name; ///< group name, or the peer's nickname in private chats
    std::string name;      ///< lilia's persona name, e.g. 莉莉娅
    std::string self_name; ///< the account's QQ nickname
};

enum struct ReplyStyle {
    SHORT,
    NORMAL,
    LONG,
};

inline std::string_view to_string(ReplyStyle style) noexcept {
    switch (style) {
        case ReplyStyle::SHORT: return "short";
        case ReplyStyle::NORMAL: return "normal";
        case ReplyStyle::LONG: return "long";
    }
    return "short";
}

/// The model's decision for one turn.
struct Plan {
    bool reply = false;
    i64 target = 0;           ///< message id lilia answers
    bool self_target = false; ///< look_up_person targets her rather than a row
    /// Whether the target was said to her: "called" (@, quote, her name),
    /// "likely", "group" (to everyone; she answers as one of them), "unsure"
    /// or "no" (to someone else, or to no one; she chips in); empty: not given.
    std::string to_her;
    bool quote = false;
    /// Whether to @ the sender of target when replying (reply tool).
    bool at = false;
    ReplyStyle style = ReplyStyle::SHORT;
    std::vector<std::string> messages; ///< One QQ bubble per entry.
    /// The send_sticker tool: the sticker to send ("s12").
    std::string sticker;
    /// The wait tool: seconds to wait before looking again (0: not waiting).
    i64 wait = 0;
    /// Decided after she already spoke this turn.
    bool follow_up = false;
    /// The repeat tool: send `target`'s text again as it is (复读).
    bool repeat = false;
    /// The poke tool: poke whoever wrote `target` (or poked her, for a poke notice).
    bool poke = false;
    /// The react tool: emoji to react with.
    std::string emoji;
    /// The set_reminder tool: in how many minutes, and what for.
    i64 minutes = 0;
    std::string note;
    std::string reason; ///< why she stays silent or waits
    /// What the model wrote before its tool calls (its view of the chat);
    /// retained with the tool calls in the session history.
    std::string analysis;
};

/// Where the chat is ("这是 QQ 群「…」。你是…"); stable, so it
/// may lead a cached prefix.
std::string chat_place(const ChatInfo &info);

/// "现在是 2026-10-03 21:05（UTC+8）。": changes every call, so it goes last.
std::string clock_line(i64 now, i32 utc_offset_minutes);

/// The chat.md rules about search_history, look_up_person, remember, update_fact and forget_fact; empty when both are off.
std::string memory_rule(bool history, bool people);

/// The chat.md rule about search_web; empty when it is off.
std::string_view search_rule(bool enabled);

/// The chat.md rule about stickers (and group-only react when `allow_react`); empty when disabled.
std::string_view sticker_rule(bool enabled, bool allow_react = true);

/// search_web when no engine found anything: one call with only the
/// provider-hosted web_search tool, asked to summarise what it finds about
/// `query`.
provider::History build_search_history(std::string_view query, i64 now, i32 utc_offset_minutes);

/// search_web: the pages the engines found, numbered with their site and
/// date and wrapped in `<untrusted_search_results>` for direct reading by
/// the chat model.
std::string render_search_hits(const std::vector<search::Hit> &hits);

/// "[HH:MM] name(qq): text", with "(你自己)" marking lilia's own lines;
/// notices as "[HH:MM] （群通知）text".
std::string render_line(const store::StoredMessage &message, i32 utc_offset_minutes);

/// The sender's name as stored (card or nickname), else the QQ number.
std::string display_name(const store::StoredMessage &message);

/// Sender names of the notice lines lilia stores (sender_id 0): group
/// notices, and her own reminders coming due.
inline constexpr std::string_view k_notice_sender = "群通知";
inline constexpr std::string_view k_reminder_sender = "提醒";

/// A stored notice ("小明戳了戳莉莉娅", a reminder of hers), not someone's message.
inline bool is_notice(const store::StoredMessage &message) { return !message.from_self && message.sender_id == 0; }

/// "（群通知）" / "（提醒）": what a notice line is, before its text.
std::string notice_label(const store::StoredMessage &message);

/// "[回复 小明: 前二十个字…] " for a message quoting `quoted`, which is named
/// `self_name` when it is hers; "[回复] " when the quoted message is unknown.
std::string quote_prefix(const store::StoredMessage *quoted, std::string_view self_name);

/// A stored text without its quote prefix: only what the sender wrote.
std::string_view without_quote(std::string_view text);

/// "YYYY-MM-DD HH:MM" in the given offset.
std::string format_local_time(i64 unix_seconds, i32 utc_offset_minutes);

/// "HH:MM" in the given offset.
std::string format_local_clock(i64 unix_seconds, i32 utc_offset_minutes);

/// Unix seconds of the most recent local midnight.
i64 local_day_start(i64 unix_seconds, i32 utc_offset_minutes);

/// Replaces every "{key}" with its value.
std::string fill_template(std::string_view text, const std::vector<std::pair<std::string_view, std::string_view>> &values);

/// Escapes structural and control characters for untrusted single-line text.
std::string sanitize_untrusted_text(std::string_view input, usize max_bytes = 300);

/// Escapes structural (`<`, `>`) and control/bidi characters while preserving `\n`
/// for untrusted multi-line logs/snippets wrapped in `<untrusted_...>` tags.
std::string sanitize_untrusted_multiline(std::string_view input, usize max_bytes = 64 * 1024);

/// Up to four concise learned references (empty when none), at most 1600 bytes.
std::string expression_reference(const std::vector<std::string> &expressions);

/// Up to four concise preheated sticker candidates for Round 0 (empty when none).
std::string sticker_reference(const std::vector<store::Sticker> &stickers, i64 now);

/// Removes Markdown that QQ shows literally: heading markers and **bold**.
std::string strip_markdown(std::string_view text);

/// Removes theatrical bracketed asides containing CJK text while preserving
/// common internet banter markers and non-CJK parentheses ("（笑" stays without
/// a closing bracket) and turns "——" into a comma.
std::string strip_asides(std::string_view text);

/// Cleans a model answer for QQ: trims, drops a leading speaker label the
/// model may copy from the log format, strips Markdown and bounds the length.
std::string clean_reply(std::string_view text, const ChatInfo &info, const std::vector<std::string> &aliases, usize max_bytes);

/// The model sometimes continues the transcript ("昵称: 内容") instead of
/// answering. Strips other speakers' labels and a bare "12345:" from reply
/// lines, and drops lines that only repeat a message in `recent`.
std::string strip_transcript(std::string_view text, const std::vector<store::StoredMessage> &recent);

/// Bounds on a reply: bytes for QQ, characters for its style, and the emoji
/// people use (the rest go).
struct ReplyLimits {
    usize max_bytes = 0;
    usize max_code_points = 0;
    std::vector<char32_t> kept_emoji;
    bool keep_asides = false;
};

/// A model answer made fit to send, and what had to change: "transcript",
/// "label", "mention", "markdown", "aside", "bytes", "length", "emoji".
struct Repaired {
    std::string text;
    std::vector<std::string_view> repairs;
};

/// Every fix a model answer gets before it is sent, in order:
/// strip_transcript, a leading speaker label and typed mention, Markdown,
/// asides, then the byte, length and emoji bounds. Trimming alone is no repair.
Repaired repair_reply(std::string_view raw, const std::vector<store::StoredMessage> &recent, const ChatInfo &info,
                      const std::vector<std::string> &aliases, const ReplyLimits &limits);

} // namespace lilia::chat
