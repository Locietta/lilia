#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <unordered_set>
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

void ensure_expression_cache(Responder *r) {
    if (r->expression_cache.version == r->store.expression_version) return;
    auto rows = r->store.expressions(0);
    if (rows.has_error()) return;
    Responder::ExpressionCache next;
    next.version = r->store.expression_version;
    next.rows = *std::move(rows);
    next.texts.reserve(next.rows.size());
    next.hashes.reserve(next.rows.size());
    std::vector<std::string> styles;
    styles.reserve(next.rows.size());
    for (const auto &row : next.rows) {
        auto text = learn::expression_text(row.situation, row.style);
        next.hashes.push_back(retrieval::text_hash(text));
        next.texts.push_back(std::move(text));
        styles.push_back(row.style);
    }
    next.kept_emoji = emoji_in(styles);
    r->expression_cache = std::move(next);
}

void ensure_jargon_cache(Responder *r) {
    if (r->jargon_cache.version == r->store.jargon_version) return;
    auto active = r->store.active_jargon();
    if (active.has_error()) return;
    Responder::JargonCache next;
    next.version = r->store.jargon_version;
    next.terms = std::move(active->terms);
    next.chats = std::move(active->chats);
    next.by_norm_content.reserve(next.terms.size());
    for (usize i = 0; i < next.terms.size(); ++i) {
        if (auto norm = learn::normalize_match_text(next.terms[i].content); !norm.empty())
            next.by_norm_content.try_emplace(std::move(norm), i);
    }
    r->jargon_cache = std::move(next);
}

bool jargon_visible_in(const Responder *r, const store::ChatKey &chat, usize index, const std::unordered_set<std::string> *frequent_norms) {
    const auto &term = r->jargon_cache.terms[index];
    if (term.created_by == "MANUAL" || term.scope == "global") return true;
    if (frequent_norms) {
        if (const auto norm = learn::normalize_match_text(term.content); !norm.empty() && frequent_norms->contains(norm)) return true;
    }
    const auto &chats = r->jargon_cache.chats[index];
    const auto &groups = r->config.learning.jargon_groups;
    return std::ranges::any_of(chats, [&](const store::ChatKey &jc) {
        if (jc == chat) return true;
        return !groups.empty() && chat.type == "group" && jc.type == "group" && learn::shares(groups, chat.id, jc.id);
    });
}

