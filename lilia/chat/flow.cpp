#include "flow.h"

#include <set>
#include <algorithm>
#include <utility>

#include <lilia/chat/delivery.h>

namespace lilia::chat {

namespace {

constexpr usize k_repeat_max_code_points = 20;

} // namespace

void Flow::arrive(store::StoredMessage message, i64 now) {
    if (unseen.empty()) first_arrival = now;
    last_arrival = now;
    unseen.push_back(std::move(message));
}

std::vector<store::StoredMessage> Flow::consume() {
    first_arrival.reset();
    return std::exchange(unseen, {});
}

i64 debounce_wait(const Flow &flow, const ChatConfig &settings, i64 now) {
    if (flow.unseen.empty()) return 0;
    const auto count = std::ranges::count_if(flow.unseen, [](const auto &line) { return !line.from_self; });
    if (static_cast<usize>(count) >= settings.debounce_max_messages) return 0;
    const bool called = flow.addressed || flow.named;
    const auto quiet = called ? settings.called_quiet_seconds : settings.debounce_quiet_seconds;
    const auto age = called ? settings.called_max_seconds : settings.debounce_max_seconds;
    return std::max<i64>(0, std::min(flow.last_arrival + quiet, flow.first_arrival.value_or(flow.last_arrival) + age) - now);
}

bool repeatable(std::string_view text) {
    if (text.empty() || text.starts_with('/') || count_code_points(text) > k_repeat_max_code_points) return false;
    // Media ("[图片]"), mentions and quoted replies are not repeated as text.
    return text.find('[') == std::string_view::npos && text.find('@') == std::string_view::npos &&
           text.find('\n') == std::string_view::npos;
}

std::optional<RepeatChain> repeat_chain(const std::vector<store::StoredMessage> &log) {
    if (log.empty() || log.back().from_self || !repeatable(log.back().text)) return std::nullopt;
    const auto &text = log.back().text;
    std::set<i64> people;
    for (auto it = log.rbegin(); it != log.rend() && it->text == text; ++it) {
        if (it->from_self) return std::nullopt; // she is already in this chain
        people.insert(it->sender_id);
    }
    return RepeatChain{.text = text, .people = people.size()};
}

} // namespace lilia::chat
