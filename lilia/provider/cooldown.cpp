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

bool is_request_intrinsic(const Error &error) {
    if (error.code == ErrorCode::CONTEXT_EXHAUSTED || error.code == ErrorCode::INVALID_REQUEST) return true;
    return error.kind == ErrorKind::HTTP_STATUS && (error.status == 400 || error.status == 422);
}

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

FallbackBreaker::ProbeGuard::ProbeGuard(std::shared_ptr<State> state, usize index, bool active) noexcept
    : state(std::move(state)), index(index), active(active) {}

FallbackBreaker::ProbeGuard::ProbeGuard(ProbeGuard &&other) noexcept
    : state(std::move(other.state)), index(other.index), active(std::exchange(other.active, false)) {}

FallbackBreaker::ProbeGuard &FallbackBreaker::ProbeGuard::operator=(ProbeGuard &&other) noexcept {
    if (this == &other) return *this;
    release();
    state = std::move(other.state);
    index = other.index;
    active = std::exchange(other.active, false);
    return *this;
}

FallbackBreaker::ProbeGuard::~ProbeGuard() { release(); }

void FallbackBreaker::ProbeGuard::release() noexcept {
    if (!active) return;
    active = false;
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
    if (link_count == 1) {
        plan.candidates.push_back(0);
        return plan;
    }

    const i64 now = clock ? clock() : system_now();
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
        return plan;
    }

    plan.retry_in_seconds = earliest_down == std::numeric_limits<i64>::max() ? 1 : std::max<i64>(1, earliest_down - now);
    plan.last_error = state->last_error;
    return plan;
}

FallbackBreaker::ProbeGuard FallbackBreaker::begin_attempt(usize index) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    if (link.down_until > 0 && !link.probing) {
        link.probing = true;
        return ProbeGuard(state, index, true);
    }
    return ProbeGuard();
}

void FallbackBreaker::record_success(usize index) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    link.down_until = 0;
    link.consecutive_failures = 0;
    link.cooldown_level = 0;
    link.hard_down = false;
    link.probing = false;
}

i64 FallbackBreaker::record_failure(usize index, const Error &error) {
    ensure_size(index + 1);
    auto &link = state->links[index];
    link.probing = false;
    state->last_error = error.message();

    if (is_request_intrinsic(error)) return 0;

    const i64 now = clock ? clock() : system_now();
    const i64 hint_seconds = retry_after_seconds(error);
    const bool has_long_retry_after = hint_seconds > k_long_retry_after_threshold_seconds;
    const i64 clamped_hint =
        has_long_retry_after ? std::clamp(hint_seconds, k_min_retry_after_cooldown_seconds, k_max_cooldown_seconds) : 0;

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
        if (++link.consecutive_failures < 2) return 0;
        duration = pick_level(k_soft_cooldowns, link.cooldown_level);
        ++link.cooldown_level;
        // After the rest, one failed probe is enough to re-enter cooldown.
        link.consecutive_failures = 1;
    }

    link.down_until = now + duration;
    link.hard_down = hard;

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
