#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

#include <lighter/async/io/watcher.h>

#include <xmake/bin2obj/voice_md.hpp>

#include <lilia/chat/delivery.h>
#include <lilia/chat/typos.h>
#include <lilia/learn/frequency.h>
#include <lilia/learn/learner.h>
#include <lilia/log.h>

// One reply: send the model's text the way MaiBot sends it.

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

/// Retrieve expressions only when at least five have been learned.
constexpr usize k_min_candidates = 5;

/// MaiBot's fallback sample (without embeddings) and its MMR weighting.
constexpr usize k_fallback_draw = 5;
constexpr usize k_min_repeated = 10;
constexpr double k_mmr_lambda = 0.85;

/// MaiBot's response_splitter: more pieces than this go out as one message;
/// the rest are packed into at most this many messages.
constexpr usize k_max_pieces = 8;
constexpr usize k_max_messages = 3;

std::string speaker(const Responder *r, const store::StoredMessage &message) {
    if (message.from_self) return r->config.chat.name + "（她自己）";
    return message.sender_name.empty() ? std::to_string(message.sender_id) : message.sender_name;
}

std::string_view quoted_phrase(std::string_view style) {
    for (const auto [open, close] : {
             std::pair{std::string_view("\""), std::string_view("\"")},
             std::pair{std::string_view("“"), std::string_view("”")},
             std::pair{std::string_view("「"), std::string_view("」")},
             std::pair{std::string_view("『"), std::string_view("』")},
             std::pair{std::string_view("‘"), std::string_view("’")},
             std::pair{std::string_view("'"), std::string_view("'")},
         }) {
        const auto start = style.find(open);
        if (start != std::string_view::npos) {
            const auto end = style.find(close, start + open.size());
            if (end != std::string_view::npos) {
                return style.substr(start + open.size(), end - (start + open.size()));
            }
        }
    }
    return style;
}

/// The learned expressions `chat` may use, retrieved against `query` by
/// embedding (MMR for variety, at most `top_k`), or a weighted sample without
/// embeddings; empty when too few are learned.
Task<std::vector<store::Expression>> expression_candidates(Responder *r, store::ChatKey chat, std::string query, usize top_k) {
    const auto &learning = r->config.learning;
    if (!learning.enabled) co_return std::vector<store::Expression>{};
    auto rows = r->store.expressions(0);
    if (rows.has_error()) co_return std::vector<store::Expression>{};
    const auto frequent = r->store.frequent_terms(chat);
    std::erase_if(*rows, [&](const store::Expression &row) {
        if (learning.checked_only && !row.checked) return true;
        if (learn::shares(learning.expression_groups, chat.id, row.chat.id)) return false;
        if (!learning.expression_groups.empty() && row.chat.type != "private" && chat.type != "private" && frequent.has_value()) {
            const auto phrase = quoted_phrase(row.style);
            const auto norm_phrase = learn::normalize_match_text(phrase);
            const auto norm_style = learn::normalize_match_text(row.style);
            if (std::ranges::any_of(*frequent, [&](const store::FrequentTerm &ft) {
                    const auto norm_ft = learn::normalize_match_text(ft.term);
                    return (!norm_phrase.empty() && norm_ft == norm_phrase) || norm_ft == norm_style;
                })) {
                return false;
            }
        }
        return true;
    });
    if (rows->size() < k_min_candidates) co_return std::vector<store::Expression>{};

    std::vector<store::Expression> candidates;
    if (r->memory) {
        // MaiBot's expression retrieval: by meaning, MMR for variety.
        std::vector<retrieval::Document> documents;
        for (const auto &row : *rows) documents.push_back({.id = row.id, .texts = {learn::expression_text(row.situation, row.style)}});
        const auto matches = co_await r->memory->retriever.search(retrieval::k_expression_task, std::move(query), documents,
                                                                  {.top_k = top_k, .mmr_lambda = k_mmr_lambda});
        for (const auto &match : matches) candidates.push_back((*rows)[match.index]);
        if (candidates.size() < std::min(k_min_candidates, top_k)) candidates.clear();
    }
    if (candidates.empty()) candidates = sample_fallback(*std::move(rows), r->rng);
    if (candidates.size() > top_k) candidates.resize(top_k);
    co_return candidates;
}

} // namespace

