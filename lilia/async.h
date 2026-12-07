#pragma once

#include <chrono>
#include <optional>
#include <type_traits>
#include <utility>

#include <lighter/async/runtime/task.h>
#include <lighter/async/runtime/timeout.h>
#include <lighter/async/vocab/error.h>

namespace lilia {

namespace detail {

template <typename T, typename E, typename C>
lighter::Task<lighter::Outcome<T, E>> settle_outcome(lighter::Task<T, E, C> call) {
    if constexpr (std::is_void_v<C>) {
        co_return co_await std::move(call);
    } else {
        auto outcome = co_await std::move(call);
        if (outcome.is_cancelled()) co_await lighter::cancel();
        if (outcome.has_error()) co_return lighter::outcome_error(std::move(outcome).error());
        if constexpr (std::is_void_v<T>) {
            co_return lighter::Outcome<void, E>{};
        } else {
            co_return *std::move(outcome);
        }
    }
}

} // namespace detail

template <typename T, typename E>
using TimeoutResult = std::conditional_t<std::is_void_v<E>, std::conditional_t<std::is_void_v<T>, bool, std::optional<T>>,
                                         std::optional<lighter::Outcome<T, E>>>;

namespace detail {

template <typename T, typename E, typename C, typename Rep, typename Period>
lighter::Task<TimeoutResult<T, E>> with_timeout_impl(lighter::Task<T, E, C> task, std::chrono::duration<Rep, Period> budget,
                                                     lighter::EventLoop &loop) {
    if constexpr (std::is_void_v<E>) {
        auto settled = co_await lighter::with_timeout(std::move(task), budget, loop);
        if (settled.is_cancelled()) co_await lighter::cancel();
        if constexpr (std::is_void_v<T>) {
            co_return settled.has_value();
        } else {
            if (settled.has_error()) co_return std::optional<T>{};
            co_return std::optional<T>(*std::move(settled));
        }
    } else {
        auto settled = co_await lighter::with_timeout(settle_outcome(std::move(task)), budget, loop);
        if (settled.is_cancelled()) co_await lighter::cancel();
        if (settled.has_error()) co_return std::optional<lighter::Outcome<T, E>>{};
        co_return std::optional<lighter::Outcome<T, E>>(*std::move(settled));
    }
}

} // namespace detail

/// Runs `task` with a timeout, always propagating outer cancellation to the
/// caller instead of turning cancellation into a timeout.
///
/// Defined as a function object (niebloid) so unqualified `with_timeout(...)`
/// calls inside `lilia::*` cannot be hijacked by ADL on `lighter::Task`.
///
/// - `Task<void, void, C>` -> `Task<bool>` (`true` completed, `false` timed out)
/// - `Task<T, void, C>`    -> `Task<std::optional<T>>` (`nullopt` timed out)
/// - `Task<T, E, C>`       -> `Task<std::optional<Outcome<T, E>>>` (`nullopt` timed out)
struct WithTimeout {
    template <typename T, typename E, typename C, typename Rep, typename Period>
    lighter::Task<TimeoutResult<T, E>> operator()(lighter::Task<T, E, C> task, std::chrono::duration<Rep, Period> budget,
                                                  lighter::EventLoop &loop = lighter::EventLoop::current()) const {
        return detail::with_timeout_impl(std::move(task), budget, loop);
    }
};

inline constexpr WithTimeout with_timeout{};

} // namespace lilia
