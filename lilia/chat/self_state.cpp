#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <lilia/chat/context.h>
#include <lilia/chat/session.h>
#include <lilia/chat/tools/registry.h>
#include <lilia/json.h>
#include <lilia/store/store.h>
#include <lilia/text.h>

namespace lilia::chat::detail {

namespace {

std::string format_time_label(i64 unix_seconds, i32 utc_offset_minutes) {
    if (unix_seconds <= 0) return "unknown";
    return format_local_time(unix_seconds, utc_offset_minutes);
}

} // namespace

std::string self_state(Responder *r, const store::ChatKey &chat, std::string_view presence) {
    if (!r) return {};

    const i64 current_time =
        r->now ? r->now() : std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const i32 offset_minutes = r->config.chat.utc_offset_minutes;

    std::string out;
    out.reserve(2048);

    // 1. as_of
    out += std::format("as_of: {}\n", format_time_label(current_time, offset_minutes));

    // 2. transport
    std::string transport = "unknown";
    if (r->outbox) {
        transport = "simulated";
    } else if (r->session) {
        transport = r->session->is_open() ? "open" : "closed";
    }
    out += std::format("transport: {}（仅当前OneBot连接；QQ登录和过去网络状态未知）\n", transport);

    // 3. recent latest_received / latest_sent / unseen
    auto recent_res = r->store.recent_messages(chat, 32);
    const store::StoredMessage *latest_rcv = nullptr;
    const store::StoredMessage *latest_snd = nullptr;
    if (recent_res.has_value()) {
        for (auto it = recent_res->rbegin(); it != recent_res->rend(); ++it) {
            if (is_notice(*it)) continue;
            if (it->from_self && !latest_snd) latest_snd = &*it;
            if (!it->from_self && !latest_rcv) latest_rcv = &*it;
            if (latest_rcv && latest_snd) break;
        }
    }

    out += "recent:\n";
    if (recent_res.has_error()) {
        out += "  latest_received: unknown（消息记录查询失败）\n";
    } else if (latest_rcv) {
        out += std::format("  latest_received: #{} (message_time: {})\n", latest_rcv->row_id,
                           format_time_label(latest_rcv->time, offset_minutes));
    } else {
        out += "  latest_received: recent_window_unknown（32条窗口内未见接收记录）\n";
    }

    if (recent_res.has_error()) {
        out += "  latest_sent: unknown（消息记录查询失败）\n";
    } else if (latest_snd) {
        out += std::format("  latest_sent: #{} (message_time: {})（记录中她发出的消息，不证明对方已读）\n", latest_snd->row_id,
                           format_time_label(latest_snd->time, offset_minutes));
    } else {
        out += "  latest_sent: recent_window_unknown（32条窗口内未见发出记录，不代表从未发过）\n";
    }

    out += "  message_time是消息记录时间，不是进程收到或确认发送的时刻。\n";
    const auto chat_it = r->chats.find(chat);
    if (chat_it != r->chats.end()) {
        out += std::format("  unseen: {}（当前待处理队列；本轮已取出的消息不计）\n", chat_it->second.flow.unseen.size());
    } else {
        out += "  unseen: unknown（无当前聊天运行状态）\n";
    }

    // Keep the fixed state ahead of the bounded action history.
    const auto pending = r->store.pending_reminders(chat);
    if (pending.has_error()) {
        out += "pending_reminders: unknown（查询失败）\n";
    } else if (pending->empty()) {
        out += "pending_reminders: 0\n";
    } else {
        const auto next = std::ranges::min_element(*pending, {}, &store::Reminder::due);
        out += std::format("pending_reminders: {}, next_due: {}\n", pending->size(), format_time_label(next->due, offset_minutes));
    }
    if (!presence.empty()) out += std::format("presence: {}\n", bounded_utf8(presence, 160));

    // 4. recent_actions (up to 6 completed actions and receipts from previous rounds)
    out += "recent_actions:（此前保留轮次中的最多6个调用及回执；reason是当时判断，非客观根因；缺结果为unknown）\n";
    usize action_count = 0;
    if (chat_it != r->chats.end()) {
        const auto &records = chat_it->second.records;
        usize rounds = 0;
        for (auto it = records.rbegin(); it != records.rend() && action_count < 6 && rounds < 32; ++it, ++rounds) {
            for (auto item_it = it->output.rbegin(); item_it != it->output.rend() && action_count < 6; ++item_it) {
                const auto *tc = std::get_if<provider::ToolCallItem>(&*item_it);
                if (!tc) continue;
                const auto inner =
                    tc->call.name == "call_tool" ? unwrap_tool_call(tc->call) : std::expected<provider::ToolCall, std::string>(tc->call);
                if (!inner) continue;
                const auto &call = *inner;
                if (call.name != "reply" && call.name != "stay_silent" && call.name != "wait" && call.name != "repeat" &&
                    call.name != "send_sticker" && call.name != "poke") {
                    continue;
                }

                std::string reason = string_field(call.input, "reason");
                if (reason.empty() && call.name == "reply") {
                    reason = string_field(call.input, "intent");
                }
                if (reason.size() > 80) {
                    reason = bounded_utf8(reason, 80);
                }

                std::string receipt = "unknown";
                const auto out_it = std::ranges::find(it->outcomes, call.id, &ToolOutcome::call_id);
                if (out_it != it->outcomes.end() && !out_it->receipt.empty()) {
                    receipt = out_it->receipt;
                }
                if (receipt.size() > 180) {
                    receipt = bounded_utf8(receipt, 180);
                }

                ++action_count;
                out += std::format("  {}. tool: {}, after_row: #{}\n     reason: {}\n     receipt: {}\n", action_count, call.name,
                                   it->after_row, reason.empty() ? "(none)" : reason, receipt);
            }
        }
    }
    if (action_count == 0) {
        out += "  unknown（保留窗口内无可用调用回执，不代表从未行动）\n";
    }

    // Bound total size to ~3KB
    constexpr usize k_max_snapshot_bytes = 3072;
    if (out.size() > k_max_snapshot_bytes) {
        out = bounded_utf8(out, k_max_snapshot_bytes);
    }

    return out;
}

} // namespace lilia::chat::detail
