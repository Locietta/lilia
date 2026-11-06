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
#include <lilia/text.h>

// One reply: send the model's text the way MaiBot sends it.

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

/// MaiBot's fallback sample (without embeddings) and its MMR weighting.
constexpr usize k_fallback_draw = 5;
constexpr usize k_min_repeated = 10;
constexpr double k_mmr_lambda = 0.85;

std::string speaker(const Responder *r, const store::StoredMessage &message) {
    if (message.from_self) return r->config.chat.name + "（她自己）";
    return message.sender_name.empty() ? std::to_string(message.sender_id) : message.sender_name;
}

/// The learned expressions `chat` may use, retrieved against `query` by
/// embedding (MMR for variety, at most `top_k`), or a relevance-filtered weighted sample without
/// embeddings; empty when no visible patterns match.
Task<std::vector<store::Expression>> expression_candidates(Responder *r, store::ChatKey chat, std::string query, usize top_k) {
    const auto &learning = r->config.learning;
    if (!learning.enabled) co_return std::vector<store::Expression>{};
    auto rows = r->store.expressions(0);
    if (rows.has_error()) co_return std::vector<store::Expression>{};
    std::erase_if(*rows, [&](const store::Expression &row) {
        if (learning.checked_only && !row.checked) return true;
        return !learn::shares(learning.expression_groups, chat.id, row.chat.id);
    });
    if (rows->empty()) co_return std::vector<store::Expression>{};

    std::vector<store::Expression> candidates;
    if (r->memory) {
        // MaiBot's expression retrieval: by meaning, MMR for variety.
        std::vector<retrieval::Document> documents;
        for (const auto &row : *rows) documents.push_back({.id = row.id, .texts = {learn::expression_text(row.situation, row.style)}});
        const auto matches = co_await r->memory->retriever.search(retrieval::k_expression_task, query, documents,
                                                                  {.top_k = top_k, .min_similarity = 0.35, .mmr_lambda = k_mmr_lambda});
        for (const auto &match : matches) candidates.push_back((*rows)[match.index]);
    }
    if (candidates.empty()) {
        const auto query_terms = learn::meaningful_terms(query);
        std::erase_if(*rows, [&](const store::Expression &row) {
            // Media placeholders are stop words for term counting, but remain
            // meaningful scene cues when no embedding match is available.
            if ((query.contains("[图片") || query.contains("[表情")) && (row.situation.contains("图片") || row.situation.contains("发图") ||
                                                                         row.situation.contains("丢图") || row.situation.contains("梗图")))
                return false;
            if ((query.contains("[图片") || query.contains("[表情")) && row.situation.contains("表情")) return false;
            const auto row_terms = learn::meaningful_terms(row.situation + " " + row.style);
            return std::ranges::none_of(query_terms, [&](const auto &q) {
                const auto norm_q = learn::normalize_match_text(q);
                if (norm_q.empty()) return false;
                return std::ranges::any_of(row_terms, [&](const auto &r) { return norm_q == learn::normalize_match_text(r); });
            });
        });
        candidates = sample_fallback(*std::move(rows), r->rng);
    }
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
    out.reserve(candidates.size());
    bool has_behaviour = false;
    for (const auto &row : candidates) {
        const bool behaviour = row.style == "保持沉默（stay_silent）" || row.style == "仅发表情包";
        if (behaviour && has_behaviour) continue;
        has_behaviour |= behaviour;
        out.push_back(std::format("当{}时，可以{}", row.situation, row.style));
    }
    co_return out;
}

std::string_view voice_rules() {
    auto voice = embedded(xmake::voice_md);
    while (voice.ends_with('\n') || voice.ends_with('\r')) voice.remove_suffix(1);
    return voice;
}

