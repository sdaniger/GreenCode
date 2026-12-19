#include "pr_watch.hpp"

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/pr_watch.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

struct ParsedArgs {
    std::vector<std::string> positionals;
    std::vector<std::string> used_options;
    bool json = false;
    bool help = false;
    bool stop_on_checks_failed = false;
    bool stop_on_merge_conflicts = false;
    std::optional<std::string> project;
    std::optional<std::string> thread;
    std::optional<std::string> interval;
    std::optional<std::string> now;
    std::optional<std::string> max_errors;
};

void usage(FILE* out) {
    std::fprintf(out,
                 "usage: greencode-cli pr-watch add <owner/repo#N|GitHub-PR-URL> --project <path> --thread <id>\n"
                 "          [--interval <seconds>] [--stop-on-checks-failed] [--stop-on-merge-conflicts]\n"
                 "          [--max-errors <count>] [--now <unix-ms>] [--json]\n"
                 "       greencode-cli pr-watch list [--json]\n"
                 "       greencode-cli pr-watch show <id-or-unique-prefix> [--json]\n"
                 "       greencode-cli pr-watch remove <id-or-unique-prefix> [--json]\n"
                 "       greencode-cli pr-watch run-due [--now <unix-ms>] [--json]\n"
                 "\n"
                 "The default interval is 120 seconds. run-due performs one explicit sweep;\n"
                 "no daemon or background loop is started. The first poll baselines existing\n"
                 "comments but reports existing failed checks, conflicts, and merged/closed state.\n"
                 "Merged/closed always auto-stop; --max-errors 0 disables error-threshold stop.\n"
                 "Corrupt records are reported in place; originals are never automatically moved/removed.\n"
                 "Dedup overflow/ambiguous-legacy stops are operational failures (run-due exits 1).\n"
                 "Recover with core reset_pr_watch_dedup or remove/recreate; schedulers must inspect\n"
                 "skipped, file_errors, events, outcome.ok, and record.stop_reason.\n");
}

int usage_error(const std::string& action, const std::string& message) {
    if (!action.empty()) std::fprintf(stderr, "pr-watch %s: %s\n", action.c_str(), message.c_str());
    else std::fprintf(stderr, "pr-watch: %s\n", message.c_str());
    usage(stderr);
    return 2;
}

int operational_error(const std::string& action, const std::string& message) {
    std::fprintf(stderr, "pr-watch %s: %s\n", action.c_str(), message.c_str());
    return 1;
}

bool parse_args(const std::vector<std::string>& args, ParsedArgs& out, std::string& error) {
    bool options_done = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (options_done || arg == "-" || arg.rfind("--", 0) != 0) {
            out.positionals.push_back(arg);
            continue;
        }
        if (arg == "--") {
            options_done = true;
            continue;
        }

        const size_t equals = arg.find('=');
        const std::string name = arg.substr(2, equals == std::string::npos ? std::string::npos : equals - 2);
        std::optional<std::string> inline_value;
        if (equals != std::string::npos) inline_value = arg.substr(equals + 1);
        auto flag = [&](bool& destination) -> bool {
            if (inline_value.has_value()) {
                error = "--" + name + " does not take a value";
                return false;
            }
            destination = true;
            out.used_options.push_back(name);
            return true;
        };
        auto value = [&](std::optional<std::string>& destination) -> bool {
            if (inline_value.has_value()) {
                destination = *inline_value;
            } else {
                if (i + 1 >= args.size()) {
                    error = "--" + name + " requires a value";
                    return false;
                }
                if (args[i + 1].rfind("--", 0) == 0) {
                    error = "--" + name + " requires a value before flag-like argument '" +
                            args[i + 1] + "'";
                    return false;
                }
                destination = args[++i];
            }
            if (destination->empty()) {
                error = "--" + name + " requires a non-empty value";
                return false;
            }
            out.used_options.push_back(name);
            return true;
        };

        if (name == "json") {
            if (!flag(out.json)) return false;
        } else if (name == "help") {
            if (!flag(out.help)) return false;
        } else if (name == "stop-on-checks-failed") {
            if (!flag(out.stop_on_checks_failed)) return false;
        } else if (name == "stop-on-merge-conflicts") {
            if (!flag(out.stop_on_merge_conflicts)) return false;
        } else if (name == "project") {
            if (!value(out.project)) return false;
        } else if (name == "thread") {
            if (!value(out.thread)) return false;
        } else if (name == "interval") {
            if (!value(out.interval)) return false;
        } else if (name == "now" || name == "now-ms") {
            if (!value(out.now)) return false;
            out.used_options.back() = "now";
        } else if (name == "max-errors") {
            if (!value(out.max_errors)) return false;
        } else {
            error = "unknown option '--" + name + "'";
            return false;
        }
    }
    return true;
}

