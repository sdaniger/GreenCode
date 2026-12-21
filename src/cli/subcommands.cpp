#include "internal.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <thread>

#include <termios.h>

#include "greencode/core/orchestrator.hpp"
#include "greencode/core/workflow.hpp"

namespace greencode::cli {

// Defined in main.cpp: set when --cron <expr> is parsed (kept out of
// CliOptions because src/cli/internal.hpp is outside the cron file scope).
extern std::optional<std::string> g_workflow_cron;

namespace {

namespace fs = std::filesystem;

int usage_auth() {
    std::fprintf(stderr, "usage: greencode-cli auth list|ls | import | login <provider> [--key <k>] | logout <provider>\n");
    return 2;
}

int usage_thread() {
    std::fprintf(stderr,
                 "usage: greencode-cli thread list [--json] | show <id> [--json] | fork <id> | delete <id>\n"
                 "       greencode-cli thread start [text...] | send <id> <text...>\n"
                 "ids may be unambiguous prefixes\n");
    return 2;
}

int usage_config() {
    std::fprintf(stderr,
                 "usage: greencode-cli config path | list | get <key> | set <key> <value> | reset <key>\n"
                 "keys are dotted (e.g. model, worktree.on_start); edits preserve comments\n");
    return 2;
}

// Built-in defaults shown by `config get` when the key is not in the file.
// Keep in sync with Config::defaults() / the Config field initializers.
const std::map<std::string, std::string>& config_default_literals() {
    static const std::map<std::string, std::string> kDefaults = {
        {"model", "anthropic/claude-sonnet-5-5"},
        {"mode", "ask"},
        {"theme", "dark"},
        {"max_tokens", "16384"},
        {"max_tool_calls", "0"},
        {"compact_at", "250000"},
        {"compaction_enabled", "true"},
        {"compaction_mid_turn", "true"},
        {"compaction_method", "summary"},
        {"old_read_previews", "true"},
        {"follow_up", "steer"},
        {"no_tools", "false"},
        {"context_files", "true"},
        {"skills_enabled", "true"},
        {"rules_enabled", "true"},
        {"sandbox", "false"},
        {"computer_use", "false"},
        {"update_repo", "sdaniger/GreenCode"},
        {"worktree.on_start", "off"},
        {"worktree.on_exit", "keep"},
    };
    return kDefaults;
}

int cmd_config(const std::vector<std::string>& args) {
    if (args.empty()) return usage_config();
    const std::string& action = args[0];
    const fs::path path = Config::config_path();

    if (action == "path") {
        std::printf("%s\n", path.string().c_str());
        return 0;
    }
    if (action == "list") {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            std::printf("# no config file at %s (defaults apply)\n", path.string().c_str());
            return 0;
        }
        std::cout << file.rdbuf();
        return 0;
    }
    if (action == "get") {
        if (args.size() < 2) return usage_config();
        auto res = toml_document_get(path, args[1]);
        if (res.ok) {
            std::printf("%s\n", res.value().c_str());
            return 0;
        }
        const auto it = config_default_literals().find(args[1]);
        if (it != config_default_literals().end()) {
            std::printf("%s\n", it->second.c_str());
            return 0;
        }
        std::fprintf(stderr, "config get: %s\n", res.err.c_str());
        return 1;
    }
    if (action == "set") {
        if (args.size() < 3) return usage_config();
        std::string value = args[2];
        for (size_t i = 3; i < args.size(); ++i) value += " " + args[i];
        auto res = toml_document_set(path, args[1], toml_literal_from_text(value));
        if (!res.ok) {
            std::fprintf(stderr, "config set: %s\n", res.err.c_str());
            return 1;
        }
        if (args[1] == "follow_up") {
            // Mark the choice as explicit so the one-time queue->steer
            // migration never overrides it on the next load.
            auto marker = toml_document_set(path, "follow_up_version", toml_literal_from_text("1"));
            if (!marker.ok) {
                std::fprintf(stderr, "config set: %s\n", marker.err.c_str());
                return 1;
            }
        }
        static const std::set<std::string> kUnused = {"worktree.on_start", "worktree.on_exit", "old_read_previews",
                                                      "advisor_model", "favorite_models"};
        if (kUnused.count(args[1]) > 0 || args[1].starts_with("model_roles"))
            std::fprintf(stderr, "note: this version saves %s but does not use it\n", args[1].c_str());
        return 0;
    }
    if (action == "reset") {
        if (args.size() < 2) return usage_config();
        auto res = toml_document_reset(path, args[1]);
        if (!res.ok) {
            std::fprintf(stderr, "config reset: %s\n", res.err.c_str());
            return 1;
        }
        return 0;
    }
    return usage_config();
}

// Reads a secret from stdin; on a terminal the prompt is shown on stderr with
// echo disabled so the key is not displayed.
bool read_secret_stdin(std::string& out) {
    if (stdin_is_tty()) {
        struct termios saved {};
        if (::tcgetattr(STDIN_FILENO, &saved) != 0) return false;
        struct termios noecho = saved;
        noecho.c_lflag &= ~ECHO;
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &noecho);
        std::fprintf(stderr, "API key: ");
        std::fflush(stderr);
        bool ok = static_cast<bool>(std::getline(std::cin, out));
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
        std::fprintf(stderr, "\n");
        return ok;
    }
    return static_cast<bool>(std::getline(std::cin, out));
}

