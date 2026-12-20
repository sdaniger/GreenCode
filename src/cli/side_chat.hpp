#pragma once

#include <string>
#include <vector>

namespace greencode {
struct Config;
}  // namespace greencode

namespace greencode::cli {
struct CliOptions;

// Entry point for main.cpp's subcommand dispatch.  opts.sub_args uses the
// forms documented by run_side_chat_command below.
int run_side_chat(const CliOptions& opts, const Config& cfg);

// Explicit argument-vector entry point for a parent frontend that already
// intercepted /side or /btw.  Supported forms:
//   run <parent-id> <prompt...>       (alias: ask)
//   <parent-id> <prompt...>           (shorthand for run)
//   list [--json]
//   show <side-chat-id> [--json]
//   bring-back <side-chat-id> [--json] (aliases: bring_back, bring)
int run_side_chat_command(
    const std::vector<std::string>& args,
    const CliOptions& opts,
    const Config& cfg);

// Spelling alias for parents that use "sidechat" as one word.
inline int run_sidechat(const CliOptions& opts, const Config& cfg) {
    return run_side_chat(opts, cfg);
}

}  // namespace greencode::cli
