#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>
#include <lilia/store/learn_store.h>
#include <lilia/store/memory_store.h>
#include <lilia/store/message_store.h>
#include <lilia/store/sqlite.h>
#include <lilia/store/sticker_store.h>
#include <lilia/store/telemetry_store.h>
#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

struct Store {
    static Result<Store> open(const std::filesystem::path &path);
    /// Existing database without schema changes; for inspection tools.
    static Result<Store> open_readonly(const std::filesystem::path &path);
    static Result<Store> open_memory();

    /// Duplicates (same chat and message id) are ignored.
    Result<void> add_message(const StoredMessage &message);

    /// The newest `limit` messages of a chat, oldest first.
    Result<std::vector<StoredMessage>> recent_messages(const ChatKey &chat, usize limit);

    /// One stored message by its QQ id (row_id set); nullopt when not stored.
    Result<std::optional<StoredMessage>> message(const ChatKey &chat, i64 message_id);

    /// The name `user_id` had on their newest stored message in `chat`;
    /// empty when they have none.
    Result<std::string> sender_name(const ChatKey &chat, i64 user_id);

    Result<void> add_llm_call(const LlmCall &call);

    Result<i64> add_planner_turn(const PlannerTurn &turn);
    Result<void> set_planner_turn_sent(i64 id, std::string_view message_ids);
    /// A chat's planner rounds since `since`, oldest first.
    Result<std::vector<PlannerTurn>> planner_turns(const ChatKey &chat, i64 since);
    /// Forgets rounds older than `before`; returns how many went.
    Result<i64> prune_planner_turns(i64 before);

    /// Reminders: pending until they fire or are cancelled.
    Result<i64> add_reminder(const Reminder &reminder);
    /// A chat's pending reminders, soonest first.
    Result<std::vector<Reminder>> pending_reminders(const ChatKey &chat);
    /// Every chat's pending reminders due by `now`, soonest first.
    Result<std::vector<Reminder>> due_reminders(i64 now);
    /// Ends a pending reminder ("fired" or "cancelled"); false when it was
    /// not pending in `chat`.
    Result<bool> end_reminder(const ChatKey &chat, i64 id, std::string_view state);

    /// Hindsight feedback: how far a chat has been judged, labels (one per
    /// message, the first kept), effects of her messages, fitted models.
    Result<i64> feedback_progress(const ChatKey &chat);
    Result<void> set_feedback_progress(const ChatKey &chat, i64 through_row);
    Result<void> add_addressee_label(const AddresseeLabel &label);
    /// Labels with this feature version (0: any); `source` empty: all.
    Result<std::vector<AddresseeLabel>> addressee_labels(i64 feature_version, std::string_view source = {});
    Result<void> add_reply_effect(const ReplyEffect &effect);
    Result<std::vector<ReplyEffect>> reply_effects(const ChatKey &chat, i64 since);
    Result<void> save_addressee_model(const AddresseeModel &model);
    Result<std::vector<AddresseeModel>> addressee_models();
    /// The reward of every sticker she has sent and had judged, by id.
    Result<std::map<i64, StickerReward>> sticker_rewards();

    /// Input plus output tokens of the calls at or after `since` (unix
    /// seconds): all of them, those made for chats (group and private), or
    /// the background ones (learning, sticker tagging).
    Result<u64> tokens_since(i64 since, TokenScope scope = TokenScope::ALL);

    Result<void> add_media(const MediaRecord &media);

    /// Media rows of one message, in segment order.
    Result<std::vector<MediaRecord>> message_media(const ChatKey &chat, i64 message_id);

    /// A description already made for the same content; empty when none.
    Result<std::string> media_description(std::string_view sha1);

    /// Replaces the plain-text projection of a stored message (e.g. once its
    /// images have been described).
    Result<void> update_message_text(const ChatKey &chat, i64 message_id, std::string_view text);

    /// Adds a pattern learned in `chat`, or counts it again when that chat
    /// already has the style (the newest situation leads; all are kept).
    /// Returns its id.
    Result<i64> learn_expression(const ChatKey &chat, std::string_view situation, std::string_view style, i64 now);

    /// Marks patterns as selected now.
    Result<void> touch_expressions(const std::vector<i64> &ids, i64 now);

    /// A person approves (or withdraws approval of) a pattern.
    Result<void> set_expression_checked(i64 id, bool checked);

    Result<void> add_expression_review(const ExpressionReview &review);

    /// Review verdicts, newest first; `verdict` empty lists all.
    Result<std::vector<ExpressionReview>> expression_reviews(std::string_view verdict, usize limit);

    Result<std::optional<ExpressionReview>> expression_review(i64 id);

    /// All slang terms, most seen first.
    Result<std::vector<Jargon>> jargon_terms();

    Result<std::optional<Jargon>> jargon_by_content(std::string_view content);

    /// Counts a sighting of `content` in `chat` with its evidence (the newest
    /// `keep_evidence` are kept per term); creates the term. Returns it.
    Result<Jargon> add_jargon_hit(std::string_view content, const ChatKey &chat, std::string_view snippet, i64 now, usize keep_evidence);

    Result<std::vector<JargonEvidence>> jargon_evidence(i64 jargon_id, usize limit);

    /// Chats (ids) a term has been seen in.
    Result<std::vector<i64>> jargon_chats(i64 jargon_id);

    /// Records an inference: meaning, verdict and the count it was made at.
    Result<void> set_jargon_inference(i64 id, std::string_view meaning, i64 is_jargon, i64 at_count, bool complete);

    /// A person defines (or redefines) a term; inference leaves it alone.
    Result<void> set_jargon_manual(std::string_view content, std::string_view meaning, i64 now);

    Result<void> delete_jargon(std::string_view content);

