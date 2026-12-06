#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/config.h>
#include <lilia/onebot/types.h>
#include <lilia/provider/decision.h>
#include <lilia/provider/history.h>
#include <lilia/provider/provider.h>
#include <lilia/retrieval/retriever.h>
#include <lilia/store/store.h>

namespace lilia::learn {

// Learning from group chat, after MaiBot's expression and jargon learners.
// Every group the account is in feeds per-group batches (lilia's own lines
// ride along as [SELF] context and are never learned from). Each batch gives
// two calls:
// - expressions: "当[情境]时，可以[说法]" patterns, filtered, reviewed with
//   reasons (all verdicts logged; rejected ones can be rescued by hand),
//   stored per source chat with merged situations and an embedding;
// - jargon: terms that need in-group context, plus sightings of known terms;
//   each sighting keeps an anonymised snippet as evidence, and at 4, 8, 25
//   and 100 sightings the meaning is inferred twice (from context, from the
//   word alone) and compared: the same meaning means an ordinary word.
// Batches of the chats she talks in also feed their high-frequency terms
// (frequency.h), which rank slang in the jargon reference.

struct Line {
    i64 sender = 0;
    std::string text;
    bool self = false; ///< lilia's own line, context only
    i64 time = 0;      ///< unix seconds; 0 when unknown
};

struct Learned {
    std::string situation;
    std::string style;
    usize source = 0; ///< 0-based line index
};

struct Rejected {
    usize index = 0; ///< into the reviewed list
    std::string reason;
};

struct Candidate {
    std::string content;
    usize source = 0; ///< 0-based line index
};

struct Meaning {
    std::string meaning;
    bool no_info = false;
    std::string scope = "group"; ///< "global" or "group"
};

struct LearnerRequest {
    provider::History history;
    std::vector<provider::ToolDefinition> tools;
};

/// The input of the first call of `tool` among the answer's items; its
/// fields are read with lilia/json.h.
const glz::generic *tool_input(const std::vector<provider::OutputItem> &items, std::string_view tool);

/// Speakers become 群友1, 群友2 ... in order of appearance, lilia's lines
/// "[SELF] 名字"; lines are numbered from 1.
std::string render_lines(const std::vector<Line> &lines, std::string_view self_name);

LearnerRequest build_learner_request(std::string_view prompt, const std::vector<Line> &lines, std::string_view self_name);

/// Reads record_expressions. nullopt: more than 20 items, the whole batch is
/// discarded (MaiBot). Drops items citing a missing or [SELF] line, mentioning
/// SELF, equal to one of `names`, too long, or put-downs, and
/// styles whose quoted words (each part of 用"…", cut at ellipses) are not
/// in their source line; those last are counted in `ungrounded`. Fixed silence
/// and sticker-only behaviours need no quotation and may cite media context.
std::optional<std::vector<Learned>> parse_learned(const std::vector<provider::OutputItem> &items, const std::vector<Line> &lines,
                                                  const std::vector<std::string> &names, usize *ungrounded = nullptr);

/// True for patterns that put people down, which lilia must never pick up:
/// outright slurs always; words like 区/菜/垃圾 only when aimed at a person
/// (a situation about 别人/对方/某人, or a phrase said to 你), since they are
/// fine about cards, items and other things. ASCII words (sb) match whole,
/// single characters only as words of their own (区, not 区别).
bool blocked_expression(std::string_view situation, std::string_view style);

/// One spelling per style: 「」“”『』 become ASCII quotes and 说"…"/回"…"/使用"…"
/// become 用"…", so the same phrase learned twice counts up. Fixed silence
/// and sticker-only aliases also share one spelling.
std::string normalize_style(std::string_view style);

/// The review (MaiBot's suitability check): which of `learned` to drop and
/// why (tool review_expressions, field reject: [{id, reason}]).
LearnerRequest build_review_request(std::string_view prompt, const std::vector<Learned> &learned, const std::vector<Line> &lines = {},
                                    std::string_view self_name = {});

/// nullopt when the review tool was not called.
std::optional<std::vector<Rejected>> parse_review(const std::vector<provider::OutputItem> &items, usize count);

/// Decision API review request: shared untrusted items + optional source
/// context, with one parallel choice question per candidate.
provider::DecisionRequest build_review_decision(const std::vector<Learned> &learned, const std::vector<Line> &lines = {},
                                                std::string_view self_name = {});

/// nullopt when any candidate answer is missing or carries an unknown choice.
std::optional<std::vector<Rejected>> parse_review_decision(const provider::DecisionResult &result, const std::vector<Learned> &learned,
                                                           double keep_threshold, double behaviour_threshold);

LearnerRequest build_jargon_request(std::string_view prompt, const std::vector<Line> &lines, std::string_view self_name);

/// Words in the jieba dictionary with frequency >= 500 are common everyday words.
inline constexpr i64 k_max_jargon_dict_frequency = 500;

/// Returns true if term is all ASCII digits/punctuation/spaces (e.g. "200"),
/// or if dictionary_frequency(term) >= k_max_jargon_dict_frequency (checked
/// for both term and normalize_match_text(term)).
bool ordinary_jargon_word(std::string_view term);

/// Reads record_jargon: 2-12 characters, a real line that contains the term,
/// not a name; at most 30, deduplicated.
std::vector<Candidate> parse_jargon(const std::vector<provider::OutputItem> &items, const std::vector<Line> &lines,
                                    const std::vector<std::string> &names);

/// Known terms (2+ characters) that occur in others' lines, with the first
/// line each occurs in; ASCII terms must stand as whole words.
std::vector<Candidate> known_hits(const std::vector<Line> &lines, const std::vector<std::string> &terms);

/// The line and three on each side, speakers anonymised as in render_lines.
std::string evidence_snippet(const std::vector<Line> &lines, usize source, std::string_view self_name);

/// Inference is due when a threshold (4, 8, 25, 100) lies in
/// (last_inference_count, count].
bool inference_due(i64 count, i64 last_inference_count);

LearnerRequest build_inference_request(std::string_view prompt, const store::Jargon &term,
                                       const std::vector<store::JargonEvidence> &evidence, std::string_view self_name);
LearnerRequest build_word_inference_request(std::string_view prompt, std::string_view content);
std::optional<Meaning> parse_meaning(const std::vector<provider::OutputItem> &items);
LearnerRequest build_compare_request(std::string_view prompt, std::string_view first, std::string_view second);
/// nullopt when record_comparison was not called.
std::optional<bool> parse_similar(const std::vector<provider::OutputItem> &items);

/// Decision API comparison between context-inferred meaning and word-only meaning.
provider::DecisionRequest build_jargon_compare_decision(std::string_view first, std::string_view second);
/// nullopt when `is_similar` is missing from the decision result.
std::optional<bool> parse_jargon_compare_decision(const provider::DecisionResult &result, double similar_threshold);

/// Decision API classification of whether each slang term applies across groups
/// ("global") or is specific to one group/circle ("group").
provider::DecisionRequest build_jargon_scope_decision(const std::vector<store::Jargon> &terms);
/// One entry per term in `terms`: "global", "group", or nullopt if missing/invalid.
std::vector<std::optional<std::string>> parse_jargon_scope_decision(const provider::DecisionResult &result, usize count);

/// Whether chats `a` and `b` share learned material under `groups` (each a
/// sharing group; 0 means every chat). Empty `groups`: everything is shared;
/// `b` == 0 (learned before chats were recorded) is shared everywhere.
bool shares(const std::vector<std::vector<i64>> &groups, i64 a, i64 b);

/// What a pattern is embedded as (MaiBot's form): "情景：…\n风格：…".
std::string expression_text(std::string_view situation, std::string_view style);

/// Every pattern as embedded, for the startup backfill.
std::vector<std::string> embedded_texts(store::Store &store);

/// The first sentence of `meaning` (cut at "。" or newline, including "。").
std::string_view first_sentence(std::string_view meaning);

/// Slang (is_jargon, with a meaning) that occurs in others' messages of `log`,
/// ranked as MaiBot does: by count and frequent-term boost, prioritising
/// recent and newly arrived messages (`row_id >= first_new_row`), at most `limit`.
std::vector<const store::Jargon *> jargon_matches(const std::vector<store::Jargon> &terms, const std::vector<store::StoredMessage> &log,
                                                  const std::vector<store::FrequentTerm> &frequent, usize limit, i64 first_new_row = 0);

/// Text and fixed image/face placeholders, trimmed; mentions and replies omitted.
/// Empty for commands, overlong messages or messages without supported segments.
std::string learnable_text(const onebot::Message &message);

struct Learner {
    using Spawn = std::move_only_function<void(lighter::Task<>)>;
    using Clock = std::move_only_function<i64()>;

