#pragma once

#include <filesystem>
#include <optional>
#include <map>
#include <string>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia {

using namespace lighter::types;

struct OneBotConfig {
    std::string host = "127.0.0.1"; ///< numeric address of the OneBot websocket server
    i32 port = 3001;
    std::string path = "/";
    std::string access_token; ///< secret; usually "$LILIA_ONEBOT_TOKEN"
};

/// A backup endpoint tried when the primary model fails.
struct ModelFallback {
    std::optional<std::string> service_tier;
    std::string model;
    std::string base_url; ///< empty means ModelConfig::base_url
    std::string api_key;  ///< secret; empty means ModelConfig::api_key
    /// What `base_url` serves (see ModelConfig::provider); used only with
    /// this fallback's own `base_url`.
    std::string provider = "anthropic";
    bool bearer = false;
    std::string thinking_off; ///< empty means "disabled"
    /// Thinking with this effort ("minimal", "low", "medium", "high"); unset:
    /// as the role it stands in for.
    std::optional<std::string> reasoning_effort;
    /// Optional Google generationConfig.mediaResolution ("low", "medium", "high");
    /// unset inherits ModelConfig::media_resolution.
    std::optional<std::string> media_resolution;
    /// Whether this fallback model accepts images; false replaces ImagePart with
    /// a text placeholder and excludes the link from vision-only chains (sticker tagging).
    bool vision = true;
};

struct ModelConfig {
    std::optional<std::string> service_tier;
    bool bearer = false; ///< Treat api_key as a Bearer token (e.g. Vertex OAuth).
    std::string base_url = "https://api.deepseek.com/anthropic";
    std::string provider = "anthropic";
    std::string api_key; ///< secret
    std::string model = "deepseek-flash";
    u32 max_tokens = 4096;
    std::optional<std::string> reasoning_effort;
    /// Optional Google generationConfig.mediaResolution ("low", "medium", "high").
    std::optional<std::string> media_resolution;
    /// Whether models on `base_url` accept images (text-only endpoints set false).
    bool vision = true;
    /// Optional chat endpoint overrides; empty strings inherit the base endpoint.
    std::string chat_base_url;
    std::string chat_provider;
    std::string chat_api_key;
    bool chat_bearer = false;
    std::string chat_thinking_off;
    std::optional<std::string> chat_reasoning_effort;
    std::optional<std::string> chat_media_resolution;
    std::optional<bool> chat_vision;
    std::vector<ModelFallback> fallbacks;
    std::string helper_model;
    std::vector<ModelFallback> helper_fallbacks;
    bool thinking = false;
    u32 timeout_seconds = 30;
    u32 search_timeout_seconds = 90;
    std::string vision_model = "deepseek-flash";
    bool web_search = true;

    const std::string &helper() const { return helper_model.empty() ? model : helper_model; }
};

struct TypoConfig {
    bool enabled = true;
    /// Chance a single-character word is mistyped; inside an n-character
    /// word each character gets error_rate * 0.7^(n-1).
    double error_rate = 0.01;
    /// Homophones less frequent than this (character frequency, 0..1000)
    /// are never used.
    double min_freq = 9;
    /// Chance the homophones of another tone are considered too.
    double tone_error_rate = 0.1;
    /// Chance a whole word is swapped for a homophone word.
    double word_replace_rate = 0.006;
    /// The follow-up correction quotes the mistyped message.
    bool correction_quote = true;
};

