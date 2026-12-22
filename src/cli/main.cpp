#include "internal.hpp"
#include "side_chat.hpp"
#include "monitors.hpp"
#include "pr_watch.hpp"
#include "hubs.hpp"

#include <cstdio>
#include <ctime>

namespace greencode::cli {
// Set when --cron <expr> is parsed in main() below; consumed by
// cmd_workflow_schedule in subcommands.cpp. Kept as a namespace-scope
// variable (instead of a CliOptions field) because src/cli/internal.hpp is
// outside the cron feature's file scope.
std::optional<std::string> g_workflow_cron;
}  // namespace greencode::cli

namespace {

bool is_hub_command_name(const std::string& arg) {
    return arg == "hubs" || arg == "hub";
}

bool global_flag_takes_value(const std::string& arg) {
    for (const std::string_view flag : {"-p", "--prompt", "--resume", "--export", "--port", "--every",
                                        "--at", "--cron", "--name", "--choice", "--reason", "--model",
                                        "--backend", "--mode", "--cwd", "--tls-cert", "--tls-key"}) {
        if (arg == flag) return true;
    }
    return false;
}

// Find hubs before the legacy parser rejects its appearance flags. Existing
// pr-watch/monitor early dispatch above remains untouched, and global values
// (including TLS paths) are skipped so they cannot be mistaken for commands.
std::optional<size_t> early_hub_command_index(const std::vector<std::string>& args) {
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--") {
            if (i + 1 < args.size() && is_hub_command_name(args[i + 1])) return i + 1;
            return std::nullopt;
        }
        if (arg == "-v" || arg == "--version") return std::nullopt;
        if (arg.size() > 1 && arg[0] == '-') {
            if (global_flag_takes_value(arg) && i + 1 < args.size()) ++i;
            continue;
        }
        if (is_hub_command_name(arg)) return i;
        return std::nullopt;
    }
    return std::nullopt;
}

void print_usage() {
    std::printf(
        "greencode-cli %s (%s)\n"
        "\n"
        "usage: greencode-cli [flags] [subcommand]\n"
        "\n"
        "subcommands:\n"
        "  pr-watch add|list|show|remove|run-due [--json]  durable PR watches (120s default)\n"
        "          explicit run-due sweep; reset_pr_watch_dedup is core-only (remove/recreate available)\n"
        "          corrupt originals remain in place with evidence copies; schedulers inspect\n"
        "          skipped/file_errors/events/outcome.ok/record.stop_reason.\n"
        "  auth list|ls | import | login <provider> [--key <k>] | logout <provider>\n"
        "  thread list [--json] | show <id> [--json] | fork <id> | delete <id>\n"
        "          start [text...] | send <id> <text...>   (ids may be prefixes)\n"
        "  side-chat run [--json] [--timeout-ms N] [--cancel-after-ms N] <parent-id> <prompt...>\n"
        "          list [--json] | show <id> [--json] | bring-back <id> [--json]\n"
        "  config path | list | get <key> | set <key> <value> | reset <key>\n"
        "  triage [symptom...]       open a scratch investigation thread (read-only until confirmed)\n"
        "  serve [--port N] [--rotate] [--tls-cert PATH --tls-key PATH]\n"
        "          token-authenticated JSON API on 127.0.0.1 (plain HTTP by default)\n"
        "  service install [--dry-run] | status | restart | uninstall   (launchd/systemd user)\n"
        "  guest-link create <thread-id> [hours] | list | revoke <token>   (read-only links for serve)\n"
        "  hubs create <project-dir> [--name <n>] [--icon <key>] [--color <key>] [--json]\n"
        "       bind <project-dir> <thread-id> [--name <n>] [--icon <key>] [--color <key>] [--json]\n"
        "       list|ls [--json] | remove <project-dir> [--json]\n"
        "                                                  (one persistent coordinator thread per project)\n"
        "  workflow run <file.json|toml> | run --due | list | show <run-id>\n"
        "          schedule add <file> (--every <dur> | --at <HH:MM> | --cron <expr>) [--name <n>]\n"
        "          schedule list | schedule remove <id>\n"
        "                                              (durable runs + schedules; --cron takes a\n"
        "                                              5-field expression: minute hour day-of-month\n"
        "                                              month day-of-week, matched in local time)\n"
        "          questions [--json]                     (runs waiting for human approval)\n"
        "          approve <run-id> (--yes | --no | --choice <value>) [--reason <text>]\n"
        "                                                       (answer an approval gate)\n"
        "          cancel <run-id> [--reason <text>]      (withdraw a waiting run)\n"
        "  monitor list | add (--interval <dur> | --once) [options] <command...>\n"
        "          remove <id> | run-due [--now <ms>]      (durable local monitors; leading --json only)\n"
        "  orchestrate pipeline|fanout <goal...> | list | show <run-id>   (multi-agent runs)\n"
        "  acp                       run the ACP JSON-RPC stdio server\n"
        "  mcp                       run the MCP JSON-RPC stdio server\n"
        "  mcp-computer              run the MCP computer-use stdio server (macOS)\n"
        "  update                    show current commit and update repo\n"
        "\n"
        "flags:\n"
        "  -p, --prompt <text>       run one headless turn ('-' reads the prompt from stdin)\n"
        "      --text                line-oriented mode: one turn per stdin line\n"
        "      --json                stream NDJSON events on stdout (headless)\n"
        "      --continue            resume the latest session in this directory\n"
        "      --resume <id>         resume a saved session\n"
        "      --export <path>       export the resolved transcript (Markdown, or HTML for .html) and exit\n"
        "      --model <spec>        model to use, e.g. anthropic/claude-sonnet-5-5\n"
        "      --backend <name>      external backend (default: native)\n"
        "      --mode <mode>         ask | full | plan | readonly\n"
        "      --cwd <dir>           working directory\n"
        "      --tls-cert <path>     serve HTTPS certificate (requires --tls-key)\n"
        "      --tls-key <path>      serve HTTPS private key (requires --tls-cert)\n"
        "  -v, --version             print version and exit\n"
        "  -h, --help                show this help\n"
        "\n"
        "without -p/--text and with a terminal on stdin, starts the interactive TUI.\n",
        GREENCODE_VERSION, GREENCODE_BUILD_COMMIT);
}

}  // namespace

