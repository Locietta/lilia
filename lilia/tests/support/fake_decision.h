#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/provider/decision.h>

namespace lilia::test {

/// A decision client that answers from a script, for unit tests.
struct FakeDecisionClient {
    struct State {
        std::move_only_function<std::optional<provider::DecisionResult>(const provider::DecisionRequest &)> answer;
        Error failure = Error::api("overloaded_error", "fake decision failure", "", false);
        std::vector<provider::DecisionRequest> requests;
    };
    std::shared_ptr<State> state;

    lighter::Task<provider::DecisionResult, Error> decide(const provider::DecisionRequest &request) {
        state->requests.push_back(request);
        auto result = state->answer ? state->answer(request) : std::nullopt;
        if (!result) co_await lighter::fail(state->failure);
        co_return *std::move(result);
    }
};

inline provider::DecisionClient fake_decision_client(std::shared_ptr<FakeDecisionClient::State> state) {
    return pro::make_proxy<provider::DecisionFacade, FakeDecisionClient>(FakeDecisionClient{.state = std::move(state)});
}

} // namespace lilia::test
