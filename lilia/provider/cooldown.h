#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <lighter/types.hpp>

#include <lilia/error.h>

namespace lilia::provider {

using namespace lighter::types;

/// True when `error` is intrinsic to the request payload itself (content block,
/// local validation error, context window overflow, HTTP 400/422) rather than an
/// endpoint/key failure: must never cool down a link or trigger fallback cascade.
bool is_request_intrinsic(const Error &error) noexcept;

/// Per-link circuit breaker shared across chat fallbacks, helper Chains, and DecisionChains.
struct FallbackBreaker {
    using Clock = std::move_only_function<i64()>;

    struct LinkState {
        i64 down_until = 0;
        u32 consecutive_failures = 0;
        u32 cooldown_level = 0;
        bool hard_down = false;
        bool probing = false;
        u64 epoch = 0;
    };

    struct State {
        std::vector<LinkState> links;
        i64 last_all_down_probe = 0;
        std::string last_error;
    };

    /// RAII guard for an in-flight link attempt. Evaluates to false when the
    /// link became ineligible (cooled down or already probing) at send time,
    /// and releases a half-open probe slot on scope exit / coroutine cancellation.
    struct ProbeGuard {
        std::shared_ptr<State> state;
        usize index = 0;
        bool acquired = false;
        bool probing = false;
        u64 epoch = 0;

        ProbeGuard() = default;
        ProbeGuard(std::shared_ptr<State> state, usize index, bool acquired, bool probing, u64 epoch) noexcept;
        ProbeGuard(const ProbeGuard &) = delete;
        ProbeGuard &operator=(const ProbeGuard &) = delete;
        ProbeGuard(ProbeGuard &&other) noexcept;
        ProbeGuard &operator=(ProbeGuard &&other) noexcept;
        ~ProbeGuard();

        explicit operator bool() const noexcept { return acquired; }
        void release() noexcept;
    };

    struct Plan {
        /// Ordered link indices to attempt. Empty means all links are cooling down (fail fast).
        std::vector<usize> candidates;
        /// Seconds until the earliest cooling-down link recovers (meaningful when `candidates` is empty).
        i64 retry_in_seconds = 0;
        /// Last failure recorded on this breaker, for fail-fast error messages.
        std::string last_error;
        /// True when `candidates` authorizes an early soft probe before `down_until`.
        bool allow_early_probe = false;
    };

    explicit FallbackBreaker(usize link_count = 0, Clock clock = {}, std::shared_ptr<State> shared = nullptr);

    /// Ensures the breaker has state for `link_count` links.
    void ensure_size(usize link_count);

    /// Selects ready links in priority order, or an early soft probe when all links are cooling down.
    /// Single-link breakers still enforce persistent hard cooldowns (e.g. QUOTA_EXHAUSTED, 401/403).
    Plan select(usize link_count);

    /// Re-checks link eligibility at send time and acquires a half-open probe
    /// slot when recovering from cooldown. Returns a falsy guard if a concurrent
    /// sibling cooled the link down or is already probing it.
    ProbeGuard begin_attempt(usize index, bool allow_early_probe = false);

    /// Clears cooldown and failure counters for `index`. When `expected_epoch`
    /// is provided, stale successes from an earlier epoch are ignored so they
    /// cannot clear a newer failure. Returns true if applied.
    bool record_success(usize index, std::optional<u64> expected_epoch = std::nullopt);

    /// Updates cooldown state for `index` based on `error`.
    /// Returns the cooldown duration in seconds if this failure put (or extended) the link in cooldown, else 0.
    i64 record_failure(usize index, const Error &error, std::optional<u64> expected_epoch = std::nullopt);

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
