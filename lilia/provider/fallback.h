#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/error.h>
#include <lilia/provider/cooldown.h>
#include <lilia/provider/decision.h>
#include <lilia/provider/history.h>
#include <lilia/provider/provider.h>

namespace lilia::provider {

/// One provider of a chain and the model it calls, for the log.
struct Link {
    std::string model;
    Provider provider;
};

/// Providers tried in turn until one answers; a provider itself, so whoever
/// calls it never knows. An attempt's completed items are held back until it
/// succeeds, so one failing halfway leaves nothing behind (only
/// `on_item_completed` is passed on). Failing links rest via `breaker`.
struct Chain {
    lighter::Task<ProviderCallCompletion, Error> complete(const History &history, const std::vector<ToolDefinition> &tools,
                                                          const StreamCallbacks &callbacks, const CallContext &context);

    std::vector<Link> links;
    FallbackBreaker breaker;
    std::chrono::seconds link_timeout{0};
};

/// Wraps `links` in a `Chain` with cooldowns and timeouts (including 1-link chains).
Provider make_chain(std::vector<Link> links, std::chrono::seconds link_timeout = {}, FallbackBreaker::Clock clock = {},
                    std::shared_ptr<FallbackBreaker::State> shared_state = nullptr);

/// One decision client of a fallback chain and its label for the log.
struct DecisionLink {
    std::string label;
    DecisionClient client;
};

/// Decision clients tried in turn until one answers, with per-link cooldowns.
struct DecisionChain {
    lighter::Task<DecisionResult, Error> decide(const DecisionRequest &request);

    std::vector<DecisionLink> links;
    FallbackBreaker breaker;
    std::chrono::seconds link_timeout{0};
};

/// Decision chain wrapping `links` with cooldowns, timeouts, and failure hooks.
DecisionClient make_decision_chain(std::vector<DecisionLink> links, std::chrono::seconds link_timeout = {},
                                   FallbackBreaker::Clock clock = {}, std::shared_ptr<FallbackBreaker::State> shared_state = nullptr);

} // namespace lilia::provider