struct ChatConfig {
    /// Only these groups are logged and answered.
    std::vector<i64> groups;
    /// Groups whose messages are never stored in `messages`.
    std::vector<i64> ignore_groups;
    /// Private chats are answered only for these QQ numbers.
    std::vector<i64> private_users;
    /// May use /lilia admin commands.
    std::vector<i64> admins;
    /// lilia's name in the persona and prompts.
    std::string name = "莉莉娅";
    /// Calling the bot by any of these names (case-insensitive) addresses her.
    std::vector<std::string> aliases = {"lilia", "莉莉娅"};
    /// Recent messages rendered into the model context.
    usize context_messages = 40;
    /// Byte budget for the rendered chat log; older lines are dropped first.
    usize context_bytes = 12'000;
    /// Target inline images kept in a chat window after trimming (2x-then-1x hysteresis); 0 means unlimited.
    usize context_images = 4;
    /// Quiet time since the newest unseen message before starting a turn.
    u32 debounce_quiet_seconds = 6;
    /// Start once this many unseen messages from others have accumulated.
    usize debounce_max_messages = 8;
    /// Maximum age of the oldest unseen arrival before starting a turn.
    u32 debounce_max_seconds = 15;
    /// Quiet time when an unseen message @s, quotes or names her (also private).
    u32 called_quiet_seconds = 3;
    /// Maximum age of the oldest unseen arrival when she has been called.
    u32 called_max_seconds = 10;
    /// Recent participation keeps the chat on a faster cadence.
    u32 active_window_seconds = 300;
    u32 active_quiet_seconds = 4;
    u32 active_max_seconds = 12;
    /// In a group turn where nobody @s, quotes or names her, a reply the
    /// model marks `to_her` "no" is held back with this probability. "Unsure"
    /// replies are also eligible outside the active window unless approved by
    /// the speaking gate.
    double unaddressed_drop_probability = 0.9;
    /// Typing speed: a casual reply's first message waits until it could have
    /// been typed since the model decided, each later one for its own
    /// typing; 0 sends immediately.
    double typing_speed = 1.0;
    TypoConfig typos;
    /// How long a turn waits for the pictures of new messages to be fetched.
    u32 image_wait_seconds = 5;
    /// Billable-equivalent tokens (uncached input, output, cache writes, and
    /// 0.1x cache reads) per local calendar day across all chats (calls made
    /// for them; learning has its own budget).
    u64 daily_token_budget = 2'000'000;
    usize max_reply_bytes = 1'500;
    /// Safety limits (characters) per model style, about twice what the
    /// prompt asks for: cutting a reply short leaves her mid-thought, so
    /// these only catch runaways. Whole sentences are kept where possible.
    usize short_reply_chars = 40;
    usize normal_reply_chars = 100;
    usize long_reply_chars = 300;
    /// Local time for chat logs and the daily budget boundary (UTC+8).
    i32 utc_offset_minutes = 480;
};

struct ArchiveConfig {
    /// Copy media of allowed chats into <data_dir>/media.
    bool enabled = true;
    u64 max_file_bytes = 50ull * 1024 * 1024;
    /// The OneBot server's QQ data directory inside its container and where that
    /// directory is bind-mounted on the host (paths from get_file are mapped).
    std::string container_qq_dir = "/app/.config/QQ";
    std::string host_qq_dir = "~/services/snowluma/qq-config/QQ";
};

struct LearningConfig {
    /// Learn expression patterns from group chat. Every group the account is
    /// in may feed it (read-only); only allowed groups ever get replies.
    bool enabled = true;
    /// Groups never learned from.
    std::vector<i64> exclude_groups;
    /// Others' lines buffered per group before one learning batch (her own
    /// lines ride along as [SELF] context), at least this many seconds apart
    /// per group, with at most `max_concurrent` batches running at once.
    usize batch_messages = 30;
    i64 min_interval_seconds = 30;
    usize max_concurrent = 3;
    /// Patterns beyond this are dropped (lowest count first); 0 keeps all.
    /// A pattern is a short row, so the pool is allowed to grow.
    usize max_expressions = 0;
    /// Use only patterns a person has checked (`lilia expressions --check`).
    bool checked_only = false;
    /// Chats that share learned patterns: each inner list is a sharing group,
    /// 0 stands for every chat. Empty: everything is shared.
    std::vector<std::vector<i64>> expression_groups;
    /// Slang learning (MaiBot's jargon): extract terms, infer meanings at
    /// count thresholds, show them to the model when they come up.
    bool jargon = true;
    /// Sharing groups for slang, as for expressions.
    std::vector<std::vector<i64>> jargon_groups;
    /// Throttle lurk-only groups (groups not in `chat.groups`): `lurk_batch_messages`
    /// overrides `batch_messages` when > 0, and `lurk_min_interval_seconds` enforces
    /// a longer cooldown so read-only groups do not dominate background LLM calls.
    usize lurk_batch_messages = 0;
    i64 lurk_min_interval_seconds = 300;
    /// Prune unconfirmed low-count jargon candidates (`is_jargon = -1 && count < 4`)
    /// unseen for this many days; 0 keeps all.
    i64 jargon_candidate_ttl_days = 30;
    /// Evidence snippets kept per term (speakers anonymised).
    usize jargon_evidence = 10;
    /// Terms shown to the model per turn.
    usize jargon_matches = 10;
    /// Tokens per rolling 24 hours for background work (learning batches and
    /// sticker tagging count). Past it new learning batches wait; replies are
    /// not affected. 0: no limit.
    u64 daily_token_budget = 1'000'000;
};

