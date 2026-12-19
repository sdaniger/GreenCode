#include "monitors.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

#include "greencode/core/monitors.hpp"

namespace greencode::cli {
namespace {

using greencode::Json;
using greencode::Monitor;
using greencode::MonitorFileIssue;
using greencode::MonitorKind;

bool is_monitor_word(const std::string& word) {
    return word == "monitor" || word == "monitors";
}

bool is_json_flag(const std::string& arg) {
    return arg == "--json" || arg == "--json=true" || arg == "--json=false";
}

bool json_flag_value(const std::string& arg) {
    return arg != "--json=false";
}

std::vector<std::string> extract_json(std::vector<std::string> args, bool& json) {
    std::vector<std::string> rest;
    rest.reserve(args.size());
    bool options = true;
    for (const auto& arg : args) {
        if (options && arg == "--") {
            options = false;
            rest.push_back(arg);
        } else if (options && is_json_flag(arg)) {
            json = json_flag_value(arg);
        } else {
            rest.push_back(arg);
        }
    }
    return rest;
}

// Non-add commands have no positional command payload.  Remove the option
// delimiter after JSON extraction so `remove -- id` works, while any following
// --json remains an ordinary (and invalid) positional argument.
std::vector<std::string> normalize_option_delimiter(std::vector<std::string> args) {
    const auto delimiter = std::find(args.begin(), args.end(), "--");
    if (delimiter != args.end()) args.erase(delimiter);
    return args;
}

void print_json(const Json& value) {
    const std::string text = value.dump();
    std::printf("%s\n", text.c_str());
}

int usage(FILE* out = stderr) {
    std::fprintf(out,
                 "usage: greencode-cli [--json] monitor list [--json]\n"
                 "       greencode-cli [--json] monitor add (--interval <dur> | --once) [options] <argv...>\n"
                 "       greencode-cli [--json] monitor add (--interval <dur> | --once) [options] --shell <command>\n"
                 "       greencode-cli [--json] monitor remove <id-or-unique-prefix> [--json]\n"
                 "       greencode-cli [--json] monitor run-due [--now <epoch-ms>] [--json]\n"
                 "add options: --id <id> --name <name> --at <epoch-ms>\n"
                 "             --expires-at <epoch-ms> | --expires-in <dur>\n"
                 "             --auto-stop-on-success --failure-threshold <n>\n"
                 "             --timeout <dur> --now <epoch-ms>\n"
                 "normal arguments persist as JSON argv and use shell-free execvp.\n"
                 "--shell <command> is the explicit /bin/sh -c escape hatch.\n"
                 "aliases: --every=--interval, --one-shot=--once, --stop-on-success=--auto-stop-on-success\n"
                 "durations accept 500ms | 30s | 5m | 2h | 1d (bare numbers are seconds).\n"
                 "default timeout is 300000ms; --timeout 0 explicitly opts out.\n"
                 "use -- before argv whose arguments begin with '-'.\n"
                 "monitors fire only during an explicit run-due sweep; no daemon is installed.\n");
    return 2;
}

int help() {
    usage(stdout);
    return 0;
}

bool parse_u64(const std::string& text, uint64_t& value) {
    if (text.empty()) return false;
    uint64_t parsed = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (parsed > (UINT64_MAX - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    value = parsed;
    return true;
}

bool parse_now_ms(const std::string& text, uint64_t& value) {
    // Keep CLI usage validation in sync with the core JSON signed-64-bit
    // timestamp representation.  Larger values are usage errors (exit 2),
    // not delayed persistence/sweep failures (exit 1).
    return parse_u64(text, value) && value <= static_cast<uint64_t>(INT64_MAX);
}

uint64_t saturated_add(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

bool option_matches(const std::string& arg, const char* name) {
    const std::string option(name);
    return arg == option || arg.rfind(option + "=", 0) == 0;
}

std::optional<std::string> option_value(const std::vector<std::string>& args, size_t& index,
                                        const char* name) {
    const std::string option(name);
    const std::string& arg = args[index];
    if (arg == option) {
        if (index + 1 >= args.size()) return std::nullopt;
        return args[++index];
    }
    return arg.substr(option.size() + 1);
}

Json argv_json(const std::vector<std::string>& argv) {
    Json result = Json::array();
    for (const auto& argument : argv) result.push_back(argument);
    return result;
}

std::string command_display(const Monitor& monitor) {
    if (!monitor.argv.empty()) return "argv=" + argv_json(monitor.argv).dump();
    if (!monitor.command.empty()) return "shell=" + monitor.command;
    return {};
}

std::string duration_text(uint64_t ms) {
    if (ms == 0) return "0s";
    if (ms % 86400000ULL == 0) return std::to_string(ms / 86400000ULL) + "d";
    if (ms % 3600000ULL == 0) return std::to_string(ms / 3600000ULL) + "h";
    if (ms % 60000ULL == 0) return std::to_string(ms / 60000ULL) + "m";
    if (ms % 1000ULL == 0) return std::to_string(ms / 1000ULL) + "s";
    return std::to_string(ms) + "ms";
}

void print_monitor_line(const Monitor& monitor) {
    const char* state = monitor.enabled ? "enabled" : "stopped";
    const std::string last = monitor.last_status.empty() ? "-" : monitor.last_status;
    const std::string command = command_display(monitor);
    std::printf("%-24s %-9s %-8s %-12s %-12s %s\n", monitor.id.c_str(),
                monitor_kind_to_str(monitor.kind), state, duration_text(monitor.interval_ms).c_str(),
                last.c_str(), command.c_str());
}

int fail(const char* action, const std::string& error) {
    std::fprintf(stderr, "monitor %s: %s\n", action, error.c_str());
    return 1;
}

void warn_summary(const char* action, const std::string& summary) {
    if (!summary.empty()) std::fprintf(stderr, "monitor %s: warning: %s\n", action, summary.c_str());
}

void print_file_issues(const std::vector<MonitorFileIssue>& issues) {
    for (const auto& issue : issues) {
        std::fprintf(stderr, "monitor file issue: %s: %s\n", issue.path.c_str(), issue.error.c_str());
    }
}

}  // namespace

int monitor_command_index(int argc, char** argv) {
    if (argc <= 1 || argv == nullptr) return -1;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) return -1;
        const std::string arg(argv[i]);
        if (is_monitor_word(arg)) return i;
        if (is_json_flag(arg)) continue;
        return -1;
    }
    return -1;
}

int monitor_list(const std::vector<std::string>& args, bool json) {
    bool json_output = json;
    const auto rest = normalize_option_delimiter(extract_json(args, json_output));
    if (!rest.empty() && (rest[0] == "--help" || rest[0] == "-h")) return help();
    if (!rest.empty()) return usage();
    const auto loaded = greencode::list_monitors_with_issues();
    if (!loaded.ok) return fail("list", loaded.err);
    print_file_issues(loaded.value().issues);
    const auto& monitors = loaded.value().monitors;
    if (json_output) {
        Json array = Json::array();
        for (const auto& monitor : monitors) array.push_back(monitor.to_json());
        print_json(array);
        return 0;
    }
    if (monitors.empty()) {
        std::printf("no monitors\n");
        return 0;
    }
    std::printf("%-24s %-9s %-8s %-12s %-12s %s\n", "id", "kind", "state", "interval", "last",
                "command");
    for (const auto& monitor : monitors) print_monitor_line(monitor);
    return 0;
}

int monitor_add(const std::vector<std::string>& args, bool json) {
    bool json_output = json;
    const auto rest = extract_json(args, json_output);
    if (!rest.empty() && (rest[0] == "--help" || rest[0] == "-h")) return help();

    Monitor monitor;
    bool have_interval = false;
    bool have_once = false;
    bool have_expires_at = false;
    bool have_expires_in = false;
    bool options = true;
    uint64_t now_ms = greencode::unix_time_ms();
    uint64_t expires_in_ms = 0;
    std::vector<std::string> command_parts;
    std::optional<std::string> shell_command;

    for (size_t i = 0; i < rest.size(); ++i) {
        const std::string& arg = rest[i];
        if (options && arg == "--") {
            options = false;
            continue;
        }
        if (options && (arg == "--help" || arg == "-h")) return help();
        if (options && (arg == "--once" || arg == "--one-shot")) {
            have_once = true;
            monitor.kind = MonitorKind::OneShot;
            continue;
        }
        if (options && (arg == "--auto-stop-on-success" || arg == "--stop-on-success")) {
            monitor.auto_stop_on_success = true;
            continue;
        }
        if (options && (option_matches(arg, "--interval") || option_matches(arg, "--every"))) {
            const bool every = option_matches(arg, "--every") && !option_matches(arg, "--interval");
            const auto value = option_value(rest, i, every ? "--every" : "--interval");
            if (!value.has_value()) {
                std::fprintf(stderr, "monitor add: %s requires a value\n", every ? "--every" : "--interval");
                return 2;
            }
            const auto parsed = greencode::parse_monitor_duration_ms(*value);
            if (!parsed.ok) {
                std::fprintf(stderr, "monitor add: %s\n", parsed.err.c_str());
                return 2;
            }
            have_interval = true;
            monitor.kind = MonitorKind::Interval;
            monitor.interval_ms = parsed.value();
            continue;
        }
        if (options && option_matches(arg, "--id")) {
            const auto value = option_value(rest, i, "--id");
            if (!value.has_value()) {
                std::fprintf(stderr, "monitor add: --id requires a value\n");
                return 2;
            }
            monitor.id = *value;
            continue;
        }
        if (options && option_matches(arg, "--name")) {
            const auto value = option_value(rest, i, "--name");
            if (!value.has_value()) {
                std::fprintf(stderr, "monitor add: --name requires a value\n");
                return 2;
            }
            monitor.name = *value;
            continue;
        }
        if (options && option_matches(arg, "--at")) {
            const auto value = option_value(rest, i, "--at");
            uint64_t parsed = 0;
            if (!value.has_value() || !parse_u64(*value, parsed)) {
                std::fprintf(stderr, "monitor add: --at requires a non-negative epoch-ms value\n");
                return 2;
            }
            monitor.next_due_at = parsed;
            continue;
        }
        if (options && option_matches(arg, "--now")) {
            const auto value = option_value(rest, i, "--now");
            uint64_t parsed = 0;
            if (!value.has_value() || !parse_now_ms(*value, parsed)) {
                std::fprintf(stderr,
                             "monitor add: --now requires a non-negative epoch-ms value in the signed 64-bit range\n");
                return 2;
            }
            now_ms = parsed;
            continue;
        }
        if (options && option_matches(arg, "--expires-at")) {
            const auto value = option_value(rest, i, "--expires-at");
            uint64_t parsed = 0;
            if (!value.has_value() || !parse_u64(*value, parsed)) {
                std::fprintf(stderr, "monitor add: --expires-at requires a non-negative epoch-ms value\n");
                return 2;
            }
            have_expires_at = true;
            monitor.expires_at = parsed;
            continue;
        }
        if (options && option_matches(arg, "--expires-in")) {
            const auto value = option_value(rest, i, "--expires-in");
            if (!value.has_value()) {
                std::fprintf(stderr, "monitor add: --expires-in requires a value\n");
                return 2;
            }
            const auto parsed = greencode::parse_monitor_duration_ms(*value);
            if (!parsed.ok) {
                std::fprintf(stderr, "monitor add: %s\n", parsed.err.c_str());
                return 2;
            }
            have_expires_in = true;
            expires_in_ms = parsed.value();
            continue;
        }
        if (options && (option_matches(arg, "--failure-threshold") ||
                        option_matches(arg, "--max-failures"))) {
            const bool maximum = option_matches(arg, "--max-failures") &&
                                 !option_matches(arg, "--failure-threshold");
            const auto value = option_value(rest, i, maximum ? "--max-failures" : "--failure-threshold");
            uint64_t parsed = 0;
            if (!value.has_value() || !parse_u64(*value, parsed)) {
                std::fprintf(stderr, "monitor add: failure threshold requires a non-negative integer\n");
                return 2;
            }
            monitor.failure_threshold = parsed;
            continue;
        }
        if (options && option_matches(arg, "--timeout")) {
            const auto value = option_value(rest, i, "--timeout");
            if (!value.has_value()) {
                std::fprintf(stderr, "monitor add: --timeout requires a value\n");
                return 2;
            }
            if (*value == "0") {
                monitor.timeout_ms = 0;
            } else {
                const auto parsed = greencode::parse_monitor_duration_ms(*value);
                if (!parsed.ok) {
                    std::fprintf(stderr, "monitor add: %s\n", parsed.err.c_str());
                    return 2;
                }
                monitor.timeout_ms = parsed.value();
            }
            continue;
        }
        if (options && option_matches(arg, "--shell")) {
            if (shell_command.has_value()) {
                std::fprintf(stderr, "monitor add: --shell may only be passed once\n");
                return 2;
            }
            const auto value = option_value(rest, i, "--shell");
            if (!value.has_value() || value->empty()) {
                std::fprintf(stderr, "monitor add: --shell requires one non-empty command string\n");
                return 2;
            }
            shell_command = *value;
            continue;
        }
        if (options && !arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "monitor add: unknown option '%s' (use -- before argv)\n", arg.c_str());
            return 2;
        }
        command_parts.push_back(arg);
    }

