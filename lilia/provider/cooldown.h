#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::provider {

using namespace lighter::types;

/// Per-link circuit breaker shared across chat fallbacks, helper Chains, and DecisionChains.
struct FallbackBreaker {
    using Clock = std::move_only_function<i64()>;

    struct LinkState {
        i64 down_until = 0;
        u32 consecutive_failures = 0;
        u32 cooldown_level = 0;
        bool hard_down = false;
        bool probing = false;
    };

    struct State {
        std::vector<LinkState> links;
        i64 last_all_down_probe = 0;
        std::string last_error;
    };

    /// RAII guard that releases a half-open probe slot even on coroutine cancellation.
    struct ProbeGuard {
        std::shared_ptr<State> state;
        usize index = 0;
        bool active = false;

        ProbeGuard() = default;
        ProbeGuard(std::shared_ptr<State> state, usize index, bool active) noexcept;
        ProbeGuard(const ProbeGuard &) = delete;
        ProbeGuard &operator=(const ProbeGuard &) = delete;
        ProbeGuard(ProbeGuard &&other) noexcept;
        ProbeGuard &operator=(ProbeGuard &&other) noexcept;
        ~ProbeGuard();

        void release() noexcept;
    };

    struct Plan {
        /// Ordered link indices to attempt. Empty means all links are cooling down (fail fast).
        std::vector<usize> candidates;
        /// Seconds until the earliest cooling-down link recovers (meaningful when `candidates` is empty).
        i64 retry_in_seconds = 0;
        /// Last failure recorded on this breaker, for fail-fast error messages.
        std::string last_error;
    };

    explicit FallbackBreaker(usize link_count = 0, Clock clock = {}, std::shared_ptr<State> shared = nullptr);

    /// Ensures the breaker has state for `link_count` links.
    void ensure_size(usize link_count);

    /// Selects ready links in priority order, or an early soft probe when all links are cooling down.
    /// Single-link breakers (`link_count <= 1`) always return `{0}` (never skip the sole link).
    Plan select(usize link_count);

    /// Marks `index` as probing if it is recovering from a cooldown (or during an all-down probe).
    /// Keep the returned guard alive across the `co_await` call.
    ProbeGuard begin_attempt(usize index);

    /// Clears cooldown and failure counters for `index`.
    void record_success(usize index);

    /// Updates cooldown state for `index` based on `error`.
    /// Returns the cooldown duration in seconds if this failure put (or kept) the link in cooldown, else 0.
    i64 record_failure(usize index, const Error &error);

    /// Current cooldown expiry (unix seconds) for `index`, or 0 if ready / out of range.
    i64 down_until(usize index) const noexcept;

    /// Returns the shared state handle (e.g. so responder.decision and learner.decision share cooldowns).
    std::shared_ptr<State> shared_state() const noexcept { return state; }

    /// Default system unix-second clock.
    static i64 system_now() noexcept;

    std::shared_ptr<State> state;
    Clock clock;
};

} // namespace lilia::provider
