#include "hubs.hpp"

#include <cstdio>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "greencode/core/hubs.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

void print_usage(FILE* out) {
    std::fprintf(
        out,
        "usage: greencode-cli hubs create <project-dir> [--name <n>] [--icon <key>] [--color <key>]\n"
        "                                  [--model <spec>] [--backend <name>] [--mode <mode>] [--json]\n"
        "       greencode-cli hubs bind <project-dir> <thread-id> [--name <n>] [--icon <key>]\n"
        "                                [--color <key>] [--json]\n"
        "       greencode-cli hubs list|ls [--json]\n"
        "       greencode-cli hubs remove <project-dir> [--json]\n"
        "create, bind, list, or remove one designated persistent coordinator thread per project;\n"
        "remove keeps the thread and its transcript\n");
}

struct ParsedHubArgs {
    std::string action;
    std::vector<std::string> positional;
    std::set<std::string> seen_flags;
    bool json = false;
    std::optional<std::string> name;
    std::optional<std::string> icon;
    std::optional<std::string> color;
    std::optional<std::string> model;
    std::optional<std::string> backend;
    std::optional<std::string> mode;
    std::optional<std::string> cwd;
};

Result<ParsedHubArgs> parse_args(const std::vector<std::string>& args) {
    ParsedHubArgs parsed;
    if (args.empty()) return Result<ParsedHubArgs>::failure("missing action");
    parsed.action = args.front();

    bool flags_done = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (!flags_done && arg == "--") {
            flags_done = true;
            continue;
        }
        if (flags_done || arg.size() <= 1 || arg[0] != '-') {
            parsed.positional.push_back(arg);
            continue;
        }
        if (arg.rfind("--", 0) != 0) {
            return Result<ParsedHubArgs>::failure("unknown flag '" + arg + "'");
        }

        const size_t equal = arg.find('=');
        const std::string key = arg.substr(2, equal == std::string::npos ? std::string::npos : equal - 2);
        std::optional<std::string> attached;
        if (equal != std::string::npos) attached = arg.substr(equal + 1);
        parsed.seen_flags.insert(key);

        if (key == "json") {
            if (attached.has_value()) {
                return Result<ParsedHubArgs>::failure("--json does not take a value");
            }
            parsed.json = true;
            continue;
        }

        const bool known = key == "name" || key == "icon" || key == "color" || key == "model" ||
                           key == "backend" || key == "mode" || key == "cwd";
        if (!known) return Result<ParsedHubArgs>::failure("unknown flag '--" + key + "'");
        std::string value;
        if (attached.has_value()) {
            value = *attached;
        } else {
            if (i + 1 >= args.size()) {
                return Result<ParsedHubArgs>::failure("--" + key + " requires a value");
            }
            value = args[++i];
        }

        if (key == "name") parsed.name = std::move(value);
        else if (key == "icon") parsed.icon = std::move(value);
        else if (key == "color") parsed.color = std::move(value);
        else if (key == "model") parsed.model = std::move(value);
        else if (key == "backend") parsed.backend = std::move(value);
        else if (key == "mode") parsed.mode = std::move(value);
        else if (key == "cwd") parsed.cwd = std::move(value);
    }
    return Result<ParsedHubArgs>::success(std::move(parsed));
}

std::optional<std::string> disallowed_flag(const ParsedHubArgs& parsed,
                                           std::initializer_list<std::string_view> allowed) {
    for (const std::string& flag : parsed.seen_flags) {
        bool ok = false;
        for (const std::string_view candidate : allowed) {
            if (flag == candidate) {
                ok = true;
                break;
            }
        }
        if (!ok) return "--" + flag + " is not valid for hubs " + parsed.action;
    }
    return std::nullopt;
}

Result<fs::path> resolve_cwd(const ParsedHubArgs& parsed, const fs::path& base) {
    std::error_code ec;
    fs::path resolved = base;
    if (resolved.empty()) resolved = fs::current_path(ec);
    if (ec) return Result<fs::path>::failure("cannot resolve cwd: " + ec.message());
    if (resolved.is_relative()) {
        resolved = fs::absolute(resolved, ec);
        if (ec) return Result<fs::path>::failure("cannot resolve cwd: " + ec.message());
    }
    if (parsed.cwd.has_value()) {
        if (parsed.cwd->empty()) return Result<fs::path>::failure("--cwd requires a non-empty value");
        fs::path override_path(*parsed.cwd);
        if (override_path.is_relative()) override_path = resolved / override_path;
        resolved = std::move(override_path).lexically_normal();
    }
    const bool directory = fs::is_directory(resolved, ec);
    if (ec) return Result<fs::path>::failure("cannot use cwd '" + resolved.string() + "': " + ec.message());
    if (!directory) {
        return Result<fs::path>::failure("cannot use cwd '" + resolved.string() + "': not a directory");
    }
    return Result<fs::path>::success(std::move(resolved));
}

