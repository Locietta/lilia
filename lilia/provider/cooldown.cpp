#include "cooldown.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <optional>
#include <utility>

namespace lilia::provider {
namespace {

constexpr i64 k_long_retry_after_threshold_seconds = 10;
constexpr i64 k_min_retry_after_cooldown_seconds = 60;
constexpr i64 k_max_cooldown_seconds = 3600;
constexpr i64 k_all_down_probe_seconds = 30;

constexpr std::array<i64, 2> k_hard_cooldowns{1800, 3600};
constexpr std::array<i64, 3> k_rate_limit_cooldowns{60, 300, 600};
constexpr std::array<i64, 3> k_soft_cooldowns{120, 300, 600};

bool is_hard_failure(const Error &error) {
    if (error.code == ErrorCode::QUOTA_EXHAUSTED) return true;
    if (error.kind == ErrorKind::CONFIG) return true;
    return error.kind == ErrorKind::HTTP_STATUS &&
           (error.status == 401 || error.status == 402 || error.status == 403 || error.status == 404);
}

i64 retry_after_seconds(const Error &error) {
    if (!error.retry_after) return 0;
    const i64 ms = error.retry_after->count();
    if (ms <= 0) return 0;
    return (ms + 999) / 1000;
}

template <usize N>
i64 pick_level(const std::array<i64, N> &tiers, u32 level) {
    return tiers[std::min<usize>(level, N - 1)];
}

} // namespace

bool is_request_intrinsic(const Error &error) noexcept {
    if (error.code == ErrorCode::QUOTA_EXHAUSTED || error.code == ErrorCode::AUTH_NOT_CONFIGURED) return false;
    if (error.code == ErrorCode::CONTEXT_EXHAUSTED || error.code == ErrorCode::INVALID_REQUEST ||
        error.code == ErrorCode::CONTENT_BLOCKED) {
        return true;
    }
    return error.kind == ErrorKind::HTTP_STATUS && (error.status == 400 || error.status == 422);
}

FallbackBreaker::ProbeGuard::ProbeGuard(std::shared_ptr<State> state, usize index, bool acquired, bool probing, u64 epoch) noexcept
    : state(std::move(state)), index(index), acquired(acquired), probing(probing), epoch(epoch) {}

FallbackBreaker::ProbeGuard::ProbeGuard(ProbeGuard &&other) noexcept
    : state(std::move(other.state)), index(other.index), acquired(std::exchange(other.acquired, false)),
      probing(std::exchange(other.probing, false)), epoch(other.epoch) {}

FallbackBreaker::ProbeGuard &FallbackBreaker::ProbeGuard::operator=(ProbeGuard &&other) noexcept {
    if (this == &other) return *this;
    release();
    state = std::move(other.state);
    index = other.index;
    acquired = std::exchange(other.acquired, false);
    probing = std::exchange(other.probing, false);
    epoch = other.epoch;
    return *this;
}

FallbackBreaker::ProbeGuard::~ProbeGuard() { release(); }

void FallbackBreaker::ProbeGuard::release() noexcept {
    if (!probing) return;
    probing = false;
    if (state && index < state->links.size()) state->links[index].probing = false;
}

i64 FallbackBreaker::system_now() noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

FallbackBreaker::FallbackBreaker(usize link_count, Clock clock, std::shared_ptr<State> shared)
    : state(shared ? std::move(shared) : std::make_shared<State>()), clock(std::move(clock)) {
    if (!this->clock) this->clock = &system_now;
    ensure_size(link_count);
}

void FallbackBreaker::ensure_size(usize link_count) {
    if (!state) state = std::make_shared<State>();
    if (state->links.size() < link_count) state->links.resize(link_count);
}

FallbackBreaker::Plan FallbackBreaker::select(usize link_count) {
    ensure_size(link_count);
    Plan plan;
    if (link_count == 0) return plan;

    const i64 now = clock ? clock() : system_now();
    if (link_count == 1) {
        const auto &link = state->links[0];
        if (link.probing) {
            plan.retry_in_seconds = link.down_until > now ? std::max<i64>(1, link.down_until - now) : 1;
            plan.last_error = state->last_error;
            return plan;
        }
        if (link.hard_down && now < link.down_until) {
            plan.retry_in_seconds = std::max<i64>(1, link.down_until - now);
            plan.last_error = state->last_error;
            return plan;
        }
        plan.candidates.push_back(0);
        plan.allow_early_probe = now < link.down_until;
        return plan;
    }

    for (usize i = 0; i < link_count; ++i) {
        const auto &link = state->links[i];
        if (!link.probing && now >= link.down_until) plan.candidates.push_back(i);
    }
    if (!plan.candidates.empty()) return plan;

    // Every link is either cooling down or currently probing.
    i64 earliest_down = std::numeric_limits<i64>::max();
    std::optional<usize> best_soft;
    i64 best_soft_down = std::numeric_limits<i64>::max();
    for (usize i = 0; i < link_count; ++i) {
        const auto &link = state->links[i];
        if (link.down_until > now && link.down_until < earliest_down) earliest_down = link.down_until;
        if (!link.probing && !link.hard_down && link.down_until < best_soft_down) {
            best_soft = i;
            best_soft_down = link.down_until;
        }
    }

    if (best_soft && now >= state->last_all_down_probe + k_all_down_probe_seconds) {
        state->last_all_down_probe = now;
        plan.candidates.push_back(*best_soft);
        plan.allow_early_probe = true;
        return plan;
    }

    plan.retry_in_seconds = earliest_down == std::numeric_limits<i64>::max() ? 1 : std::max<i64>(1, earliest_down - now);
    plan.last_error = state->last_error;
    return plan;
}

FallbackBreaker::ProbeGuard FallbackBreaker::begin_attempt(usize index, bool allow_early_probe) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    const i64 now = clock ? clock() : system_now();
    if (link.probing) return ProbeGuard();
    if (now < link.down_until) {
        if (!allow_early_probe || link.hard_down) return ProbeGuard();
        link.probing = true;
        return ProbeGuard(state, index, true, true, link.epoch);
    }
    if (link.down_until > 0) {
        link.probing = true;
        return ProbeGuard(state, index, true, true, link.epoch);
    }
    return ProbeGuard(state, index, true, false, link.epoch);
}

