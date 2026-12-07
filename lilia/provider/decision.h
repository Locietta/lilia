#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <proxy/proxy.h>

#include <lighter/async/runtime/task.h>
#include <lighter/types.hpp>

#include <lilia/error.h>
#include <lilia/provider/history.h>

namespace lilia::provider {

using namespace lighter::types;

struct DecisionTextPart {
    std::string text;
};

/// Inline base64-encoded image for multimodal decision inputs.
struct DecisionImagePart {
    std::string media_type; ///< e.g. image/png, image/jpeg, image/webp
    std::string data;       ///< base64 payload
};

using DecisionInputPart = std::variant<DecisionTextPart, DecisionImagePart>;

enum struct DecisionQuestionKind {
    NOUL,
    CHOICE,
};

struct DecisionQuestion {
    DecisionQuestionKind kind = DecisionQuestionKind::NOUL;
    std::string instructions;
    /// Choice options mapped to their descriptions (used when kind == CHOICE).
    std::map<std::string, std::string> criteria;
};

struct DecisionRequest {
    std::vector<DecisionInputPart> input;
    std::map<std::string, DecisionQuestion> questions;
    /// Optional wall-clock total budget across fallback links; when > 0,
    /// DecisionChain budgets per-link timeouts within remaining total budget.
    /// Ignored by JSON encoders.
    std::chrono::milliseconds total_budget{0};
    /// Optional observer invoked by DecisionChain whenever a link attempt fails
    /// before failover or final failure. Ignored by JSON encoders.
    std::copyable_function<void(std::string_view link_label, const Error &error) const> on_link_failure{};
};

struct DecisionAnswer {
    DecisionQuestionKind kind = DecisionQuestionKind::NOUL;
    /// For NOUL: probability of "yes" (0..1). For CHOICE: winning option's confidence.
    double probability = 0.0;
    double confidence = 0.0;
    /// Winning option key when kind == CHOICE.
    std::string choice;
    /// Full option probability distribution when kind == CHOICE.
    std::map<std::string, double, std::less<>> probabilities;

    bool has_probabilities() const noexcept { return !probabilities.empty(); }

    double option_probability(std::string_view option) const {
        if (probabilities.empty()) return choice == option ? confidence : 0.0;
        const auto it = probabilities.find(option);
        return it == probabilities.end() ? 0.0 : it->second;
    }
};

struct DecisionResult {
    std::map<std::string, DecisionAnswer> answers;
    Usage usage;
    std::string model;
    std::string request_id;
};

PRO_DEF_MEM_DISPATCH(DecideDispatch, decide);

struct DecisionFacade
    : pro::facade_builder::add_convention<DecideDispatch, lighter::Task<DecisionResult, Error>(const DecisionRequest &)>::build {};

using DecisionClient = pro::proxy<DecisionFacade>;

} // namespace lilia::provider