Task<Delivered> deliver(Responder *r, store::ChatKey chat, Plan plan, std::vector<store::StoredMessage> log_lines,
                        store::StoredMessage target, ChatInfo info, std::chrono::steady_clock::time_point model_started,
                        ReplyGuard *guard) {
    const auto decided = model_started;
    const auto &settings = r->config.chat;
    if (plan.style != ReplyStyle::SHORT && (plan.to_her == "group" || plan.to_her == "no" || plan.to_her == "unsure")) {
        log::warn("{} reply style clamped to short for to_her={}", describe(chat), plan.to_her);
        plan.style = ReplyStyle::SHORT;
    }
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
    std::vector<Segment> segments;
    usize remaining = limits.max_code_points;
    usize remaining_bytes = limits.max_bytes;
    const usize max_messages = plan.style == ReplyStyle::NORMAL ? 3 : 1;
    if (plan.messages.size() > 3) log::warn("{} reply has more than three bubbles; extras dropped", describe(chat));
    for (usize i = 0; i < std::min<usize>(3, plan.messages.size()); ++i) {
        if (segments.size() >= max_messages || remaining == 0 || remaining_bytes == 0) break;
        auto bubble_limits = limits;
        bubble_limits.max_bytes = remaining_bytes;
        bubble_limits.max_code_points = plan.style == ReplyStyle::LONG ? remaining : std::numeric_limits<usize>::max();
        auto repaired = repair_reply(plan.messages[i], log_lines, info, settings.aliases, bubble_limits);
        log_repairs(repaired, "model", r->config.model.model);
        auto clean = first_lines(repaired.text, std::numeric_limits<usize>::max());
        clean = bounded_utf8(clean, remaining_bytes);
        if (plan.style != ReplyStyle::LONG) {
            clean = tighten_spacing(clean);
            auto fitted = fit_budget(clean, remaining);
            if (fitted != clean) log::warn("{} reply bubble trimmed to remaining casual budget", describe(chat));
            clean = std::move(fitted);
        }
        if (clean.empty()) continue;
        remaining -= std::min(remaining, count_code_points(clean));
        remaining_bytes -= std::min(remaining_bytes, clean.size());
        segments.push_back({.text = clean, .clean_text = clean});
    }
    if (segments.empty()) co_return Delivered{.refused = "这句话修完什么都不剩了（只剩名字、引号、括号或者表情），没有发；换个说法再写。"};
    if (plan.style != ReplyStyle::LONG) {
        auto names = settings.aliases;
        names.push_back(settings.name);
        names.push_back(info.self_name);
        names.push_back(r->self.nickname);
        if (auto known = r->store.sender_names(chat); known.has_value()) names.insert(names.end(), known->begin(), known->end());
        for (const auto &line : log_lines) names.push_back(line.sender_name);
        segments = add_typos(std::move(segments), settings.typos, r->rng, names);
    }
    std::vector<std::string> bubbles;
    for (const auto &segment : segments)
        if (!segment.clean_text.empty()) bubbles.push_back(segment.clean_text);
    if (bubbles.empty()) {
        log::warn("model returned an empty reply for {}", describe(chat));
        co_return Delivered{};
    }

    std::optional<i64> sent_id;
    usize sent = 0;
    i64 first_sent_row = 0;
    std::vector<store::StoredMessage> own; ///< what went out, for her own facts
    for (const auto &line : log_lines) first_sent_row = std::max(first_sent_row, line.row_id);
    for (const auto &line : r->chats[chat].flow.unseen) first_sent_row = std::max(first_sent_row, line.row_id);
    for (usize i = 0; i < segments.size(); ++i) {
        // Each message waits for its "typing". The first was being typed since
        // the model decided, so a short one goes out as soon as it is
        // written; a deliberate long reply's first goes out at once.
        if (r->realtime && (i > 0 || plan.style != ReplyStyle::LONG)) {
            const auto typing = typing_wait(segments[i].text, settings.typing_speed, i == 0 ? decided : std::chrono::steady_clock::now(),
                                            std::chrono::steady_clock::now());
            if (typing.count() > 0) co_await lighter::sleep(typing);
        }
        const auto &flow = r->chats[chat].flow;
        const auto unseen_sender = [&](i64 after) {
            return std::ranges::any_of(flow.unseen, [&](const auto &line) {
                return line.row_id > after && !line.from_self && line.sender_id == target.sender_id;
            });
        };
        if (i == 0 && guard && !guard->refused) {
            const auto called = [&](const std::optional<i64> &id) {
                return id && std::ranges::any_of(flow.unseen,
                                                 [&](const auto &line) { return line.message_id == *id && line.row_id > guard->seen_row; });
            };
            if (unseen_sender(guard->seen_row) || called(flow.addressed) || called(flow.named)) {
                guard->refused = true;
                log::info("{}: new lines arrived before her reply went out; holding it for another look", describe(chat));
                co_return Delivered{.refused = "对方又发了新消息，还没看，先别发；看完新消息再决定。", .refresh = true};
            }
        }
        if (i > 0 && unseen_sender(first_sent_row)) {
            log::info("{}: the person she answers spoke again; dropping {} unsent bubble(s)", describe(chat), segments.size() - i);
            break;
        }
        if (i == 0) {
            for (const auto &line : flow.unseen) first_sent_row = std::max(first_sent_row, line.row_id);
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
        // Correction bubbles are wire-only: the original is already archived cleanly.
        if (segments[i].clean_text.empty()) {
            sent_id = co_await send_message(r, chat, std::move(message));
        } else {
            sent_id = co_await send_and_record(r, chat, std::move(message), segments[i].clean_text, true);
        }
        if (!sent_id) break;
        if (i == 0) {
            log::info("{} first message out {} ms after the decision", describe(chat),
                      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - decided).count());
        }
        if (!segments[i].clean_text.empty())
            own.push_back({.chat = chat, .message_id = *sent_id, .time = r->now(), .text = segments[i].clean_text, .from_self = true});
        ++sent;
    }
    if (sent == 0) co_return Delivered{};

    bubbles.clear();
    for (usize i = 0; i < sent; ++i)
        if (!segments[i].clean_text.empty()) bubbles.push_back(segments[i].clean_text);
    if (r->observer) r->observer(chat, plan, bubbles);

    std::string said;
    for (usize i = 0; i < sent; ++i)
        if (!segments[i].clean_text.empty()) said += (said.empty() ? "" : " ") + segments[i].clean_text;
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
