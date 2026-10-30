#include "catalog.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/json.hpp>

#include <lilia/onebot/message.h>
#include <lilia/text.h>

namespace lilia::onebot {

namespace {

bool equals_ignore_case(std::string_view a, std::string_view b) noexcept {
    return std::ranges::equal(
        a, b, [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}

bool normalized_name_equals(std::string_view a, std::string_view b) noexcept {
    auto it_a = a.begin();
    auto it_b = b.begin();
    while (it_a != a.end() || it_b != b.end()) {
        while (it_a != a.end() && *it_a == '_') ++it_a;
        while (it_b != b.end() && *it_b == '_') ++it_b;
        if (it_a == a.end() && it_b == b.end()) return true;
        if (it_a == a.end() || it_b == b.end()) return false;
        if (std::tolower(static_cast<unsigned char>(*it_a)) != std::tolower(static_cast<unsigned char>(*it_b))) return false;
        ++it_a;
        ++it_b;
    }
    return true;
}

bool contains_token_ignore_case(std::string_view field, std::string_view token_lower) noexcept {
    if (token_lower.empty()) return true;
    auto it = std::search(field.begin(), field.end(), token_lower.begin(), token_lower.end(),
                          [](char c1, char c2) { return std::tolower(static_cast<unsigned char>(c1)) == static_cast<unsigned char>(c2); });
    return it != field.end();
}

std::string truncate_bounded(std::string_view text, usize max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    if (max_bytes <= 3) return bounded_utf8(text, max_bytes);
    return bounded_utf8(text, max_bytes - 3) + "…";
}

constexpr auto k_readonly_actions = std::to_array<ActionEntry>({
    {
        .name = "get_msg",
        .category = "message",
        .summary = "获取单条消息详情（发送者、时间、原始消息段）",
        .params_hint = R"({"message_id": 消息ID})",
        .group_scoped = false,
        .message_scoped = true,
    },
    {
        .name = "get_forward_msg",
        .category = "message",
        .summary = "获取合并转发消息的具体内容节点",
        .params_hint = R"({"message_id": 转发消息ID})",
        .group_scoped = false,
        .message_scoped = true,
    },
    {
        .name = "get_group_msg_history",
        .category = "message",
        .summary = "获取群历史消息记录",
        .params_hint =
            R"({"group_id": 群号(可选,默认当前群), "message_id": 起始消息ID(可选), "reverse_order": true, "count": 获取条数(可选,默认20)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_info",
        .category = "group",
        .summary = "获取群信息（群名称、群人数、最大人数等）",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "no_cache": false})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_list",
        .category = "group",
        .summary = "获取机器人加入的群列表",
        .params_hint = R"({"no_cache": false})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_group_member_info",
        .category = "group",
        .summary = "获取群成员详细信息（群名片、昵称、专属头衔title、入群时间join_time、最后发言last_sent_time、角色role）",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "user_id": QQ号, "no_cache": false})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_member_list",
        .category = "group",
        .summary = "获取群成员列表",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "no_cache": false})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_honor_info",
        .category = "group",
        .summary = "获取群荣誉信息（龙王talkative、群聊之火performer、快乐源泉emotion等）",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "type": "talkative|performer|legend|strong_newbie|emotion|all"})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "_get_group_notice",
        .category = "group",
        .summary = "获取群公告列表",
        .params_hint = R"({"group_id": 群号(可选,默认当前群)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_essence_msg_list",
        .category = "group",
        .summary = "获取群精华消息列表",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "page": 页码(可选,从1开始)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_at_all_remain",
        .category = "group",
        .summary = "获取群 @全体成员 剩余次数与限制",
        .params_hint = R"({"group_id": 群号(可选,默认当前群)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_system_msg",
        .category = "group",
        .summary = "获取群系统消息（入群申请、被邀请等）",
        .params_hint = R"({})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_group_file_system_info",
        .category = "file",
        .summary = "获取群文件系统空间与限制信息",
        .params_hint = R"({"group_id": 群号(可选,默认当前群)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_root_files",
        .category = "file",
        .summary = "获取群根目录文件和文件夹列表",
        .params_hint = R"({"group_id": 群号(可选,默认当前群)})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_group_files_by_folder",
        .category = "file",
        .summary = "获取群指定文件夹下的文件列表",
        .params_hint = R"({"group_id": 群号(可选,默认当前群), "folder_id": 文件夹ID})",
        .group_scoped = true,
        .message_scoped = false,
    },
    {
        .name = "get_stranger_info",
        .category = "user",
        .summary = "获取QQ号对应的陌生人/用户公开资料（昵称、签名、等级、性别等）",
        .params_hint = R"({"user_id": QQ号, "no_cache": false})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_friend_list",
        .category = "user",
        .summary = "获取机器人好友列表",
        .params_hint = R"({})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_login_info",
        .category = "system",
        .summary = "获取当前机器人登录账号信息（QQ号、昵称）",
        .params_hint = R"({})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_status",
        .category = "system",
        .summary = "获取OneBot运行状态与在线情况",
        .params_hint = R"({})",
        .group_scoped = false,
        .message_scoped = false,
    },
    {
        .name = "get_version_info",
        .category = "system",
        .summary = "获取协议端版本信息",
        .params_hint = R"({})",
        .group_scoped = false,
        .message_scoped = false,
    },
});

