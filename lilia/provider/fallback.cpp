#include "fallback.h"

#include <algorithm>
#include <chrono>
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
    const i64 retry_in = std::max<i64>(1, plan.retry_in_seconds);
    if (plan.last_error.empty()) {
        return std::format("all {} cooling down; earliest retry in {}s", kind, retry_in);
    }
    return std::format("all {} cooling down; earliest retry in {}s (last: {})", kind, retry_in, plan.last_error);
}

lighter::Task<Result<ProviderCallCompletion>> call_link(Provider &provider, const History &history,
                                                        const std::vector<ToolDefinition> &tools, const StreamCallbacks &callbacks,
                                                        const CallContext &context, std::chrono::seconds link_timeout) {
    if (link_timeout.count() <= 0) {
        co_return co_await provider->complete(history, tools, callbacks, context);
    }
    auto settled = co_await lighter::with_timeout(settle(provider->complete(history, tools, callbacks, context)), link_timeout);
    if (settled.is_cancelled()) co_await lighter::cancel();
    if (settled.has_error()) {
        co_return lighter::outcome_error(
            Error::api("timeout", std::format("the call exceeded its {}s deadline", link_timeout.count()), "", true));
    }
    co_return *std::move(settled);
}

lighter::Task<Result<DecisionResult>> decide_link(DecisionClient &client, const DecisionRequest &request,
                                                  std::chrono::milliseconds link_timeout) {
    if (link_timeout.count() <= 0) {
        co_return co_await client->decide(request);
    }
    auto settled = co_await lighter::with_timeout(settle(client->decide(request)), link_timeout);
    if (settled.is_cancelled()) co_await lighter::cancel();
    if (settled.has_error()) {
        const auto detail = link_timeout.count() % 1000 == 0 ?
                                std::format("the decision call exceeded its {}s deadline", link_timeout.count() / 1000) :
                                std::format("the decision call exceeded its {}ms deadline", link_timeout.count());
        co_return lighter::outcome_error(Error::api("timeout", detail, "", true));
    }
    co_return *std::move(settled);
}

std::chrono::milliseconds budgeted_timeout(std::chrono::seconds link_timeout, std::chrono::milliseconds remaining, usize remaining_links) {
    auto attempt_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(link_timeout);
    std::chrono::milliseconds share = remaining;
    if (remaining_links > 1) {
        const auto equal_share = remaining / static_cast<i64>(remaining_links);
        share = remaining >= std::chrono::milliseconds(1500) ?
                    std::min(remaining - std::chrono::milliseconds(500), std::max(std::chrono::milliseconds(1000), equal_share)) :
                    std::max(std::chrono::milliseconds(1), equal_share);
    }
    return attempt_timeout.count() > 0 ? std::min(attempt_timeout, share) : share;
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
    bool attempted = false;
    for (usize pos = 0; pos < plan.candidates.size(); ++pos) {
        const usize i = plan.candidates[pos];
        auto guard = breaker.begin_attempt(i, plan.allow_early_probe);
        if (!guard) continue;
        attempted = true;
        std::vector<OutputItem> items;
        const StreamCallbacks held{.on_item_completed = [&items](const OutputItem &item) { items.push_back(item); }};
        auto outcome = co_await call_link(links[i].provider, history, tools, held, context, link_timeout);
        if (outcome) {
            breaker.record_success(i, guard.epoch);
            guard.release();
            if (callbacks.on_item_completed) {
                for (const auto &item : items) callbacks.on_item_completed(item);
            }
            co_return *std::move(outcome);
        }
        failure = std::move(outcome).error();
        const auto rested = breaker.record_failure(i, failure, guard.epoch);
        guard.release();
        if (rested > 0) log::warn("{} resting for {}s after failure: {}", links[i].model, rested, failure.message());
        if (failure.code == ErrorCode::INVALID_REQUEST) {
            log::warn("{} rejected invalid local request; not failing over: {}", links[i].model, failure.message());
            break;
        }
        if (pos + 1 < plan.candidates.size()) {
            log::warn("{} failed, {} answers instead: {}", links[i].model, links[plan.candidates[pos + 1]].model, failure.message());
        }
    }
    if (!attempted) {
        const auto detail = cooldown_detail("providers", plan);
        log::warn("{}", detail);
        co_await lighter::fail(Error::api("cooldown", detail, "", false));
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

    const auto started = std::chrono::steady_clock::now();
    Error failure = Error::config("no decision provider to call");
    bool attempted = false;
    for (usize pos = 0; pos < plan.candidates.size(); ++pos) {
        const usize i = plan.candidates[pos];
        auto guard = breaker.begin_attempt(i, plan.allow_early_probe);
        if (!guard) continue;

        const auto full_link_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(link_timeout);
        std::chrono::milliseconds attempt_timeout = full_link_timeout;
        if (request.total_budget.count() > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
            const auto remaining = request.total_budget - elapsed;
            if (remaining.count() <= 0) {
                guard.release();
                if (!attempted) {
                    failure = Error::api("timeout", "the decision call exceeded its budget", "", true);
                    attempted = true;
                }
                break;
            }
            attempt_timeout = budgeted_timeout(link_timeout, remaining, plan.candidates.size() - pos);
        }
        const bool budget_truncated = full_link_timeout.count() > 0 && attempt_timeout < full_link_timeout;

        attempted = true;
        auto outcome = co_await decide_link(links[i].client, request, attempt_timeout);
        if (outcome) {
            breaker.record_success(i, guard.epoch);
            guard.release();
            auto result = *std::move(outcome);
            const auto &label = links[i].label;
            if (!label.empty() && (result.model.empty() || label.contains(':') || label.contains('#'))) {
                result.model = label;
            }
            co_return result;
        }
        failure = std::move(outcome).error();
        const i64 rested = (budget_truncated && failure.api_type == "timeout") ? 0 : breaker.record_failure(i, failure, guard.epoch);
        guard.release();
        if (request.on_link_failure) request.on_link_failure(links[i].label, failure);
        if (rested > 0) log::warn("decision {} resting for {}s after failure: {}", links[i].label, rested, failure.message());
        if (is_request_intrinsic(failure)) {
            log::warn("decision {} rejected request; not failing over: {}", links[i].label, failure.message());
            break;
        }
        if (pos + 1 < plan.candidates.size()) {
            log::warn("decision {} failed, {} answers instead: {}", links[i].label, links[plan.candidates[pos + 1]].label,
                      failure.message());
        }
    }
    if (!attempted) {
        const auto detail = cooldown_detail("decision providers", plan);
        log::warn("{}", detail);
        co_await lighter::fail(Error::api("cooldown", detail, "", false));
    }
    co_await lighter::fail(std::move(failure));
}

DecisionClient make_decision_chain(std::vector<DecisionLink> links, std::chrono::seconds link_timeout, FallbackBreaker::Clock clock,
                                   std::shared_ptr<FallbackBreaker::State> shared_state) {
    const usize count = links.size();
    return pro::make_proxy<DecisionFacade, DecisionChain>(DecisionChain{
        .links = std::move(links),
        .breaker = FallbackBreaker(count, std::move(clock), std::move(shared_state)),
        .link_timeout = link_timeout,
    });
}

} // namespace lilia::provider
