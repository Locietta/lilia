#include "fallback.h"

#include <format>
#include <utility>

#include <lighter/async/runtime/timeout.h>

#include <lilia/log.h>

namespace lilia::provider {
namespace {

template <typename T>
lighter::Task<Result<T>> settle(lighter::Task<T, Error> call) {
    auto outcome = co_await std::move(call);
    co_return outcome;
}

std::string cooldown_detail(std::string_view kind, const FallbackBreaker::Plan &plan) {
    if (plan.last_error.empty()) {
        return std::format("all {} cooling down; earliest retry in {}s", kind, plan.retry_in_seconds);
    }
    return std::format("all {} cooling down; earliest retry in {}s (last: {})", kind, plan.retry_in_seconds, plan.last_error);
}

lighter::Task<Result<ProviderCallCompletion>> call_link(Provider &provider, const History &history,
                                                        const std::vector<ToolDefinition> &tools, const StreamCallbacks &callbacks,
                                                        const CallContext &context, std::chrono::seconds link_timeout) {
    if (link_timeout.count() <= 0) {
        co_return co_await provider->complete(history, tools, callbacks, context);
    }
    auto settled = co_await lighter::with_timeout(settle(provider->complete(history, tools, callbacks, context)), link_timeout);
    if (settled.has_error()) {
        co_return lighter::outcome_error(
            Error::api("timeout", std::format("the call exceeded its {}s deadline", link_timeout.count()), "", true));
    }
    co_return *std::move(settled);
}

lighter::Task<Result<DecisionResult>> decide_link(DecisionClient &client, const DecisionRequest &request,
                                                  std::chrono::seconds link_timeout) {
    if (link_timeout.count() <= 0) {
        co_return co_await client->decide(request);
    }
    auto settled = co_await lighter::with_timeout(settle(client->decide(request)), link_timeout);
    if (settled.has_error()) {
        co_return lighter::outcome_error(
            Error::api("timeout", std::format("the decision call exceeded its {}s deadline", link_timeout.count()), "", true));
    }
    co_return *std::move(settled);
}

} // namespace

lighter::Task<ProviderCallCompletion, Error> Chain::complete(const History &history, const std::vector<ToolDefinition> &tools,
                                                             const StreamCallbacks &callbacks, const CallContext &context) {
    if (links.empty()) co_await lighter::fail(Error::config("no provider to call"));

    const auto plan = breaker.select(links.size());
    if (plan.candidates.empty()) {
        const auto detail = cooldown_detail("providers", plan);
        log::warn("{}", detail);
        co_await lighter::fail(Error::api("cooldown", detail, "", false));
    }

    Error failure = Error::config("no provider to call");
    for (usize pos = 0; pos < plan.candidates.size(); ++pos) {
        const usize i = plan.candidates[pos];
        auto guard = breaker.begin_attempt(i);
        std::vector<OutputItem> items;
        const StreamCallbacks held{.on_item_completed = [&items](const OutputItem &item) { items.push_back(item); }};
        auto outcome = co_await call_link(links[i].provider, history, tools, held, context, link_timeout);
        if (outcome) {
            breaker.record_success(i);
            guard.release();
            if (callbacks.on_item_completed) {
                for (const auto &item : items) callbacks.on_item_completed(item);
            }
            co_return *std::move(outcome);
        }
        failure = std::move(outcome).error();
        const auto rested = breaker.record_failure(i, failure);
        guard.release();
        if (rested > 0) log::warn("{} resting for {}s after failure: {}", links[i].model, rested, failure.message());
        if (pos + 1 < plan.candidates.size()) {
            log::warn("{} failed, {} answers instead: {}", links[i].model, links[plan.candidates[pos + 1]].model, failure.message());
        }
    }
    co_await lighter::fail(std::move(failure));
}

Provider make_chain(std::vector<Link> links, std::chrono::seconds link_timeout, FallbackBreaker::Clock clock,
                    std::shared_ptr<FallbackBreaker::State> shared_state) {
    if (links.size() == 1) return std::move(links.front().provider);
    const usize count = links.size();
    return pro::make_proxy<ProviderFacade, Chain>(Chain{
        .links = std::move(links),
        .breaker = FallbackBreaker(count, std::move(clock), std::move(shared_state)),
        .link_timeout = link_timeout,
    });
}

lighter::Task<DecisionResult, Error> DecisionChain::decide(const DecisionRequest &request) {
    if (links.empty()) co_await lighter::fail(Error::config("no decision provider to call"));

    const auto plan = breaker.select(links.size());
    if (plan.candidates.empty()) {
        const auto detail = cooldown_detail("decision providers", plan);
        log::warn("{}", detail);
        co_await lighter::fail(Error::api("cooldown", detail, "", false));
    }

    Error failure = Error::config("no decision provider to call");
    for (usize pos = 0; pos < plan.candidates.size(); ++pos) {
        const usize i = plan.candidates[pos];
        auto guard = breaker.begin_attempt(i);
        auto outcome = co_await decide_link(links[i].client, request, link_timeout);
        if (outcome) {
            breaker.record_success(i);
            guard.release();
            co_return *std::move(outcome);
        }
        failure = std::move(outcome).error();
        const auto rested = breaker.record_failure(i, failure);
        guard.release();
        if (rested > 0) log::warn("decision {} resting for {}s after failure: {}", links[i].label, rested, failure.message());
        if (pos + 1 < plan.candidates.size()) {
            log::warn("decision {} failed, {} answers instead: {}", links[i].label, links[plan.candidates[pos + 1]].label,
                      failure.message());
        }
    }
    co_await lighter::fail(std::move(failure));
}

DecisionClient make_decision_chain(std::vector<DecisionLink> links, std::chrono::seconds link_timeout, FallbackBreaker::Clock clock,
                                   std::shared_ptr<FallbackBreaker::State> shared_state) {
    if (links.size() == 1) return std::move(links.front().client);
    const usize count = links.size();
    return pro::make_proxy<DecisionFacade, DecisionChain>(DecisionChain{
        .links = std::move(links),
        .breaker = FallbackBreaker(count, std::move(clock), std::move(shared_state)),
        .link_timeout = link_timeout,
    });
}

} // namespace lilia::provider
