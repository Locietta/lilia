#pragma once

#include <deque>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/chat/addressee.h>
#include <lilia/chat/context.h>
#include <lilia/provider/common.h>
#include <lilia/provider/history.h>
#include <lilia/store/store.h>

namespace lilia::chat {

// The model's history of one chat, the way MaiBot's model keeps one: the
// chat's lines (stored rows after the window's anchor) interleaved with the
// model's own rounds (its analysis, its tool calls and their results). Each
// round renders it again; between trims it only grows, so consecutive calls
// share a cacheable prefix and the model always sees what it thought and did
// before.

/// One model round as it stays in the chat's history.
struct TurnRecord {
    i64 after_row = 0; ///< the newest row the round's request showed
    u64 cycle = 0;     ///< the turn it belongs to
    /// Its analysis text and tool call(s); the text goes when the record is
    /// folded at a trim.
    std::vector<provider::OutputItem> output;
    /// One result per tool call, in call order.
    std::vector<ToolOutcome> outcomes;
    /// Extra parts a tool returned besides its text receipt (search_history
    /// images, for example). They follow the outcomes in the same user turn.
    std::vector<provider::Part> extra;
};

/// What pictures one line contributes to the model's view.
struct PictureAttachments {
    std::vector<provider::ImagePart> parts;
    /// Text placed before each picture; same size as `parts`, empty for a
    /// static one. A note belongs to its own image, not the whole line.
    std::vector<std::string> notes;
};

/// The pictures models are shown, by row (chat/pictures.h).
using Pictures = std::map<i64, PictureAttachments>;

/// What the model is told per round and never kept: the newest lines,
/// notes, facts about the new messages, the time.
struct TurnTail {
    i64 first_new_row = 0;          ///< 0: nothing new since it last looked
    std::vector<std::string> facts; ///< "#18345 提到了她的名字", a poke, 复读
    std::string presence;           ///< just woke up, was busy, back online
    std::string reminders;          ///< her pending reminders here (render_reminders)
    std::string caller_hint;        ///< count of facts about whoever called her
    std::string self_hint;          ///< count of her own visible facts
    std::string jargon;             ///< slang terms in the recent lines
    std::string recall_hint;        ///< pointer to an older matching window summary
    i64 now = 0;
    i32 utc_offset_minutes = 480;
};

/// "#18345 [21:05] 小明(20001)→小红: [回复 #18340 小红: …] 内容": a line of the
/// model's history, with whom it is explicitly said to (`edges`, when
/// known). The number is the row id, stable for as long as the line is shown.
std::string session_line(const store::StoredMessage &message, i32 utc_offset_minutes, const LineEdges *edges = nullptr);

/// The model request: the system prompt, then `rows` and `records` merged
/// by row (a record closes the lines before it; its results open the next
/// user message, followed by the lines that came after), the last line ending
/// a cached prefix, then `tail` as a final part. `edges` are the rows'
/// (aligned with them; empty: none shown). `earlier`, the summaries of what
/// scrolled out of the window (memory::render_earlier), leads the log. A
/// row's `pictures` come right before its line.
provider::History render_session(std::string_view prompt, const ChatInfo &info, const std::vector<store::StoredMessage> &rows,
                                 const std::deque<TurnRecord> &records, const TurnTail &tail, const std::vector<LineEdges> &edges = {},
                                 std::string_view earlier = {}, const Pictures &pictures = {});

/// After the window's anchor moved to `anchor_row`: records about lines no
/// longer shown go, and all but the newest `keep_cycles` turns lose their
/// analysis text (their tool calls and results stay).
void trim_records(std::deque<TurnRecord> &records, i64 anchor_row, usize keep_cycles);

/// The rounds about lines up to `through_row`, for the window summary of
/// those lines: "- 看到 #812 时：analysis → result；result" lines, cut short;
/// empty when there are none. Only she knows them; the summary keeps what
/// she meant and promised.
std::string render_rounds(const std::deque<TurnRecord> &records, i64 through_row);

/// After a restart: the logged rounds (planner_turns, oldest first) about
/// `rows` (after `anchor_row`, up to the newest of them), as records again. Each is its analysis
/// with what it did noted after it ("当时：reply #812"); the calls themselves
/// are not restored. Turns are numbered 1, 2, ... in order.
std::deque<TurnRecord> restore_records(const std::vector<store::PlannerTurn> &turns, const std::vector<store::StoredMessage> &rows,
                                       i64 anchor_row);

/// Which model tools a chat offers.
struct TurnToolSet {
    bool memory = false;      ///< search_history
    bool people = false;      ///< look_up_person
    bool web = false;         ///< search_web
    bool stickers = false;    ///< find_sticker and send_sticker
    bool poke = false;        ///< poke (groups only)
    bool expressions = false; ///< find_expressions
    bool react = false;       ///< react (groups only)
    bool onebot = false;      ///< read-only OneBot actions and recall_own_message
    bool facts = false;       ///< remember, update_fact, forget_fact
    bool jargon = false;      ///< look_up_term
};

/// "r3 10-24 21:40「喊大家打游戏」" lines for the tail; empty when none.
std::string render_reminders(const std::vector<store::Reminder> &reminders, i32 utc_offset_minutes);

/// "r3" or "3" -> 3; nullopt when it is not a reminder number.
std::optional<i64> parse_reminder(std::string_view text);

/// Built-in tools reached through call_tool, filtered by this chat's capabilities.
std::vector<provider::ToolDefinition> deferred_tools(const TurnToolSet &set);

/// The core tools and the catalog of deferred tools; stable throughout a turn.
std::vector<provider::ToolDefinition> turn_tools(const TurnToolSet &set, std::span<const provider::ToolDefinition> extra_deferred = {});

/// Whether a built-in name is deferred, including tools unavailable in this chat.
bool is_deferred_tool(std::string_view name);

/// Reads the arguments of one model tool call. Targets are "#<row id>"
/// among `rows`; waits are clamped to 1..60 seconds. A call it cannot read (a
/// target not shown, a wait without seconds) gives the receipt telling the
/// model why. A tool with no arguments for a Plan (search_web, or a name that
/// is no tool) reads as an empty Plan.
std::expected<Plan, std::string> parse_call(const provider::ToolCall &call, const std::vector<store::StoredMessage> &rows);

/// parse_call() of the first tool call in `items` (a call it cannot read has
/// its receipt as the reason); no call means silence.
Plan parse_plan(const std::vector<provider::OutputItem> &items, const std::vector<store::StoredMessage> &rows);

} // namespace lilia::chat
