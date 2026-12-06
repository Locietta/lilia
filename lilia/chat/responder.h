#pragma once

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <lighter/async/runtime/sync.h>
#include <lighter/async/runtime/task.h>

#include <lilia/archive/archiver.h>
#include <lilia/chat/context.h>
#include <lilia/chat/flow.h>
#include <lilia/chat/pictures.h>
#include <lilia/chat/session.h>
#include <lilia/config.h>
#include <lilia/mcp/manager.h>
#include <lilia/learn/learner.h>
#include <lilia/memory/memory.h>
#include <lilia/sticker/sticker.h>
#include <lilia/onebot/session.h>
#include <lilia/provider/cooldown.h>
#include <lilia/provider/decision.h>
#include <lilia/provider/provider.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/search/search.h>
#include <lilia/store/store.h>

namespace lilia::chat {

/// Turns OneBot events into stored messages and replies. Lives for the whole
/// process; sessions come and go as OneBot server reconnects.
///
/// A turn: every batch of new messages gets one; after the burst settles
/// (at once when she is called), the model works in rounds, as MaiBot's does. Each round it
/// sees its whole history in this chat (the recent lines with its own earlier
/// analyses, tool calls and results among them), writes a short analysis and
/// replies, waits, looks something up or ends the turn. A reply's text comes
/// from the model and goes out as 1-3 messages.
struct Responder {
    using Spawn = std::move_only_function<void(lighter::Task<>)>;
    using Clock = std::move_only_function<i64()>;
    /// Sends one message; returns its id, or nullopt when sending failed.
    using Outbox = std::move_only_function<lighter::Task<std::optional<i64>>(const store::ChatKey &, onebot::Message)>;
    /// Observes every turn decision (replay output, tests).
    using PlanObserver = std::move_only_function<void(const store::ChatKey &, const Plan &, const std::vector<std::string> &)>;
    /// Lets `seconds` pass during a model wait.
    using Pause = std::move_only_function<lighter::Task<>(const store::ChatKey &, i64 seconds)>;

    Responder(const Config &config, store::Store &store, provider::Provider model, provider::Provider searcher,
              std::filesystem::path persona_path, Spawn spawn);

    void attach(std::shared_ptr<onebot::Session> session, onebot::LoginInfo login);
    void detach() noexcept;

    /// Called on the session's reader loop for every event; never blocks.
    /// Turns run as spawned tasks, at most one per chat at a time.
    void on_event(onebot::Event event);

    /// A notice of an allowed group: a recall marks the message recalled, a
    /// mute of her (or everyone) holds her turns, a poke may be returned;
    /// pokes, reactions, essence and joins become notice lines in the log
    /// (context only: they never start a turn).
    void notice(const onebot::NoticeEvent &notice);

    /// Starts the chat's turn worker unless one is running (it looks again
    /// after its turn).
    void wake(const store::ChatKey &chat);

    /// The message is stored as recalled and is never answered.
    void recall(const store::ChatKey &chat, i64 message_id);

    /// Her reminders that are due become "（提醒）…" lines that call her, like
    /// an @; returns the chats that now wait for a turn (the caller wakes
    /// them). Nothing fires before there is a session or an outbox.
    std::vector<store::ChatKey> fire_reminders();

    /// Her name in `chat`: the group card when she has one, else the QQ nickname.
    std::string self_name(const store::ChatKey &chat) const;

    /// Stores an allowed message and updates its chat's flow. Returns the
    /// chat when the model should look at it (not for her own messages,
    /// admin commands or while she is muted). Spawns admin commands and
    /// media archiving.
    std::optional<store::ChatKey> ingest(const onebot::MessageEvent &message);

    /// One turn of model rounds and the replies they ask for. Consumes the
    /// chat's unseen messages, including those arriving during the turn.
    lighter::Task<> run_turn(store::ChatKey chat);

    Result<void> reload_persona();