struct MemoryConfig {
    /// Searchable history of the allowed chats; needs an embedding service.
    bool enabled = false;
    std::string embedding_url = "http://127.0.0.1:8090";
    /// OpenAI-style embeddings route: /v1/embeddings (llama.cpp) or
    /// /v3/embeddings (OpenVINO Model Server, qvl). Routes ending in
    /// /embeddings/multimodal or /multimodal use the Volcengine Ark protocol:
    /// one text entity per request and a data object containing the embedding.
    std::string embedding_path = "/v1/embeddings";
    /// Sent as the request's model and stored with every vector; changing it drops and rebuilds all chunks.
    std::string embedding_model = "Qwen3-Embedding-0.6B";
    /// Bearer token for cloud embedding APIs (OpenAI, DashScope, Ark, etc.);
    /// empty sends no Authorization header (for local embedding servers).
    std::string api_key;
    /// The task of chat-search queries; empty sends the query as is.
    std::string query_instruction = "Given a question about a group chat, retrieve the chat messages that answer it";
    /// How a query's task reaches the model: "inline" prefixes it in
    /// Qwen3-Embedding's "Instruct: …\nQuery:…" form; "field" sends it as the
    /// request's "instruction", which qvl puts in Qwen3-VL-Embedding's system turn
    /// ("instructions" for the Ark multimodal endpoint);
    /// "none" sends the query text bare without instruction (Doubao, OpenAI, BGE-M3).
    std::string instruction_mode = "inline";
    /// Messages per chunk, and the pause that starts a new chunk.
    usize chunk_messages = 6;
    i64 chunk_gap_seconds = 1800;
    /// Chunks returned per search, and the least similarity that counts.
    usize search_results = 5;
    double min_score = 0.35;
    /// Searches the model may run before deciding.
    usize max_searches = 2;
    /// Learn facts about the person she answers (from their own words).
    bool facts = true;
    /// Facts shown per person, and the similarity that counts as a repeat.
    usize facts_per_person = 6;
    /// Measured with the default Qwen3-Embedding-0.6B: paraphrases ~0.86-0.88,
    /// different facts ("学吉他" vs "学钢琴") ~0.75. Similarities shift with the
    /// model; re-measure this and the scores below when changing it.
    double duplicate_fact_score = 0.82;
    /// Recall: the last messages compared against window summary cues, and
    /// the similarity that brings a summary back (measured on rolling
    /// summaries' cues; window summaries' may want another).
    usize recall_messages = 6;
    /// Measured with the default Qwen3-Embedding-0.6B (tests/replay/recall.jsonl):
    /// unrelated chatter ~0.45, the topic coming back 0.61-0.69.
    double recall_score = 0.6;
};

