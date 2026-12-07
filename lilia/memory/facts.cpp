#include "memory.h"

#include <algorithm>
#include <format>

#include <lilia/chat/context.h>
#include <lilia/log.h>
#include <lilia/text.h>

namespace lilia::memory {

using lighter::Task;

namespace {

constexpr usize k_newest_self_facts = 3;

/// Two facts share deduplication and replacement scope: public facts are shared
/// across groups; a private fact only compares within the exact same private chat.
bool shares_scope(const store::ChatKey &a, const store::ChatKey &b) {
    if (a.type != "private" && b.type != "private") return true;
    return a == b;
}

bool visible_in(const store::PersonFact &fact, const store::ChatKey &chat) { return fact.chat.type != "private" || fact.chat == chat; }

std::string short_date(i64 unix_seconds, i32 utc_offset_minutes) {
    return lilia::chat::format_local_time(unix_seconds, utc_offset_minutes).substr(5, 5);
}

} // namespace

std::string render_facts(const std::vector<store::PersonFact> &facts, bool with_ids, std::optional<i32> utc_offset_minutes) {
    std::string out;
    for (const auto &fact : facts) {
        std::string_view text = fact.fact;
        if (text.starts_with("TA")) text.remove_prefix(2);
        const auto clean = std::string(trim(lilia::chat::sanitize_untrusted_text(text, 512)));
        if (clean.empty()) continue;
        if (!out.empty()) out += "；";
        if (with_ids && fact.id > 0) {
            out += std::format("[f{}] ", fact.id);
        }
        if (utc_offset_minutes && fact.time > 0) {
            out += std::format("[{}] ", short_date(fact.time, *utc_offset_minutes));
        }
        out += clean;
    }
    return out;
}

Task<bool> Memory::remember(store::PersonFact fact, bool replace) {
    auto existing = store.facts(fact.person_id, 0);
    if (existing.has_error()) {
        log::error("memory: {}", existing.error().message());
        co_return false;
    }
    std::erase_if(*existing, [&](const store::PersonFact &known) { return !shares_scope(fact.chat, known.chat); });
    if (std::ranges::any_of(*existing, [&](const store::PersonFact &known) { return known.fact == fact.fact; })) co_return false;
    if (!existing->empty()) {
        std::vector<std::string> known_texts;
        known_texts.reserve(existing->size());
        for (const auto &known : *existing) known_texts.push_back(known.fact);
        const auto alike = co_await retriever.similarities(fact.fact, std::move(known_texts));
        if (alike) {
            for (usize i = 0; i < existing->size(); ++i) {
                if ((*alike)[i] < config.duplicate_fact_score) continue;
                if (!replace) co_return false;
                log::info("memory: {} replaces \"{}\"", fact.fact, (*existing)[i].fact);
                std::ignore = store.delete_fact((*existing)[i].id);
            }
        } else {
            // Embedding outage: degrade to the exact-match check above rather
            // than silently discarding what the user just told her.
            log::warn("memory: embedding unavailable while remembering fact for {}; falling back to exact dedup", fact.person_id);
        }
    }
    if (auto added = store.add_fact(fact); added.has_error()) {
        log::error("memory: {}", added.error().message());
        co_return false;
    }
    log::info("memory: learned about {}: {}", fact.person_id, fact.fact);
    co_return true;
}

bool Memory::has_scoped_fact(i64 person_id, const store::ChatKey &chat, std::string_view fact_text) {
    auto existing = store.facts(person_id, 0);
    if (existing.has_error()) return false;
    return std::ranges::any_of(*existing,
                               [&](const store::PersonFact &known) { return shares_scope(chat, known.chat) && known.fact == fact_text; });
}

usize Memory::visible_fact_count(i64 person_id, const store::ChatKey &chat) {
    auto count = store.visible_fact_count(person_id, chat);
    return count.has_value() ? *count : 0;
}

std::string Memory::active_speaker_briefs(const store::ChatKey &chat, const std::vector<store::StoredMessage> &rows, i64 self_id,
                                          usize max_speakers, usize facts_per_speaker, usize max_bytes,
                                          std::map<i64, usize> *shown_counts) {
    std::string out;
    if (shown_counts) shown_counts->clear();
    std::vector<i64> speakers;
    if (max_speakers == 0 || facts_per_speaker == 0 || max_bytes == 0) return out;
    for (auto it = rows.rbegin(); it != rows.rend() && speakers.size() < max_speakers; ++it) {
        if (it->from_self || it->sender_id == self_id || lilia::chat::is_notice(*it) || std::ranges::contains(speakers, it->sender_id))
            continue;
        speakers.push_back(it->sender_id);
        auto known = store.facts(it->sender_id, 0);
        if (!known) continue;

        auto clean_name = std::string(trim(lilia::chat::sanitize_untrusted_text(lilia::chat::display_name(*it), 64)));
        if (clean_name.empty()) clean_name = std::to_string(it->sender_id);
        auto line = std::format("- {}: ", clean_name);
        if (out.size() >= max_bytes || line.size() + 1 >= max_bytes - out.size()) continue;
        usize count = 0;
        for (const auto &fact : *known) {
            if (!visible_in(fact, chat)) continue;
            std::string_view body = fact.fact;
            if (body.starts_with("TA")) body.remove_prefix(2);
            auto clean_body = std::string(trim(lilia::chat::sanitize_untrusted_text(body, max_bytes)));
            if (clean_body.empty()) continue;
            const std::string_view separator = count == 0 ? "" : "；";
            const std::string date_prefix = fact.time > 0 ? std::format("[{}] ", short_date(fact.time, utc_offset_minutes)) : std::string();
            const usize remaining = max_bytes - out.size() - line.size() - 1;
            if (remaining <= separator.size() + date_prefix.size()) break;
            auto part = bounded_utf8(clean_body, remaining - separator.size() - date_prefix.size());
            if (part.empty()) break;
            line += separator;
            line += date_prefix;
            line += part;
            if (++count >= facts_per_speaker || part.size() < clean_body.size()) break;
        }
        if (count > 0) {
            out += line + '\n';
            if (shown_counts) (*shown_counts)[it->sender_id] = count;
        }
    }
    return out;
}

std::string Memory::self_briefs(const store::ChatKey &chat, i64 self_id, usize max_facts, usize max_bytes) {
    std::string out;
    if (max_facts == 0 || max_bytes == 0) return out;
    auto known = store.facts(self_id, 0); // newest first
    if (!known || known->empty()) return out;

    usize count = 0;
    for (const auto &fact : *known) {
        if (!visible_in(fact, chat)) continue;
        auto clean_body = std::string(trim(lilia::chat::sanitize_untrusted_text(fact.fact, max_bytes)));
        if (clean_body.empty()) continue;
        std::string prefix = "- ";
        if (fact.id > 0) prefix += std::format("[f{}] ", fact.id);
        if (fact.time > 0) prefix += std::format("[{}] ", short_date(fact.time, utc_offset_minutes));
        if (out.size() >= max_bytes) break;
        const usize remaining = max_bytes - out.size();
        if (remaining <= prefix.size() + 1) break;
        auto part = bounded_utf8(clean_body, remaining - prefix.size() - 1);
        if (part.empty()) break;
        out += prefix;
        out += part;
        out += '\n';
        if (++count >= max_facts || part.size() < clean_body.size()) break;
    }
    return out;
}

Task<std::string> Memory::self_notes(i64 self_id, store::ChatKey chat, std::string context, usize limit) {
    auto facts = store.facts(self_id, 0); // newest first
    if (facts.has_error() || facts->empty()) co_return std::string();

    std::erase_if(*facts, [&](const store::PersonFact &fact) { return !visible_in(fact, chat); });
    if (facts->empty()) co_return std::string();

    std::vector<usize> picked;
    for (usize i = 0; i < facts->size() && i < k_newest_self_facts; ++i) picked.push_back(i);
    if (facts->size() > picked.size()) {
        std::vector<retrieval::Document> documents;
        for (const auto &fact : *facts) documents.push_back({.id = fact.id, .texts = {fact.fact}});
        const auto matches =
            co_await retriever.search(retrieval::k_self_task, std::move(context), documents, {.top_k = limit, .embed_missing = false});
        for (const auto &match : matches) {
            if (!std::ranges::contains(picked, match.index)) picked.push_back(match.index);
        }
    }
    std::ranges::sort(picked, std::greater<>{}); // oldest first
    std::string notes;
    for (const auto i : picked) {
        const auto &fact = (*facts)[i];
        const auto clean = std::string(trim(lilia::chat::sanitize_untrusted_text(fact.fact, 512)));
        if (clean.empty()) continue;
        notes += "- ";
        if (fact.id > 0) notes += std::format("[f{}] ", fact.id);
        if (fact.time > 0) notes += std::format("[{}] ", short_date(fact.time, utc_offset_minutes));
        notes += clean;
        notes += '\n';
    }
    co_return notes;
}

Task<std::string> Memory::person_notes(i64 person_id, store::ChatKey chat, std::string context, usize limit) {
    auto facts = store.facts(person_id, 0); // newest first
    if (facts.has_error() || facts->empty() || limit == 0) co_return std::string();

    std::erase_if(*facts, [&](const store::PersonFact &fact) { return !visible_in(fact, chat); });
    if (facts->empty()) co_return std::string();

    const bool with_ids = !context.empty();
    if (facts->size() <= limit || context.empty()) {
        if (facts->size() > limit) facts->resize(limit);
        co_return render_facts(*facts, with_ids, utc_offset_minutes);
    }

    const usize newest = std::min<usize>(k_newest_self_facts, limit);
    std::vector<usize> picked;
    picked.reserve(limit);
    for (usize i = 0; i < newest; ++i) picked.push_back(i);

    std::vector<retrieval::Document> documents;
    documents.reserve(facts->size());
    for (const auto &fact : *facts) documents.push_back({.id = fact.id, .texts = {fact.fact}});
    const auto matches =
        co_await retriever.search(retrieval::k_self_task, std::move(context), documents, {.top_k = limit, .embed_missing = false});
    for (const auto &match : matches) {
        if (picked.size() >= limit) break;
        if (!std::ranges::contains(picked, match.index)) picked.push_back(match.index);
    }
    for (usize i = 0; picked.size() < limit && i < facts->size(); ++i) {
        if (!std::ranges::contains(picked, i)) picked.push_back(i);
    }
    std::ranges::sort(picked);
    std::vector<store::PersonFact> selected;
    selected.reserve(picked.size());
    for (const auto i : picked) selected.push_back((*facts)[i]);
    co_return render_facts(selected, with_ids, utc_offset_minutes);
}

} // namespace lilia::memory