bool only_options(const ParsedArgs& parsed,
                  std::initializer_list<std::string_view> allowed,
                  std::string& error) {
    for (const auto& used : parsed.used_options) {
        bool ok = false;
        for (const std::string_view candidate : allowed) {
            if (used == candidate) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            error = "option --" + used + " is not valid for this action";
            return false;
        }
    }
    return true;
}

bool parse_u64(std::string_view text, uint64_t& out) {
    if (text.empty()) return false;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, out);
    return parsed.ec == std::errc{} && parsed.ptr == end && out <= kMaxPrWatchUint64;
}

bool optional_now(const ParsedArgs& parsed, uint64_t& now, std::string& error) {
    if (!parsed.now.has_value()) {
        now = unix_time_ms();
        if (now > kMaxPrWatchUint64) {
            error = "current Unix timestamp exceeds INT64_MAX";
            return false;
        }
        return true;
    }
    if (!parse_u64(*parsed.now, now)) {
        error = "--now must be an unsigned Unix timestamp in milliseconds no greater than INT64_MAX";
        return false;
    }
    return true;
}

bool absolute_project(const std::string& text, fs::path& out, std::string& error) {
    out = fs::path(text);
    std::error_code ec;
    if (out.is_relative()) {
        const fs::path cwd = fs::current_path(ec);
        if (ec) {
            error = "cannot resolve current directory: " + ec.message();
            return false;
        }
        out = cwd / out;
    }
    out = out.lexically_normal();
    if (out.empty()) {
        error = "--project must not be empty";
        return false;
    }
    return true;
}

void print_json(const Json& value) {
    std::printf("%s\n", value.dump().c_str());
}

int cmd_add(const ParsedArgs& parsed) {
    const std::string action = "add";
    std::string error;
    if (!only_options(parsed,
                      {"json", "help", "project", "thread", "interval", "now", "stop-on-checks-failed",
                       "stop-on-merge-conflicts", "max-errors"},
                      error)) {
        return usage_error(action, error);
    }
    if (parsed.positionals.size() != 2) return usage_error(action, "expected exactly one PR target");
    if (!parsed.project.has_value()) return usage_error(action, "--project is required");
    if (!parsed.thread.has_value()) return usage_error(action, "--thread is required");

    auto target = parse_pr_target(parsed.positionals[1]);
    if (!target.ok) return usage_error(action, target.err);
    PrWatchCreateOptions options;
    options.repository = target.value().repository;
    options.pr_number = target.value().pr_number;
    options.thread_id = *parsed.thread;
    options.stop_on_checks_failed = parsed.stop_on_checks_failed;
    options.stop_on_merge_conflicts = parsed.stop_on_merge_conflicts;
    if (!absolute_project(*parsed.project, options.project_path, error)) return usage_error(action, error);

    if (parsed.interval.has_value()) {
        uint64_t seconds = 0;
        if (!parse_u64(*parsed.interval, seconds) || seconds == 0 ||
            seconds > kMaxPrWatchUint64 / 1000) {
            return usage_error(action,
                               "--interval must be positive and interval_ms must not exceed INT64_MAX");
        }
        options.interval_ms = seconds * 1000;
    }
    if (parsed.max_errors.has_value() && !parse_u64(*parsed.max_errors, options.max_consecutive_errors)) {
        return usage_error(action,
                           "--max-errors must be an unsigned integer no greater than INT64_MAX (0 disables stop)");
    }
    uint64_t now = unix_time_ms();
    if (parsed.now.has_value()) {
        if (!parse_u64(*parsed.now, now)) {
            return usage_error(action, "--now must be an unsigned Unix timestamp no greater than INT64_MAX");
        }
    }
    if (now > kMaxPrWatchUint64 || options.interval_ms > kMaxPrWatchUint64 - now) {
        return usage_error(action, "--now plus --interval exceeds INT64_MAX");
    }

    auto added = add_pr_watch(options, now);
    if (!added.ok) return operational_error(action, added.err);
    const PrWatchRecord& record = added.value();
    if (parsed.json) {
        print_json(record.to_json());
        return 0;
    }
    std::printf("added PR watch %s for %s#%d\n", record.id.c_str(), record.repository.c_str(), record.pr_number);
    std::printf("project: %s\nthread: %s\ninterval: %llu ms\nnext_poll_at: %llu\n",
                record.project_path.string().c_str(), record.thread_id.c_str(),
                static_cast<unsigned long long>(record.interval_ms),
                static_cast<unsigned long long>(record.next_poll_at));
    return 0;
}