struct StickerConfig {
    /// Collect stickers from every group (images only, read-only) and let
    /// lilia send registered ones. Needs model.vision_model for tagging.
    bool enabled = false;
    /// Groups never collected from.
    std::vector<i64> exclude_groups;
    /// Budgets: new stickers described (vision calls) and downloads per hour.
    usize descriptions_per_hour = 10;
    usize downloads_per_hour = 200;
    u64 max_bytes = 2ull * 1024 * 1024;
    /// Stickers find_sticker shows the model, and the pause between hers.
    usize candidates = 8;
    i64 cooldown_seconds = 60;
    /// Learn what stickers are used for from the lines around them (searched
    /// and shown to the model): snippets kept per sticker, lines on each
    /// side, how long to wait for the lines after, inference calls per hour.
    bool usage = true;
    usize usage_evidence = 12;
    usize usage_context_lines = 3;
    i64 usage_after_seconds = 180;
    usize usage_inferences_per_hour = 20;
};

/// A web search service.
struct SearchEngineConfig {
    std::string kind;    ///< "deepseek", "tavily" or "exa"
    std::string api_key; ///< secret; e.g. "$TAVILY_API_KEY"
    std::string url;     ///< empty: the service's own (tests point it elsewhere)
};

/// How search_web looks things up: every engine at once, their results
/// merged (engines fail differently: on 2026-10-23 DeepSeek's was best for
/// fresh Chinese news, Exa's for official pages) and returned directly to
/// the chat model in bounded excerpts.
struct SearchConfig {
    std::vector<SearchEngineConfig> engines;
    /// Results asked of each engine.
    u32 results = 3;
    /// When no engine found anything, a model searches with its host's own
    /// web_search tool (DeepSeek's and Claude's have one; OpenCode drops
    /// it). A searched answer costs tens of thousands of input tokens with
    /// DeepSeek.
    bool hosted_fallback = true;
    /// Where that model runs: empty `base_url` means ModelConfig::base_url,
    /// empty `model` the helper model.
    ModelFallback hosted;
};

struct McpServerConfig {
    std::string name;
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    std::string cwd;
    std::vector<std::string> allow;
    std::vector<std::string> deny;
    std::vector<i64> chats;
};

struct McpConfig {
    bool enabled = false;
    usize max_result_bytes = 8000;
    usize max_turn_bytes = 24000;
    usize max_calls_per_turn = 3;
    u32 timeout_seconds = 20;
    u32 list_timeout_seconds = 10;
    std::vector<McpServerConfig> servers;
};

/// A backup decision endpoint tried when the primary decision endpoint fails.
struct DecisionFallback {
    /// "google" (Gemini Decisions /v1beta/decisions) or "opencode" (SystemOne /systemone/v1/systemone).
    std::string provider = "google";
    /// Empty inherits `decision.base_url` for "google", or OpenCode Go root for "opencode".
    std::string base_url;
    /// Secret; empty inherits `decision.api_key` only when `provider == decision.provider`.
    std::string api_key;
    bool bearer = false;
    /// Empty inherits `decision.model`.
    std::string model;
};

struct DecisionConfig {
    /// Use a Decisions API (`gemini-decision-1`) for fast,
    /// zero-output-token scoring and gating on selected pipeline stages.
    bool enabled = false;
    /// "google" (Gemini Decisions /v1beta/decisions) or "opencode" (SystemOne /systemone/v1/systemone).
    std::string provider = "google";
    std::string base_url = "https://generativelanguage.googleapis.com";
    /// Secret; empty inherits `model.api_key` (and `model.bearer`).
    std::string api_key;
    bool bearer = false;
    std::string model = "gemini-decision-1";
    std::vector<DecisionFallback> fallbacks;
    u32 timeout_seconds = 10;