    /// Tools from configured MCP servers; unset, a turn offers none.
    std::shared_ptr<mcp::Manager> mcp;
    /// Unix seconds; replaceable for tests and replay.
    Clock now;
    /// Replaces the live session for sending (replay).
    Outbox outbox;
    PlanObserver observer;
    /// How a model wait passes; unset, it sleeps (when realtime). Replay
    /// advances its clock and feeds the messages of that time.
    Pause pause;
    /// Debounce and typing delays; replay turns them off.
    bool realtime = true;
    /// Replay and probes cannot access persistent script workspaces.
    bool scripts_enabled = true;
    /// Blind comparisons (replay --continue-at): until she has replied, the
    /// model may only reply (or look something up); a turn without a reply
    /// answers the newest message anyway.
    bool must_speak = false;

    struct ChatState {
        Flow flow;
        std::string name;
        bool busy = false;
        i64 budget_notice_day = -1;
        /// The model's own rounds since the window's anchor (its analyses,
        /// tool calls and results), part of its history; see render_session().
        std::deque<TurnRecord> records;
        /// model turns run here so far.
        u64 cycles = 0;
        /// Why she is only now looking (just came back online), for the
        /// next turn; consumed by it.
        std::string presence_note;
        /// When she last poked each person (unix seconds).
        std::map<i64, i64> poked;
        /// When she last sent a sticker here (unix seconds).
        i64 last_sticker = 0;
        /// Muted here until then (unix seconds): no turns, no model calls.
        i64 muted_until = 0;
        /// Her group card here; empty when she has none (or it is unknown).
        std::string self_card;
        /// The log turns show starts after this row (messages.id); nullopt:
        /// not set yet. See log_window().
        std::optional<i64> log_anchor;
        /// Where the anchor moves once the window summary of the lines up to
        /// it is stored; nullopt: no move waiting.
        std::optional<i64> pending_anchor;
        /// Cached `memory->earlier(chat)` snapshot for the current `log_anchor`,
        /// keeping `contents[0]` immutable between window trims for prefix caching.
        std::optional<std::string> window_earlier;
        /// Only rows with `row_id > *image_anchor_row` attach inline images;
        /// initialized on window start/trim and advanced monotonically on 2x-then-1x image overflow.
        std::optional<i64> image_anchor_row;
        /// Frozen per-row text and attached inline media captured on first
        /// main-model render so late Archiver updates or recalls never mutate
        /// earlier cached prefix rows in-place; cleared on anchor move.
        struct FrozenRow {
            std::string text;
            std::vector<store::MediaRecord> media;
            /// Frozen per-media resolution hints (aligned with `media`), keeping
            /// cached prefixes immutable across rounds and turns.
            std::vector<std::optional<std::string>> media_resolutions;
            /// Optional per-media header label (aligned with `media`), used when a
            /// later quoting row re-attaches an image that was omitted on an earlier
            /// frozen row without mutating that prefix row.
            std::vector<std::string> media_labels;
            /// Media records omitted on this row as ambient images when frozen,
            /// retained so a later quoting row can re-attach them on demand.
            std::vector<store::MediaRecord> omitted_media;
        };
        std::map<i64, FrozenRow> frozen_rows;
        /// Context-dependent ambient-image skip verdicts scoped per `(row_id, sha1)` in this chat.
        std::map<std::pair<i64, std::string>, bool> ambient_by_row;
        /// Whom each shown row is said to, by row; a row's never change.
        std::map<i64, LineEdges> edges;
        /// Cached display names/cards seen in this chat (for typo name
        /// protection); lazily seeded once from SQLite and updated on ingest.
        std::optional<std::unordered_set<std::string>> sender_names;
        /// Set when a message comes in; ends a model wait in a private chat.
        std::shared_ptr<lighter::Event> arrival = std::make_shared<lighter::Event>();

        void remember_ambient(i64 row_id, const std::string &sha1, bool ambient);
        std::optional<bool> ambient_of(i64 row_id, const std::string &sha1) const;
        /// Counts inline images rendered for `row` in the current window, accounting
        /// for frozen rows, unquoted ambient-image omission, and quoted omitted-media
        /// re-attachment from earlier frozen rows.
        usize count_row_images(const store::StoredMessage &row, const LineEdges *edge,
                               const std::map<i64, std::vector<store::MediaRecord>> &unfrozen_media, const std::set<i64> &quoted_rows,
                               bool check_ambient_skip) const;
    };