namespace detail {

std::vector<store::Jargon> visible_jargon_terms(Responder *r, const store::ChatKey &chat) {
    if (!r->config.learning.enabled || !r->config.learning.jargon) return {};
    auto terms = r->store.jargon_terms();
    if (terms.has_error()) return {};
    auto frequent = r->store.frequent_terms(chat);
    if (!r->config.learning.jargon_groups.empty()) {
        std::erase_if(*terms, [&](const store::Jargon &term) {
            if (term.created_by == "MANUAL") return false;
            if (frequent.has_value()) {
                const auto norm_term = learn::normalize_match_text(term.content);
                if (std::ranges::any_of(*frequent,
                                        [&](const store::FrequentTerm &ft) { return learn::normalize_match_text(ft.term) == norm_term; })) {
                    return false;
                }
            }
            auto chats = r->store.jargon_chats(term.id);
            return chats.has_value() &&
                   std::ranges::none_of(*chats, [&](i64 id) { return learn::shares(r->config.learning.jargon_groups, chat.id, id); });
        });
    }
    return std::move(*terms);
}

Task<std::vector<std::string>> find_expressions_for(Responder *r, store::ChatKey chat, std::string situation, usize count) {
    const auto candidates = co_await expression_candidates(r, chat, std::move(situation), count);
    std::vector<std::string> out;
    std::vector<i64> ids;
    out.reserve(candidates.size());
    ids.reserve(candidates.size());
    for (const auto &row : candidates) {
        out.push_back(std::format("当{}时，可以{}", row.situation, row.style));
        ids.push_back(row.id);
    }
    if (!ids.empty()) {
        std::ignore = r->store.touch_expressions(ids, r->now());
    }
    co_return out;
}

std::string_view voice_rules() {
    auto voice = embedded(xmake::voice_md);
    while (voice.ends_with('\n') || voice.ends_with('\r')) voice.remove_suffix(1);
    return voice;
}

Task<Delivered> deliver(Responder *r, store::ChatKey chat, Plan plan, std::vector<store::StoredMessage> log_lines,
                        store::StoredMessage target, ChatInfo info, std::chrono::steady_clock::time_point model_started) {
    const auto decided = model_started;
    const auto &settings = r->config.chat;
    // Emoji go unless people use them (they show up in learned expressions).
    auto styles = r->store.expression_styles();
    const ReplyLimits limits{
        .max_bytes = settings.max_reply_bytes,
        .max_code_points = plan.style == ReplyStyle::SHORT  ? settings.short_reply_chars :
                           plan.style == ReplyStyle::NORMAL ? settings.normal_reply_chars :
                                                              settings.long_reply_chars,
        .kept_emoji = emoji_in(styles.has_value() ? *styles : std::vector<std::string>{}),
        .keep_asides = plan.style == ReplyStyle::LONG,
    };
    // Every repair is logged by kind (never the text) so their rates can be read.
    const auto log_repairs = [&](const Repaired &repaired, std::string_view who, std::string_view model) {
        if (repaired.repairs.empty()) return;
        std::string kinds;
        for (const auto kind : repaired.repairs) kinds += std::format("{}{}", kinds.empty() ? "" : ", ", kind);
        log::warn("{} {} output repaired ({}): {}", describe(chat), who, model, kinds);
    };
    Repaired repaired;
    if (!plan.text.empty()) {
        // When delivery cleanup leaves nothing, ask her to write again.
        repaired = repair_reply(plan.text, log_lines, info, settings.aliases, limits);
        log_repairs(repaired, "model", r->config.model.model);
        if (repaired.text.empty())
            co_return Delivered{.refused = "这句话修完什么都不剩了（只剩名字、引号、括号或者表情），没有发；换个说法再写。"};
    }
    const auto &reply = repaired.text;

    // Casual replies go out the way MaiBot sends them: split at punctuation,
    // neighbours merged at random, a homophone typo now and then (sometimes
    // corrected right after), at most three messages. A long reply is on
    // purpose (an explanation, a copypasta): one message, untouched.
    std::vector<Segment> segments;
    if (plan.style == ReplyStyle::LONG) {
        if (auto clean = first_lines(reply, std::numeric_limits<usize>::max()); !clean.empty()) {
            segments.push_back({.text = std::move(clean)});
        }
    } else {
        // Every line, trimmed, blank ones dropped; no spaces around English
        // words, which the split would take for breaks.
        const auto casual = tighten_spacing(first_lines(reply, std::numeric_limits<usize>::max()));

        auto names = settings.aliases;
        names.push_back(settings.name);
        names.push_back(info.self_name);
        names.push_back(r->self.nickname);
        if (auto known = r->store.sender_names(chat); known.has_value()) names.insert(names.end(), known->begin(), known->end());
        for (const auto &line : log_lines) names.push_back(line.sender_name);
        segments = add_typos(split_segments(casual, r->rng), settings.typos, r->rng, names);
        if (segments.size() > k_max_pieces) {
            segments.clear();
            for (auto &whole : whole_message(casual)) segments.push_back({.text = std::move(whole)});
        }
        segments = pack_segments(std::move(segments), k_max_messages);
    }
    std::vector<std::string> bubbles;
    for (const auto &segment : segments) bubbles.push_back(segment.text);
    if (bubbles.empty()) {
        log::warn("model returned an empty reply for {}", describe(chat));
        co_return Delivered{};
    }
    if (r->observer) r->observer(chat, plan, bubbles);

    std::optional<i64> sent_id;
    usize sent = 0;
    std::vector<store::StoredMessage> own; ///< what went out, for her own facts
    for (usize i = 0; i < segments.size(); ++i) {
        // Each message waits for its "typing". The first was being typed since
        // the model decided, so a short one goes out as soon as it is
        // written; a deliberate long reply's first goes out at once.
        if (r->realtime && (i > 0 || plan.style != ReplyStyle::LONG)) {
            const auto typing = typing_wait(segments[i].text, settings.typing_speed, i == 0 ? decided : std::chrono::steady_clock::now(),
                                            std::chrono::steady_clock::now());
            if (typing.count() > 0) co_await lighter::sleep(typing);
        }
        onebot::Message message;
        if (i == 0 && plan.quote && chat.type == "group" && plan.target > 0) {
            message.push_back(onebot::reply_segment(plan.target));
        } else if (segments[i].quote_previous && sent_id) {
            message.push_back(onebot::reply_segment(*sent_id));
        }
        std::string text = segments[i].text;
        if (i == 0 && plan.at && chat.type == "group" && target.sender_id > 0 && !target.from_self) {
            message.push_back(onebot::at_segment(target.sender_id));
            if (!text.starts_with(' ')) text = " " + text;
        }
        message.push_back(onebot::text_segment(std::move(text)));
        sent_id = co_await send_and_record(r, chat, std::move(message));
        if (!sent_id) break;
        if (i == 0) {
            log::info("{} first message out {} ms after the decision", describe(chat),
                      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - decided).count());
        }
        own.push_back({.chat = chat, .message_id = *sent_id, .time = r->now(), .text = segments[i].text, .from_self = true});
        ++sent;
    }
    if (sent == 0) co_return Delivered{};
    // Background async fact extraction disabled in favor of explicit model memory tools
    // (remember, update_fact, forget_fact).