void print_file_errors(const std::string& action, const std::vector<PrWatchFileError>& errors) {
    for (const auto& error : errors) {
        if (error.transient) {
            std::fprintf(stderr, "pr-watch %s: transient %s: %s (left in place for retry)\n",
                         action.c_str(), error.path.c_str(), error.error.c_str());
            continue;
        }
        std::fprintf(stderr, "pr-watch %s: in-place file issue %s: %s\n", action.c_str(),
                     error.path.c_str(), error.error.c_str());
        if (!error.evidence_path.empty()) {
            std::fprintf(stderr, "pr-watch %s: evidence copy (original untouched): %s\n",
                         action.c_str(), error.evidence_path.c_str());
        }
    }
}

int cmd_list(const ParsedArgs& parsed) {
    const std::string action = "list";
    std::string error;
    if (!only_options(parsed, {"json", "help"}, error)) return usage_error(action, error);
    if (parsed.positionals.size() != 1) return usage_error(action, "no positional arguments expected");
    auto listed = list_pr_watches_ex();
    if (!listed.ok) return operational_error(action, listed.err);
    print_file_errors(action, listed.value().file_errors);
    const auto& records = listed.value().records;
    if (parsed.json) {
        Json out = Json::array();
        for (const auto& record : records) out.push_back(record.to_json());
        print_json(out);
        return 0;
    }
    if (records.empty()) {
        std::printf("no PR watches\n");
        return 0;
    }
    for (const auto& record : records) {
        std::printf("%s %s %s#%d project=%s thread=%s next_poll_at=%llu",
                    record.id.c_str(), record.active ? "active" : "stopped", record.repository.c_str(),
                    record.pr_number, record.project_path.string().c_str(), record.thread_id.c_str(),
                    static_cast<unsigned long long>(record.next_poll_at));
        if (!record.stop_reason.empty()) std::printf(" stop_reason=%s", record.stop_reason.c_str());
        std::printf("\n");
    }
    return 0;
}

int cmd_show(const ParsedArgs& parsed) {
    const std::string action = "show";
    std::string error;
    if (!only_options(parsed, {"json", "help"}, error)) return usage_error(action, error);
    if (parsed.positionals.size() != 2) return usage_error(action, "expected one watch ID or unique prefix");
    auto loaded = load_pr_watch(parsed.positionals[1]);
    if (!loaded.ok) return operational_error(action, loaded.err);
    const PrWatchRecord& record = loaded.value();
    if (parsed.json) {
        print_json(record.to_json());
        return 0;
    }
    std::printf("watch: %s\nPR: %s#%d\nproject: %s\nthread: %s\nstatus: %s\n",
                record.id.c_str(), record.repository.c_str(), record.pr_number,
                record.project_path.string().c_str(), record.thread_id.c_str(),
                record.active ? "active" : "stopped");
    std::printf("interval_ms: %llu\nnext_poll_at: %llu\nlast_polled_at: %llu\nlast_successful_poll_at: %llu\n",
                static_cast<unsigned long long>(record.interval_ms),
                static_cast<unsigned long long>(record.next_poll_at),
                static_cast<unsigned long long>(record.last_polled_at),
                static_cast<unsigned long long>(record.last_successful_poll_at));
    if (!record.stop_reason.empty()) std::printf("stop_reason: %s\n", record.stop_reason.c_str());
    if (!record.last_error.empty()) std::printf("last_error: %s\n", record.last_error.c_str());
    if (record.has_last_seen) {
        size_t failed = 0;
        for (const auto& check : record.last_seen.checks) {
            if (pr_watch_check_failed(check)) ++failed;
        }
        std::printf("last_state: %s\nlast_head: %s\nfailed_checks: %zu\ncomments_and_reviews: %zu\n",
                    record.last_seen.state.c_str(), record.last_seen.head_oid.c_str(), failed,
                    record.last_seen.comments.size());
        if (pr_watch_snapshot_has_conflict(record.last_seen)) std::printf("merge_conflicts: true\n");
    } else {
        std::printf("last_state: never polled\n");
    }
    return 0;
}