    /// Adds a batch's tallies to `chat`'s high-frequency terms, keeps the top
    /// `max_terms` (by occurrences, then messages, longer first, then text)
    /// and re-ranks them.
    Result<void> merge_frequent_terms(const ChatKey &chat, const std::vector<TermTally> &tallies, i64 now, usize max_terms);

    /// A chat's high-frequency terms, by rank.
    Result<std::vector<FrequentTerm>> frequent_terms(const ChatKey &chat);

    /// Patterns, most counted first; `limit` 0 returns all of them.
    Result<std::vector<Expression>> expressions(usize limit);

    /// The style text of every learned expression (no vectors), in no order.
    Result<std::vector<std::string>> expression_styles();

    /// Messages of `chat` stored after row `after_row`, oldest first (with
    /// row_id set), at most `limit`.
    Result<std::vector<StoredMessage>> messages_after(const ChatKey &chat, i64 after_row, usize limit);
    /// The newest `limit` messages of `chat` stored before row `before_row`,
    /// oldest first (with row_id set).
    Result<std::vector<StoredMessage>> messages_before(const ChatKey &chat, i64 before_row, usize limit);

    Result<void> add_chunk(const MemoryChunk &chunk);

    /// The last message row covered by chunks of `chat` (0: none).
    Result<i64> last_chunk_row(const ChatKey &chat);

    /// All chunks of `chat`, oldest first.
    Result<std::vector<MemoryChunk>> chunks(const ChatKey &chat);

    /// The search text of every chunk of every chat (for the embedding backfill).
    Result<std::vector<std::string>> search_texts();

    Result<void> add_summary(const ChatSummary &summary);

    /// The last message row covered by summaries of `chat` of `kind` (0: none).
    Result<i64> last_summary_row(const ChatKey &chat, std::string_view kind = k_rolling_summary);

    /// Summaries of `chat` of `kind`, oldest first; `limit` > 0 keeps only the newest.
    Result<std::vector<ChatSummary>> summaries(const ChatKey &chat, usize limit, std::string_view kind = k_rolling_summary);

    /// Every summary of every chat, of either kind.
    Result<std::vector<ChatSummary>> all_summaries();

    /// The sticker with this content hash, if known.
    Result<std::optional<Sticker>> sticker_by_hash(std::string_view sha1);
    Result<std::optional<Sticker>> sticker_by_id(i64 id);
    Result<i64> add_sticker(const Sticker &sticker);
    /// Counts another sighting, which adds 1 to its decayed heat; returns the
    /// sticker as it is now.
    Result<Sticker> sticker_seen(i64 id, i64 time, double half_life_days);
    /// Machine tags and the status; the tags and description of a sticker a
    /// person edited stay as they are.
    Result<void> describe_sticker(i64 id, std::string_view description, std::string_view tags, std::string_view status);
    /// A person's tags and description, kept from then on.
    Result<void> edit_sticker(i64 id, std::string_view tags, std::string_view description);
    /// Adds a sighting's snippet (only the newest `keep` stay) and counts it;
    /// returns the sticker as it is now.
    Result<Sticker> add_sticker_evidence(i64 id, const ChatKey &chat, std::string_view snippet, bool own, i64 time, usize keep);
    /// The newest `limit` snippets of a sticker, oldest first.
    Result<std::vector<StickerEvidence>> sticker_evidence(i64 id, usize limit);
    /// The usage inferred at `at_count` snippets (nullopt: unchanged), and its
    /// tags unless a person edited them.
    Result<void> set_sticker_usage(i64 id, std::optional<std::string_view> usage, std::optional<std::string_view> tags, i64 at_count);
    /// Forgets a group's snippets; returns how many went.
    Result<i64> delete_sticker_evidence_of_group(i64 chat_id);
    Result<void> set_sticker_status(i64 id, std::string_view status);
    /// Counts one of her sends, which adds 2 to its decayed heat.
    Result<void> sticker_used(i64 id, i64 time, double half_life_days);
    /// Stickers with this status, most seen first: an order for listing them;
    /// current_heat is what ranks them.
    Result<std::vector<Sticker>> stickers(std::string_view status);

    Result<void> add_fact(const PersonFact &fact);

    /// Facts about `person_id`, newest first; `limit` 0 returns all.
    Result<std::vector<PersonFact>> facts(i64 person_id, usize limit);

    /// Every fact about everyone.
    Result<std::vector<PersonFact>> all_facts();

    Result<void> delete_fact(i64 id);
    Result<bool> update_fact(const ChatKey &chat, i64 id, std::string_view fact, i64 time);
    Result<bool> forget_fact(const ChatKey &chat, i64 id);

    /// Stored vectors of `profile` for these text hashes: (hash, raw
    /// little-endian float32) for each one found.
    Result<std::vector<std::pair<std::string, std::string>>> embeddings(std::string_view profile, const std::vector<std::string> &hashes);

    /// Stores (hash, vector) rows under `profile`, in one transaction.
    Result<void> add_embeddings(std::string_view profile, const std::vector<std::pair<std::string, std::string>> &rows);

    /// Drops vectors of every other profile (another model); returns how many.
    Result<i64> delete_embeddings_except(std::string_view profile);

    /// The stretch of `group_id` already learned from; nullopt when none.
    Result<std::optional<LearnedSpan>> learned_span(i64 group_id);
    /// Widens the span to cover [first_time, last_time].
    Result<void> extend_learned_span(i64 group_id, i64 first_time, i64 last_time);

    /// Deletes the patterns with these ids.
    Result<void> delete_expressions(const std::vector<i64> &ids);

    /// Keeps the `keep` most counted (then most recent) patterns.
    Result<void> prune_expressions(usize keep);

    Database database;
};

} // namespace lilia::store
