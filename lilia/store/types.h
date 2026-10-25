#pragma once

#include <string>

#include <lighter/types.hpp>

namespace lilia::store {

using namespace lighter::types;

/// Conversation key. `type` is "group" or "private"; `id` is the group number
/// or the peer's QQ number.
struct ChatKey {
    std::string type;
    i64 id = 0;

    auto operator<=>(const ChatKey &) const = default;
};

} // namespace lilia::store
