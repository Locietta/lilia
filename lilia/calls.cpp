#include "calls.h"

#include <algorithm>
#include <format>
#include <utility>
#include <variant>

#include <lighter/async/runtime/timeout.h>

#include <lilia/log.h>
#include <lilia/net/codec.h>

namespace lilia {

using lighter::Task;

namespace {

/// with_timeout takes lighter's error type; hand the outcome through as a value.
template <typename T>
Task<Result<T>> settle(lighter::Task<T, Error> call) {
    auto outcome = co_await std::move(call);
    co_return outcome;
}

} // namespace

std::string session_id(const store::ChatKey &chat) {
    return "lilia-" + net::sha1_hex(std::format("{}:{}", chat.type, chat.id)).substr(0, 16);
}

Task<Result<std::vector<provider::OutputItem>>> call_recorded(provider::Provider &provider, const provider::History &history,
                                                              const std::vector<provider::ToolDefinition> &tools,
                                                              std::chrono::seconds deadline, store::Store &store, store::LlmCall &call) {
    std::vector<provider::OutputItem> items;
    const provider::StreamCallbacks callbacks{.on_item_completed = [&items](const provider::OutputItem &item) { items.push_back(item); }};
    const provider::CallContext context{.session = session_id(call.chat)};
    auto settled = co_await lighter::with_timeout(settle(provider->complete(history, tools, callbacks, context)), deadline);
    if (settled.is_cancelled()) co_await lighter::cancel();
    auto completion = settled.has_error() ?
                          Result<provider::ProviderCallCompletion>(lighter::outcome_error(
                              Error::api("timeout", std::format("the call exceeded its {}s deadline", deadline.count()), "", true))) :
                          *std::move(settled);
    if (completion.has_error()) {
        call.error = completion.error().message();
        call.request_id = completion.error().request_id;
    } else {
        if (!completion->model.empty()) call.model = completion->model;
        call.input_tokens = completion->usage.input_tokens;
        call.output_tokens = completion->usage.output_tokens;
        call.cache_read_tokens = completion->usage.cache_read_tokens;
        call.cache_write_tokens = completion->usage.cache_write_tokens;
        call.stop = completion->stop_detail;
        call.request_id = completion->request_id;
        const bool has_tool_call = std::ranges::any_of(
            items, [](const provider::OutputItem &item) { return std::holds_alternative<provider::ToolCallItem>(item); });
        if (completion->stop == provider::StopKind::CONTEXT_EXHAUSTED && !has_tool_call) {
            auto exhausted =
                Error::api("context_exhausted", completion->stop_detail.empty() ? "model context window exceeded" : completion->stop_detail,
                           completion->request_id, false);
            exhausted.code = ErrorCode::CONTEXT_EXHAUSTED;
            call.error = exhausted.message();
            completion = lighter::outcome_error(std::move(exhausted));
        }
    }
    if (auto recorded = store.add_llm_call(call); recorded.has_error())
        log::error("cannot record model call: {}", recorded.error().message());
    if (completion.has_error()) co_return lighter::outcome_error(std::move(completion).error());
    co_return std::move(items);
}

Task<Result<provider::DecisionResult>> decide_recorded(provider::DecisionClient &client, const provider::DecisionRequest &request,
                                                       std::chrono::seconds deadline, store::Store &store, store::LlmCall &call) {
    provider::DecisionRequest effective = request;
    if (effective.total_budget.count() <= 0 && deadline.count() > 0) {
        effective.total_budget = std::chrono::duration_cast<std::chrono::milliseconds>(deadline);
    }
    const auto upstream_on_failure = effective.on_link_failure;
    usize recorded_link_failures = 0;
    std::string last_failed_link;
    effective.on_link_failure = [&](std::string_view link_label, const Error &error) {
        if (upstream_on_failure) upstream_on_failure(link_label, error);
        store::LlmCall failed_call = call;
        if (!link_label.empty()) failed_call.model = std::string(link_label);
        failed_call.error = error.message();
        failed_call.request_id = error.request_id;
        if (auto recorded = store.add_llm_call(failed_call); recorded.has_error()) {
            log::error("cannot record decision call: {}", recorded.error().message());
        }
        ++recorded_link_failures;
        last_failed_link = failed_call.model;
    };

    // Give inner DecisionChain link budgeting a small head start so equal-deadline
    // expirations attribute the timeout to the active link rather than the outer guard.
    const auto deadline_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline);
    const auto outer_deadline =
        deadline_ms.count() > 0 ? deadline_ms + std::chrono::milliseconds(std::clamp<i64>(deadline_ms.count() / 10, 50, 300)) : deadline_ms;
    auto settled = co_await lighter::with_timeout(settle(client->decide(effective)), outer_deadline);
    if (settled.is_cancelled()) co_await lighter::cancel();
    const bool outer_timeout = settled.has_error();
    auto decision = outer_timeout ?
                        Result<provider::DecisionResult>(lighter::outcome_error(Error::api(
                            "timeout", std::format("the decision call exceeded its {}s deadline", deadline.count()), "", true))) :
                        *std::move(settled);
    if (decision.has_error()) {
        if (!outer_timeout && !last_failed_link.empty()) call.model = last_failed_link;
        call.error = decision.error().message();
        call.request_id = decision.error().request_id;
        if (outer_timeout || recorded_link_failures == 0) {
            if (auto recorded = store.add_llm_call(call); recorded.has_error()) {
                log::error("cannot record decision call: {}", recorded.error().message());
            }
        }
        co_return lighter::outcome_error(std::move(decision).error());
    }
    if (!decision->model.empty()) call.model = decision->model;
    call.input_tokens = decision->usage.input_tokens;
    call.output_tokens = decision->usage.output_tokens;
    call.stop = "decision";
    call.request_id = decision->request_id;
    if (auto recorded = store.add_llm_call(call); recorded.has_error())
        log::error("cannot record decision call: {}", recorded.error().message());
    co_return *std::move(decision);
}

std::string answer_text(const std::vector<provider::OutputItem> &items) {
    std::string answer;
    for (const auto &item : items) {
        if (const auto *message = std::get_if<provider::AssistantMessageItem>(&item)) {
            for (const auto &part : message->parts) answer += part.text;
        }
    }
    return answer;
}

} // namespace lilia
