#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace lilia::test {

inline void require(bool condition, std::string message) {
    if (!condition) throw std::runtime_error(std::move(message));
}

} // namespace lilia::test
