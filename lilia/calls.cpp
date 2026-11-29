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
    auto settled = co_await lighter::with_timeout(settle(client->decide(request)), deadline);
    auto decision = settled.has_error() ?
                        Result<provider::DecisionResult>(lighter::outcome_error(Error::api(
                            "timeout", std::format("the decision call exceeded its {}s deadline", deadline.count()), "", true))) :
                        *std::move(settled);
    if (decision.has_error()) {
        call.error = decision.error().message();
        call.request_id = decision.error().request_id;
    } else {
        if (!decision->model.empty()) call.model = decision->model;
        call.input_tokens = decision->usage.input_tokens;
        call.output_tokens = decision->usage.output_tokens;
        call.stop = "decision";
        call.request_id = decision->request_id;
    }
    if (auto recorded = store.add_llm_call(call); recorded.has_error())
        log::error("cannot record decision call: {}", recorded.error().message());
    if (decision.has_error()) co_return lighter::outcome_error(std::move(decision).error());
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
