#pragma once
#include <functional>
#include <memory>
#include <vector>
#include <lighter/async/runtime/task.h>
#include <lilia/config.h>
#include <lilia/provider/common.h>
#include <lilia/tools/outcome.h>

namespace lilia::mcp {
struct Server;
struct Tool {
    provider::ToolDefinition definition;
    std::shared_ptr<Server> server;
    std::string original;
};
struct Budget {
    usize calls = 0;
    usize bytes = 0;
};
/// All state is confined to the application's event loop. Spawned tasks own
/// their server state and are cancelled with the application's TaskGroup.
struct Manager {
    explicit Manager(McpConfig config);
    void start(std::function_ref<void(lighter::Task<>)> spawn);
    /// Waits for each server's first discovery attempt; normal chat startup never awaits this.
    lighter::Task<> ready();
    std::vector<Tool> snapshot(i64 chat) const;
    lighter::Task<ToolOutcome> call(const Tool &tool, const provider::ToolCall &call, Budget &budget);
private:
    McpConfig config;
    std::vector<std::shared_ptr<Server>> servers;
    bool started = false;
};
} // namespace lilia::mcp
