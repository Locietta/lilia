#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/chat/pictures.h>
#include <lilia/config.h>
#include <lilia/error.h>
#include <lilia/provider/history.h>
#include <lilia/provider/provider.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/store/store.h>

namespace lilia::memory {

// Long-term memory, part one: searchable history of the allowed chats.
// Consecutive messages are grouped into small chunks; a search ranks a
// chat's chunks and summaries by meaning and by keywords (retrieval/), the
// newer a little higher.

struct Hit {
    store::MemoryChunk chunk;
    double score = 0; ///< similarity to the query
};

/// Splits messages (oldest first) into chunks of at most `size`, starting a
/// new chunk at gaps of `gap_seconds`. The last group is complete only when
/// it is full or older than `gap_seconds` at `now`; incomplete groups are
/// left for later and not returned.
std::vector<std::vector<store::StoredMessage>> complete_chunks(const std::vector<store::StoredMessage> &messages, usize size,
                                                               i64 gap_seconds, i64 now);

/// "[10-05 21:03] 名字: 内容" lines, the stored and displayed form.
std::string display_text(const std::vector<store::StoredMessage> &messages, std::string_view self_name, i32 utc_offset_minutes);

/// "名字: 内容" lines without times, the embedded form.
std::string embed_text(const std::vector<store::StoredMessage> &messages, std::string_view self_name);

/// Recent chat context formatted for recall and "none"-mode shared queries.
std::string recent_recall_query(const std::vector<store::StoredMessage> &log, std::string_view self_name, usize recall_messages);

/// Search results as the model see them.
std::string render_hits(const std::vector<Hit> &hits);

struct FactRequest {
    provider::History history;
    std::vector<provider::ToolDefinition> tools;
};

/// "对芒果过敏；住在杭州": facts about TA, newest first, joined.
/// When `utc_offset_minutes` is given, facts with `time > 0` get a "[MM-DD] "
/// prefix in that offset.
std::string render_facts(const std::vector<store::PersonFact> &facts, bool with_ids = false,
                         std::optional<i32> utc_offset_minutes = std::nullopt);

// Window summaries preserve departing context; legacy rolling summaries remain searchable.

/// Window summaries shown ahead of the model's log; older ones are found
/// through search_history (and recall).
inline constexpr usize k_earlier_summaries = 3;

struct SummaryResult {
    std::string summary;
    std::vector<std::string> cues;
};

/// A recalled summary's start time and its matched cue (at most 20 code points).
struct RecallCue {
    i64 start_time = 0;
    std::string cue;
};

/// A short, local-time pointer to a recalled summary for the turn tail.
std::string render_recall_hint(const RecallCue &recall, i32 utc_offset_minutes);

/// `previous` (oldest first) are shown for context only; `rounds` are her own
/// thoughts and actions about the lines (chat::render_rounds), when given;
/// `pictures` are the lines' pictures in order (models see photos themselves).
FactRequest build_summary_request(std::string_view prompt, const std::vector<store::ChatSummary> &previous, std::string_view lines,
                                  std::string_view rounds = {}, const std::vector<provider::ImagePart> &pictures = {},
                                  const std::vector<std::string> &picture_notes = {});

/// Reads record_summary; nullopt when the tool was not called. An empty
/// summary is a valid "nothing new" answer.
std::optional<SummaryResult> parse_summary(const std::vector<provider::OutputItem> &items);

/// "[10-05 21:00 至 22:30 的聊天摘要] ..." as a rankable chunk.
store::MemoryChunk summary_chunk(const store::ChatSummary &summary, i32 utc_offset_minutes);

/// What a summary is found by: the summary, then each recall cue.
std::vector<std::string> summary_texts(const store::ChatSummary &summary);

/// Everything memory embeds (chunks, summaries and their cues, facts), for
/// the startup backfill.
std::vector<std::string> embedded_texts(store::Store &store);

struct Memory {
    Memory(const MemoryConfig &config, std::string self_name, i32 utc_offset_minutes, store::Store &store, retrieval::Retriever &retriever);

    /// Chunks and embeds the messages of `chat` not covered yet (the whole
    /// history the first time). Calls for a chat while one runs are merged.
    lighter::Task<> index(store::ChatKey chat);

    /// The best chunks of `chat` for `query`.
    lighter::Task<std::vector<Hit>> search(store::ChatKey chat, std::string query);

    /// Stores `fact` unless the person already has one meaning the same
    /// (same text, or cosine >= the duplicate threshold). True if stored.
    /// `replace`: a close match is replaced instead (her own facts change:
    /// "还没看" becomes "看完了").
    lighter::Task<bool> remember(store::PersonFact fact, bool replace = false);