int cmd_auth(const std::vector<std::string>& args, const Config& cfg) {
    if (args.empty() || args[0] == "list" || args[0] == "ls") {
        auto statuses = AuthStore::list_all(cfg);
        if (statuses.empty()) {
            std::printf("no providers configured\n");
            return 0;
        }
        std::printf("%-20s %-10s %-14s %s\n", "provider", "status", "source", "label");
        for (const auto& s : statuses) {
            std::printf("%-20s %-10s %-14s %s\n", s.provider.c_str(), s.signed_in ? "signed-in" : "-",
                        s.source.c_str(), s.label.c_str());
        }
        return 0;
    }
    if (args[0] == "import") {
        auto res = AuthStore::import_cli_logins();
        if (!res.ok) {
            std::fprintf(stderr, "auth import failed: %s\n", res.err.c_str());
            return 1;
        }
        const auto& summary = res.value();
        std::printf("claude: %s\ncodex: %s\nvibe: %s\n", summary.claude_imported ? "imported" : "none",
                    summary.codex_imported ? "imported" : "none", summary.vibe_detected ? "detected" : "none");
        return 0;
    }
    if (args[0] == "login") {
        if (args.size() < 2) return usage_auth();
        const std::string& provider = args[1];
        std::optional<std::string> key;
        for (size_t i = 2; i < args.size(); i++) {
            if (args[i] == "--key" && i + 1 < args.size()) {
                key = args[++i];
            } else if (args[i].rfind("--key=", 0) == 0) {
                key = args[i].substr(6);
            }
        }
        std::string secret;
        if (key.has_value()) {
            secret = *key;
        } else if (!read_secret_stdin(secret)) {
            std::fprintf(stderr, "auth login: failed to read key\n");
            return 1;
        }
        if (trim_copy(secret).empty()) {
            std::fprintf(stderr, "auth login: empty key\n");
            return 1;
        }
        auto res = AuthStore::set_secret(provider, trim_copy(secret));
        if (!res.ok) {
            std::fprintf(stderr, "auth login failed: %s\n", res.err.c_str());
            return 1;
        }
        std::printf("saved credentials for %s\n", provider.c_str());
        return 0;
    }
    if (args[0] == "logout") {
        if (args.size() < 2) return usage_auth();
        auto res = AuthStore::clear_secret(args[1]);
        if (!res.ok) {
            std::fprintf(stderr, "auth logout failed: %s\n", res.err.c_str());
            return 1;
        }
        std::printf("removed credentials for %s\n", args[1].c_str());
        return 0;
    }
    return usage_auth();
}

int cmd_triage(const std::vector<std::string>& args, CliOptions opts, const Config& cfg) {
    std::string symptom;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) symptom += " ";
        symptom += args[i];
    }
    SessionStore store;
    SessionMeta meta = SessionMeta::create_new(opts.cwd, initial_model(opts, cfg),
                                               opts.backend.value_or("native"));
    meta.mode = opts.mode.value_or(cfg.mode);
    meta.title = symptom.empty() ? "Triage" : "Triage: " + symptom.substr(0, 48);
    auto saved = store.save_meta(meta);
    if (!saved.ok) {
        std::fprintf(stderr, "triage: %s\n", saved.err.c_str());
        return 1;
    }
    if (!opts.json) {
        std::printf("%s\n", meta.id.c_str());
        std::fflush(stdout);
    }
    opts.resume_id = meta.id;
    opts.prompt = triage_playbook(symptom);
    opts.continue_latest = false;
    opts.text = false;
    return run_headless(opts, cfg);
}

int usage_guest_link() {
    std::fprintf(stderr,
                 "usage: greencode-cli guest-link create <thread-id> [hours] | list | revoke <token-prefix>\n"
                 "creates read-only expiring links for `serve` (default 24h, max 168h)\n");
    return 2;
}

int cmd_guest_link(const std::vector<std::string>& args, const CliOptions& opts) {
    if (args.empty()) return usage_guest_link();
    const std::string& action = args[0];
    SessionStore store;

    if (action == "create") {
        if (args.size() < 2) return usage_guest_link();
        auto resolved = store.resolve_id(args[1]);
        if (!resolved.ok) {
            std::fprintf(stderr, "guest-link: %s\n", resolved.err.c_str());
            return 1;
        }
        uint64_t hours = 24;
        if (args.size() >= 3) {
            hours = static_cast<uint64_t>(std::atol(args[2].c_str()));
            if (hours == 0 || hours > 168) {
                std::fprintf(stderr, "guest-link: hours must be 1..168\n");
                return 2;
            }
        }
        auto link = create_guest_link(resolved.value(), hours * 60ULL * 60ULL * 1000ULL);
        if (!link.ok) {
            std::fprintf(stderr, "guest-link: %s\n", link.err.c_str());
            return 1;
        }
        std::printf("http://127.0.0.1:%u/api/threads/%s?token=%s\n", opts.serve_port,
                    resolved.value().c_str(), link.value().token.c_str());
        std::printf("read-only, expires in %llu hours\n", static_cast<unsigned long long>(hours));
        return 0;
    }
    if (action == "list") {
        auto links = list_guest_links();
        if (!links.ok) {
            std::fprintf(stderr, "guest-link: %s\n", links.err.c_str());
            return 1;
        }
        if (links.value().empty()) {
            std::printf("no active guest links\n");
            return 0;
        }
        std::printf("%-10s %-10s %s\n", "token", "thread", "expires");
        for (const GuestLink& l : links.value()) {
            const std::string tok = l.token.size() > 8 ? l.token.substr(0, 8) : l.token;
            const std::string tid = l.thread_id.size() > 8 ? l.thread_id.substr(0, 8) : l.thread_id;
            std::printf("%-10s %-10s %s\n", tok.c_str(), tid.c_str(),
                        format_timestamp_ms(l.expires_ms).c_str());
        }
        return 0;
    }
    if (action == "revoke") {
        if (args.size() < 2) return usage_guest_link();
        auto revoked = revoke_guest_link(args[1]);
        if (!revoked.ok) {
            std::fprintf(stderr, "guest-link: %s\n", revoked.err.c_str());
            return 1;
        }
        if (!revoked.value()) {
            std::fprintf(stderr, "guest-link: no link matches '%s'\n", args[1].c_str());
            return 1;
        }
        std::printf("revoked\n");
        return 0;
    }
    return usage_guest_link();
}

