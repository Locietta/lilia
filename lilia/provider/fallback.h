#pragma once

#include <string>
#include <vector>

#include <lighter/async/runtime/task.h>

#include <lilia/error.h>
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
/// `on_item_completed` is passed on). When all fail, the last error.
struct Chain {
    lighter::Task<ProviderCallCompletion, Error> complete(const History &history, const std::vector<ToolDefinition> &tools,
                                                          const StreamCallbacks &callbacks, const CallContext &context);

    std::vector<Link> links;
};

/// The chain of `links`, or its only provider.
Provider make_chain(std::vector<Link> links);

} // namespace lilia::provider