bool FallbackBreaker::record_success(usize index, std::optional<u64> expected_epoch) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    const i64 now = clock ? clock() : system_now();
    if (expected_epoch && link.epoch != *expected_epoch) {
        // Do not clear a newer cooldown or active probe, but if the link is
        // currently healthy an intermittent success still breaks a failure streak.
        if (!link.probing && now >= link.down_until) link.consecutive_failures = 0;
        return false;
    }
    link.down_until = 0;
    link.consecutive_failures = 0;
    link.cooldown_level = 0;
    link.hard_down = false;
    link.probing = false;
    ++link.epoch;
    return true;
}

i64 FallbackBreaker::record_failure(usize index, const Error &error, std::optional<u64> expected_epoch) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    const bool stale_epoch = expected_epoch && link.epoch != *expected_epoch;
    if (!stale_epoch) link.probing = false;

    if (is_request_intrinsic(error)) return 0;
    if (stale_epoch && link.probing) return 0;

    state->last_error = error.message();

    const i64 now = clock ? clock() : system_now();
    const i64 hint_seconds = retry_after_seconds(error);
    const bool has_long_retry_after = hint_seconds > k_long_retry_after_threshold_seconds;
    const i64 clamped_hint =
        has_long_retry_after ? std::clamp(hint_seconds, k_min_retry_after_cooldown_seconds, k_max_cooldown_seconds) : 0;

    if (now < link.down_until) {
        // A concurrent sibling already tripped cooldown for this link (or an
        // early soft probe failed before expiry): do not escalate cooldown_level
        // again, but still honor a harder failure class or longer Retry-After.
        const u32 level = link.cooldown_level > 0 ? link.cooldown_level - 1 : 0;
        i64 extended = 0;
        if (is_hard_failure(error)) {
            const i64 hard_duration = std::max(pick_level(k_hard_cooldowns, level), clamped_hint);
            link.hard_down = true;
            if (now + hard_duration > link.down_until) {
                link.down_until = now + hard_duration;
                extended = hard_duration;
            }
        } else if (clamped_hint > 0 && now + clamped_hint > link.down_until) {
            link.down_until = now + clamped_hint;
            extended = clamped_hint;
        }
        ++link.epoch;
        const bool all_down =
            std::ranges::all_of(state->links, [&](const LinkState &entry) { return entry.probing || now < entry.down_until; });
        if (all_down) state->last_all_down_probe = now;
        return extended;
    }

    i64 duration = 0;
    bool hard = false;

    if (is_hard_failure(error)) {
        hard = true;
        duration = std::max(pick_level(k_hard_cooldowns, link.cooldown_level), clamped_hint);
        ++link.cooldown_level;
        link.consecutive_failures = 1;
    } else if (error.kind == ErrorKind::HTTP_STATUS && error.status == 429) {
        duration = std::max(pick_level(k_rate_limit_cooldowns, link.cooldown_level), clamped_hint);
        ++link.cooldown_level;
        link.consecutive_failures = 1;
    } else if (has_long_retry_after) {
        duration = clamped_hint;
        ++link.cooldown_level;
        link.consecutive_failures = 1;
    } else {
        if (++link.consecutive_failures < 2) {
            ++link.epoch;
            return 0;
        }
        duration = pick_level(k_soft_cooldowns, link.cooldown_level);
        ++link.cooldown_level;
        // After the rest, one failed probe is enough to re-enter cooldown.
        link.consecutive_failures = 1;
    }

    link.down_until = now + duration;
    link.hard_down = hard;
    ++link.epoch;

    const bool all_down =
        std::ranges::all_of(state->links, [&](const LinkState &entry) { return entry.probing || now < entry.down_until; });
    if (all_down) state->last_all_down_probe = now;

    return duration;
}

i64 FallbackBreaker::down_until(usize index) const noexcept {
    if (!state || index >= state->links.size()) return 0;
    return state->links[index].down_until;
}

} // namespace lilia::provider