int cmd_thread(const std::vector<std::string>& args, CliOptions opts, const Config& cfg) {
    if (args.empty()) return usage_thread();
    SessionStore store;
    const std::string& action = args[0];
    bool json = opts.json;  // main() already consumed a --json it saw first
    std::vector<std::string> rest;
    for (size_t i = 1; i < args.size(); i++) {
        if (args[i] == "--json") json = true;
        else rest.push_back(args[i]);
    }
    if (json) opts.json = true;

    // Runs one headless turn against `meta` with `text` as the prompt.
    auto run_text_turn = [&](const SessionMeta& meta, const std::string& text) {
        opts.resume_id = meta.id;
        opts.prompt = text;
        opts.continue_latest = false;
        opts.text = false;
        return run_headless(opts, cfg);
    };

    if (action == "start") {
        SessionMeta meta = SessionMeta::create_new(opts.cwd, initial_model(opts, cfg),
                                                   opts.backend.value_or("native"));
        meta.mode = opts.mode.value_or(cfg.mode);
        auto saved = store.save_meta(meta);
        if (!saved.ok) {
            std::fprintf(stderr, "thread start: %s\n", saved.err.c_str());
            return 1;
        }
        std::string text;
        for (size_t i = 0; i < rest.size(); ++i) {
            if (i > 0) text += " ";
            text += rest[i];
        }
        if (text.empty()) {
            std::printf("%s\n", meta.id.c_str());
            return 0;
        }
        if (!opts.json) {
            std::printf("%s\n", meta.id.c_str());
            std::fflush(stdout);  // keep the id ahead of the turn's stderr output when piped
        }
        return run_text_turn(meta, text);
    }
    if (action == "send") {
        if (rest.size() < 2) return usage_thread();
        auto resolved = store.resolve_id(rest[0]);
        if (!resolved.ok) {
            std::fprintf(stderr, "thread send: %s\n", resolved.err.c_str());
            return 1;
        }
        auto meta = store.load_meta(resolved.value());
        if (!meta.ok) {
            std::fprintf(stderr, "thread send: %s\n", meta.err.c_str());
            return 1;
        }
        std::string text;
        for (size_t i = 1; i < rest.size(); ++i) {
            if (i > 1) text += " ";
            text += rest[i];
        }
        return run_text_turn(meta.value(), text);
    }

    if (action == "list") {
        auto metas = store.list_metas(false);
        if (!metas.ok) {
            std::fprintf(stderr, "thread list: %s\n", metas.err.c_str());
            return 1;
        }
        if (json) {
            Json arr = Json::array();
            for (const auto& m : metas.value()) arr.push_back(m.to_json());
            rpc_send(arr);
            return 0;
        }
        std::printf("%-10s %-18s %-28s %s\n", "id", "updated", "model", "title");
        for (const auto& m : metas.value()) {
            std::printf("%-10s %-18s %-28s %s\n", short_id(m.id).c_str(), format_timestamp_ms(m.updated).c_str(),
                        m.model.c_str(), m.title.c_str());
        }
        return 0;
    }
    if (action == "show") {
        if (rest.empty()) return usage_thread();
        auto resolved = store.resolve_id(rest[0]);
        if (!resolved.ok) {
            std::fprintf(stderr, "thread show: %s\n", resolved.err.c_str());
            return 1;
        }
        auto rec = store.load_full(resolved.value());
        if (!rec.ok) {
            std::fprintf(stderr, "thread show: %s\n", rec.err.c_str());
            return 1;
        }
        if (json) {
            Json j = Json::object();
            j["meta"] = rec.value().meta.to_json();
            Json msgs = Json::array();
            for (const auto& m : rec.value().messages) msgs.push_back(m.to_json());
            j["messages"] = msgs;
            rpc_send(j);
            return 0;
        }
        for (const auto& m : rec.value().messages) {
            std::printf("== %s ==\n", role_to_str(m.role));
            for (const auto& b : m.content) {
                switch (b.kind) {
                    case Block::Kind::Text:
                        std::printf("%s\n", b.text.c_str());
                        break;
                    case Block::Kind::Thinking:
                        std::printf("[thinking] %s\n", b.text.c_str());
                        break;
                    case Block::Kind::ToolUse:
                        std::printf("[tool] %s %s\n", b.name.c_str(), b.input.dump().c_str());
                        break;
                    case Block::Kind::ToolResult:
                        if (b.is_error) std::printf("[tool-error] %s\n", b.text.c_str());
                        break;
                    default:
                        break;
                }
            }
        }
        return 0;
    }
    if (action == "fork") {
        if (rest.empty()) return usage_thread();
        auto resolved = store.resolve_id(rest[0]);
        if (!resolved.ok) {
            std::fprintf(stderr, "thread fork: %s\n", resolved.err.c_str());
            return 1;
        }
        auto forked = store.fork_session(resolved.value());
        if (!forked.ok) {
            std::fprintf(stderr, "thread fork: %s\n", forked.err.c_str());
            return 1;
        }
        std::printf("%s\n", forked.value().id.c_str());
        return 0;
    }
    if (action == "delete") {
        if (rest.empty()) return usage_thread();
        auto resolved = store.resolve_id(rest[0]);
        if (!resolved.ok) {
            std::fprintf(stderr, "thread delete: %s\n", resolved.err.c_str());
            return 1;
        }
        auto res = store.delete_session(resolved.value());
        if (!res.ok) {
            std::fprintf(stderr, "thread delete: %s\n", res.err.c_str());
            return 1;
        }
        std::printf("deleted %s\n", resolved.value().c_str());
        return 0;
    }
    return usage_thread();
}

