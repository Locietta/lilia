#include "memory.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <iterator>

#include <glaze/json.hpp>

#include <xmake/bin2obj/window_summary_md.hpp>

#include <lilia/calls.h>
#include <lilia/chat/context.h>
#include <lilia/log.h>
#include <lilia/json.h>

namespace lilia::memory {

using lighter::Task;

namespace {

constexpr usize k_max_cues = 5;

provider::ToolDefinition record_summary_tool() {
    glz::generic cue_schema;
    std::ignore = glz::read_json(cue_schema, R"({"type": "string"})");
    provider::SchemaProperty cues{.type = "array", .description = "3 到 5 句回想线索；没有新内容时为空"};
    cues.items.emplace(std::move(cue_schema));
    return {
        .name = "record_summary",
        .description = "提交这段聊天的增量摘要和回想线索",
        .input_schema = {.properties = {{"summary", {.type = "string", .description = "新内容的摘要；没有就写空字符串"}},
                                        {"recall_cues", std::move(cues)}},
                         .required = {"summary", "recall_cues"}},
    };
}

constexpr std::chrono::seconds k_summary_deadline{90};

std::string local_time(i64 unix_seconds, i32 utc_offset_minutes) {
    return std::format("{:%m-%d %H:%M}", std::chrono::sys_seconds(std::chrono::seconds(unix_seconds + i64{utc_offset_minutes} * 60)));
}

/// The first 20 code points, on one line.
std::string short_cue(std::string_view text) {
    constexpr usize k_cue_code_points = 20;
    usize end = 0;
    for (usize count = 0; end < text.size() && count < k_cue_code_points; ++count) {
        ++end;
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) ++end;
    }
    std::string cue(text.substr(0, end));
    std::ranges::replace(cue, '\n', ' ');
    std::ranges::replace(cue, '\r', ' ');
    return cue;
}

} // namespace

std::string render_recall_hint(const RecallCue &recall, i32 utc_offset_minutes) {
    const auto local = std::chrono::sys_seconds(std::chrono::seconds(recall.start_time + i64{utc_offset_minutes} * 60));
    const auto hour = std::chrono::duration_cast<std::chrono::hours>(local - std::chrono::floor<std::chrono::days>(local)).count();
    const std::string_view period = hour < 5 ? "凌晨" : hour < 12 ? "早上" : hour < 14 ? "中午" : hour < 18 ? "下午" : "晚上";
    return std::format("可能有关的旧聊天：{:%m-%d} {}「{}」（search_history 可查）。", local, period, recall.cue);
}

FactRequest build_summary_request(std::string_view prompt, const std::vector<store::ChatSummary> &previous, std::string_view lines,
                                  std::string_view rounds, const std::vector<provider::ImagePart> &pictures,
                                  const std::vector<std::string> &picture_notes) {
    FactRequest request;
    provider::append_system(request.history, std::string(prompt));
    std::string user;
    std::string earlier;
    for (const auto &summary : previous) {
        if (!summary.summary.empty()) earlier += "- " + summary.summary + "\n";
    }
    if (!earlier.empty()) user += "以前的摘要（只用来理解上下文，别照抄）：\n" + earlier + "\n";
    user += "新的聊天记录：\n";
    user += lines;
    if (!rounds.empty()) user += std::format("\n她当时的想法和做的事（只有她自己知道，群里看不到）：\n{}", rounds);
    if (!pictures.empty()) user += "\n记录里写 [图片] 的地方，图按出现的顺序附在下面：";
    provider::append_user(request.history, std::move(user));
    for (usize i = 0; i < pictures.size(); ++i) {
        if (i < picture_notes.size() && !picture_notes[i].empty())
            request.history.back().parts.push_back(provider::TextPart{.text = picture_notes[i]});
        request.history.back().parts.push_back(pictures[i]);
    }
    request.tools.push_back(record_summary_tool());
    return request;
}

std::optional<SummaryResult> parse_summary(const std::vector<provider::OutputItem> &items) {
    for (const auto &item : items) {
        const auto *call = std::get_if<provider::ToolCallItem>(&item);
        if (!call || call->call.name != "record_summary") continue;
        SummaryResult result;
        if (const auto *summary = field(call->call.input, "summary"); summary && summary->is_string())
            result.summary = summary->get_string();
        if (const auto *cues = field(call->call.input, "recall_cues"); cues && cues->is_array()) {
            for (const auto &cue : cues->get_array()) {
                if (cue.is_string() && !cue.get_string().empty() && result.cues.size() < k_max_cues)
                    result.cues.push_back(cue.get_string());
            }
        }
        // Cues without a summary have nothing to bring back.
        if (result.summary.empty()) result.cues.clear();
        return result;
    }
    return std::nullopt;
}

