#pragma once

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
};

struct DecisionAnswer {
    DecisionQuestionKind kind = DecisionQuestionKind::NOUL;
    /// For NOUL: probability of "yes" (0..1). For CHOICE: winning option's confidence.
    double probability = 0.0;
    double confidence = 0.0;
    /// Winning option key when kind == CHOICE.
    std::string choice;
    /// Full option probability distribution when kind == CHOICE.
    std::map<std::string, double> probabilities;

    double option_probability(std::string_view option) const {
        const auto it = probabilities.find(std::string(option));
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
