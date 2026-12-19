#pragma once

#include <string>
#include <vector>

namespace greencode::cli {

// Entry point for `greencode-cli pr-watch ...`.
// args excludes the leading "pr-watch" and includes this command's own flags.
// The caller should dispatch before main.cpp's global flag parser so flags such
// as --project, --thread, --interval, and --now reach this function unchanged.
// Every invocation is finite; run-due performs one explicit sweep, never a
// background loop. Returns 0 on success, 1 on operational failure, 2 on usage.
int run_pr_watch(const std::vector<std::string>& args);

}  // namespace greencode::cli
