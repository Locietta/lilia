#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/chat/context.h>
#include <lilia/chat/responder.h>
#include <lilia/error.h>
#include <lilia/onebot/message.h>
#include <lilia/provider/common.h>
#include <lilia/provider/history.h>
#include <lilia/store/store.h>
#include <lilia/text.h>

// What the parts of the responder share: responder.cpp (connections,
// ingest, the turn worker), turn.cpp (the model loop), reply.cpp (the
// reply delivery), notices.cpp (notice lines) and calls.cpp
// (model calls and sending).

namespace lilia::chat::detail {

/// A prompt compiled into the binary.
inline std::string_view embedded(std::span<const std::byte> content) noexcept { return embedded_text(content); }

/// Waits up to `duration` seconds in a group chat, waking early when addressed.
lighter::Task<> wait_until_addressed(Responder::ChatState &state, std::chrono::seconds duration);

/// "group:123" for logs.
std::string describe(const store::ChatKey &chat);

/// Sends one message through the outbox or the live session; its id, or
/// nullopt when it could not be sent.
lighter::Task<std::optional<i64>> send_message(Responder *r, const store::ChatKey &chat, onebot::Message message);

/// Sends one message and records it as lilia's own (as `text` when given,
/// else as rendered); its id, or nullopt when it could not be sent.
/// clean_segments archives text segments and learning context using `text` too.
lighter::Task<std::optional<i64>> send_and_record(Responder *r, const store::ChatKey &chat, onebot::Message message, std::string text = {},
                                                  bool clean_segments = false);

/// One OneBot action through the live session; false when it is gone or the
/// call failed.
lighter::Task<bool> call_action(Responder *r, std::string action, std::string params);

/// Runs one model call, records its usage, and returns the completed output
/// items (nullopt on failure, with the error in `failure` when given).
lighter::Task<std::optional<std::vector<provider::OutputItem>>>
call_model(Responder *r, provider::Provider &provider, std::string model, std::string_view purpose, const store::ChatKey &chat,
           const provider::History &history, const std::vector<provider::ToolDefinition> &tools, Error *failure = nullptr);

/// A chat model call, then each model fallback in turn while they fail.
/// Returns the completed output items, or the terminal Error (preferring any
/// ErrorCode::CONTEXT_EXHAUSTED encountered so callers can force-trim and retry).
lighter::Task<Result<std::vector<provider::OutputItem>>> call_chat(Responder *r, std::string_view purpose, const store::ChatKey &chat,
                                                                   const provider::History &history,
                                                                   const std::vector<provider::ToolDefinition> &tools);

/// Synchronizes a 2x inline-image overflow with a `log_anchor` slide when the
/// window is already past 1.3x of `context_messages` or `context_bytes` so
/// prefix caches reset once instead of twice. Returns true when `rows` was
/// trimmed and replaced.
bool sync_window_images(Responder *r, const store::ChatKey &chat, std::vector<store::StoredMessage> &rows);

/// Force-trims `log_anchor`, `image_anchor_row`, `state.records` (keeping at
/// most 2 bounded current-cycle records without extra attachments), and frozen
/// snapshots after `ErrorCode::CONTEXT_EXHAUSTED`, updating `rows` in-place.
void force_trim_context(Responder *r, const store::ChatKey &chat, u64 cycle, std::vector<store::StoredMessage> &rows);

/// Text after the last non-text item; earlier text is narration such as
/// "let me search for that".
std::string final_text(const std::vector<provider::OutputItem> &items);

/// A person in a notice line: her name in the chat, the name on their newest
/// message, or their QQ number.
std::string person(Responder *r, const store::ChatKey &chat, i64 user);

/// Who did what a notice line tells (a poke's poker); 0 when unknown.
i64 notice_actor(const store::StoredMessage &line);

/// She has stickers she may send.
bool stickers_ready(Responder *r);

/// The model's find_sticker: the registered stickers closest to `feeling`
/// (by embedding, or by words without one), at most `stickers.candidates`.
lighter::Task<std::vector<store::Sticker>> find_stickers(Responder *r, std::string feeling);

/// Stickers fitting `feeling` with bounded count, optional shared dense query
/// (for `"none"`-mode single-flight reuse), and optional MMR diversity.
lighter::Task<std::vector<store::Sticker>> find_stickers_for(Responder *r, std::string feeling, usize count, std::string dense_query = {},
                                                             double mmr_lambda = 0);

/// Sends `sticker` as a QQ sticker and records it ("[表情: 描述]"); false
/// when it could not be read or sent.
lighter::Task<bool> send_sticker(Responder *r, store::ChatKey chat, store::Sticker sticker);

/// What one reply came to.
struct Delivered {
    bool sent = false;
    std::vector<i64> message_ids; ///< of her messages, in order
    /// Why nothing was attempted (the target was recalled, or is hers), for
    /// the model.
    std::string refused;
    bool refresh = false; ///< skip remaining calls and read new lines before deciding again
    /// Not sent: nobody called her and the reply was not to her
    /// (`chat.unaddressed_drop_probability`); the turn ends in silence.
    bool held_back = false;
};

/// Jargon terms visible to `chat`, filtered by scope, sharing groups and frequent terms.
std::vector<store::Jargon> visible_jargon_terms(Responder *r, const store::ChatKey &chat,
                                                const std::vector<store::FrequentTerm> *frequent = nullptr);

/// Looks up one active slang term visible to `chat` in O(1) via the cached index.
std::optional<store::Jargon> lookup_jargon_term(Responder *r, const store::ChatKey &chat, std::string_view term_query);

/// Finds learned expressions fitting `situation` (`dense_query` overrides the
/// embedding query when given, e.g. for "none"-mode sharing); empty when none found or learning is off.
lighter::Task<std::vector<std::string>> find_expressions_for(Responder *r, store::ChatKey chat, std::string situation, usize count = 8,
                                                             std::string dense_query = {});

std::string_view voice_rules();

/// Shared across every reply attempt in one turn, including typing waits.
struct ReplyGuard {
    i64 seen_row = 0; ///< newest row rendered for the current model call
    bool refused = false;
};

/// Sends the model's reply and records what she said.
lighter::Task<Delivered> deliver(Responder *r, store::ChatKey chat, Plan plan, std::vector<store::StoredMessage> log_lines,
                                 store::StoredMessage target, ChatInfo info, std::chrono::steady_clock::time_point model_started,
                                 ReplyGuard *guard = nullptr, bool in_active_chat = false, bool gate_passed = false);

/// The model prompt for this kind of chat: `{situation}` in
/// `prompt` becomes the group or private variant, then `values` are filled.
std::string situated(std::string_view prompt, const store::ChatKey &chat, std::vector<std::pair<std::string_view, std::string_view>> values,
                     std::string_view group, std::string_view private_chat);

/// Read-only snapshot of this chat's dynamic runtime state (for inspect_self).
std::string self_state(Responder *r, const store::ChatKey &chat, std::string_view presence);

} // namespace lilia::chat::detail