    /// Whether an exact copy of `fact_text` already exists in the same
    /// public/private scope as `chat`.
    bool has_scoped_fact(i64 person_id, const store::ChatKey &chat, std::string_view fact_text);

    /// Number of this person's facts visible in `chat`, without retrieval.
    usize visible_fact_count(i64 person_id, const store::ChatKey &chat);

    /// Concise visible facts for the newest distinct speakers in `rows`
    /// (excluding `self_id` and notices), bounded by speaker count, facts per
    /// speaker and total UTF-8 bytes; empty when none. When `shown_counts` is
    /// given, records how many facts were actually rendered for each speaker.
    std::string active_speaker_briefs(const store::ChatKey &chat, const std::vector<store::StoredMessage> &rows, i64 self_id,
                                      usize max_speakers = 4, usize facts_per_speaker = 2, usize max_bytes = 600,
                                      std::map<i64, usize> *shown_counts = nullptr);

    /// Concise recent visible facts about herself (stored under `self_id`)
    /// without retrieval, bounded by fact count and total UTF-8 bytes; each
    /// line carries `[f<id>]` and `[MM-DD]` when present; empty when none.
    std::string self_briefs(const store::ChatKey &chat, i64 self_id, usize max_facts = 3, usize max_bytes = 240);

    /// What she has said about herself (facts stored under `self_id`) that can
    /// be shown in `chat` (private-chat facts stay in their own private chat) and
    /// bear on `context`: the `limit` closest plus the newest few, oldest
    /// first, each "- [f<id>] [MM-DD] …" (omitting `[MM-DD]` when undated);
    /// empty when there is none.
    lighter::Task<std::string> self_notes(i64 self_id, store::ChatKey chat, std::string context, usize limit);

    /// Facts about `person_id` that can be shown in `chat` (private-chat facts stay
    /// in their own private chat), up to `limit`: the newest few plus the closest
    /// to `context` when there are more, rendered with render_facts().
    lighter::Task<std::string> person_notes(i64 person_id, store::ChatKey chat, std::string context, usize limit);

    /// Before (or once) the model's window of `chat` moves past
    /// `through_row`: one window summary of the lines up to it that no window
    /// summary covers yet, at most the newest `span`, with `rounds`: what she
    /// thought and did about them (chat::render_rounds). One runs per chat at
    /// a time; a call meanwhile is done after it. Needs `summarizer`.
    lighter::Task<> summarize_window(store::ChatKey chat, i64 through_row, usize span, std::string rounds = {});

    /// The newest `count` window summaries, oldest first, one
    /// "[MM-DD HH:MM 至 MM-DD HH:MM] summary" line each; empty when none.
    std::string earlier(const store::ChatKey &chat, usize count = k_earlier_summaries);

    /// A cue for a window summary matching the last few messages of `log`,
    /// among the older ones earlier() leaves out; nullopt when none matches.
    lighter::Task<std::optional<RecallCue>> recall(store::ChatKey chat, std::vector<store::StoredMessage> log);

    std::move_only_function<i64()> now;
    const MemoryConfig &config;
    std::string self_name;
    i32 utc_offset_minutes;
    store::Store &store;
    retrieval::Retriever &retriever;
    /// Writes summaries; null leaves summarizing off.
    std::optional<provider::Provider> summarizer;
    std::string summarizer_model;
    /// Where the media archive is, so summaries see the chats' pictures.
    std::filesystem::path data_dir;
    chat::PictureCache pictures;
    std::vector<store::ChatKey> indexing;  ///< chats with an index() running
    std::vector<store::ChatKey> again;     ///< asked again while running
    std::vector<store::ChatKey> windowing; ///< chats with a summarize_window() running
    /// What calls meanwhile asked for: the furthest row, their rounds.
    std::map<store::ChatKey, std::pair<i64, std::string>> rewindow;

private:
    /// One summary call over `messages` (oldest first, at least one), stored
    /// as `kind` and embedded; false when the call failed.
    lighter::Task<bool> write_summary(store::ChatKey chat, std::string_view kind, std::string_view prompt,
                                      std::vector<store::ChatSummary> previous, std::vector<store::StoredMessage> messages,
                                      std::string rounds = {});

    /// Window summaries of `chat` with something in them, oldest first.
    std::vector<store::ChatSummary> window_summaries(const store::ChatKey &chat);
};

} // namespace lilia::memory
