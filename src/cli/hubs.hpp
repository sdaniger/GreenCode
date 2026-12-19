#pragma once

// Internal CLI entry points for the hubs/core feature. Not installed.
// Parent integration owns top-level command registration and CMake sources.

#include "internal.hpp"

namespace greencode::cli {

// Dispatch using an already-parsed CliOptions. This is the convenient entry
// for the existing run_subcommand-style integration. Global --json, --name,
// --model, --backend, --mode, and --cwd values are forwarded to the raw parser.
int run_hubs(const CliOptions& opts, const Config& cfg);

// Dispatch raw arguments after the top-level "hub"/"hubs" word, for example
// {"create", "/work/repo", "--icon", "bot", "--color", "violet"}. Recognized
// leading flags are also accepted and normalized behind the action.
// This entry is useful when the parent dispatches before its global parser, so
// hub-specific --icon/--color flags do not require new CliOptions fields.
// cwd is used to resolve relative project paths and as the base for --cwd.
// Returns 0 on success, 1 on validation/lookup/persistence failure, and 2 on
// command-line syntax errors. list with no hubs is a successful empty result.
int run_hubs_command(const std::vector<std::string>& args,
                     const std::filesystem::path& cwd,
                     const Config& cfg);

}  // namespace greencode::cli
