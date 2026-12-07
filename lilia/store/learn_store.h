#pragma once

#include <string>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/store/types.h>

namespace lilia::store {

using namespace lighter::types;

/// A learned expression pattern: 当 situation 时，可以 style. `chat` is where
/// it was learned (empty type: before schema 9, shared). `situations` lists
/// every situation merged into it, newline-separated (MaiBot's content_list).
struct Expression {
    i64 id = 0;
    ChatKey chat;
    std::string situation;
    std::string style;
    std::string situations;
    i64 count = 1; ///< times learned
    i64 first_seen = 0;
    i64 last_active = 0;  ///< learned or selected
    bool checked = false; ///< approved by a person
    std::string modified_by = "AI";
};

/// One verdict of the learning review: "kept", "rejected" or "rescued".
struct ExpressionReview {
    i64 id = 0;
    i64 time = 0;
    ChatKey chat;
    std::string situation;
    std::string style;
    std::string verdict;
    std::string reason;
};

/// A slang term (MaiBot's jargon). `is_jargon`: -1 unknown yet, 0 ordinary
/// word, 1 jargon. `scope`: "" legacy unclassified, "global" cross-group
/// slang, "group" local inside joke. Meanings are inferred at count
/// thresholds; MANUAL entries are never touched by inference.
struct Jargon {
    i64 id = 0;
    std::string content;
    std::string meaning;
    i64 is_jargon = -1;
    i64 count = 0;
    i64 last_inference_count = 0;
    bool complete = false;
    std::string created_by = "AI";
    i64 first_seen = 0;
    i64 last_seen = 0;
    std::string scope;
};

/// Active slang terms (`is_jargon = 1` with non-empty meaning) and the chats
/// each was observed in, loaded in two bulk queries.
struct ActiveJargonData {
    std::vector<Jargon> terms;
    std::vector<std::vector<ChatKey>> chats;
};

/// Context where a slang term was seen: the line and three on each side,
/// speakers anonymised.
struct JargonEvidence {
    i64 id = 0;
    ChatKey chat;
    std::string snippet;
    i64 time = 0;
};

/// Occurrences of a word or phrase in one batch of messages.
struct TermTally {
    std::string term;
    i64 count = 0;
    i64 message_count = 0; ///< messages it occurs in
};

/// A chat's high-frequency word or phrase (MaiBot's HighFrequencyTerm):
/// running totals, ranked from 1 by occurrences; frequencies are shares of
/// the chat's kept terms.
struct FrequentTerm {
    std::string term;
    i64 occurrence_count = 0;
    i64 message_count = 0;
    i64 rank = 0;
    double frequency = 0;
    double message_frequency = 0;
    i64 created_at = 0;
    i64 updated_at = 0;
};

/// Message times (unix seconds) of a group that learning has covered, live
/// or from fetched history. Gaps inside it (her downtime) are not tracked.
struct LearnedSpan {
    i64 first_time = 0;
    i64 last_time = 0;
};

} // namespace lilia::store