int usage_workflow() {
    std::fprintf(stderr,
                 "usage: greencode-cli workflow run <file.json|toml> | run --due [--json]\n"
                 "       greencode-cli workflow list [--json] | show <run-id> [--json]\n"
                 "       greencode-cli workflow schedule add <file> (--every <dur> | --at <HH:MM> | --cron <expr>) [--name <n>]\n"
                 "       greencode-cli workflow schedule list [--json] | schedule remove <id>\n"
                 "       greencode-cli workflow questions [--json]\n"
                 "       greencode-cli workflow approve <run-id> (--yes | --no | --choice <value>) [--reason <text>] [--json]\n"
                 "       greencode-cli workflow cancel <run-id> [--reason <text>] [--json]\n"
                 "durations accept 500ms | 30s | 5m | 2h | 1d (a bare number is seconds).\n"
                 "cron expressions have 5 fields (minute hour day-of-month month day-of-week)\n"
                 "and support *, */n steps, lists, ranges and 3-letter month/day names\n"
                 "(jan..dec, sun..sat); day-of-week takes 0-7 with 0 and 7 = Sunday. fields\n"
                 "match in local time; L, W, #, ? and @macros are rejected.\n"
                 "schedules fire only when a `workflow run --due` sweep executes them;\n"
                 "no system scheduler is installed. runs and schedules persist under the\n"
                 "GreenCode home (workflow-runs/, workflow-schedules/).\n"
                 "a step with \"approval\": true (or a question string) pauses the run before\n"
                 "executing that step until `workflow approve` answers it. an object form\n"
                 "\"approval\": {\"question\": \"...\", \"choices\": [{\"value\": \"...\",\n"
                 "\"description\": \"...\", \"requireReason\": true}], \"timeout\": \"30m\"}\n"
                 "offers multiple choices (--choice <value>; requireReason refuses an empty\n"
                 "--reason) and an optional timeout that the --due sweep auto-answers as\n"
                 "\"<timeout>\", cancelling the run. exit codes:\n"
                 "0 completed, 1 failed/cancelled, 2 usage, 3 waiting_for_approval.\n");
    return 2;
}