    std::string said;
    for (usize i = 0; i < sent; ++i) said += (said.empty() ? "" : " ") + bubbles[i];
    std::vector<i64> ids;
    for (const auto &message : own) ids.push_back(message.message_id);
    co_return Delivered{.sent = true, .said = std::move(said), .message_ids = std::move(ids)};
}

} // namespace detail

std::vector<store::Expression> sample_fallback(std::vector<store::Expression> pool, std::mt19937 &rng) {
    if (pool.empty()) return {};
    // MaiBot's fallback without embeddings: weights mapped from counts onto
    // 1..5; five from everything, five from patterns learned more than once.
    const auto [low, high] = std::ranges::minmax(pool | std::views::transform(&store::Expression::count));
    const auto weight = [&](const store::Expression &row) {
        return high == low ? 1.0 : 1.0 + 4.0 * static_cast<double>(row.count - low) / static_cast<double>(high - low);
    };
    std::vector<store::Expression> picked;
    const auto draw = [&](const std::vector<const store::Expression *> &from, usize count) {
        std::vector<double> weights;
        for (const auto *row : from) weights.push_back(std::ranges::contains(picked, row->id, &store::Expression::id) ? 0.0 : weight(*row));
        for (usize n = 0; n < count; ++n) {
            if (std::ranges::all_of(weights, [](double w) { return w == 0; })) break;
            std::discrete_distribution<usize> pick(weights.begin(), weights.end());
            const auto index = pick(rng);
            picked.push_back(*from[index]);
            weights[index] = 0;
        }
    };
    std::vector<const store::Expression *> everything;
    std::vector<const store::Expression *> repeated;
    for (const auto &row : pool) {
        everything.push_back(&row);
        if (row.count > 1) repeated.push_back(&row);
    }
    draw(everything, k_fallback_draw);
    if (repeated.size() >= k_min_repeated) draw(repeated, k_fallback_draw);
    return picked;
}

} // namespace lilia::chat
