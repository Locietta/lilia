#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glaze/json.hpp>

#include <lighter/types.hpp>

namespace lilia::onebot {

using namespace lighter::types;

struct ActionEntry {
    std::string_view name;        ///< e.g. "get_group_info"
    std::string_view category;    ///< e.g. "group", "message", "user", "file", "system"
    std::string_view summary;     ///< Chinese summary of what it queries
    std::string_view params_hint; ///< Compact parameter hint, e.g. R"({"group_id": 群号(可选,默认当前群), "no_cache": false})"
    bool group_scoped = false;    ///< true if `group_id` can be auto-filled from current group chat
    bool message_scoped = false;  ///< true if `message_id` / `id` can be resolved from `#<row_id>`
};

std::span<const ActionEntry> readonly_actions() noexcept;

const ActionEntry *find_readonly_action(std::string_view name) noexcept;

std::vector<const ActionEntry *> search_readonly_actions(std::string_view query);

std::string render_action_catalog(std::span<const ActionEntry *const> entries);

std::optional<std::string> resolve_emoji_id(std::string_view emoji);

std::string summarize_action_result(std::string_view action, const glz::generic_i64 &data, usize max_bytes = 1500);

} // namespace lilia::onebot