store::MemoryChunk summary_chunk(const store::ChatSummary &summary, i32 utc_offset_minutes) {
    return {
        .id = -summary.id,
        .chat = summary.chat,
        .first_row = summary.first_row,
        .last_row = summary.last_row,
        .start_time = summary.start_time,
        .end_time = summary.end_time,
        .text = std::format("[{} 至 {} 的聊天摘要] {}\n", local_time(summary.start_time, utc_offset_minutes),
                            local_time(summary.end_time, utc_offset_minutes), summary.summary),
    };
}

std::vector<std::string> summary_texts(const store::ChatSummary &summary) {
    if (summary.summary.empty()) return {};
    std::vector<std::string> texts{summary.summary};
    for (usize start = 0; start < summary.cues.size();) {
        const auto end = std::min(summary.cues.find('\n', start), summary.cues.size());
        if (end > start) texts.push_back(summary.cues.substr(start, end - start));
        start = end + 1;
    }
    return texts;
}

Task<bool> Memory::write_summary(store::ChatKey chat, std::string_view kind, std::string_view prompt,
                                 std::vector<store::ChatSummary> previous, std::vector<store::StoredMessage> messages, std::string rounds) {
    // The lines' pictures, the newest few, in order.
    constexpr usize k_summary_pictures = 8;
    std::vector<provider::ImagePart> shown;
    std::vector<std::string> shown_notes;
    for (auto &[row, attachment] : chat::pictures_of(store, data_dir, messages, pictures)) {
        for (usize i = 0; i < attachment.parts.size(); ++i) {
            shown.push_back(std::move(attachment.parts[i]));
            shown_notes.push_back(i < attachment.notes.size() ? std::move(attachment.notes[i]) : std::string());
        }
    }
    if (shown.size() > k_summary_pictures) {
        shown.erase(shown.begin(), shown.end() - static_cast<std::ptrdiff_t>(k_summary_pictures));
        shown_notes.erase(shown_notes.begin(), shown_notes.end() - static_cast<std::ptrdiff_t>(k_summary_pictures));
    }
    const auto request =
        build_summary_request(prompt, previous, display_text(messages, self_name, utc_offset_minutes), rounds, shown, shown_notes);
    store::LlmCall call{.time = now(), .chat = chat, .model = summarizer_model, .purpose = std::string(kind) + "_summary"};
    const auto started = std::chrono::steady_clock::now();
    // Past the deadline the call counts as failed; a hang must not block indexing.
    const auto items = co_await call_recorded(*summarizer, request.history, request.tools, k_summary_deadline, store, call);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (items.has_error()) {
        log::warn("memory: {} summary call failed after {} ms: {}", kind, took, call.error);
        co_return false;
    }
    const auto result = parse_summary(*items);
    if (!result) {
        log::warn("memory: the {} summary call did not use record_summary ({} ms)", kind, took);
        co_return false;
    }

    store::ChatSummary summary{
        .chat = chat,
        .first_row = messages.front().row_id,
        .last_row = messages.back().row_id,
        .start_time = messages.front().time,
        .end_time = messages.back().time,
        .summary = result->summary,
        .kind = std::string(kind),
    };
    for (usize i = 0; i < result->cues.size(); ++i) summary.cues += (i ? "\n" : "") + result->cues[i];
    if (auto added = store.add_summary(summary); added.has_error()) {
        log::error("memory: {}", added.error().message());
        co_return false;
    }
    // Embedded now; one that fails is embedded by the next recall or backfill.
    std::ignore = co_await retriever.backfill(summary_texts(summary));
    log::info("memory: {} summary of {}:{} ({} messages, {} ms): {}", kind, chat.type, chat.id, messages.size(), took,
              result->summary.empty() ? "(nothing new)" : result->summary);
    co_return true;
}