/// The learned expressions `chat` may use, retrieved against `query` by
/// embedding (MMR for variety, at most `top_k`), or a relevance-filtered weighted sample without
/// embeddings; empty when no visible patterns match.
Task<std::vector<store::Expression>> expression_candidates(Responder *r, store::ChatKey chat, std::string query, usize top_k,
                                                           std::string dense_query) {
    const auto &learning = r->config.learning;
    if (!learning.enabled) co_return std::vector<store::Expression>{};
    ensure_expression_cache(r);
    std::vector<usize> visible;
    visible.reserve(r->expression_cache.rows.size());
    for (usize i = 0; i < r->expression_cache.rows.size(); ++i) {
        const auto &row = r->expression_cache.rows[i];
        if (learning.checked_only && !row.checked) continue;
        if (learn::shares(learning.expression_groups, chat.id, row.chat.id)) visible.push_back(i);
    }
    if (visible.empty()) co_return std::vector<store::Expression>{};

    std::vector<store::Expression> candidates;
    if (r->memory) {
        // MaiBot's expression retrieval: by meaning, MMR for variety.
        std::vector<retrieval::Document> documents;
        documents.reserve(visible.size());
        for (const usize idx : visible) {
            documents.push_back({.id = r->expression_cache.rows[idx].id,
                                 .texts = {r->expression_cache.texts[idx]},
                                 .hashes = {r->expression_cache.hashes[idx]}});
        }
        const auto matches = co_await r->memory->retriever.search(
            retrieval::k_expression_task, dense_query.empty() ? query : std::move(dense_query), documents,
            {.top_k = top_k, .min_similarity = 0.35, .mmr_lambda = k_mmr_lambda, .embed_missing = false});
        for (const auto &match : matches) candidates.push_back(r->expression_cache.rows[visible[match.index]]);
    }
    if (candidates.empty()) {
        std::vector<store::Expression> rows;
        rows.reserve(visible.size());
        for (const usize idx : visible) rows.push_back(r->expression_cache.rows[idx]);
        const auto query_terms = learn::meaningful_terms(query);
        std::erase_if(rows, [&](const store::Expression &row) {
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
        candidates = sample_fallback(std::move(rows), r->rng);
    }
    if (candidates.size() > top_k) candidates.resize(top_k);
    co_return candidates;
}

} // namespace

namespace detail {

std::vector<store::Jargon> visible_jargon_terms(Responder *r, const store::ChatKey &chat,
                                                const std::vector<store::FrequentTerm> *frequent) {
    if (!r->config.learning.enabled || !r->config.learning.jargon) return {};
    ensure_jargon_cache(r);
    if (r->jargon_cache.terms.empty()) return {};
    std::optional<std::vector<store::FrequentTerm>> loaded_frequent;
    if (!frequent) {
        if (auto ft = r->store.frequent_terms(chat); ft.has_value()) loaded_frequent = *std::move(ft);
        frequent = loaded_frequent ? &*loaded_frequent : nullptr;
    }
    std::unordered_set<std::string> frequent_norms;
    if (frequent) {
        frequent_norms.reserve(frequent->size());
        for (const auto &ft : *frequent) frequent_norms.insert(learn::normalize_match_text(ft.term));
    }
    std::vector<store::Jargon> out;
    out.reserve(r->jargon_cache.terms.size());
    for (usize i = 0; i < r->jargon_cache.terms.size(); ++i) {
        if (jargon_visible_in(r, chat, i, frequent ? &frequent_norms : nullptr)) out.push_back(r->jargon_cache.terms[i]);
    }
    return out;
}

std::optional<store::Jargon> lookup_jargon_term(Responder *r, const store::ChatKey &chat, std::string_view term_query) {
    if (!r->config.learning.enabled || !r->config.learning.jargon) return std::nullopt;
    ensure_jargon_cache(r);
    const auto key = learn::normalize_match_text(term_query);
    if (key.empty()) return std::nullopt;
    const auto found = r->jargon_cache.by_norm_content.find(key);
    if (found == r->jargon_cache.by_norm_content.end()) return std::nullopt;
    const usize idx = found->second;
    const auto &term = r->jargon_cache.terms[idx];
    if (term.created_by != "MANUAL" && learn::ordinary_jargon_word(term.content)) return std::nullopt;
    if (jargon_visible_in(r, chat, idx, nullptr)) return term;
    if (auto frequent = r->store.frequent_terms(chat); frequent.has_value()) {
        const bool is_freq =
            std::ranges::any_of(*frequent, [&](const store::FrequentTerm &ft) { return learn::normalize_match_text(ft.term) == key; });
        if (is_freq) return term;
    }
    return std::nullopt;
}

Task<std::vector<std::string>> find_expressions_for(Responder *r, store::ChatKey chat, std::string situation, usize count,
                                                    std::string dense_query) {
    const auto candidates = co_await expression_candidates(r, chat, std::move(situation), count, std::move(dense_query));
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
                        store::StoredMessage target, ChatInfo info, std::chrono::steady_clock::time_point model_started, ReplyGuard *guard,
                        bool in_active_chat, bool gate_passed) {
    const auto decided = model_started;
    const auto &settings = r->config.chat;
    if (chat.type == "group") {
        const bool allow_unsure_normal = in_active_chat || gate_passed;
        if (plan.style != ReplyStyle::SHORT && (plan.to_her == "no" || (!allow_unsure_normal && plan.to_her == "unsure"))) {
            log::warn("{} reply style clamped to short for to_her={}", describe(chat), plan.to_her);
            plan.style = ReplyStyle::SHORT;
        } else if (plan.style == ReplyStyle::LONG && (plan.to_her == "group" || (allow_unsure_normal && plan.to_her == "unsure"))) {
            log::warn("{} reply style clamped to normal for to_her={}", describe(chat), plan.to_her);
            plan.style = ReplyStyle::NORMAL;
        }
    }
    // Emoji go unless people use them (they show up in learned expressions).
    ensure_expression_cache(r);
    const ReplyLimits limits{
        .max_bytes = settings.max_reply_bytes,
        .max_code_points = plan.style == ReplyStyle::SHORT  ? settings.short_reply_chars :
                           plan.style == ReplyStyle::NORMAL ? settings.normal_reply_chars :
                                                              settings.long_reply_chars,
        .kept_emoji = r->expression_cache.kept_emoji,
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
    if (plan.style == ReplyStyle::SHORT && plan.messages.size() > 1) {
        log::warn("{} short reply has {} bubbles; keeping at most 1", describe(chat), plan.messages.size());
    }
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
    if (plan.style != ReplyStyle::LONG && settings.typos.enabled) {
        auto names = settings.aliases;
        names.push_back(settings.name);
        names.push_back(info.self_name);
        names.push_back(r->self.nickname);
        auto &state = r->chats[chat];
        if (!state.sender_names) {
            if (auto known = r->store.sender_names(chat); known.has_value()) {
                state.sender_names.emplace(known->begin(), known->end());
            }
        }
        if (state.sender_names) {
            for (const auto &line : log_lines) {
                if (!line.sender_name.empty()) state.sender_names->insert(line.sender_name);
            }
            names.insert(names.end(), state.sender_names->begin(), state.sender_names->end());
        } else {
            for (const auto &line : log_lines) {
                if (!line.sender_name.empty()) names.push_back(line.sender_name);
            }
        }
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
