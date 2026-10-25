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

/// The planner's decision for one turn.
struct Plan {
    bool reply = false;
    i64 target = 0; ///< message id lilia answers
    /// Whether the target was said to her: "called" (@, quote, her name),
    /// "likely", "group" (to everyone; she answers as one of them), "unsure"
    /// or "no" (to someone else, or to no one; she chips in); empty: not given.
    std::string to_her;
    bool quote = false;
    /// Whether to @ the sender of target when replying (reply tool).
    bool at = false;
    ReplyStyle style = ReplyStyle::SHORT;
    std::string intent;
    /// What she says, when the planner writes it (`model.planner_writes`);
    /// empty: the writer writes from `intent`.
    std::string text;
    /// What the picture in the target shows, in the planner's words; the
    /// writer always gets it (it may not see, or see well).
    std::string picture;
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
    /// What the planner wrote before its tool calls (its view of the chat);
    /// logged, never shown to the writer.
    std::string analysis;
};

/// Where the chat is ("这是 QQ 群「…」。她在这里的名字是…"); stable, so it
/// may lead a cached prefix.
std::string chat_place(const ChatInfo &info);

/// "现在是 2026-10-03 21:05（UTC+8）。": changes every call, so it goes last.
std::string clock_line(i64 now, i32 utc_offset_minutes);

/// The planner.md rules about search_history and look_up_person; empty when
/// both are off.
std::string memory_rule(bool history, bool people);

/// The planner.md rule about web_search; empty when it is off.
std::string_view search_rule(bool enabled);

/// The planner.md rule about stickers; empty when she has none to send.
std::string_view sticker_rule(bool enabled);

/// What she knows about one person, for the writer.
struct KnownPerson {
    std::string name;
    std::string facts; ///< "对芒果过敏；住在杭州"
};

struct WriterInput {
    std::string persona;
    std::string rules; ///< writer.md, its situation filled in
    ChatInfo info;
    std::vector<store::StoredMessage> recent;
    store::StoredMessage target;
    /// Its intent reaches the writer, "#row" numbers replaced by
    /// the lines they stand for. Its analysis does not: that is decision talk
    /// (MaiBot stopped passing it on, 908dfa6e).
    Plan plan;
    i64 now = 0;
    i32 utc_offset_minutes = 480;
    usize log_bytes = 12'000;
    /// Facts from the search step; the writer picks one point from them.
    std::string reference;
    /// Slang meanings for terms in recent lines.
    std::string jargon;
    /// Learned patterns the selector picked for this reply, "当X时，可以Y".
    std::vector<std::string> habits;
    /// Older chat this turn brought back: the recalled summary and what
    /// search_history found.
    std::string remembered;
    /// The newest window summary: what just scrolled out of the log above.
    std::string earlier;
    /// The person she answers, then anyone the planner looked up this turn.
    std::vector<KnownPerson> known;
    /// What she has said about herself before ("- [MM-DD] 她……"), to stay
    /// consistent with.
    std::string self_notes;
    /// Why she is only now answering (just woke up, was busy); empty usually.
    std::string presence;
    /// Dynamic runtime state snapshot from inspect_self, empty when not queried.
    std::string self_state;
    /// What she already said to this same target, when she answers it again.
    std::string previous_reply;
    /// The target's pictures, for a writer that can see (model.writer_vision).
    std::vector<provider::ImagePart> pictures;
};

/// search_web when no engine found anything: one call with only the
/// provider-hosted web_search tool, asked to summarise what it finds about
/// `query`.
provider::History build_search_history(std::string_view query, i64 now, i32 utc_offset_minutes);

/// search_web: the pages the engines found about `query`, numbered with
/// their site and date, to be summed up in a few sentences.
provider::History build_digest_history(std::string_view query, const std::vector<search::Hit> &hits, i64 now, i32 utc_offset_minutes);

/// SYSTEM persona and rules; then the chat log as alternating turns (lilia's
/// own lines are assistant turns; the last one ends a cached prefix); then a
/// final user part with where and when, the style and notes, ending with a
/// note that it is her turn to answer `target`.
provider::History build_writer_history(const WriterInput &input);

/// "[HH:MM] name(qq): text", with "(她自己)" marking lilia's own lines (the
/// planner is told it is not her); notices as "[HH:MM] （群通知）text".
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

/// Unix seconds of the most recent local midnight.
i64 local_day_start(i64 unix_seconds, i32 utc_offset_minutes);

/// Replaces every "{key}" with its value.
std::string fill_template(std::string_view text, const std::vector<std::pair<std::string_view, std::string_view>> &values);

/// Removes Markdown that QQ shows literally: heading markers and **bold**.
std::string strip_markdown(std::string_view text);

/// Removes bracketed asides containing CJK text ("（笑" stays without a
/// closing bracket) and turns "——" into a comma.
std::string strip_asides(std::string_view text);

/// Cleans a model answer for QQ: trims, drops a leading speaker label the
/// model may copy from the log format, strips Markdown and bounds the length.
std::string clean_reply(std::string_view text, const ChatInfo &info, const std::vector<std::string> &aliases, usize max_bytes);

/// The writer sometimes continues the transcript ("昵称: 内容") instead of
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

/// A writer answer made fit to send, and what had to change: "transcript",
/// "label", "mention", "markdown", "aside", "bytes", "length", "emoji".
struct Repaired {
    std::string text;
    std::vector<std::string_view> repairs;
};

/// Every fix a writer answer gets before it is sent, in order:
/// strip_transcript, a leading speaker label and typed mention, Markdown,
/// asides, then the byte, length and emoji bounds. Trimming alone is no repair.
Repaired repair_reply(std::string_view raw, const std::vector<store::StoredMessage> &recent, const ChatInfo &info,
                      const std::vector<std::string> &aliases, const ReplyLimits &limits);

} // namespace lilia::chat