    /// The chat log a turn shows, oldest first: everything after the chat's
    /// anchor. Between trims it only grows, so the prompts built on it share
    /// a cacheable prefix (MaiBot's 2x-then-1x trimming). Past twice
    /// `context_messages` or `context_bytes` (including `state.records` weight
    /// at turn start) the anchor moves to keep the newest `context_messages`
    /// within `context_bytes`, and what it passed is summarised
    /// (memory::Memory::summarize_window). With a summarizer the summary comes
    /// first: the window keeps growing until it is stored (at most 2.5x), so
    /// the dropped lines are never neither shown nor summarised. Pass the
    /// running `active_cycle` mid-turn so current-turn tool results are never
    /// evicted before the next round sees them.
    std::vector<store::StoredMessage> log_window(const store::ChatKey &chat, u64 active_cycle = 0);

    const Config &config;
    store::Store &store;
    provider::Provider model;
    /// Optional Gemini Decisions client for the unaddressed group speaking gate.
    std::optional<provider::DecisionClient> decision;
    /// Searches with its host's own web_search tool, when the engines found
    /// nothing (`search.hosted_fallback`).
    provider::Provider searcher;
    /// The search engines search_web asks first; null or empty: only the
    /// hosted search.
    search::Web *web = nullptr;
    /// Tried in order when `model` fails or returns nothing.
    struct NamedProvider {
        std::string model;
        provider::Provider provider;
    };
    /// Tried in order when a `model` call fails.
    std::vector<NamedProvider> fallbacks;
    /// Per-link circuit breaker covering `model` (index 0) and `fallbacks` (1..N).
    provider::FallbackBreaker chat_breaker;
    std::filesystem::path persona_path;
    std::string persona;
    /// Dialogue examples appended to her voice rules, from voice_examples.md
    /// beside the persona; empty without one. Real excerpts of the chats are
    /// private, so they live in the data directory, never in the tree.
    std::string voice_examples;
    /// Replaces prompts/chat.md when set (replays comparing prompts).
    std::string chat_prompt;
    Spawn spawn;
    /// Archives media of allowed chats; null when archiving is disabled.
    archive::Archiver *archiver = nullptr;
    /// Searchable history of the allowed chats; null when disabled.
    memory::Memory *memory = nullptr;
    /// Collects stickers from every group and holds the pool she sends from;
    /// null when disabled.
    sticker::Collector *stickers = nullptr;
    /// Learns expressions from every group (read-only); null when disabled.
    learn::Learner *learner = nullptr;
    /// The chats' pictures as the models are shown them, by content.
    PictureCache picture_cache;
    struct ExpressionCache {
        u64 version = 0;
        std::vector<store::Expression> rows;
        std::vector<std::string> texts;
        std::vector<std::string> hashes;
        std::vector<char32_t> kept_emoji;
    };
    struct JargonCache {
        u64 version = 0;
        std::vector<store::Jargon> terms;
        std::vector<std::vector<store::ChatKey>> chats;
        std::unordered_map<std::string, usize> by_norm_content;
    };
    struct StickerSnapshot {
        u64 version = 0;
        i64 data_version = 0;
        std::vector<store::Sticker> rows;
        std::vector<retrieval::Document> documents;
    };
    ExpressionCache expression_cache;
    JargonCache jargon_cache;
    std::shared_ptr<const StickerSnapshot> sticker_cache;
    std::mt19937 rng{std::random_device{}()};

    std::shared_ptr<onebot::Session> session;
    onebot::LoginInfo self;
    std::map<store::ChatKey, ChatState> chats;
    /// Message ids for stored notice lines: negative, so they never collide
    /// with QQ's; counts down from the start time in milliseconds.
    i64 next_notice_id = 0;
    /// The loop that fires due reminders runs (started on the first connection).
    bool reminders_watched = false;
};

/// Built-in persona used until the data directory has a persona.md.
std::string_view default_persona();

/// Learned patterns offered to the model: about a third the most counted,
/// the rest random, shuffled; rendered "当X时，可以Y".
/// MaiBot's expression sample without embeddings: five weighted by count
/// (mapped onto 1..5) from `pool`, five more from patterns learned more than
/// once (when there are enough), without repeats.
std::vector<store::Expression> sample_fallback(std::vector<store::Expression> pool, std::mt19937 &rng);

} // namespace lilia::chat
