#pragma once

#include <chrono>
#include <string>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/error.h>
#include <lilia/provider/decision.h>
#include <lilia/provider/provider.h>
#include <lilia/store/store.h>

namespace lilia {

/// The conversation id sent with every call about `chat`: stable across
/// restarts, and a hash, so no QQ number leaves the host.
std::string session_id(const store::ChatKey &chat);

/// One model call with a deadline (the client's retries included), recorded
/// in llm_calls. `call` names the row (time, chat, model) and comes back
/// filled in: the model that answered, usage, stop and request id, or the
/// error. Past the deadline the call fails like any other error, so a hung
/// request cannot hold up whoever waits on it.
lighter::Task<Result<std::vector<provider::OutputItem>>> call_recorded(provider::Provider &provider, const provider::History &history,
                                                                       const std::vector<provider::ToolDefinition> &tools,
                                                                       std::chrono::seconds deadline, store::Store &store,
                                                                       store::LlmCall &call);

/// One decision API call with a deadline, recorded in llm_calls (output_tokens = 0).
lighter::Task<Result<provider::DecisionResult>> decide_recorded(provider::DecisionClient &client, const provider::DecisionRequest &request,
                                                                std::chrono::seconds deadline, store::Store &store, store::LlmCall &call);

/// The text of the assistant messages among `items`, joined.
std::string answer_text(const std::vector<provider::OutputItem> &items);

/// Input JSON object of the first tool call named `name` among `items`, or null.
const glz::generic *tool_input(const std::vector<provider::OutputItem> &items, std::string_view name);

} // namespace lilia
