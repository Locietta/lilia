#include "opencode.h"

#include <string>
#include <utility>

#include <xmake/version/lilia.hpp>

namespace lilia::opencode {

anthropic::ClientOptions client_options(anthropic::ClientOptions options) {
    while (!options.base_url.empty() && options.base_url.back() == '/') options.base_url.pop_back();
    options.base_url += "/anthropic";
    options.session_header = "x-opencode-session";
    options.user_agent = "lilia/" + std::string(xmake::version::version);
    return options;
}

provider::Provider make_client(anthropic::ClientOptions options) {
    return pro::make_proxy<provider::ProviderFacade, anthropic::Client>(client_options(std::move(options)));
}

} // namespace lilia::opencode
