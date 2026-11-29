#pragma once

#include <expected>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/async/runtime/task.h>
#include <lighter/types.hpp>

#include <lilia/chat/context.h>
#include <lilia/chat/session.h>
#include <lilia/provider/common.h>
#include <lilia/store/store.h>

namespace lilia::mcp {
struct Tool;
} // namespace lilia::mcp

namespace lilia::chat::detail {
struct Delivered;
} // namespace lilia::chat::detail

namespace lilia::chat {

using namespace lighter::types;

struct Responder;

/// What comes after a tool call: the round's next call, the next round (its
/// later calls are not run), or the end of the turn.
enum struct Next {
    GO_ON,
    PAUSE,
    END,
};

/// What one tool call came to.
struct Step {
    std::string receipt; ///< its result, for the model
    Next next = Next::GO_ON;
    std::string ended; ///< why the turn ended (Next::END)
    /// Whether the tool call executed without validation or runtime failure
    /// (used by the turn loop's anti-loop guard).
    bool ok = false;
    /// Extra parts to show the model after the tool result (images from
    /// search_history, for example). They stay in this turn's history.
    std::vector<provider::Part> extra;
};

/// Per-turn state needed by tool handlers in run_turn.
struct ToolContext {
    Responder *responder = nullptr;
    const store::ChatKey &chat;
    const ChatInfo &info;
    const std::vector<store::StoredMessage> &rows;
    const std::vector<provider::ToolDefinition> &deferred;
    std::span<const mcp::Tool> mcp_tools;
    std::string_view presence;
    usize &waits;
    usize &replies;
    std::move_only_function<lighter::Task<detail::Delivered>(Plan)> reply_to;
};

/// Whether a tool gathers information, updates state, acts visibly in chat,
/// or controls loop flow (used by end-of-round auto-stop).
enum struct ToolEffect {
    QUERY,
    HOUSEKEEPING,
    ACTION,
    CONTROL,
};

/// One model tool: whether the chat offers it this turn, how often a turn
/// may call it, and what a call does.
struct ToolHandler {
    std::string_view name;
    bool available = true;
    usize limit = std::numeric_limits<usize>::max(); ///< calls per turn
    bool stops = false;                              ///< the turn may stop here (wait, stay_silent)
    ToolEffect effect = ToolEffect::QUERY;
    /// A call, its arguments as read and its planner_turns row.
    std::move_only_function<lighter::Task<Step>(const provider::ToolCall &, Plan, i64)> run;
    usize used = 0; ///< calls run this turn
};

/// Decodes a call_tool envelope, preserving its id for the tool result.
std::expected<provider::ToolCall, std::string> unwrap_tool_call(const provider::ToolCall &call);

/// The find_tools receipt for `query`: matching built-in schemas, MCP raw
/// schemas, and the read-only OneBot catalogue when asked. An exact tool name
/// wins over substring matches.
std::string render_tool_definitions(std::span<const provider::ToolDefinition> deferred, std::string_view query, bool onebot_enabled);
std::string render_tool_definitions(std::span<const provider::ToolDefinition> deferred, std::span<const mcp::Tool> mcp_tools,
                                    std::string_view query, bool onebot_enabled);

/// Reads the arguments of one model tool call. Targets are "#<row id>"
/// among `rows`; waits are clamped to 1..60 seconds. A call it cannot read (a
/// target not shown, a wait without seconds) gives the receipt telling the
/// model why. A tool with no arguments for a Plan (search_web, or a name that
/// is no tool) reads as an empty Plan.
std::expected<Plan, std::string> parse_call(const provider::ToolCall &call, const std::vector<store::StoredMessage> &rows);

/// "r3" or "3" -> 3; nullopt when it is not a reminder number.
std::optional<i64> parse_reminder(std::string_view text);

/// Builds the handlers for the tools offered this turn.
std::vector<ToolHandler> build_tool_handlers(ToolContext &ctx, const TurnToolSet &offered);

/// Executes one tool call with its handler, argument validation, and limits.
lighter::Task<Step> execute_tool_call(std::span<ToolHandler> handlers, const provider::ToolCall &call,
                                      std::expected<Plan, std::string> parsed, i64 turn_id, std::string_view analysis,
                                      bool must_still_speak, bool follow_up);

} // namespace lilia::chat
