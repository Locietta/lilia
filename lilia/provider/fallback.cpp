#include "fallback.h"

#include <utility>

#include <lilia/log.h>

namespace lilia::provider {

lighter::Task<ProviderCallCompletion, Error> Chain::complete(const History &history, const std::vector<ToolDefinition> &tools,
                                                             const StreamCallbacks &callbacks, const CallContext &context) {
    Error failure = Error::config("no provider to call");
    for (usize i = 0; i < links.size(); ++i) {
        std::vector<OutputItem> items;
        const StreamCallbacks held{.on_item_completed = [&items](const OutputItem &item) { items.push_back(item); }};
        auto outcome = co_await links[i].provider->complete(history, tools, held, context);
        if (outcome) {
            if (callbacks.on_item_completed) {
                for (const auto &item : items) callbacks.on_item_completed(item);
            }
            co_return *std::move(outcome);
        }
        failure = std::move(outcome).error();
        if (i + 1 < links.size()) log::warn("{} failed, {} answers instead: {}", links[i].model, links[i + 1].model, failure.message());
    }
    co_await lighter::fail(std::move(failure));
}

Provider make_chain(std::vector<Link> links) {
    if (links.size() == 1) return std::move(links.front().provider);
    return pro::make_proxy<ProviderFacade, Chain>(Chain{.links = std::move(links)});
}

lighter::Task<DecisionResult, Error> DecisionChain::decide(const DecisionRequest &request) {
    Error failure = Error::config("no decision provider to call");
    for (usize i = 0; i < links.size(); ++i) {
        auto outcome = co_await links[i].client->decide(request);
        if (outcome) co_return *std::move(outcome);
        failure = std::move(outcome).error();
        if (i + 1 < links.size())
            log::warn("decision {} failed, {} answers instead: {}", links[i].label, links[i + 1].label, failure.message());
    }
    co_await lighter::fail(std::move(failure));
}

DecisionClient make_decision_chain(std::vector<DecisionLink> links) {
    if (links.size() == 1) return std::move(links.front().client);
    return pro::make_proxy<DecisionFacade, DecisionChain>(DecisionChain{.links = std::move(links)});
}

} // namespace lilia::provider