    /// Stage 1: compare jargon context meaning against word-only meaning.
    bool jargon_compare = true;
    /// Stage 2: review extracted expressions/behaviours in one shared-prefill call.
    bool review = true;
    /// Stage 3: pre-gate unaddressed, non-active-window group turns before waking the chat model.
    bool speaking_gate = true;
    /// Stage 4: classify inline chat images as high vs medium resolution
    /// (per-part Gemini Part.mediaResolution.level) so dense/small-text
    /// screenshots stay crisp while ordinary photos and memes save ~50% image tokens.
    bool image_resolution = false;
    /// Stage 5: filter standalone ambient art/beauty/wallpaper images via
    /// Decisions API — skipping pure-ambient-image group turns (including during
    /// the gate bypass window) and omitting those images from chat history unless
    /// explicitly quoted or opened on demand via `view_image`.
    bool image_skip = false;

    /// Probability thresholds (0..1):
    /// jargon_compare: p(similar) >= threshold => ordinary word (not slang).
    double jargon_similar_threshold = 0.5;
    /// review: p(keep) < threshold (or choice != "keep") => rejected.
    double review_keep_threshold = 0.5;
    double review_behaviour_threshold = 0.65;
    /// speaking_gate: drop silently when:
    /// - p(should_engage) < gate_silent_threshold && p(to_lilia) < gate_to_her_guard, OR
    /// - addressee in {others, closing} && p(should_engage) < gate_non_target_threshold && p(to_lilia) < gate_to_her_guard.
    double gate_silent_threshold = 0.30;
    double gate_non_target_threshold = 0.45;
    double gate_to_her_guard = 0.20;
    /// speaking_gate: zero-chat-model `react` and `repeat` fast paths piggybacked on the gate call.
    bool gate_fast_actions = false;
    double gate_react_threshold = 0.75;
    double gate_repeat_threshold = 0.75;
    /// Decision-gated Round-0 `<untrusted_sticker_candidates>` injection and jargon definition inlining.
    bool tail_gating = false;
    double tail_sticker_threshold = 0.35;
    double tail_jargon_inline_threshold = 0.50;
    /// speaking_gate: when p(mid_burst) >= threshold, pause briefly once before re-evaluating.
    double gate_mid_burst_threshold = 0.75;
    u32 gate_mid_burst_wait_seconds = 4;
    /// Seconds after lilia's last reply during which unaddressed group turns
    /// bypass the speaking gate (keeps fast follow-ups while prompt cache is
    /// warm); 0 means never bypass the gate when unaddressed.
    u32 gate_bypass_window_seconds = 120;
    /// Include archived images of new messages in speaking_gate input.
    bool gate_images = true;
    /// image_resolution: p(needs_high_resolution) >= threshold => "high", else "medium".
    double image_resolution_high_threshold = 0.35;
    /// image_skip: p(skip_ambient_image) >= threshold => omit standalone ambient image.
    double image_skip_threshold = 0.80;
};

struct Config {
    McpConfig mcp;
    OneBotConfig onebot;
    ModelConfig model;
    DecisionConfig decision;
    SearchConfig search;
    ChatConfig chat;
    ArchiveConfig archive;
    LearningConfig learning;
    MemoryConfig memory;
    StickerConfig stickers;
    /// Database and persona location; empty means the platform default.
    std::string data_dir;
    std::string log_level = "info";
};

/// Reads JSON (comments allowed). Unknown keys are errors so typos surface.
/// Secret fields of the form "$NAME" are replaced from the environment; a
/// literal secret is only accepted when the file is private to its owner.
/// `resolve_secrets = false` leaves every secret empty and skips the checks;
/// for inspection tools that never call a model.
Result<Config> load_config(const std::filesystem::path &path, bool resolve_secrets = true);

/// Parses config text without touching the file system or environment.
Result<Config> parse_config(std::string_view text);

/// "$NAME" -> value of NAME (error when unset or empty); anything else as-is.
Result<std::string> resolve_secret(std::string_view value, std::string_view field);

/// $XDG_DATA_HOME/lilia or ~/.local/share/lilia; %LOCALAPPDATA%/lilia on Windows.
std::filesystem::path default_data_dir();

/// ~/.config/lilia/config.json (XDG); %APPDATA%/lilia/config.json on Windows.
std::filesystem::path default_config_path();

} // namespace lilia