    if (have_interval == have_once) {
        std::fprintf(stderr, "monitor add: pass exactly one of --interval <dur> or --once\n");
        return 2;
    }
    if (have_expires_at && have_expires_in) {
        std::fprintf(stderr, "monitor add: pass only one of --expires-at or --expires-in\n");
        return 2;
    }
    if (shell_command.has_value() && !command_parts.empty()) {
        std::fprintf(stderr, "monitor add: --shell cannot be combined with positional argv\n");
        return 2;
    }
    if (!shell_command.has_value() && command_parts.empty()) {
        std::fprintf(stderr, "monitor add: argv or --shell <command> is required\n");
        return 2;
    }
    if (have_expires_in) {
        if (expires_in_ms > UINT64_MAX - now_ms) {
            std::fprintf(stderr, "monitor add: expiry is too large for the current timestamp\n");
            return 2;
        }
        monitor.expires_at = saturated_add(now_ms, expires_in_ms);
    }
    if (shell_command.has_value()) {
        monitor.command = *shell_command;
        monitor.argv.clear();
    } else {
        // Preserve every argument exactly.  No shell joining or escaping is
        // involved; the default runner uses execvp for this representation.
        monitor.argv = std::move(command_parts);
        monitor.command.clear();
    }
    const auto added = greencode::add_monitor(std::move(monitor), now_ms);
    if (!added.ok) return fail("add", added.err);
    warn_summary("add", added.err);
    const Monitor& saved = added.value();
    if (json_output) {
        print_json(saved.to_json());
        return 0;
    }
    std::printf("added %s (%s)\n", saved.id.c_str(), saved.name.c_str());
    std::printf("kind: %s\n", monitor_kind_to_str(saved.kind));
    if (!saved.argv.empty()) {
        std::printf("argv: %s\n", argv_json(saved.argv).dump().c_str());
    } else {
        std::printf("shell: %s\n", saved.command.c_str());
    }
    std::printf("timeout_ms: %llu\n", static_cast<unsigned long long>(saved.timeout_ms));
    std::printf("next_due_at: %llu\n", static_cast<unsigned long long>(saved.next_due_at));
    if (saved.expires_at != 0) {
        std::printf("expires_at: %llu\n", static_cast<unsigned long long>(saved.expires_at));
    }
    std::printf("fires on: greencode-cli monitor run-due\n");
    return 0;
}

int monitor_remove(const std::vector<std::string>& args, bool json) {
    bool json_output = json;
    const auto rest = normalize_option_delimiter(extract_json(args, json_output));
    if (!rest.empty() && (rest[0] == "--help" || rest[0] == "-h")) return help();
    if (rest.size() != 1) return usage();
    const auto found = greencode::load_monitor(rest[0]);
    if (!found.ok) return fail("remove", found.err);
    warn_summary("remove", found.err);
    const std::string id = found.value().id;
    const auto removed = greencode::remove_monitor(id);
    if (!removed.ok) return fail("remove", removed.err);
    warn_summary("remove", removed.err);
    if (!removed.value()) return fail("remove", "monitor disappeared before removal");
    if (json_output) {
        Json result = Json::object();
        result["removed"] = true;
        result["id"] = id;
        print_json(result);
    } else {
        std::printf("removed %s (%s)\n", found.value().name.c_str(), id.c_str());
    }
    return 0;
}

int monitor_run_due(const std::vector<std::string>& args, bool json) {
    bool json_output = json;
    const auto rest = normalize_option_delimiter(extract_json(args, json_output));
    if (!rest.empty() && (rest[0] == "--help" || rest[0] == "-h")) return help();
    uint64_t now_ms = greencode::unix_time_ms();
    bool have_now = false;
    for (size_t i = 0; i < rest.size(); ++i) {
        const std::string& arg = rest[i];
        if (option_matches(arg, "--now")) {
            if (have_now) {
                std::fprintf(stderr, "monitor run-due: --now may only be passed once\n");
                return 2;
            }
            const auto value = option_value(rest, i, "--now");
            if (!value.has_value() || !parse_now_ms(*value, now_ms)) {
                std::fprintf(stderr,
                             "monitor run-due: --now requires a non-negative epoch-ms value in the signed 64-bit range\n");
                return 2;
            }
            have_now = true;
            continue;
        }
        if (!have_now && parse_now_ms(arg, now_ms)) {
            have_now = true;
            continue;
        }
        std::fprintf(stderr, "monitor run-due: unknown argument '%s'\n", arg.c_str());
        return 2;
    }

    greencode::EventQueue events;
    const auto swept = greencode::run_due_monitors(now_ms, greencode::MonitorRunner{}, &events);
    const auto event_list = events.drain();
    for (const auto& event : event_list) {
        std::fprintf(stderr, "%s %s: %s\n", event.name.c_str(), event.id.c_str(), event.text.c_str());
    }
    if (!swept.ok) return fail("run-due", swept.err);

    size_t fired = 0;
    size_t stopped = 0;
    size_t failed = 0;
    for (const auto& outcome : swept.value()) {
        if (outcome.fired) ++fired;
        if (outcome.stopped) ++stopped;
        if (!outcome.error.empty() || (outcome.fired && !outcome.result.success())) ++failed;
    }
    if (json_output) {
        Json array = Json::array();
        for (const auto& outcome : swept.value()) array.push_back(outcome.to_json());
        print_json(array);
    } else {
        for (const auto& outcome : swept.value()) {
            if (outcome.fired) {
                std::printf("%s %s (%s): exit %d\n",
                            outcome.result.success() ? "ok" : "failed", outcome.monitor_id.c_str(),
                            outcome.monitor_name.c_str(), outcome.result.exit_code);
                if (!outcome.monitor.last_output.empty()) {
                    std::printf("%s\n", outcome.monitor.last_output.c_str());
                }
            }
            if (outcome.stopped) {
                std::printf("stopped %s (%s): %s\n", outcome.monitor_id.c_str(),
                            outcome.monitor_name.c_str(), outcome.monitor.stop_reason.c_str());
            }
            if (!outcome.error.empty()) {
                std::printf("%s %s: %s\n", outcome.file_issue ? "file-error" : "error",
                            outcome.monitor_id.c_str(), outcome.error.c_str());
            }
        }
        std::printf("%zu monitor(s), %zu fired, %zu stopped, %zu failed\n", swept.value().size(), fired,
                    stopped, failed);
    }
    return failed == 0 ? 0 : 1;
}

int run_monitors_command(const std::vector<std::string>& args, bool json) {
    bool json_output = json;
    const auto rest = extract_json(args, json_output);
    if (rest.empty()) return usage();
    const std::string& action = rest[0];
    const std::vector<std::string> remaining(rest.begin() + 1, rest.end());
    if (action == "list" || action == "ls") return monitor_list(remaining, json_output);
    if (action == "add") return monitor_add(remaining, json_output);
    if (action == "remove" || action == "rm" || action == "delete") {
        return monitor_remove(remaining, json_output);
    }
    if (action == "run-due" || action == "run_due" || action == "due") {
        return monitor_run_due(remaining, json_output);
    }
    if (action == "run" && !remaining.empty() && remaining[0] == "--due") {
        return monitor_run_due(std::vector<std::string>(remaining.begin() + 1, remaining.end()), json_output);
    }
    if (action == "--help" || action == "-h" || action == "help") return help();
    std::fprintf(stderr, "monitor: unknown action '%s'\n", action.c_str());
    return usage();
}

int run_monitors_command(int argc, char** argv) {
    const int monitor_index = monitor_command_index(argc, argv);
    if (monitor_index > 0) {
        bool json = false;
        for (int i = 1; i < monitor_index; ++i) {
            const std::string flag(argv[i]);
            if (is_json_flag(flag)) json = json_flag_value(flag);
        }
        std::vector<std::string> args;
        for (int i = monitor_index + 1; i < argc; ++i) {
            if (argv[i] != nullptr) args.emplace_back(argv[i]);
        }
        return run_monitors_command(args, json);
    }

    // Shifted argv has argv[0] == monitor/monitors.  Retain the previous
    // fallback for embedders that pass a custom argv[0].
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr) args.emplace_back(argv[i]);
    }
    return run_monitors_command(args, false);
}

}  // namespace greencode::cli