Task<> Memory::summarize_window(store::ChatKey chat, i64 through_row, usize span, std::string rounds) {
    if (!summarizer) co_return;
    if (std::ranges::contains(windowing, chat)) {
        // The running one takes this on when it is done.
        auto &[row, more] = rewindow[chat];
        row = std::max(row, through_row);
        more += rounds;
        co_return;
    }
    windowing.push_back(chat);
    const auto prompt = chat::fill_template(
        {reinterpret_cast<const char *>(xmake::window_summary_md.data()), xmake::window_summary_md.size()}, {{"name", self_name}});
    for (;;) {
        auto last = store.last_summary_row(chat, store::k_window_summary);
        // Match the context window: span counts others, including her intervening rows.
        auto messages = store.messages_before(chat, through_row + 1, span, true);
        if (last.has_value() && messages.has_value()) {
            std::erase_if(*messages, [&](const store::StoredMessage &message) { return message.row_id <= *last; });
            if (!messages->empty())
                std::ignore = co_await write_summary(chat, store::k_window_summary, prompt, {}, *std::move(messages), std::move(rounds));
        }
        const auto queued = rewindow.find(chat);
        if (queued == rewindow.end()) break;
        through_row = queued->second.first;
        rounds = std::move(queued->second.second);
        rewindow.erase(queued);
    }
    std::erase(windowing, chat);
}

std::vector<store::ChatSummary> Memory::window_summaries(const store::ChatKey &chat) {
    auto summaries = store.summaries(chat, 0, store::k_window_summary);
    if (summaries.has_error()) return {};
    std::erase_if(*summaries, [](const store::ChatSummary &summary) { return summary.summary.empty(); });
    return *std::move(summaries);
}

std::string Memory::earlier(const store::ChatKey &chat, usize count) {
    const auto summaries = window_summaries(chat);
    std::string text;
    for (usize i = summaries.size() > count ? summaries.size() - count : 0; i < summaries.size(); ++i) {
        const auto &summary = summaries[i];
        text += std::format("[{} 至 {}] {}\n", local_time(summary.start_time, utc_offset_minutes),
                            local_time(summary.end_time, utc_offset_minutes), summary.summary);
    }
    return text;
}

std::string recent_recall_query(const std::vector<store::StoredMessage> &log, std::string_view self_name, usize recall_messages) {
    if (log.empty() || recall_messages == 0) return {};
    const std::vector<store::StoredMessage> recent(log.end() - static_cast<std::ptrdiff_t>(std::min(log.size(), recall_messages)),
                                                   log.end());
    return embed_text(recent, self_name);
}

Task<std::optional<RecallCue>> Memory::recall(store::ChatKey chat, std::vector<store::StoredMessage> log) {
    if (log.empty() || config.recall_messages == 0) co_return std::nullopt;
    // MaiBot's mid-term recall: among the window summaries that scrolled out
    // of view, except the newest few the model sees anyway (earlier()).
    auto summaries = window_summaries(chat);
    const i64 first_visible = log.front().row_id;
    std::erase_if(summaries, [&](const store::ChatSummary &summary) { return first_visible > 0 && summary.last_row >= first_visible; });
    summaries.resize(summaries.size() > k_earlier_summaries ? summaries.size() - k_earlier_summaries : 0);
    if (summaries.empty()) co_return std::nullopt;

    std::vector<retrieval::Document> documents;
    for (const auto &summary : summaries) documents.push_back({.id = summary.id, .texts = summary_texts(summary)});
    // The summary whose best cue matches the chat.
    const auto matches = co_await retriever.search(retrieval::k_recall_task, recent_recall_query(log, self_name, config.recall_messages),
                                                   documents, {.top_k = 1, .min_similarity = config.recall_score, .embed_missing = false});
    if (matches.empty()) co_return std::nullopt;
    const auto &match = matches.front();
    const auto &best = summaries[match.index];
    log::info("memory: recalled a summary of {}:{} ({:.2f})", chat.type, chat.id, match.similarity.value_or(0));
    const auto texts = summary_texts(best);
    // Prefer the specific recall cue that won dense matching (texts[1..]); when
    // the summary body itself won or tied (best_text == 0), still fall back to
    // the first cue if available since cues are phrased as concise hint labels.
    const usize cue_index = match.best_text > 0 && match.best_text < texts.size() ? match.best_text : (texts.size() > 1 ? 1 : 0);
    co_return RecallCue{.start_time = best.start_time, .cue = short_cue(texts[cue_index])};
}

} // namespace lilia::memory