// Drains workflow events to stderr for the lifetime of the enclosing scope.
class EventDrainer {
public:
    explicit EventDrainer(EventQueue& queue)
        : queue_(queue), thread_([this] {
              Event ev;
              while (!stop_.load()) {
                  if (queue_.wait_pop(ev, 50)) log_event_stderr(ev, true);
              }
          }) {}
    ~EventDrainer() {
        stop_.store(true);
        thread_.join();
    }
    EventDrainer(const EventDrainer&) = delete;
    EventDrainer& operator=(const EventDrainer&) = delete;

private:
    EventQueue& queue_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::string workflow_abs_path(const std::string& file) {
    std::error_code ec;
    std::string abs = std::filesystem::absolute(file, ec).lexically_normal().string();
    if (ec) abs = file;
    return abs;
}

// Prints an object-form gate's choices and timeout for a waiting run (the
// binary yes/no case has no choices and no timeout, so this prints nothing).
void print_pending_gate_extras(const WorkflowRunRecord& r, FILE* out) {
    for (const auto& c : r.pending_approval_choices) {
        std::string line = "  choice: " + c.value;
        if (!c.description.empty()) line += " - " + c.description;
        if (c.require_reason) line += " (reason required)";
        std::fprintf(out, "%s\n", line.c_str());
    }
    if (r.pending_approval_timeout_ms != 0) {
        std::fprintf(out, "  timeout: %s\n", format_interval_ms(r.pending_approval_timeout_ms).c_str());
    }
}

int cmd_workflow_run_file(const std::string& file, const Config& cfg) {
    const auto wf = load_workflow_file(file);
    if (!wf.ok) {
        std::fprintf(stderr, "workflow: %s\n", wf.err.c_str());
        return 1;
    }
    EventQueue queue;
    EventDrainer drainer(queue);
    const auto rec = execute_workflow_persisted(wf.value(), workflow_abs_path(file), cfg, &queue,
                                                nullptr, "manual", "");
    if (!rec.ok) {
        std::fprintf(stderr, "workflow: %s\n", rec.err.c_str());
        return 1;
    }
    if (rec.value().status == WorkflowRunStatus::WaitingForApproval) {
        std::fprintf(stderr, "workflow paused before step '%s' waiting for approval\n",
                     rec.value().pending_approval_step.c_str());
        if (!rec.value().pending_approval_question.empty()) {
            std::fprintf(stderr, "question: %s\n", rec.value().pending_approval_question.c_str());
        }
        print_pending_gate_extras(rec.value(), stderr);
        std::fprintf(stderr, "run record %s saved as waiting_for_approval\n", rec.value().run_id.c_str());
        if (rec.value().pending_approval_choices.empty()) {
            std::fprintf(stderr, "answer with: greencode-cli workflow approve %s --yes | --no\n",
                         rec.value().run_id.c_str());
        } else {
            std::fprintf(stderr, "answer with: greencode-cli workflow approve %s --choice <value> [--reason <text>]\n",
                         rec.value().run_id.c_str());
        }
        return 3;
    }
    if (rec.value().status != WorkflowRunStatus::Completed) {
        std::fprintf(stderr, "workflow failed: %s\n", rec.value().error.c_str());
        std::fprintf(stderr, "run record %s saved as %s\n", rec.value().run_id.c_str(),
                     workflow_run_status_to_str(rec.value().status));
        return 1;
    }
    for (const auto& entry : rec.value().step_outputs) {
        std::printf("== %s ==\n%s\n", entry.first.c_str(), entry.second.c_str());
    }
    std::fprintf(stderr, "run record %s saved as completed\n", rec.value().run_id.c_str());
    return 0;
}

int cmd_workflow_run_due(const CliOptions& opts, const Config& cfg) {
    EventQueue queue;
    EventDrainer drainer(queue);
    const uint64_t now = unix_time_ms();
    // Auto-answer waiting runs whose approval timeout has elapsed (reported
    // here; run_due_workflow_schedules re-sweeps idempotently before firing).
    const auto timed_out = sweep_timed_out_approvals(now);
    if (!timed_out.ok) {
        std::fprintf(stderr, "workflow run --due: %s\n", timed_out.err.c_str());
        return 1;
    }
    const auto swept = run_due_workflow_schedules(cfg, &queue, now);
    if (!swept.ok) {
        std::fprintf(stderr, "workflow run --due: %s\n", swept.err.c_str());
        return 1;
    }
    size_t fired = 0;
    size_t failed = 0;
    size_t waiting = 0;
    for (const auto& o : swept.value()) {
        if (!o.fired) continue;
        ++fired;
        if (o.record.status == WorkflowRunStatus::WaitingForApproval) ++waiting;
        else if (o.record.status != WorkflowRunStatus::Completed) ++failed;
    }
    if (opts.json) {
        Json arr = Json::array();
        for (const auto& o : swept.value()) {
            Json j = Json::object();
            j["schedule_id"] = o.schedule_id;
            j["name"] = o.schedule_name;
            j["fired"] = o.fired;
            if (o.fired) {
                j["run_id"] = o.record.run_id;
                j["status"] = workflow_run_status_to_str(o.record.status);
                j["error"] = o.record.error;
            }
            if (!o.schedule_error.empty()) j["schedule_error"] = o.schedule_error;
            arr.push_back(std::move(j));
        }
        // Additive: timed-out approval runs appended as "timed_out" entries.
        for (const auto& r : timed_out.value()) {
            Json j = Json::object();
            j["timed_out"] = true;
            j["run_id"] = r.run_id;
            j["workflow"] = r.workflow_name;
            j["status"] = workflow_run_status_to_str(r.status);
            j["error"] = r.error;
            arr.push_back(std::move(j));
        }
        rpc_send(arr);
    } else {
        for (const auto& r : timed_out.value()) {
            std::printf("timed out %s: run %s -> %s\n", r.workflow_name.c_str(), r.run_id.c_str(),
                        workflow_run_status_to_str(r.status));
            if (!r.error.empty()) {
                std::printf("  error: %s\n", first_line(r.error, 300).c_str());
            }
        }
        for (const auto& o : swept.value()) {
            if (!o.fired) continue;
            const char* label = "failed";
            if (o.record.status == WorkflowRunStatus::Completed) label = "fired";
            else if (o.record.status == WorkflowRunStatus::WaitingForApproval) label = "waiting";
            std::printf("%s %s (%s): run %s -> %s\n", label,
                        o.schedule_name.c_str(), o.schedule_id.c_str(), o.record.run_id.c_str(),
                        workflow_run_status_to_str(o.record.status));
            if (!o.record.error.empty()) {
                std::printf("  error: %s\n", first_line(o.record.error, 300).c_str());
            }
            if (!o.schedule_error.empty()) {
                std::printf("  schedule update failed: %s\n", o.schedule_error.c_str());
            }
        }
        std::printf("%zu schedule(s), %zu fired, %zu failed, %zu waiting for approval, %zu timed out\n",
                    swept.value().size(), fired, failed, waiting, timed_out.value().size());
    }
    return (failed == 0 && waiting == 0 && timed_out.value().empty()) ? 0 : 1;
}

int cmd_workflow_list(const CliOptions& opts) {
    const auto runs = list_workflow_runs();
    if (!runs.ok) {
        std::fprintf(stderr, "workflow list: %s\n", runs.err.c_str());
        return 1;
    }
    if (opts.json) {
        Json arr = Json::array();
        for (const auto& r : runs.value()) arr.push_back(r.to_json());
        rpc_send(arr);
        return 0;
    }
    if (runs.value().empty()) {
        std::printf("no workflow runs\n");
        return 0;
    }
    std::printf("%-22s %-10s %-9s %-20s %-24s %s\n", "run", "status", "trigger", "workflow",
                "schedule", "created");
    for (const auto& r : runs.value()) {
        std::printf("%-22s %-10s %-9s %-20s %-24s %s\n", r.run_id.c_str(),
                    workflow_run_status_to_str(r.status), r.trigger.c_str(),
                    truncate_text(r.workflow_name, 20).c_str(),
                    r.schedule_id.empty() ? "-" : r.schedule_id.c_str(),
                    format_timestamp_ms(r.created_at).c_str());
    }
    return 0;
}

int cmd_workflow_show(const std::string& id_or_prefix, const CliOptions& opts) {
    const auto rec = load_workflow_run(id_or_prefix);
    if (!rec.ok) {
        std::fprintf(stderr, "workflow show: %s\n", rec.err.c_str());
        return 1;
    }
    const WorkflowRunRecord& r = rec.value();
    if (opts.json) {
        rpc_send(r.to_json());
        return 0;
    }
    std::printf("run:      %s\n", r.run_id.c_str());
    std::printf("workflow: %s\n", r.workflow_name.c_str());
    std::printf("file:     %s\n", r.workflow_file.c_str());
    std::printf("trigger:  %s\n", r.trigger.c_str());
    if (!r.schedule_id.empty()) std::printf("schedule: %s\n", r.schedule_id.c_str());
    std::printf("status:   %s\n", workflow_run_status_to_str(r.status));
    std::printf("created:  %s\n", format_timestamp_ms(r.created_at).c_str());
    std::printf("started:  %s\n", format_timestamp_ms(r.started_at).c_str());
    std::printf("finished: %s\n",
                r.finished_at != 0 ? format_timestamp_ms(r.finished_at).c_str() : "-");
    if (!r.error.empty()) std::printf("error:    %s\n", r.error.c_str());
    if (r.status == WorkflowRunStatus::WaitingForApproval) {
        std::printf("waiting:  approval of step '%s'\n", r.pending_approval_step.c_str());
        if (!r.pending_approval_question.empty()) {
            std::printf("question: %s\n", r.pending_approval_question.c_str());
        }
        if (r.approval_requested_at != 0) {
            std::printf("since:    %s\n", format_timestamp_ms(r.approval_requested_at).c_str());
        }
        print_pending_gate_extras(r, stdout);
        if (r.pending_approval_timeout_ms != 0 && r.approval_requested_at != 0) {
            std::printf("due:      %s\n",
                        format_timestamp_ms(r.approval_requested_at + r.pending_approval_timeout_ms).c_str());
        }
        if (r.pending_approval_choices.empty()) {
            std::printf("answer:   greencode-cli workflow approve %s --yes | --no\n", r.run_id.c_str());
        } else {
            std::printf("answer:   greencode-cli workflow approve %s --choice <value> [--reason <text>]\n",
                        r.run_id.c_str());
        }
    }
    for (const auto& entry : r.approvals) {
        std::printf("approval: %s -> %s\n", entry.first.c_str(), entry.second.c_str());
        const auto it = r.approval_reasons.find(entry.first);
        if (it != r.approval_reasons.end() && !it->second.empty()) {
            std::printf("  reason: %s\n", it->second.c_str());
        }
    }
    for (const auto& entry : r.step_outputs) {
        std::printf("== %s ==\n%s\n", entry.first.c_str(), entry.second.c_str());
    }
    return 0;
}

int cmd_workflow_questions(const CliOptions& opts) {
    const auto pending = list_pending_approvals();
    if (!pending.ok) {
        std::fprintf(stderr, "workflow questions: %s\n", pending.err.c_str());
        return 1;
    }
    if (opts.json) {
        Json arr = Json::array();
        for (const auto& r : pending.value()) arr.push_back(r.to_json());
        rpc_send(arr);
        return 0;
    }
    if (pending.value().empty()) {
        std::printf("no workflows waiting for approval\n");
        return 0;
    }
    std::printf("%-22s %-20s %-16s %-24s %s\n", "run", "workflow", "step", "waiting since", "question");
    for (const auto& r : pending.value()) {
        std::printf("%-22s %-20s %-16s %-24s %s\n", r.run_id.c_str(),
                    truncate_text(r.workflow_name, 20).c_str(),
                    truncate_text(r.pending_approval_step, 16).c_str(),
                    format_timestamp_ms(r.approval_requested_at).c_str(),
                    first_line(r.pending_approval_question, 60).c_str());
        print_pending_gate_extras(r, stdout);
    }
    return 0;
}

int cmd_workflow_approve(const std::vector<std::string>& args, const CliOptions& opts, const Config& cfg) {
    if (args.size() < 2) return usage_workflow();
    const int modes = (opts.approve_yes ? 1 : 0) + (opts.approve_no ? 1 : 0) +
                      (opts.approve_choice.has_value() ? 1 : 0);
    if (modes != 1) {
        std::fprintf(stderr, "workflow approve: pass exactly one of --yes, --no or --choice <value>\n");
        return 2;
    }
    EventQueue queue;
    EventDrainer drainer(queue);
    const std::string reason = opts.approve_reason.value_or("");
    Result<WorkflowRunRecord> rec = Result<WorkflowRunRecord>::failure("no answer mode");
    if (opts.approve_choice.has_value()) {
        rec = answer_workflow_approval_choice(args[1], *opts.approve_choice, reason, cfg, &queue);
    } else {
        rec = answer_workflow_approval(args[1], opts.approve_yes, reason, cfg, &queue);
    }
    if (!rec.ok) {
        std::fprintf(stderr, "workflow approve: %s\n", rec.err.c_str());
        return 1;
    }
    const WorkflowRunRecord& r = rec.value();
    if (opts.json) {
        rpc_send(r.to_json());
        if (r.status == WorkflowRunStatus::Completed) return 0;
        return r.status == WorkflowRunStatus::WaitingForApproval ? 3 : 1;
    }
    if (r.status == WorkflowRunStatus::WaitingForApproval) {
        // A later gate in the chain paused the resumed run again.
        std::fprintf(stderr, "workflow run %s paused again before step '%s' waiting for approval\n",
                     r.run_id.c_str(), r.pending_approval_step.c_str());
        if (!r.pending_approval_question.empty()) {
            std::fprintf(stderr, "question: %s\n", r.pending_approval_question.c_str());
        }
        print_pending_gate_extras(r, stderr);
        if (r.pending_approval_choices.empty()) {
            std::fprintf(stderr, "answer with: greencode-cli workflow approve %s --yes | --no\n",
                         r.run_id.c_str());
        } else {
            std::fprintf(stderr, "answer with: greencode-cli workflow approve %s --choice <value> [--reason <text>]\n",
                         r.run_id.c_str());
        }
        return 3;
    }
    if (r.status != WorkflowRunStatus::Completed) {
        std::fprintf(stderr, "workflow run %s %s: %s\n", r.run_id.c_str(),
                     workflow_run_status_to_str(r.status), r.error.c_str());
        return 1;
    }
    for (const auto& entry : r.step_outputs) {
        std::printf("== %s ==\n%s\n", entry.first.c_str(), entry.second.c_str());
    }
    std::fprintf(stderr, "workflow run %s completed\n", r.run_id.c_str());
    return 0;
}

int cmd_workflow_cancel(const std::vector<std::string>& args, const CliOptions& opts) {
    if (args.size() < 2) return usage_workflow();
    const auto rec = cancel_workflow_run(args[1], opts.approve_reason.value_or(""));
    if (!rec.ok) {
        std::fprintf(stderr, "workflow cancel: %s\n", rec.err.c_str());
        return 1;
    }
    if (opts.json) {
        rpc_send(rec.value().to_json());
        return 0;
    }
    std::printf("cancelled run %s (%s)\n", rec.value().run_id.c_str(), rec.value().workflow_name.c_str());
    if (!rec.value().error.empty()) std::printf("reason: %s\n", rec.value().error.c_str());
    return 0;
}

int cmd_workflow_schedule(const std::vector<std::string>& args, const CliOptions& opts) {
    if (args.empty()) return usage_workflow();
    const std::string& action = args[0];

    if (action == "add") {
        if (args.size() < 2) return usage_workflow();
        const std::string& file = args[1];
        const bool have_every = opts.workflow_every.has_value();
        const bool have_at = opts.workflow_at.has_value();
        const bool have_cron = g_workflow_cron.has_value();
        if (static_cast<int>(have_every) + static_cast<int>(have_at) + static_cast<int>(have_cron) != 1) {
            std::fprintf(stderr,
                         "workflow schedule add: pass exactly one of --every <dur>, --at <HH:MM> or --cron <expr>\n");
            return 2;
        }
        const auto wf = load_workflow_file(file);
        if (!wf.ok) {
            std::fprintf(stderr, "workflow schedule add: %s\n", wf.err.c_str());
            return 1;
        }
        std::string kind;
        uint64_t interval_ms = 0;
        std::string daily_hhmm;
        std::string cron_expr;
        if (have_every) {
            const auto parsed = parse_interval_ms(*opts.workflow_every);
            if (!parsed.ok) {
                std::fprintf(stderr, "workflow schedule add: %s\n", parsed.err.c_str());
                return 2;
            }
            kind = "interval";
            interval_ms = parsed.value();
        } else if (have_at) {
            const auto parsed = parse_daily_hhmm(*opts.workflow_at);
            if (!parsed.ok) {
                std::fprintf(stderr, "workflow schedule add: %s\n", parsed.err.c_str());
                return 2;
            }
            char buf[8];
            std::snprintf(buf, sizeof buf, "%02d:%02d", parsed.value().first, parsed.value().second);
            kind = "daily";
            daily_hhmm = buf;
        } else {
            const auto parsed = parse_cron_expression(*g_workflow_cron);
            if (!parsed.ok) {
                std::fprintf(stderr, "workflow schedule add: %s\n", parsed.err.c_str());
                return 2;
            }
            kind = "cron";
            cron_expr = parsed.value().source;
        }
        const std::string name =
            opts.workflow_name.has_value() ? *opts.workflow_name : wf.value().name;
        const auto sched =
            add_workflow_schedule(workflow_abs_path(file), name, kind, interval_ms, daily_hhmm, cron_expr);
        if (!sched.ok) {
            std::fprintf(stderr, "workflow schedule add: %s\n", sched.err.c_str());
            return 1;
        }
        std::printf("scheduled %s (%s)\n", sched.value().name.c_str(), sched.value().id.c_str());
        std::printf("workflow: %s\n", sched.value().workflow_file.c_str());
        if (sched.value().kind == "daily") {
            std::printf("daily:    %s local\n", sched.value().daily_hhmm.c_str());
        } else if (sched.value().kind == "cron") {
            std::printf("cron:     %s local\n", sched.value().cron_expr.c_str());
        } else {
            std::printf("every:    %s\n", format_interval_ms(sched.value().interval_ms).c_str());
        }
        std::printf("next due: %s\n", format_timestamp_ms(sched.value().next_due_at).c_str());
        std::printf("fires on: greencode-cli workflow run --due\n");
        return 0;
    }

    if (action == "list") {
        const auto scheds = list_workflow_schedules();
        if (!scheds.ok) {
            std::fprintf(stderr, "workflow schedule list: %s\n", scheds.err.c_str());
            return 1;
        }
        if (opts.json) {
            Json arr = Json::array();
            for (const auto& s : scheds.value()) arr.push_back(s.to_json());
            rpc_send(arr);
            return 0;
        }
        if (scheds.value().empty()) {
            std::printf("no workflow schedules\n");
            return 0;
        }
        std::printf("%-24s %-20s %-24s %-16s %5s %s\n", "id", "name", "when", "next due", "runs",
                    "last");
        for (const auto& s : scheds.value()) {
            const std::string when = s.kind == "daily" ? "daily " + s.daily_hhmm
                                     : s.kind == "cron" ? "cron " + s.cron_expr
                                                       : "every " + format_interval_ms(s.interval_ms);
            std::printf("%-24s %-20s %-24s %-16s %5llu %s\n", s.id.c_str(),
                        truncate_text(s.name, 20).c_str(), truncate_text(when, 24).c_str(),
                        format_timestamp_ms(s.next_due_at).c_str(),
                        static_cast<unsigned long long>(s.run_count),
                        s.last_status.empty() ? "-" : s.last_status.c_str());
        }
        return 0;
    }

    if (action == "remove") {
        if (args.size() < 2) return usage_workflow();
        const auto found = load_workflow_schedule(args[1]);
        if (!found.ok) {
            std::fprintf(stderr, "workflow schedule remove: %s (match by id, see 'workflow schedule list')\n",
                         found.err.c_str());
            return 1;
        }
        const auto removed = remove_workflow_schedule(found.value().id);
        if (!removed.ok) {
            std::fprintf(stderr, "workflow schedule remove: %s\n", removed.err.c_str());
            return 1;
        }
        std::printf("removed %s (%s)\n", found.value().name.c_str(), found.value().id.c_str());
        return 0;
    }

    return usage_workflow();
}

int cmd_workflow(const std::vector<std::string>& args, const CliOptions& opts, const Config& cfg) {
    if (args.empty()) return usage_workflow();
    const std::string& action = args[0];
    if (action == "run") {
        if (opts.due) {
            if (args.size() >= 2) {
                std::fprintf(stderr, "workflow run --due takes no workflow file argument\n");
                return 2;
            }
            return cmd_workflow_run_due(opts, cfg);
        }
        if (args.size() < 2) return usage_workflow();
        return cmd_workflow_run_file(args[1], cfg);
    }
    if (action == "list") return cmd_workflow_list(opts);
    if (action == "show") {
        if (args.size() < 2) return usage_workflow();
        return cmd_workflow_show(args[1], opts);
    }
    if (action == "questions") return cmd_workflow_questions(opts);
    if (action == "approve") return cmd_workflow_approve(args, opts, cfg);
    if (action == "cancel") return cmd_workflow_cancel(args, opts);
    if (action == "schedule") {
        const std::vector<std::string> rest(args.begin() + 1, args.end());
        return cmd_workflow_schedule(rest, opts);
    }
    return usage_workflow();
}

int usage_orchestrate() {
    std::fprintf(stderr, "usage: greencode-cli orchestrate pipeline|fanout <goal...> | list | show <run-id>\n");
    return 2;
}

// Loads persisted runs into a fresh Orchestrator and returns them newest first.
std::vector<OrchestrationRun> load_orchestration_runs(const Config& cfg) {
    Orchestrator orch(cfg, std::make_shared<SessionStore>());
    orch.load_persisted_runs();
    auto runs = orch.list_runs();
    std::sort(runs.begin(), runs.end(), [](const OrchestrationRun& a, const OrchestrationRun& b) {
        return a.created_at > b.created_at;
    });
    return runs;
}

int cmd_orchestrate(const std::vector<std::string>& args, const Config& cfg) {
    if (args.empty()) return usage_orchestrate();
    const std::string& action = args[0];

    if (action == "pipeline" || action == "fanout") {
        std::string goal;
        for (size_t i = 1; i < args.size(); ++i) {
            if (i > 1) goal += " ";
            goal += args[i];
        }
        if (trim_copy(goal).empty()) {
            std::fprintf(stderr, "orchestrate %s: empty goal\n", action.c_str());
            return usage_orchestrate();
        }
        // main.cpp already switched the process cwd to --cwd before dispatch.
        const fs::path cwd = fs::current_path();
        OrchestrationPlan plan;
        if (action == "pipeline") {
            plan = OrchestrationPlan::make_pipeline(cwd, goal, cfg.model, cfg.model, cfg.model);
        } else {
            // Same backend pairing as AppState::launch_fanout_orchestration:
            // available+enabled backends (up to 3), else native twice.
            std::vector<std::pair<std::string, std::string>> pairs;
            for (const auto& b : cfg.backends) {
                if (b.available && b.enabled && pairs.size() < 3) {
                    pairs.push_back({b.name, cfg.model});
                }
            }
            if (pairs.size() < 2) {
                pairs.clear();
                pairs.push_back({"native", cfg.model});
                pairs.push_back({"native", cfg.subagent_model.value_or(cfg.model)});
            }
            plan = OrchestrationPlan::make_fanout(cwd, goal, std::move(pairs));
        }
        Orchestrator orch(cfg, std::make_shared<SessionStore>());
        auto result = orch.run_sync(plan);
        if (!result.ok) {
            std::fprintf(stderr, "orchestrate: %s\n", result.err.c_str());
            return 1;
        }
        const OrchestrationRun& run = result.value();
        std::printf("run %s (%s)\n", run.run_id.c_str(), task_status_to_str(run.status));
        for (const auto& t : run.tasks) {
            std::printf("[%s] %s %s\n", task_status_to_str(t.status), t.role.c_str(), t.title.c_str());
            if (!t.output.empty()) std::printf("%s\n", truncate_text(t.output, 400).c_str());
            if (!t.error.empty()) std::printf("error: %s\n", truncate_text(t.error, 400).c_str());
        }
        return run.status == TaskStatus::Completed ? 0 : 1;
    }

    if (action == "list") {
        auto runs = load_orchestration_runs(cfg);
        if (runs.empty()) {
            std::printf("no orchestration runs\n");
            return 0;
        }
        std::printf("%-10s %-10s %-28s %-40s %5s %s\n", "run", "status", "name", "goal", "tasks", "created");
        for (const auto& r : runs) {
            std::printf("%-10s %-10s %-28s %-40s %5zu %s\n", short_id(r.run_id).c_str(),
                        task_status_to_str(r.status), truncate_text(r.name, 28).c_str(),
                        first_line(r.goal, 40).c_str(), r.tasks.size(),
                        format_timestamp_ms(r.created_at).c_str());
        }
        return 0;
    }

    if (action == "show") {
        if (args.size() < 2) return usage_orchestrate();
        auto runs = load_orchestration_runs(cfg);
        const OrchestrationRun* match = nullptr;
        for (const auto& r : runs) {
            if (r.run_id == args[1]) {
                match = &r;
                break;
            }
        }
        if (!match) {
            bool ambiguous = false;
            for (const auto& r : runs) {
                if (r.run_id.rfind(args[1], 0) != 0) continue;  // prefix match
                if (match) {
                    ambiguous = true;
                    break;
                }
                match = &r;
            }
            if (ambiguous) {
                std::fprintf(stderr, "orchestrate show: '%s' matches several runs\n", args[1].c_str());
                return 1;
            }
        }
        if (!match) {
            std::fprintf(stderr, "orchestrate show: no run matches '%s'\n", args[1].c_str());
            return 1;
        }
        const OrchestrationRun& r = *match;
        std::printf("run:      %s\n", r.run_id.c_str());
        std::printf("name:     %s\n", r.name.c_str());
        std::printf("status:   %s\n", task_status_to_str(r.status));
        std::printf("goal:     %s\n", r.goal.c_str());
        std::printf("repo:     %s\n", r.repo_cwd.string().c_str());
        std::printf("created:  %s\n", format_timestamp_ms(r.created_at).c_str());
        std::printf("finished: %s\n",
                    r.finished_at != 0 ? format_timestamp_ms(r.finished_at).c_str() : "-");
        for (const auto& t : r.tasks) {
            std::printf("[%s] %s %s (model=%s backend=%s)\n", task_status_to_str(t.status), t.role.c_str(),
                        t.title.c_str(), t.model.c_str(), t.backend.c_str());
            if (!t.output.empty()) std::printf("%s\n", truncate_text(t.output, 800).c_str());
            if (!t.error.empty()) std::printf("error: %s\n", truncate_text(t.error, 800).c_str());
        }
        return 0;
    }

    return usage_orchestrate();
}

int cmd_update(const Config& cfg) {
    std::printf("greencode-cli %s (%s)\n", GREENCODE_VERSION, GREENCODE_BUILD_COMMIT);
    std::printf("update repo: %s\n", cfg.update_repo.value_or("sdaniger/GreenCode").c_str());
    std::printf("config: %s\n", Config::config_path().string().c_str());
    std::printf("report only; set update_repo in config.toml or GREENCODE_UPDATE_REPO to change the source\n");
    return 0;
}

}  // namespace

int run_subcommand(const CliOptions& opts, const Config& cfg) {
    if (opts.subcommand == "auth") return cmd_auth(opts.sub_args, cfg);
    if (opts.subcommand == "thread") return cmd_thread(opts.sub_args, opts, cfg);
    if (opts.subcommand == "config") return cmd_config(opts.sub_args);
    if (opts.subcommand == "guest-link") return cmd_guest_link(opts.sub_args, opts);
    if (opts.subcommand == "triage") return cmd_triage(opts.sub_args, opts, cfg);
    if (opts.subcommand == "workflow") return cmd_workflow(opts.sub_args, opts, cfg);
    if (opts.subcommand == "orchestrate") return cmd_orchestrate(opts.sub_args, cfg);
    if (opts.subcommand == "update") return cmd_update(cfg);
    std::fprintf(stderr, "greencode-cli: unknown subcommand '%s'\n", opts.subcommand.c_str());
    return 2;
}

}  // namespace greencode::cli
