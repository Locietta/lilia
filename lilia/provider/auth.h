#pragma once

#include <functional>
#include <string>

#include <lighter/async/runtime/task.h>

#include <lilia/error.h>

namespace lilia::provider {

struct ResolvedAuth {
    std::string bearer_token;
    std::string api_key;
};

using AuthResolver = std::copyable_function<lighter::Task<ResolvedAuth, Error>() const>;

AuthResolver api_key_auth(std::string api_key, bool bearer);

} // namespace lilia::provider