constexpr std::pair<std::string_view, std::string_view> k_emoji_aliases[] = {
    {"狗头", "179"}, {"doge", "179"}, {"强", "76"},    {"大拇指", "76"}, {"加油", "30"}, {"奋斗", "30"}, {"汗", "27"},    {"红心", "66"},
    {"心", "66"},    {"爱心", "66"},  {"握手", "78"},  {"抱拳", "118"},  {"问号", "32"}, {"疑问", "32"}, {"笑哭", "182"}, {"捂脸", "264"},
    {"微笑", "14"},  {"呲牙", "13"},  {"偷笑", "20"},  {"难过", "15"},   {"惊讶", "0"},  {"酷", "16"},   {"擦汗", "97"},  {"流泪", "5"},
    {"大哭", "9"},   {"鼓掌", "99"},  {"OK", "124"},   {"ok", "124"},    {"NO", "123"},  {"no", "123"},  {"牛", "299"},   {"牛啊", "299"},
    {"666", "356"},  {"裂开", "357"}, {"庆祝", "320"}, {"喝彩", "144"},
};

constexpr std::pair<std::string_view, std::string_view> k_unicode_emojis[] = {
    {"👍", "76"},  {"❤️", "66"},   {"\xE2\x9D\xA4", "66"}, {"😂", "182"}, {"😭", "5"},   {"👌", "124"}, {"👏", "99"},  {"🎉", "144"},
    {"🙏", "297"}, {"💪", "30"},  {"🌹", "63"},           {"🎂", "53"},  {"☕", "60"},  {"💔", "67"},  {"😎", "16"},  {"🤔", "32"},
    {"💩", "59"},  {"🐶", "179"}, {"🥰", "319"},          {"😍", "2"},   {"🙄", "22"},  {"😴", "8"},   {"👋", "129"}, {"🤝", "78"},
    {"✌️", "79"},   {"✌", "79"},   {"🙈", "264"},          {"🍉", "89"},  {"🥳", "320"}, {"✨", "74"},  {"⭐", "74"},  {"🌟", "74"},
};

} // namespace

std::span<const ActionEntry> readonly_actions() noexcept { return k_readonly_actions; }

const ActionEntry *find_readonly_action(std::string_view name) noexcept {
    name = trim(name);
    if (name.empty()) return nullptr;

    for (const auto &action : k_readonly_actions) {
        if (action.name == name) return &action;
    }
    for (const auto &action : k_readonly_actions) {
        if (normalized_name_equals(action.name, name)) return &action;
    }
    return nullptr;
}

