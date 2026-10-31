#include "addressee.h"

#include <algorithm>
#include <format>

#include <glaze/json.hpp>

#include <lilia/chat/context.h>
#include <lilia/chat/delivery.h>
#include <lilia/chat/trigger.h>
#include <lilia/onebot/message.h>

namespace lilia::chat {

namespace {

constexpr std::string_view k_quote_open = "[回复 ";

std::string join(const std::vector<std::string> &names, std::string_view separator) {
    std::string out;
    for (const auto &name : names) {
        if (!out.empty()) out += separator;
        out += name;
    }
    return out;
}

} // namespace

LineEdges line_edges(const store::StoredMessage &line, i64 self_id, std::string_view self_name, const std::vector<std::string> &aliases,
                     const std::function<std::optional<store::StoredMessage>(i64)> &lookup,
                     const std::function<std::string(i64)> &name_of) {
    LineEdges edges;
    onebot::Message segments;
    if (line.segments_json.empty() || glz::read<onebot::k_read_opts>(segments, line.segments_json)) return edges;
    const auto add = [&](std::string name) {
        if (!name.empty() && !std::ranges::contains(edges.to, name)) edges.to.push_back(std::move(name));
    };
    std::string text;
    for (const auto &segment : segments) {
        if (segment.type == "text") {
            text += onebot::data_string(segment, "text").value_or("");
        } else if (segment.type == "reply") {
            const auto id = onebot::reply_target({segment});
            const auto quoted = id ? lookup(*id) : std::nullopt;
            if (!quoted) continue;
            edges.quoted_row = quoted->row_id;
            if (line.from_self) edges.quote = quote_prefix(&*quoted, self_name);
            if (quoted->from_self) {
                if (!line.from_self) edges.to_her = true;
            } else if (quoted->sender_id != line.sender_id || line.from_self) {
                add(display_name(*quoted));
            }
        } else if (segment.type == "at") {
            const auto target = onebot::data_string(segment, "qq").value_or("");
            if (target == "all") {
                edges.to_all = true;
                continue;
            }
            const i64 user = onebot::data_integer(segment, "qq").value_or(0);
            if (user != 0 && user == self_id) {
                if (!line.from_self) edges.to_her = true;
                continue;
            }
            auto name = onebot::data_string(segment, "name").value_or("");
            if (name.starts_with('@')) name.erase(0, 1);
            add(name.empty() ? name_of(user) : name);
        }
    }
    edges.names_her = !line.from_self && contains_alias(text, aliases);
    return edges;
}

std::string edge_label(const LineEdges &edges) {
    std::vector<std::string> names;
    if (edges.to_her) names.emplace_back("她");
    for (const auto &name : edges.to) names.push_back(name);
    if (edges.to_all) names.emplace_back("全体");
    return names.empty() ? std::string() : "→" + join(names, "、");
}

std::string text_with_quote(const store::StoredMessage &line, const LineEdges &edges) {
    std::string text = line.text;
    if (edges.quoted_row <= 0) return text;
    if (!text.starts_with(k_quote_open) && !edges.quote.empty()) text = edges.quote + text;
    if (text.starts_with(k_quote_open)) text.insert(k_quote_open.size(), std::format("#{} ", edges.quoted_row));
    return text;
}

} // namespace lilia::chat
