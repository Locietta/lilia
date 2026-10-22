#include "completion_retry.h"

#include <utility>

#include <lighter/async/runtime/task.h>

namespace lilia::provider::detail {

using lighter::fail;

namespace {

/// A server asking for a longer pause (a used-up subscription window says
/// hours) is not waited out: the call fails now, so a fallback can answer
/// before the caller's deadline.
constexpr std::chrono::seconds k_longest_retry_wait{10};

} // namespace

lighter::Task<ProviderCallCompletion, Error> complete_with_retry(const CompletionAttempts &attempts, std::string body,
                                                                 const StreamCallbacks &callbacks, usize max_retries,
                                                                 std::chrono::milliseconds initial_retry_delay) {
    bool output_emitted = false;
    for (usize attempt = 0;; ++attempt) {
        auto outcome = co_await attempts.stream(body, callbacks, output_emitted);
        if (outcome) {
            co_return *std::move(outcome);
        }
        auto error = std::move(outcome).error();
        if (attempt >= max_retries || !error.retryable() || output_emitted || error.retry_after > k_longest_retry_wait) {
            co_await fail(std::move(error));
        }

        auto delay = error.retry_after.value_or(initial_retry_delay * (1 << attempt));
        co_await attempts.sleep(delay);
    }
}

} // namespace lilia::provider::detail