fs::path project_from(const std::string& text, const fs::path& cwd) {
    // Preserve an explicitly empty argument so core validation rejects it
    // instead of accidentally turning it into the current working directory.
    if (text.empty()) return fs::path();
    fs::path project(text);
    if (project.is_relative()) project = cwd / project;
    return project.lexically_normal();
}

std::string hub_short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

std::string summary_status(const HubSummary& summary) {
    if (!summary.project_exists && !summary.coordinator.has_value()) return "missing-project+thread";
    if (!summary.project_exists) return "missing-project";
    if (!summary.coordinator.has_value()) return "missing-thread";
    return "ready";
}

void print_summary(const HubSummary& summary, const char* action) {
    std::printf("%s hub %s\n", action, summary.hub.id.c_str());
    std::printf("project:    %s\n", summary.hub.project_path.string().c_str());
    std::printf("coordinator: %s\n", summary.hub.coordinator_thread_id.c_str());
    std::printf("name:       %s\n", summary.hub.coordinator_name.c_str());
    std::printf("icon:       %s\n", summary.hub.coordinator_icon.c_str());
    std::printf("color:      %s\n", summary.hub.coordinator_color.c_str());
    std::printf("approvals:  %zu\n", summary.pending_approval_count);
    std::printf("status:     %s\n", summary_status(summary).c_str());
    if (!summary.coordinator_error.empty()) {
        std::printf("warning:    %s\n", summary.coordinator_error.c_str());
    }
}

int core_error(const char* operation, const std::string& error) {
    std::fprintf(stderr, "hubs %s: %s\n", operation, error.c_str());
    return 1;
}

int syntax_error(const std::string& error) {
    std::fprintf(stderr, "hubs: %s\n", error.c_str());
    print_usage(stderr);
    return 2;
}

HubAppearance appearance_from(const ParsedHubArgs& parsed) {
    HubAppearance appearance;
    if (parsed.name.has_value()) appearance.coordinator_name = *parsed.name;
    if (parsed.icon.has_value()) appearance.coordinator_icon = *parsed.icon;
    if (parsed.color.has_value()) appearance.coordinator_color = *parsed.color;
    return appearance;
}

bool is_hub_action(std::string_view arg) {
    return arg == "create" || arg == "bind" || arg == "list" || arg == "ls" || arg == "remove" ||
           arg == "help";
}

bool hub_flag_takes_value(std::string_view arg) {
    return arg == "--name" || arg == "--icon" || arg == "--color" || arg == "--model" ||
           arg == "--backend" || arg == "--mode" || arg == "--cwd";
}

bool hub_flag_has_attached_value(const std::string& arg) {
    for (const std::string_view prefix : {"--name=", "--icon=", "--color=", "--model=", "--backend=",
                                          "--mode=", "--cwd="}) {
        if (arg.rfind(prefix, 0) == 0) return true;
    }
    return false;
}

// The legacy main parser removes global flags before calling run_hubs(), but
// early raw dispatch intentionally preserves them. Move a leading run of known
// hub flags behind the action so both forms reach the same parser.
std::vector<std::string> action_first_args(const std::vector<std::string>& args) {
    if (args.empty() || is_hub_action(args[0]) || args[0] == "--help" || args[0] == "-h") return args;
    size_t action = 0;
    while (action < args.size() && !is_hub_action(args[action])) {
        const std::string& arg = args[action];
        if (arg == "--") {
            ++action;
            continue;
        }
        if (arg == "--json" || hub_flag_has_attached_value(arg)) {
            ++action;
            continue;
        }
        if (hub_flag_takes_value(arg)) {
            if (action + 1 >= args.size()) return args;
            action += 2;
            continue;
        }
        return args;
    }
    if (action >= args.size()) return {};

    std::vector<std::string> out;
    out.push_back(args[action]);
    for (size_t i = 0; i < action; ++i) {
        if (args[i] != "--") out.push_back(args[i]);
    }
    for (size_t i = action + 1; i < args.size(); ++i) out.push_back(args[i]);
    return out;
}

}  // namespace

