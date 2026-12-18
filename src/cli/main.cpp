#include "internal.hpp"

#include <cstdio>
#include <ctime>

namespace greencode::cli {

bool stdin_is_tty() { return ::isatty(STDIN_FILENO) != 0; }

bool stdout_is_tty() { return ::isatty(STDOUT_FILENO) != 0; }

std::string read_all_stdin() {
    std::string data;
    char buf[4096];
    while (true) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        data.append(buf, static_cast<size_t>(n));
    }
    return data;
}

std::string short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

std::string format_timestamp_ms(uint64_t ms) {
    uint64_t sec = ms;
    if (ms > 100000000000ULL) sec = ms / 1000;  // accept both ms and s epochs
    std::time_t t = static_cast<std::time_t>(sec);
    std::tm tmv{};
    localtime_r(&t, &tmv);
    char buf[32];
    if (std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tmv) == 0) return "-";
    return buf;
}

std::optional<PermissionMode> parse_mode_strict(std::string_view s) {
    if (s == "ask") return PermissionMode::Ask;
    if (s == "full" || s == "full-access" || s == "auto-approve" || s == "yolo") return PermissionMode::Full;
    if (s == "plan") return PermissionMode::Plan;
    if (s == "readonly" || s == "read-only") return PermissionMode::ReadOnly;
    return std::nullopt;
}

Result<SessionMeta> resolve_session_meta(const CliOptions& opts, const Config& cfg, SessionStore& store) {
    if (opts.resume_id.has_value()) {
        auto meta = store.load_meta(*opts.resume_id);
        if (!meta.ok) return Result<SessionMeta>::failure("session not found: " + *opts.resume_id);
        return meta;
    }
    if (opts.continue_latest) {
        auto latest = store.latest_for_cwd(opts.cwd);
        if (latest.ok && latest.value().has_value()) {
            return Result<SessionMeta>::success(*latest.value());
        }
    }
    SessionMeta meta =
        SessionMeta::create_new(opts.cwd, opts.model.value_or(cfg.model), opts.backend.value_or("native"));
    meta.mode = opts.mode.value_or(cfg.mode);
    auto saved = store.save_meta(meta);
    if (!saved.ok) return Result<SessionMeta>::failure("cannot save session: " + saved.err);
    return Result<SessionMeta>::success(std::move(meta));
}

void log_event_stderr(const Event& ev, bool include_text_deltas) {
    switch (ev.kind) {
        case Event::Kind::TextDelta:
            if (include_text_deltas) {
                std::fwrite(ev.text.data(), 1, ev.text.size(), stderr);
                std::fflush(stderr);
            }
            break;
        case Event::Kind::ThinkingDelta:
            if (include_text_deltas) {
                std::fprintf(stderr, "\x1b[2m%s\x1b[0m", ev.text.c_str());
                std::fflush(stderr);
            }
            break;
        case Event::Kind::ToolStart: {
            std::string summary = summarize_tool_input(ev.input);
            if (summary.empty()) summary = ev.text;
            std::string line = "tool: " + ev.name;
            if (!summary.empty()) line += " (" + truncate_text(summary, 100) + ")";
            std::fprintf(stderr, "%s\n", line.c_str());
            break;
        }
        case Event::Kind::ToolEnd: {
            std::string line = "tool: " + ev.name + (ev.is_error ? " failed" : " done");
            if (ev.is_error && !ev.text.empty()) line += ": " + first_line(ev.text);
            std::fprintf(stderr, "%s\n", line.c_str());
            break;
        }
        case Event::Kind::PermissionRequest:
            std::fprintf(stderr, "permission request: %s %s\n", ev.name.c_str(), ev.text.c_str());
            break;
        case Event::Kind::Notify:
            std::fprintf(stderr, "note: %s\n", ev.text.c_str());
            break;
        case Event::Kind::CommandResult:
            std::fprintf(stderr, "note: %s\n", ev.text.c_str());
            break;
        case Event::Kind::SessionSwitch:
            break;
        case Event::Kind::Error:
            std::fprintf(stderr, "error: %s\n", ev.text.c_str());
            break;
        case Event::Kind::UsageUpdate:
        case Event::Kind::UsageAux:
        case Event::Kind::UserMessageCommitted:
        case Event::Kind::Done:
            break;
    }
}

}  // namespace greencode::cli

namespace {

void print_usage() {
    std::printf(
        "greencode-cli %s (%s)\n"
        "\n"
        "usage: greencode-cli [flags] [subcommand]\n"
        "\n"
        "subcommands:\n"
        "  auth list|ls | import | login <provider> [--key <k>] | logout <provider>\n"
        "  thread list [--json] | show <id> [--json] | fork <id> | delete <id>\n"
        "          start [text...] | send <id> <text...>   (ids may be prefixes)\n"
        "  config path | list | get <key> | set <key> <value> | reset <key>\n"
        "  triage [symptom...]       open a scratch investigation thread (read-only until confirmed)\n"
        "  serve [--port N] [--rotate]  token-authenticated JSON API on 127.0.0.1\n"
        "  service install [--dry-run] | status | restart | uninstall   (launchd/systemd user)\n"
        "  guest-link create <thread-id> [hours] | list | revoke <token>   (read-only links for serve)\n"
        "  workflow run <file.json|toml>\n"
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

    CliOptions opts;
    opts.cwd = std::filesystem::current_path();

    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);

    std::vector<std::string> positionals;
    bool flags_done = false;
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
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
            } else if (a == "--port") {
                auto v = need_value("--port");
                if (!v.has_value()) return 2;
                opts.serve_port = static_cast<uint16_t>(std::atoi(v->c_str()));
            } else if (a == "--rotate") {
                opts.serve_rotate = true;
            } else if (a == "--dry-run") {
                opts.dry_run = true;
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
        static const char* kKnown[] = {"auth", "thread", "config", "triage", "serve", "service", "guest-link", "workflow", "update", "acp", "mcp", "mcp-computer"};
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

    if (opts.version) {
        std::printf("greencode-cli %s (%s)\n", GREENCODE_VERSION, GREENCODE_BUILD_COMMIT);
        return 0;
    }
    if (opts.help) {
        print_usage();
        return 0;
    }

    Config cfg = Config::defaults();
    auto loaded = Config::load();
    if (loaded.ok) {
        cfg = loaded.value();
    } else {
        std::fprintf(stderr, "greencode-cli: warning: using default config (%s)\n", loaded.err.c_str());
    }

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
        if (opts.subcommand == "mcp-computer") return run_mcp_computer_server(opts, cfg);
        if (opts.subcommand == "serve") return run_serve(opts, cfg);
        if (opts.subcommand == "service") return run_service(opts, cfg);
        return run_subcommand(opts, cfg);
    }

    if (opts.prompt.has_value() || opts.text || !stdin_is_tty()) return run_headless(opts, cfg);
    return run_tui(opts, cfg);
}
