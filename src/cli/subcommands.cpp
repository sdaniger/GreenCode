#include "internal.hpp"

#include <cstdio>
#include <iostream>
#include <thread>

#include <termios.h>

namespace greencode::cli {
namespace {

int usage_auth() {
    std::fprintf(stderr, "usage: greencode-cli auth list|ls | import | login <provider> [--key <k>] | logout <provider>\n");
    return 2;
}

int usage_thread() {
    std::fprintf(stderr, "usage: greencode-cli thread list [--json] | show <id> [--json] | fork <id> | delete <id>\n");
    return 2;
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

int cmd_thread(const std::vector<std::string>& args) {
    if (args.empty()) return usage_thread();
    SessionStore store;
    const std::string& action = args[0];
    bool json = false;
    std::vector<std::string> rest;
    for (size_t i = 1; i < args.size(); i++) {
        if (args[i] == "--json") json = true;
        else rest.push_back(args[i]);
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
        auto rec = store.load_full(rest[0]);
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
        auto forked = store.fork_session(rest[0]);
        if (!forked.ok) {
            std::fprintf(stderr, "thread fork: %s\n", forked.err.c_str());
            return 1;
        }
        std::printf("%s\n", forked.value().id.c_str());
        return 0;
    }
    if (action == "delete") {
        if (rest.empty()) return usage_thread();
        auto res = store.delete_session(rest[0]);
        if (!res.ok) {
            std::fprintf(stderr, "thread delete: %s\n", res.err.c_str());
            return 1;
        }
        std::printf("deleted %s\n", rest[0].c_str());
        return 0;
    }
    return usage_thread();
}

int cmd_workflow(const std::vector<std::string>& args, const Config& cfg) {
    if (args.size() < 2 || args[0] != "run") {
        std::fprintf(stderr, "usage: greencode-cli workflow run <file.json|toml>\n");
        return 2;
    }
    auto wf = load_workflow_file(args[1]);
    if (!wf.ok) {
        std::fprintf(stderr, "workflow: %s\n", wf.err.c_str());
        return 1;
    }
    EventQueue queue;
    std::atomic<bool> stop{false};
    std::thread drainer([&] {
        Event ev;
        while (!stop.load()) {
            if (queue.wait_pop(ev, 50)) log_event_stderr(ev, true);
        }
    });
    auto results = run_workflow(wf.value(), cfg, &queue, nullptr);
    stop.store(true);
    drainer.join();
    if (!results.ok) {
        std::fprintf(stderr, "workflow failed: %s\n", results.err.c_str());
        return 1;
    }
    for (const auto& entry : results.value()) {
        std::printf("== %s ==\n%s\n", entry.first.c_str(), entry.second.c_str());
    }
    return 0;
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
    if (opts.subcommand == "thread") return cmd_thread(opts.sub_args);
    if (opts.subcommand == "workflow") return cmd_workflow(opts.sub_args, cfg);
    if (opts.subcommand == "update") return cmd_update(cfg);
    std::fprintf(stderr, "greencode-cli: unknown subcommand '%s'\n", opts.subcommand.c_str());
    return 2;
}

}  // namespace greencode::cli