int cmd_remove(const ParsedArgs& parsed) {
    const std::string action = "remove";
    std::string error;
    if (!only_options(parsed, {"json", "help"}, error)) return usage_error(action, error);
    if (parsed.positionals.size() != 2) return usage_error(action, "expected one watch ID or unique prefix");
    auto loaded = load_pr_watch(parsed.positionals[1]);
    if (!loaded.ok) return operational_error(action, loaded.err);
    const std::string id = loaded.value().id;
    auto removed = remove_pr_watch(id);
    if (!removed.ok) return operational_error(action, removed.err);
    if (!removed.value()) return operational_error(action, "watch " + id + " disappeared before removal");
    if (parsed.json) {
        Json out = Json::object();
        out["removed"] = true;
        out["id"] = id;
        print_json(out);
    } else {
        std::printf("removed PR watch %s\n", id.c_str());
    }
    return 0;
}

int cmd_run_due(const ParsedArgs& parsed) {
    const std::string action = "run-due";
    std::string error;
    if (!only_options(parsed, {"json", "help", "now"}, error)) return usage_error(action, error);
    if (parsed.positionals.size() != 1) return usage_error(action, "no positional arguments expected");
    uint64_t now = 0;
    if (!optional_now(parsed, now, error)) return usage_error(action, error);
    auto swept = run_due_pr_watches(now);
    if (!swept.ok) return operational_error(action, swept.err);

    size_t failures = 0;
    for (const auto& outcome : swept.value().outcomes) {
        if (!outcome.ok) ++failures;
    }
    if (parsed.json) {
        print_json(swept.value().to_json());
        return failures == 0 ? 0 : 1;
    }
    if (swept.value().skipped) {
        std::printf("sweep skipped: %s\n", swept.value().skip_reason.c_str());
        return 0;
    }
    print_file_errors(action, swept.value().file_errors);
    for (const auto& outcome : swept.value().outcomes) {
        std::printf("%s %s %s", outcome.ok ? "polled" : "error", outcome.watch_id.c_str(),
                    outcome.record.repository.c_str());
        if (outcome.record.pr_number > 0) std::printf("#%d", outcome.record.pr_number);
        std::printf(" -> %s\n", outcome.record.active ? "active" : "stopped");
        if (!outcome.error.empty()) std::printf("  error: %s\n", outcome.error.c_str());
        for (const auto& event : outcome.events) {
            std::printf("  %s: %s\n", pr_watch_event_kind_to_str(event.kind), event.message.c_str());
        }
    }
    if (swept.value().outcomes.empty()) std::printf("no PR watches due\n");
    std::printf("%zu watch(es) polled, %zu event(s), %zu error(s)\n", swept.value().outcomes.size(),
                swept.value().events.size(), failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace

int run_pr_watch(const std::vector<std::string>& args) {
    ParsedArgs parsed;
    std::string error;
    if (!parse_args(args, parsed, error)) return usage_error("", error);
    if (parsed.help) {
        usage(stdout);
        return 0;
    }
    if (parsed.positionals.empty()) return usage_error("", "missing action");
    const std::string& action = parsed.positionals.front();
    if (action == "help") {
        usage(stdout);
        return 0;
    }
    if (action == "add") return cmd_add(parsed);
    if (action == "list" || action == "ls") return cmd_list(parsed);
    if (action == "show") return cmd_show(parsed);
    if (action == "remove" || action == "rm") return cmd_remove(parsed);
    if (action == "run-due") return cmd_run_due(parsed);
    return usage_error(action, "unknown action");
}

}  // namespace greencode::cli