    Learner(const LearningConfig &config, std::string name, std::vector<std::string> aliases, store::Store &store,
            provider::Provider provider, Spawn spawn);

    /// Buffers a group message (her own excluded; see observe_own); enough
    /// lines of one group start a batch, rate- and concurrency-limited.
    void observe(const onebot::MessageEvent &message, i64 self_id);

    /// Her own line in a group, as [SELF] context for the next batch.
    void observe_own(i64 group, std::string text);

    /// One batch: frequent terms (chats in `frequency_chats` only),
    /// expressions (extract, review, store) and slang. Returns the stored
    /// patterns. The lines' times widen the group's learned span.
    lighter::Task<std::vector<Learned>> learn(i64 group, std::vector<Line> lines);

    /// Others' lines of one batch into `chat`'s high-frequency terms.
    void count_frequent_terms(const store::ChatKey &chat, const std::vector<Line> &lines);

    /// The review call alone; nullopt when it failed. Recorded for `group`.
    lighter::Task<std::optional<std::vector<Rejected>>> review(i64 group, std::vector<Learned> learned, std::vector<Line> lines = {});

    /// Slang from one batch: candidates, known terms, evidence, inference.
    lighter::Task<> learn_jargon(i64 group, std::vector<Line> lines);

    /// Infers `term`'s meaning (context, word alone, comparison) and stores it.
    lighter::Task<> infer(store::Jargon term);

    Clock now;
    const LearningConfig &config;
    std::string name;
    std::vector<std::string> names; ///< her name and aliases
    std::string prompt;
    std::string review_prompt;
    std::string jargon_prompt;
    std::string infer_prompt;
    std::string word_prompt;
    std::string compare_prompt;
    store::Store &store;
    provider::Provider provider;
    /// Optional Gemini Decisions client for `jargon_compare` and `review`.
    std::optional<provider::DecisionClient> decision;
    DecisionConfig decision_config;
    Spawn spawn;
    /// Embeds new patterns when set (memory on).
    retrieval::Retriever *retriever = nullptr;
    /// Chats whose high-frequency terms are kept: the ones she talks in, the
    /// only place they are used (the jargon reference).
    std::vector<i64> frequency_chats;
    /// Active chats Lilia replies in; empty treats all groups uniformly.
    /// Groups outside `active_chats` skip unshared expression extraction and
    /// use `lurk_batch_messages` / `lurk_min_interval_seconds`.
    std::vector<i64> active_chats;
    std::map<i64, std::vector<Line>> buffers;
    std::map<i64, i64> last_batch;
    usize running = 0;
    u64 known_jargon_version = 0;
    std::vector<std::string> known_jargon_cache;
    i64 last_jargon_prune = 0;
};

} // namespace lilia::learn
