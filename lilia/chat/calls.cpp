#include <lilia/chat/detail/responder.h>

#include <algorithm>
#include <chrono>
#include <format>

#include <glaze/json.hpp>

#include <lighter/async/io/watcher.h>
#include <lilia/calls.h>
#include <lilia/log.h>

// Model calls (deadlines, usage records, model fallbacks) and sending.

namespace lilia::chat {

using lighter::Task;
using namespace detail;

namespace {

/// Per-purpose deadline for one model call (including the client's retries).
std::chrono::seconds call_deadline(const Responder *r, std::string_view purpose) {
    const auto &model = r->config.model;
    return std::chrono::seconds(purpose == "search" ? model.search_timeout_seconds : model.timeout_seconds);
}

} // namespace

namespace detail {

std::string describe(const store::ChatKey &chat) { return chat.type + ":" + std::to_string(chat.id); }

std::string situated(std::string_view prompt, const store::ChatKey &chat, std::vector<std::pair<std::string_view, std::string_view>> values,
                     std::string_view group, std::string_view private_chat) {
    // The variant may use the same placeholders; fill_template() does one pass.
    auto situation = fill_template(chat.type == "group" ? group : private_chat, values);
    while (!situation.empty() && (situation.back() == '\n' || situation.back() == '\r')) situation.pop_back();
    values.emplace_back("situation", situation);
    return fill_template(prompt, values);
}

Task<std::optional<i64>> send_message(Responder *r, const store::ChatKey &chat, onebot::Message message) {
    if (r->outbox) co_return co_await r->outbox(chat, std::move(message));
    auto session = r->session;
    if (!session || !session->is_open()) {
        log::warn("no live OneBot session; cannot send to {}", describe(chat));
        co_return std::nullopt;
    }
    auto sent = co_await (chat.type == "group" ? session->send_group_msg(chat.id, std::move(message)) :
                                                 session->send_private_msg(chat.id, std::move(message)));
    if (sent.has_error()) {
        log::error("send to {} failed: {}", describe(chat), sent.error().message());
        co_return std::nullopt;
    }
    co_return sent->message_id;
}

Task<std::optional<i64>> send_and_record(Responder *r, const store::ChatKey &chat, onebot::Message message, std::string text,
                                         bool clean_segments) {
    auto recorded = message;
    if (clean_segments) {
        std::erase_if(recorded, [](const auto &segment) { return segment.type == "text"; });
        recorded.push_back(onebot::text_segment(text));
    }
    auto segments_json = glz::write_json(recorded).value_or("[]");
    if (text.empty()) text = onebot::render_plain(message);
    auto plain = onebot::text_only(recorded);
    const auto id = co_await send_message(r, chat, std::move(message));
    if (!id) co_return std::nullopt;
    auto stored = r->store.add_message({
        .chat = chat,
        .message_id = *id,
        .sender_id = r->self.user_id,
        .sender_name = r->self_name(chat),
        .time = r->now(),
        .segments_json = std::move(segments_json),
        .text = std::move(text),
        .from_self = true,
    });
    if (stored.has_error()) log::error("cannot record sent message: {}", stored.error().message());
    r->chats[chat].flow.last_self_reply = r->now();
    // Her own lines join the next learning batch as [SELF] context, and the
    // lines around stickers.
    if (r->stickers && chat.type == "group") r->stickers->observe_own_text(chat.id, plain);
    if (r->learner && chat.type == "group") r->learner->observe_own(chat.id, std::move(plain));
    co_return id;
}

Task<std::optional<std::vector<provider::OutputItem>>> call_model(Responder *r, provider::Provider &provider, std::string model,
                                                                  std::string_view purpose, const store::ChatKey &chat,
                                                                  const provider::History &history,
                                                                  const std::vector<provider::ToolDefinition> &tools, Error *failure) {
    store::LlmCall call{.time = r->now(), .chat = chat, .model = std::move(model), .purpose = std::string(purpose)};
    const auto clock = std::chrono::steady_clock::now();
    // A request that never finishes must not leave her silent: past the
    // deadline it fails like any other error (and the model falls back).
    auto items = co_await call_recorded(provider, history, tools, call_deadline(r, purpose), r->store, call);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - clock).count();
    const auto label = purpose == "planner" ? std::string_view("chat") : purpose;
    if (items.has_error()) {
        log::error("{} call for {} failed after {} ms: {}", label, describe(chat), took, call.error);
        if (failure) *failure = std::move(items).error();
        co_return std::nullopt;
    }
    log::info("{} call for {} in {} ms: {} in / {} out / {} cache read / {} cache write tokens", label, describe(chat), took,
              call.input_tokens, call.output_tokens, call.cache_read_tokens, call.cache_write_tokens);
    co_return *std::move(items);
}

Task<Result<std::vector<provider::OutputItem>>> call_chat(Responder *r, std::string_view purpose, const store::ChatKey &chat,
                                                          const provider::History &history,
                                                          const std::vector<provider::ToolDefinition> &tools) {
    const usize link_count = 1 + r->fallbacks.size();
    const auto plan = r->chat_breaker.select(link_count);
    if (plan.candidates.empty()) {
        log::warn("all chat models cooling down for {}; earliest retry in {}s", describe(chat), plan.retry_in_seconds);
        co_return lighter::outcome_error(
            Error::api("cooldown", std::format("all chat models cooling down; earliest retry in {}s", plan.retry_in_seconds), "", true));
    }
    std::optional<Error> context_error;
    std::optional<Error> last_error;
    bool attempted = false;
    for (const usize idx : plan.candidates) {
        auto guard = r->chat_breaker.begin_attempt(idx, plan.allow_early_probe);
        if (!guard) continue;
        attempted = true;
        provider::Provider &provider = idx == 0 ? r->model : r->fallbacks[idx - 1].provider;
        const std::string &model = idx == 0 ? r->config.model.model : r->fallbacks[idx - 1].model;
        if (idx > 0) log::warn("model fallback for {}: {}", describe(chat), model);
        Error failure;
        auto items = co_await call_model(r, provider, model, purpose, chat, history, tools, &failure);
        if (items) {
            r->chat_breaker.record_success(idx, guard.epoch);
            guard.release();
            co_return *std::move(items);
        }
        const auto rested = r->chat_breaker.record_failure(idx, failure, guard.epoch);
        guard.release();
        if (rested > 0) {
            log::warn("model {} is resting for {}s; other links answer meanwhile", model, rested);
        }
        if (failure.code == ErrorCode::CONTEXT_EXHAUSTED && !context_error) context_error = failure;
        last_error = std::move(failure);
    }
    if (!attempted) {
        log::warn("all chat models cooling down for {}; earliest retry in {}s", describe(chat), plan.retry_in_seconds);
        co_return lighter::outcome_error(
            Error::api("cooldown", std::format("all chat models cooling down; earliest retry in {}s", plan.retry_in_seconds), "", true));
    }
    if (context_error) co_return lighter::outcome_error(*std::move(context_error));
    co_return lighter::outcome_error(last_error ? *std::move(last_error) : Error::protocol("chat model call failed"));
}

std::string final_text(const std::vector<provider::OutputItem> &items) {
    std::string answer;
    for (const auto &item : items) {
        if (const auto *message = std::get_if<provider::AssistantMessageItem>(&item)) {
            for (const auto &part : message->parts) answer += part.text;
        } else {
            answer.clear();
        }
    }
    return answer;
}

Task<bool> call_action(Responder *r, std::string action, std::string params) {
    auto session = r->session;
    if (!session || !session->is_open()) co_return false;
    auto result = co_await session->call(action, std::move(params));
    if (result.has_error()) {
        log::warn("{} failed: {}", action, result.error().message());
        co_return false;
    }
    co_return true;
}

} // namespace detail

} // namespace lilia::chat