int run_hubs_command(const std::vector<std::string>& args,
                     const std::filesystem::path& cwd,
                     const Config& cfg) {
    const std::vector<std::string> normalized_args = action_first_args(args);
    if (normalized_args.empty()) {
        std::fprintf(stderr, "hubs: missing action; expected create, bind, list (or ls), or remove\n");
        print_usage(stderr);
        return 2;
    }
    if (normalized_args.size() == 1 &&
        (normalized_args[0] == "help" || normalized_args[0] == "--help" || normalized_args[0] == "-h")) {
        print_usage(stdout);
        return 0;
    }

    auto parsed_result = parse_args(normalized_args);
    if (!parsed_result.ok) return syntax_error(parsed_result.err);
    const ParsedHubArgs& parsed = parsed_result.value();
    auto base_cwd = resolve_cwd(parsed, cwd);
    if (!base_cwd.ok) return syntax_error(base_cwd.err);

    const std::string& action = parsed.action;
    if (action == "create") {
        if (const auto error = disallowed_flag(
                parsed, {"json", "cwd", "name", "icon", "color", "model", "backend", "mode"})) {
            return syntax_error(*error);
        }
        if (parsed.positional.size() != 1) return syntax_error("create requires exactly one project directory");

        HubCreateOptions options;
        options.appearance = appearance_from(parsed);
        options.model = parsed.model.value_or(cfg.model);
        options.backend = parsed.backend.value_or("native");
        options.mode = cfg.mode;
        if (parsed.mode.has_value()) {
            const auto mode = parse_mode_strict(*parsed.mode);
            if (!mode.has_value()) return syntax_error("invalid mode '" + *parsed.mode + "'");
            options.mode = *mode;
        }
        auto created = create_hub(project_from(parsed.positional[0], base_cwd.value()), options);
        if (!created.ok) return core_error("create", created.err);
        if (parsed.json) {
            rpc_send(created.value().to_json());
        } else {
            print_summary(created.value(), "created");
        }
        return 0;
    }

    if (action == "bind") {
        if (const auto error = disallowed_flag(parsed, {"json", "cwd", "name", "icon", "color"})) {
            return syntax_error(*error);
        }
        if (parsed.positional.size() != 2) {
            return syntax_error("bind requires a project directory and a coordinator thread id");
        }
        auto bound = bind_hub(project_from(parsed.positional[0], base_cwd.value()), parsed.positional[1],
                              appearance_from(parsed));
        if (!bound.ok) return core_error("bind", bound.err);
        if (parsed.json) {
            rpc_send(bound.value().to_json());
        } else {
            print_summary(bound.value(), "bound");
        }
        return 0;
    }

    if (action == "list" || action == "ls") {
        if (const auto error = disallowed_flag(parsed, {"json", "cwd"})) return syntax_error(*error);
        if (!parsed.positional.empty()) return syntax_error("list takes no positional arguments");
        auto hubs = list_hubs();
        if (!hubs.ok) return core_error("list", hubs.err);
        if (parsed.json) {
            Json array = Json::array();
            for (const HubSummary& summary : hubs.value()) array.push_back(summary.to_json());
            rpc_send(std::move(array));
            return 0;
        }
        if (hubs.value().empty()) {
            std::printf("no hubs\n");
            return 0;
        }
        std::printf("%-10s %-24s %-36s %-10s %-10s %-8s %8s %s\n", "hub", "name", "project",
                    "coordinator", "icon", "color", "approvals", "status");
        for (const HubSummary& summary : hubs.value()) {
            std::printf("%-10s %-24s %-36s %-10s %-10s %-8s %8zu %s\n",
                        hub_short_id(summary.hub.id).c_str(),
                        truncate_text(summary.hub.coordinator_name, 24).c_str(),
                        truncate_text(summary.hub.project_path.string(), 36).c_str(),
                        hub_short_id(summary.hub.coordinator_thread_id).c_str(),
                        truncate_text(summary.hub.coordinator_icon, 10).c_str(),
                        truncate_text(summary.hub.coordinator_color, 8).c_str(),
                        summary.pending_approval_count,
                        summary_status(summary).c_str());
        }
        return 0;
    }

    if (action == "remove") {
        if (const auto error = disallowed_flag(parsed, {"json", "cwd"})) return syntax_error(*error);
        if (parsed.positional.size() != 1) return syntax_error("remove requires exactly one project directory");
        const fs::path project = project_from(parsed.positional[0], base_cwd.value());
        auto found = find_hub_by_project(project);
        if (!found.ok) return core_error("remove", found.err);
        if (!found.value().has_value()) {
            return core_error("remove", "no hub for project '" + project.string() + "'");
        }
        HubSummary summary = std::move(found.value().value());
        auto removed = remove_hub_by_id(summary.hub.id);
        if (!removed.ok) return core_error("remove", removed.err);
        if (!removed.value()) return core_error("remove", "hub disappeared before it could be removed");
        if (parsed.json) {
            Json out = summary.to_json();
            out["removed"] = true;
            rpc_send(std::move(out));
        } else {
            std::printf("removed hub %s (%s); coordinator thread %s was kept\n",
                        summary.hub.id.c_str(), summary.hub.coordinator_name.c_str(),
                        summary.hub.coordinator_thread_id.c_str());
        }
        return 0;
    }

    return syntax_error("unknown action '" + action + "'");
}

int run_hubs(const CliOptions& opts, const Config& cfg) {
    std::vector<std::string> args = opts.sub_args;
    const auto append_value = [&](const char* flag, const std::optional<std::string>& value) {
        if (!value.has_value()) return;
        args.emplace_back(flag);
        args.push_back(*value);
    };
    if (opts.json) args.emplace_back("--json");
    const std::string action = args.empty() ? "" : args.front();
    if (action == "create" || action == "bind") append_value("--name", opts.workflow_name);
    if (action == "create") {
        append_value("--model", opts.model);
        append_value("--backend", opts.backend);
        if (opts.mode.has_value()) {
            append_value("--mode", std::optional<std::string>(permission_mode_to_str(*opts.mode)));
        }
    }
    return run_hubs_command(args, opts.cwd, cfg);
}

}  // namespace greencode::cli
