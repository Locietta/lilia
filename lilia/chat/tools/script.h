#pragma once

#include <filesystem>
#include <string>

#include <lighter/async/runtime/task.h>

namespace lilia::chat {

/// Linux requires Bubblewrap and util-linux prlimit. Other hosts fail closed.
bool script_available(const std::filesystem::path &sandbox = "/usr/bin/bwrap");

/// Runs Python or POSIX shell code in a chat-specific workspace, at most 12s.
lighter::Task<std::string> run_script(std::filesystem::path workspace, std::string language, std::string code,
                                      std::filesystem::path sandbox = "/usr/bin/bwrap");

} // namespace lilia::chat