std::vector<const ActionEntry *> search_readonly_actions(std::string_view query) {
    const auto trimmed = trim(query);
    if (trimmed.empty()) {
        std::vector<const ActionEntry *> result;
        result.reserve(k_readonly_actions.size());
        for (const auto &action : k_readonly_actions) {
            result.push_back(&action);
        }
        return result;
    }

    std::vector<std::string> keywords;
    usize start = 0;
    while (start < trimmed.size()) {
        while (start < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[start]))) {
            ++start;
        }
        if (start >= trimmed.size()) break;
        usize end = start;
        while (end < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[end]))) {
            ++end;
        }
        auto token = std::string(trimmed.substr(start, end - start));
        for (char &c : token) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        keywords.push_back(std::move(token));
        start = end;
    }

    if (keywords.empty()) {
        std::vector<const ActionEntry *> result;
        result.reserve(k_readonly_actions.size());
        for (const auto &action : k_readonly_actions) {
            result.push_back(&action);
        }
        return result;
    }

    const auto strip_underscores = [](std::string_view str) {
        std::string stripped;
        stripped.reserve(str.size());
        for (char c : str) {
            if (c != '_') stripped.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        return stripped;
    };

    std::vector<const ActionEntry *> result;
    for (const auto &action : k_readonly_actions) {
        const auto action_name_stripped = strip_underscores(action.name);
        bool matches_all = true;
        for (const auto &kw : keywords) {
            const auto kw_stripped = strip_underscores(kw);
            const bool found = contains_token_ignore_case(action.name, kw) ||
                               (!kw_stripped.empty() && action_name_stripped.contains(kw_stripped)) ||
                               contains_token_ignore_case(action.category, kw) || contains_token_ignore_case(action.summary, kw) ||
                               contains_token_ignore_case(action.params_hint, kw);
            if (!found) {
                matches_all = false;
                break;
            }
        }
        if (matches_all) {
            result.push_back(&action);
        }
    }
    return result;
}

std::string render_action_catalog(std::span<const ActionEntry *const> entries) {
    if (entries.empty()) {
        return "未找到匹配的 OneBot 动作。";
    }
    std::string out;
    for (const auto *entry : entries) {
        if (!entry) continue;
        std::format_to(std::back_inserter(out), "- {}: {}\n  参数: {}\n", entry->name, entry->summary, entry->params_hint);
    }
    if (out.empty()) {
        return "未找到匹配的 OneBot 动作。";
    }
    return out;
}

std::optional<std::string> resolve_emoji_id(std::string_view emoji) {
    emoji = trim(emoji);
    if (emoji.starts_with('[') && emoji.ends_with(']') && emoji.size() >= 2) {
        emoji = trim(emoji.substr(1, emoji.size() - 2));
    }
    if (emoji.empty()) return std::nullopt;

    if (std::ranges::all_of(emoji, [](char c) { return c >= '0' && c <= '9'; })) {
        return std::string(emoji);
    }

    for (const auto &[alias, id] : k_emoji_aliases) {
        if (equals_ignore_case(alias, emoji)) return std::string(id);
    }

    for (const auto &[uni, id] : k_unicode_emojis) {
        if (uni == emoji) return std::string(id);
    }

    std::string stripped;
    for (usize i = 0; i < emoji.size();) {
        if (i + 2 < emoji.size() && static_cast<unsigned char>(emoji[i]) == 0xEF && static_cast<unsigned char>(emoji[i + 1]) == 0xB8 &&
            static_cast<unsigned char>(emoji[i + 2]) == 0x8F) {
            i += 3;
        } else {
            stripped += emoji[i++];
        }
    }
    if (stripped != emoji) {
        for (const auto &[uni, id] : k_unicode_emojis) {
            if (uni == stripped) return std::string(id);
        }
    }

    for (i64 id = 0; id <= 360; ++id) {
        const auto name = face_name(id);
        if (!name.empty() && equals_ignore_case(name, emoji)) {
            return std::to_string(id);
        }
    }

    return std::nullopt;
}

std::string summarize_action_result(std::string_view action, const glz::generic_i64 &data, usize max_bytes) {
    if (action == "get_forward_msg") {
        auto rendered = render_forward(data);
        if (!rendered.empty()) {
            return truncate_bounded(rendered, max_bytes);
        }
    }

    auto text = glz::write_json(data).value_or("");
    return truncate_bounded(text, max_bytes);
}

} // namespace lilia::onebot
