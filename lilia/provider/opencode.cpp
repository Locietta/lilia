#include "opencode.h"

#include <string>
#include <utility>

#include <xmake/version/lilia.hpp>

#include <lilia/text.h>

namespace lilia::opencode {

anthropic::ClientOptions client_options(anthropic::ClientOptions options) {
    options.base_url = std::string(strip_trailing_slash(options.base_url)) + "/anthropic";
    options.session_header = "x-opencode-session";
    options.user_agent = "lilia/" + std::string(xmake::version::version);
    return options;
}

provider::Provider make_client(anthropic::ClientOptions options) {
    return pro::make_proxy<provider::ProviderFacade, anthropic::Client>(client_options(std::move(options)));
}

} // namespace lilia::opencode
