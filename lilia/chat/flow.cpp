#include "flow.h"

#include <algorithm>
#include <array>
#include <format>
#include <set>
#include <utility>

#include <lilia/chat/context.h>
#include <lilia/chat/delivery.h>
#include <lilia/text.h>

namespace lilia::chat {

namespace {

constexpr usize k_repeat_max_code_points = 20;
constexpr i64 k_burst_span_seconds = 12;
constexpr i64 k_seconds_per_minute = 60;
constexpr usize k_burst_messages = 3;
constexpr u32 k_called_substantive_quiet_seconds = 1;
constexpr usize k_called_substantive_min_code_points = 12;
constexpr usize k_called_terminal_min_code_points = 4;

constexpr std::array<std::string_view, 8> k_media_placeholders{
    "[图片", "[表情", "[语音", "[视频", "[文件", "[聊天记录", "[转发", "[卡片",
};

constexpr std::array<std::string_view, 16> k_continuation_suffixes{
    ":", "：", ",", "，", "、", "..", "……", "—", "-", "(", "（", "[", "「", "『", "“", "\"",
};

constexpr std::array<std::string_view, 7> k_terminal_suffixes{
    "?", "？", "!", "！", "。", "~", "～",
};

std::string strip_media_placeholders(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (usize i = 0; i < text.size();) {
        const auto rest = text.substr(i);
        const bool is_placeholder =
            std::ranges::any_of(k_media_placeholders, [&](std::string_view prefix) { return rest.starts_with(prefix); });
        if (is_placeholder) {
            if (const auto close = text.find(']', i + 1); close != std::string_view::npos) {
                i = close + 1;
                continue;
            }
        }
        out.push_back(text[i++]);
    }
    return out;
}

bool is_substantive_called_text(std::string_view raw) {
    auto body = without_quote(raw);
    while (body.starts_with('@')) {
        const auto space = body.find_first_of(" \t\r\n");
        if (space == std::string_view::npos) return false;
        body = trim(body.substr(space + 1));
    }
    if (body.empty()) return false;
    // Bare URLs often precede a follow-up question in the next bubble.
    if ((body.starts_with("http://") || body.starts_with("https://")) && body.find_first_of(" \t\r\n") == std::string_view::npos) {
        return false;
    }
    const std::string stripped = strip_media_placeholders(body);
    auto clean = trim(stripped);
    if (clean.empty()) return false;
    if ((clean.starts_with("http://") || clean.starts_with("https://")) && clean.find_first_of(" \t\r\n") == std::string_view::npos) {
        return false;
    }
    for (const auto suffix : k_continuation_suffixes) {
        if (clean.ends_with(suffix)) return false;
    }
    bool has_terminal = false;
    for (;;) {
        bool stripped_one = false;
        for (const auto suffix : k_terminal_suffixes) {
            if (clean.ends_with(suffix)) {
                clean.remove_suffix(suffix.size());
                clean = trim(clean);
                has_terminal = true;
                stripped_one = true;
                break;
            }
        }
        if (!stripped_one) break;
    }
    if (has_terminal) return count_code_points(clean) >= k_called_terminal_min_code_points;
    return count_code_points(clean) >= k_called_substantive_min_code_points;
}

} // namespace

void Flow::arrive(store::StoredMessage message, i64 now) {
    if (unseen.empty()) first_arrival = now;
    last_arrival = now;
    unseen.push_back(std::move(message));
}

std::vector<store::StoredMessage> Flow::consume() {
    first_arrival.reset();
    return std::exchange(unseen, {});
}

i64 debounce_wait(const Flow &flow, const ChatConfig &settings, i64 now) {
    if (flow.unseen.empty() || settings.debounce_quiet_seconds == 0) return 0;
    const auto count = std::ranges::count_if(flow.unseen, [](const auto &line) { return !line.from_self; });
    if (static_cast<usize>(count) >= settings.debounce_max_messages) return 0;
    const bool called = flow.addressed || flow.named;
    const bool active =
        flow.last_self_reply > 0 && now >= flow.last_self_reply && now - flow.last_self_reply <= settings.active_window_seconds;
    auto quiet = called ? settings.called_quiet_seconds : active ? settings.active_quiet_seconds : settings.debounce_quiet_seconds;
    auto age = called ? settings.called_max_seconds : active ? settings.active_max_seconds : settings.debounce_max_seconds;
    if (quiet == 0 || age == 0) return 0;
    if (flow.addressed) {
        const auto addr_it = std::ranges::find(flow.unseen, *flow.addressed, &store::StoredMessage::message_id);
        if (addr_it != flow.unseen.end()) {
            if (is_notice(*addr_it)) {
                if (addr_it->sender_name == k_reminder_sender) return 0;
            } else {
                const store::StoredMessage *latest_caller = &*addr_it;
                for (auto it = flow.unseen.rbegin(); it != flow.unseen.rend(); ++it) {
                    if (!it->from_self && !is_notice(*it) && it->sender_id == addr_it->sender_id) {
                        latest_caller = &*it;
                        break;
                    }
                }
                if (is_substantive_called_text(latest_caller->text)) {
                    quiet = std::min<u32>(quiet, k_called_substantive_quiet_seconds);
                }
            }
        }
    }
    const i64 first = flow.first_arrival.value_or(flow.last_arrival);
    if (!called && static_cast<usize>(count) >= k_burst_messages && flow.last_arrival >= first &&
        flow.last_arrival - first <= k_burst_span_seconds) {
        quiet = std::min<u32>(quiet, 4);
        age = std::min<u32>(age, k_burst_span_seconds);
    }
    return std::max<i64>(0, std::min(flow.last_arrival + quiet, first + age) - now);
}

std::string rhythm_summary(const std::vector<store::StoredMessage> &rows, i64 first_new_row, i64 now, i64 last_self_reply,
                           i64 active_window_seconds) {
    usize recent = 0;
    usize own = 0;
    bool in_self_run = false;
    for (auto it = rows.rbegin(); it != rows.rend() && recent < 10; ++it) {
        if (is_notice(*it)) continue;
        if (it->from_self) {
            if (in_self_run) continue;
            in_self_run = true;
            ++own;
        } else {
            in_self_run = false;
        }
        ++recent;
    }
    if (recent == 0) return {};

    usize count = 0;
    bool has_valid_times = false;
    bool has_valid_gap = false;
    i64 earliest = 0;
    i64 latest = 0;
    i64 gap = 0;
    std::optional<i64> previous;
    for (const auto &row : rows) {
        if (is_notice(row)) continue;
        if (row.row_id >= first_new_row && !row.from_self) {
            if (count == 0 && row.time > 0 && previous && *previous > 0 && row.time >= *previous) {
                gap = row.time - *previous;
                has_valid_gap = true;
            }
            if (row.time > 0) {
                if (!has_valid_times) {
                    earliest = latest = row.time;
                    has_valid_times = true;
                } else {
                    earliest = std::min(earliest, row.time);
                    latest = std::max(latest, row.time);
                }
            }
            ++count;
        }
        if (row.time > 0) previous = row.time;
    }
    const i64 span = has_valid_times ? (latest - earliest) : 0;
    std::string out;
    if (count >= k_burst_messages && has_valid_times && span <= k_burst_span_seconds) {
        out = std::format("本轮新消息 {} 条（跨度 {} 秒，消息较密，对方话没说完可先 wait）", count, span);
    } else if (count > 0 && has_valid_gap && gap >= k_seconds_per_minute) {
        out = std::format("安静了 {} 分钟后新发了 {} 条", gap / k_seconds_per_minute, count);
    } else {
        out = std::format("本轮新消息 {} 条", count);
    }
    out += std::format("。最近 {} 条里你发了 {} 次", recent, own);
    if (last_self_reply > 0 && now >= last_self_reply) {
        const i64 elapsed = now - last_self_reply;
        out += elapsed < k_seconds_per_minute ? std::format("，距你上次发言 {} 秒", elapsed) :
                                                std::format("，距你上次发言 {} 分钟", elapsed / k_seconds_per_minute);
        if (elapsed <= active_window_seconds) out += "（你正在这段对话里）";
    }
    return out + "。";
}

bool repeatable(std::string_view text) {
    if (text.empty() || text.starts_with('/') || count_code_points(text) > k_repeat_max_code_points) return false;
    // Media ("[图片]"), mentions and quoted replies are not repeated as text.
    return text.find('[') == std::string_view::npos && text.find('@') == std::string_view::npos &&
           text.find('\n') == std::string_view::npos;
}

std::optional<RepeatChain> repeat_chain(const std::vector<store::StoredMessage> &log) {
    if (log.empty() || log.back().from_self || !repeatable(log.back().text)) return std::nullopt;
    const auto &text = log.back().text;
    std::set<i64> people;
    for (auto it = log.rbegin(); it != log.rend() && it->text == text; ++it) {
        if (it->from_self) return std::nullopt; // she is already in this chain
        people.insert(it->sender_id);
    }
    return RepeatChain{.text = text, .people = people.size()};
}

} // namespace lilia::chat
