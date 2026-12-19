#pragma once

// Self-contained CLI entry points for durable monitors.  This header does not
// include cli/internal.hpp, so integration does not require shared CLI edits.
//
// Canonical syntax (command word may be "monitor" or "monitors"):
//   greencode-cli [--json] monitor list [--json]
//   greencode-cli [--json] monitor add (--interval <dur> | --once) [options] <argv...>
//   greencode-cli [--json] monitor add (--interval <dur> | --once) [options] --shell <command>
//   greencode-cli [--json] monitor remove <id-or-unique-prefix> [--json]
//   greencode-cli [--json] monitor run-due [--now <epoch-ms>] [--json]
//
// Normal add arguments are persisted as a JSON argv array and executed with
// execvp, preserving empty arguments, whitespace, and shell metacharacters.
// --shell <command> is the explicit /bin/sh -c escape hatch and takes one
// complete command string; it cannot be combined with positional argv.
// Other add options: --id, --name, --at, --expires-at, --expires-in,
// --auto-stop-on-success, --failure-threshold, --timeout, and --now.  Aliases:
// --every, --one-shot, --stop-on-success, and --max-failures.  The default
// timeout is 300000ms; --timeout 0 explicitly opts out.  Use -- before argv
// whose arguments begin with '-'.  Durations accept ms/s/m/h/d or seconds.
//
// For list/remove/run-due, -- ends option processing and is then removed:
// `remove -- <id>` is valid, while a following `--json` is positional and is
// rejected rather than retroactively enabling JSON output.
//
// The vector overload takes arguments AFTER the command word.  The argc/argv
// overload accepts original process argv (including leading global --json) or
// a shifted argv whose argv[0] is the command word.  monitor_command_index
// returns the original-argv index of monitor/monitors after optional leading
// --json flags, or -1 when the invocation is not a monitor invocation.
//
// Parent integration (main.cpp is intentionally not edited by this slice):
//   1. Add #include "monitors.hpp" beside #include "internal.hpp".
//   2. Immediately after the two using namespace declarations in main(), and
//      BEFORE `CliOptions opts;`, insert:
//         if (greencode::cli::monitor_command_index(argc, argv) > 0) {
//             return greencode::cli::run_monitors_command(argc, argv);
//         }
//      This supports both `monitor ...` and `--json monitor ...`.  Other
//      global flags before the command remain outside this small hook.
//   3. Parent-owned CMake lists need src/core/monitors.cpp in
//      GREENCODE_CORE_SOURCES and src/cli/monitors.cpp in GREENCODE_CLI_SOURCES.
//      Optionally add a monitor line to print_usage(); no kKnown change is
//      needed with the early return.

#include <string>
#include <vector>

namespace greencode::cli {

int monitor_command_index(int argc, char** argv);

int monitor_list(const std::vector<std::string>& args, bool json = false);
int monitor_add(const std::vector<std::string>& args, bool json = false);
int monitor_remove(const std::vector<std::string>& args, bool json = false);
int monitor_run_due(const std::vector<std::string>& args, bool json = false);

int run_monitors_command(const std::vector<std::string>& args, bool json = false);
int run_monitors_command(int argc, char** argv);

inline int run_monitor_command(const std::vector<std::string>& args, bool json = false) {
    return run_monitors_command(args, json);
}
inline int run_monitor_command(int argc, char** argv) {
    return run_monitors_command(argc, argv);
}

}  // namespace greencode::cli