int main(int argc, char** argv) {
    using namespace greencode;
    using namespace greencode::cli;

    // Exact argv[1] dispatch keeps pr-watch flags away from the global parser.
    if (argc > 1 && std::string(argv[1]) == "pr-watch") {
        std::vector<std::string> pr_args;
        for (int i = 2; i < argc; ++i) pr_args.emplace_back(argv[i]);
        return greencode::cli::run_pr_watch(pr_args);
    }

    if (greencode::cli::monitor_command_index(argc, argv) > 0) {
        return greencode::cli::run_monitors_command(argc, argv);
    }

    CliOptions opts;
    opts.cwd = std::filesystem::current_path();

    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);

    const auto load_config = [] {
        Config cfg = Config::defaults();
        auto loaded = Config::load();
        if (loaded.ok) {
            cfg = loaded.value();
        } else {
            std::fprintf(stderr, "greencode-cli: warning: using default config (%s)\n", loaded.err.c_str());
        }
        return cfg;
    };

    // Keep hub-specific flags away from the legacy parser while preserving
    // the existing pr-watch, monitor, and serve/TLS dispatch paths above/below.
    if (const auto hub_index = early_hub_command_index(args); hub_index.has_value()) {
        const Config cfg = load_config();
        std::vector<std::string> hub_args;
        hub_args.insert(hub_args.end(), args.begin(), args.begin() + static_cast<std::ptrdiff_t>(*hub_index));
        hub_args.insert(hub_args.end(), args.begin() + static_cast<std::ptrdiff_t>(*hub_index + 1), args.end());
        return run_hubs_command(hub_args, opts.cwd, cfg);
    }

    std::vector<std::string> positionals;
    std::vector<std::string> serve_tls_args;
    bool flags_done = false;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        // Side-chat parses its own tail so literal prompt words such as --json
        // survive.  Global flags must precede this subcommand.  Early
        // pr-watch/monitor/hubs dispatch above is intentionally unchanged.
        if (!positionals.empty() && positionals[0] == "side-chat") {
            positionals.push_back(a);
            continue;
        }
        if (!flags_done && a == "--") {
            flags_done = true;
            continue;
        }
        if (!flags_done && a.size() > 1 && a[0] == '-') {
            auto need_value = [&](const char* name) -> std::optional<std::string> {
                if (i + 1 < args.size()) return args[++i];
                std::fprintf(stderr, "greencode-cli: %s requires a value\n", name);
                return std::nullopt;
            };
            if (a == "-v" || a == "--version") {
                opts.version = true;
            } else if (a == "-h" || a == "--help") {
                opts.help = true;
            } else if (a == "-p" || a == "--prompt") {
                auto v = need_value("-p");
                if (!v.has_value()) return 2;
                opts.prompt = *v;
            } else if (a == "--json") {
                opts.json = true;
            } else if (a == "--text") {
                opts.text = true;
            } else if (a == "--continue") {
                opts.continue_latest = true;
            } else if (a == "--resume") {
                auto v = need_value("--resume");
                if (!v.has_value()) return 2;
                opts.resume_id = *v;
            } else if (a == "--export") {
                auto v = need_value("--export");
                if (!v.has_value()) return 2;
                opts.export_path = *v;
            } else if (a == "--tls-cert" || a.rfind("--tls-cert=", 0) == 0) {
                std::optional<std::string> v;
                if (a == "--tls-cert") {
                    v = need_value("--tls-cert");
                } else {
                    v = a.substr(a.find('=') + 1);
                    if (v->empty()) {
                        std::fprintf(stderr, "greencode-cli: --tls-cert requires a value\n");
                        return 2;
                    }
                }
                if (!v.has_value()) return 2;
                serve_tls_args.emplace_back("--tls-cert");
                serve_tls_args.emplace_back(*v);
            } else if (a == "--tls-key" || a.rfind("--tls-key=", 0) == 0) {
                std::optional<std::string> v;
                if (a == "--tls-key") {
                    v = need_value("--tls-key");
                } else {
                    v = a.substr(a.find('=') + 1);
                    if (v->empty()) {
                        std::fprintf(stderr, "greencode-cli: --tls-key requires a value\n");
                        return 2;
                    }
                }
                if (!v.has_value()) return 2;
                serve_tls_args.emplace_back("--tls-key");
                serve_tls_args.emplace_back(*v);
            } else if (a == "--port") {
                auto v = need_value("--port");
                if (!v.has_value()) return 2;
                opts.serve_port = static_cast<uint16_t>(std::atoi(v->c_str()));
            } else if (a == "--rotate") {
                opts.serve_rotate = true;
            } else if (a == "--dry-run") {
                opts.dry_run = true;
            } else if (a == "--due") {
                opts.due = true;
            } else if (a == "--every") {
                auto v = need_value("--every");
                if (!v.has_value()) return 2;
                opts.workflow_every = *v;
            } else if (a == "--at") {
                auto v = need_value("--at");
                if (!v.has_value()) return 2;
                opts.workflow_at = *v;
            } else if (a == "--cron") {
                auto v = need_value("--cron");
                if (!v.has_value()) return 2;
                g_workflow_cron = *v;
            } else if (a == "--name") {
                auto v = need_value("--name");
                if (!v.has_value()) return 2;
                opts.workflow_name = *v;
            } else if (a == "--yes") {
                opts.approve_yes = true;
            } else if (a == "--no") {
                opts.approve_no = true;
            } else if (a == "--choice") {
                auto v = need_value("--choice");
                if (!v.has_value()) return 2;
                opts.approve_choice = *v;
            } else if (a == "--reason") {
                auto v = need_value("--reason");
                if (!v.has_value()) return 2;
                opts.approve_reason = *v;
            } else if (a == "--model") {
                auto v = need_value("--model");
                if (!v.has_value()) return 2;
                opts.model = *v;
            } else if (a == "--backend") {
                auto v = need_value("--backend");
                if (!v.has_value()) return 2;
                opts.backend = *v;
            } else if (a == "--mode") {
                auto v = need_value("--mode");
                if (!v.has_value()) return 2;
                auto m = parse_mode_strict(*v);
                if (!m.has_value()) {
                    std::fprintf(stderr, "greencode-cli: invalid mode '%s' (expected ask|full|plan|readonly)\n",
                                 v->c_str());
                    return 2;
                }
                opts.mode = *m;
            } else if (a == "--cwd") {
                auto v = need_value("--cwd");
                if (!v.has_value()) return 2;
                opts.cwd = *v;
            } else {
                std::fprintf(stderr, "greencode-cli: unknown flag '%s' (try --help)\n", a.c_str());
                return 2;
            }
            continue;
        }
        positionals.push_back(a);
    }

    if (!positionals.empty()) {
        static const char* kKnown[] = {
            "auth", "thread", "config", "triage", "serve", "service", "guest-link",
            "hubs", "hub", "side-chat", "workflow", "orchestrate", "update", "acp", "mcp", "mcp-computer", "mcp-helpers",
        };
        bool known = false;
        for (const char* k : kKnown) {
            if (positionals[0] == k) {
                known = true;
                break;
            }
        }
        if (!known) {
            std::fprintf(stderr, "greencode-cli: unknown command '%s' (try --help)\n", positionals[0].c_str());
            return 2;
        }
        opts.subcommand = positionals[0];
        opts.sub_args.assign(positionals.begin() + 1, positionals.end());
    }

    if (!serve_tls_args.empty()) {
        if (opts.subcommand != "serve") {
            std::fprintf(stderr, "greencode-cli: --tls-cert/--tls-key are only valid for serve\n");
            return 2;
        }
        opts.sub_args.insert(opts.sub_args.end(), serve_tls_args.begin(), serve_tls_args.end());
    }

    if (opts.version) {
        std::printf("greencode-cli %s (%s)\n", GREENCODE_VERSION, GREENCODE_BUILD_COMMIT);
        return 0;
    }
    if (opts.help) {
        print_usage();
        return 0;
    }

    Config cfg = load_config();

    if (opts.model.has_value()) cfg.model = *opts.model;
    if (opts.mode.has_value()) cfg.mode = *opts.mode;

    {
        std::error_code ec;
        std::filesystem::current_path(opts.cwd, ec);
        if (ec) {
            std::fprintf(stderr, "greencode-cli: cannot use cwd '%s': %s\n", opts.cwd.string().c_str(),
                         ec.message().c_str());
            return 2;
        }
        opts.cwd = std::filesystem::current_path();
    }

    if (opts.export_path.has_value()) {
        if (!opts.subcommand.empty()) {
            std::fprintf(stderr, "greencode-cli: --export cannot be combined with a subcommand\n");
            return 2;
        }
        if (opts.prompt.has_value() || opts.text) {
            std::fprintf(stderr, "greencode-cli: --export cannot be combined with -p/--text\n");
            return 2;
        }
        SessionStore store;
        Result<SessionMeta> meta = Result<SessionMeta>::failure("no session to export");
        if (opts.resume_id.has_value()) {
            auto resolved = store.resolve_id(*opts.resume_id);
            if (resolved.ok) meta = store.load_meta(resolved.value());
            else meta = Result<SessionMeta>::failure(resolved.err);
        } else {
            auto latest = store.latest_for_cwd(opts.cwd);
            if (latest.ok && latest.value().has_value()) meta = Result<SessionMeta>::success(*latest.value());
        }
        if (!meta.ok) {
            std::fprintf(stderr, "greencode-cli: %s (use --resume <id> or --continue)\n", meta.err.c_str());
            return 1;
        }
        auto full = store.load_full(meta.value().id);
        if (!full.ok) {
            std::fprintf(stderr, "greencode-cli: export failed: %s\n", full.err.c_str());
            return 1;
        }
        std::filesystem::path path(*opts.export_path);
        if (path.is_relative()) path = opts.cwd / path;
        auto exported = export_transcript_file(meta.value(), full.value().messages, path);
        if (!exported.ok) {
            std::fprintf(stderr, "greencode-cli: export failed: %s\n", exported.err.c_str());
            return 1;
        }
        std::printf("exported %zu messages to %s\n", full.value().messages.size(), path.string().c_str());
        return 0;
    }

    if (!opts.subcommand.empty()) {
        if (opts.subcommand == "acp") return run_acp_server(opts, cfg);
        if (opts.subcommand == "mcp") return run_mcp_server(opts, cfg);
        if (opts.subcommand == "mcp-helpers") return run_mcp_helpers_server();
        if (opts.subcommand == "mcp-computer") return run_mcp_computer_server(opts, cfg);
        if (opts.subcommand == "serve") return run_serve(opts, cfg);
        if (opts.subcommand == "service") return run_service(opts, cfg);
        if (opts.subcommand == "side-chat") return run_side_chat(opts, cfg);
        if (opts.subcommand == "hubs" || opts.subcommand == "hub") return run_hubs(opts, cfg);
        return run_subcommand(opts, cfg);
    }

    if (opts.prompt.has_value() || opts.text || !stdin_is_tty()) return run_headless(opts, cfg);
    return run_tui(opts, cfg);
}
