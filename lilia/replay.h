#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/chat/responder.h>
#include <lilia/config.h>
#include <lilia/learn/learner.h>
#include <lilia/provider/cooldown.h>
#include <lilia/provider/decision.h>
#include <lilia/provider/provider.h>
#include <lilia/retrieval/retriever.h>

namespace lilia {

/// Model clients, Anthropic-compatible or OpenCode by each endpoint's
/// `provider`. The roles on `base_url` (vision,
/// learner, summarizer) have `model.helper_fallbacks`
/// behind them.
provider::Provider make_chat(const ModelConfig &model);
/// Searches with its host's own web_search tool when no search engine found
/// anything (`search.hosted`, else the helper model on `base_url`).
provider::Provider make_searcher(const Config &config);
/// Chat model backups with the same output limit, each on its
/// own endpoint (empty: `base_url`).
std::vector<chat::Responder::NamedProvider> make_fallbacks(const ModelConfig &model);
/// Image and sticker descriptions (`vision_model` on `base_url`).
provider::Provider make_vision(const ModelConfig &model);
/// Expression learner: the helper model, must call record_expressions.
provider::Provider make_learner(const ModelConfig &model);
/// Chat summaries: the helper model, tool forced, room for a window's summary.
provider::Provider make_summarizer(const ModelConfig &model);
/// Gemini Decisions client; nullopt when `decision.enabled` is false.
std::optional<provider::DecisionClient> make_decision(const Config &config,
                                                      std::shared_ptr<provider::FallbackBreaker::State> shared_breaker = nullptr);

/// Applies standard production wiring (decision client, active/frequency chats,
/// optional retriever) to `learner` so live and CLI paths cannot drift.
void wire_learner(learn::Learner &learner, const Config &config, std::shared_ptr<provider::FallbackBreaker::State> shared_breaker = nullptr,
                  retrieval::Retriever *retriever = nullptr);

/// Feeds a JSONL chat log through the chat model loop (no
/// OneBot server, in-memory store, no delays) and prints every decision. Each line:
///   {"t": 12, "uid": 2001, "name": "小明", "text": "@莉莉娅 在吗"}
/// `t` is seconds from the start. "@name" at the start of `text`, where name
/// is lilia's name, an alias or `nickname`, becomes a mention.
/// `habits`: a lilia.db (opened read-only) whose learned expressions are
/// copied into the replay's in-memory store. `stickers`: a lilia.db
/// whose registered stickers she may send (read-only; files from its data dir).
/// `continue_at`: only what she would say right before that (0-based) line,
/// after the log up to it (its pictures archived, with memory the chat
/// indexed and what lies above her window summarised, as live). `forced`, she
/// must say something (the model still picks whom and what); otherwise she
/// may stay silent. Printed last as "RESULT {json}" (replied, messages,
/// decisions), for blind comparisons with what people really said. A log
/// line may carry `segments` (anonymised OneBot segments),
/// which lilia then renders herself as live.
lighter::Task<int> run_replay(Config config, std::filesystem::path log, std::optional<std::filesystem::path> persona,
                              std::optional<std::filesystem::path> habits, std::optional<std::filesystem::path> stickers = {},
                              std::optional<usize> continue_at = {}, bool forced = true);

/// `lilia replay <log> --probe`: for every line with an `expect`, a fresh chat
/// of its scenario's lines up to it (the last three new) and one turn, then
/// what she did against what was expected; last the tallies: intrusions
/// (spoke where she should not), misses, and how often the model's to_her
/// agrees with the expected addressee. Lines may quote (`reply_to`), @ (`at`)
/// and be hers (`self`). `repeat`: runs per probe; `chat_prompt` replaces
/// prompts/chat.md, for comparing prompts.
lighter::Task<int> run_probes(Config config, std::filesystem::path log, std::optional<std::filesystem::path> persona, usize repeat,
                              std::optional<std::filesystem::path> chat_prompt = {});

/// A hand-labelled group line: whom it was said to ("her", "other", "group"
/// or "self"), and where it is in the copy (row 0: not stored there).
struct ProbeLabel {
    store::ChatKey chat;
    i64 message_id = 0;
    i64 row_id = 0;
    i64 time = 0;
    std::string addressee;
    bool to_her() const { return addressee == "her"; }
};

/// The labels.json of scripts/addressee_label_page.py ({"labels": [{chat_id,
/// message_id, to}]}), "unclear" left out, each looked up in `source`, in
/// time order; nullopt when the file does not read.
std::optional<std::vector<ProbeLabel>> read_probe_labels(const std::filesystem::path &path, store::Store &source);

/// `lilia replay --probe-db <copy.db> --labels <labels.json>`: the same
/// probes on real chat, for hand-labelled lines of a copy of lilia.db
/// (read-only). Each run gets the line's stored context (up to
/// `chat.context_messages` lines before it) in a fresh chat, the last three
/// of others' lines ending at it new, and one turn. Prints, per run, only
/// the chat's last digits, row ids and decisions, never what anyone said
/// (hers included); last the tallies: to_her agreement on the line itself,
/// misses on lines said to her, chip-ins on the others. `limit`: every line
/// said to her and the newest others up to that many in all (0: all).
lighter::Task<int> run_db_probes(Config config, std::filesystem::path database, std::filesystem::path labels,
                                 std::optional<std::filesystem::path> persona, usize repeat, usize limit,
                                 std::optional<std::filesystem::path> chat_prompt = {});

/// The labelled lines `--probe-db` takes from `labels` (in time order): those
/// of groups, every one said to her and the newest others up to `limit` in
/// all (0: all), still in time order.
std::vector<ProbeLabel> pick_probe_labels(std::vector<ProbeLabel> labels, usize limit);

/// The flow of a chat whose stored `rows` (oldest first) end at a probed
/// line: the last three of others' lines (no notices) are unseen, and
/// `addressed` / `named` are set as ingest sets them (`config.groups` must
/// hold the chat). What the lines quote is looked up in `source`.
chat::Flow probe_flow(const std::vector<store::StoredMessage> &rows, i64 self_id, const ChatConfig &config, store::Store &source);

/// Her QQ id, from her stored messages in `groups`; 0 when she never spoke.
i64 self_id_of(store::Store &store, const std::vector<i64> &groups);

/// Runs the expression learner over a JSONL log (same format as replay) in
/// batches of `learning.batch_messages` and prints what it would learn.
lighter::Task<int> run_learn(Config config, std::filesystem::path log);

/// Learns from the groups' recent history, fetched once from the OneBot server over a
/// second (read-only) connection into the live database: up to `count`
/// newest messages per group (`groups` empty: every group the account is
/// in), skipping excluded groups and the stretch already learned (live or by
/// an earlier run). Prints what was learned.
lighter::Task<int> run_learn_history(Config config, std::vector<i64> groups, usize count);

/// Prints the learned expressions of a lilia.db (read-only).
int print_expressions(const std::filesystem::path &database, usize limit);

/// Hand management of what lilia learned (writes the database).
struct Manage {
    std::string action; ///< expressions: rejected | rescue | check | uncheck; jargon: list | set | delete
    i64 id = 0;
    std::string term;
    std::string meaning;
    usize limit = 100;
};
int manage_expressions(const std::filesystem::path &database, const Manage &request);
int manage_jargon(const std::filesystem::path &database, const Manage &request);

/// Runs the learning review over every stored expression and lists what it
/// would reject (and blocked put-downs); `apply` deletes those rows. Styles
/// containing any `keep` text are never rejected.
lighter::Task<int> review_expressions(Config config, bool apply, std::vector<std::string> keep = {});

/// Classifies `scope` ("global" vs "group") for up to `limit` legacy
/// (`scope == ''`) confirmed jargon entries using stored evidence.
lighter::Task<int> classify_jargon_scope(Config config, usize limit = 100);

} // namespace lilia
