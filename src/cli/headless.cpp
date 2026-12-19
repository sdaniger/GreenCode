#include "internal.hpp"

#include <cstdio>
#include <iostream>

namespace greencode::cli {
namespace {

struct TurnStats {
    bool wrote_text = false;
    bool had_error = false;
    std::string error_text;
    Usage usage;
    // Set when the turn emitted SessionSwitch: line mode swaps the session
    // before reading the next stdin line (single-turn mode ignores it).
    std::optional<std::string> switch_to;
};

void emit_json_event(const Event& ev, const std::string& decision) {
    Json j;
    switch (ev.kind) {
        case Event::Kind::TextDelta:
            j = json_obj({{"type", "text"}, {"text", ev.text}});
            break;
        case Event::Kind::ThinkingDelta:
            j = json_obj({{"type", "thinking"}, {"text", ev.text}});
            break;
        case Event::Kind::ToolStart:
            j = json_obj({{"type", "tool_start"}, {"id", ev.id}, {"name", ev.name}, {"input", ev.input}});
            break;
        case Event::Kind::ToolEnd:
            j = json_obj({{"type", "tool_end"},
                          {"id", ev.id},
                          {"name", ev.name},
                          {"is_error", ev.is_error},
                          {"output", ev.text}});
            break;
        case Event::Kind::PermissionRequest:
            j = json_obj({{"type", "permission"},
                          {"id", ev.id},
                          {"name", ev.name},
                          {"summary", ev.text},
                          {"decision", decision}});
            break;
        case Event::Kind::UsageUpdate:
            j = json_obj({{"type", "usage"},
                          {"input", static_cast<int64_t>(ev.usage.input)},
                          {"output", static_cast<int64_t>(ev.usage.output)},
                          {"cache_read", static_cast<int64_t>(ev.usage.cache_read)},
                          {"cache_write", static_cast<int64_t>(ev.usage.cache_write)}});
            break;
        case Event::Kind::UsageAux:
            return;
        case Event::Kind::Notify:
            j = json_obj({{"type", "notify"}, {"text", ev.text}});
            break;
        case Event::Kind::Error:
            j = json_obj({{"type", "error"}, {"message", ev.text}});
            break;
        case Event::Kind::UserMessageCommitted:
            j = json_obj({{"type", "user"}, {"text", ev.text}});
            break;
        case Event::Kind::Done:
            j = json_obj({{"type", "done"}});
            if (!ev.text.empty()) {
                j["text"] = ev.text;
                j["cancelled"] = ev.text == "cancelled";
            }
            break;
        case Event::Kind::CommandResult:
            j = json_obj({{"type", "command"}, {"text", ev.text}});
            break;
        case Event::Kind::SessionSwitch:
            j = json_obj({{"type", "session_switch"}, {"id", ev.id}, {"text", ev.text}});
            break;
    }
    if (ev.name == "model_handoff" && j.is_object()) {
        // Keep the existing event `type` values while exposing machine-readable
        // handoff status/budget/transfer details to headless callers.
        j["name"] = ev.name;
        j["input"] = ev.input;
        j["status"] = ev.input.get_str("status");
    }
    rpc_send(j);
}

Decision decide_permission(const Config& cfg, const Event& ev) {
    if (cfg.mode == PermissionMode::Full) return Decision::Allow;
    if (!stdin_is_tty()) return Decision::Deny;  // no terminal to ask: auto-deny
    std::string summary = ev.text;
    if (summary.empty()) summary = summarize_tool_input(ev.input);
    std::string hint = summary.empty() ? "" : " (" + truncate_text(summary, 80) + ")";
    std::fprintf(stderr, "permit tool '%s'%s? [a] allow / [A] always / [d] deny: ", ev.name.c_str(), hint.c_str());
    std::fflush(stderr);
    std::string line;
    if (!std::getline(std::cin, line)) return Decision::Deny;
    line = trim_copy(line);
    if (line == "a" || line == "allow" || line == "y" || line == "yes") return Decision::Allow;
    if (line == "A" || line == "always") return Decision::Always;
    return Decision::Deny;
}

void handle_event(const CliOptions& opts, const Config& cfg, const Event& ev, TurnStats& st) {
    switch (ev.kind) {
        case Event::Kind::TextDelta:
            if (opts.json) {
                emit_json_event(ev, "");
            } else {
                std::fwrite(ev.text.data(), 1, ev.text.size(), stdout);
                std::fflush(stdout);
                st.wrote_text = true;
            }
            break;
        case Event::Kind::ThinkingDelta:
            if (opts.json) emit_json_event(ev, "");
            else log_event_stderr(ev, true);
            break;
        case Event::Kind::ToolStart:
        case Event::Kind::ToolEnd:
        case Event::Kind::Notify:
            if (opts.json) emit_json_event(ev, "");
            log_event_stderr(ev, false);
            break;
        case Event::Kind::CommandResult:
            if (opts.json) {
                emit_json_event(ev, "");
            } else {
                // Slash-command output is the point of the invocation: stdout.
                std::fprintf(stdout, "%s\n", ev.text.c_str());
            }
            break;
        case Event::Kind::SessionSwitch:
            // The store operation already happened in the core. Line mode
            // records the target so the next stdin line runs on the new
            // session; single-turn mode just prints the confirmation.
            st.switch_to = ev.id;
            if (opts.json) {
                emit_json_event(ev, "");
            } else if (!ev.text.empty()) {
                std::fprintf(stdout, "%s\n", ev.text.c_str());
            }
            break;
        case Event::Kind::Error:
            if (opts.json) emit_json_event(ev, "");
            log_event_stderr(ev, false);
            st.had_error = true;
            st.error_text = ev.text;
            break;
        case Event::Kind::PermissionRequest: {
            Decision d = decide_permission(cfg, ev);
            if (opts.json) emit_json_event(ev, decision_str(d));
            else std::fprintf(stderr, "permission: %s -> %s\n", ev.name.c_str(), decision_str(d));
            if (ev.permission_reply) ev.permission_reply->set_value(d);
            break;
        }
        case Event::Kind::UsageUpdate:
            st.usage = ev.usage;
            if (opts.json) emit_json_event(ev, "");
            break;
        case Event::Kind::UsageAux:
            if (opts.json) emit_json_event(ev, "");
            break;
        case Event::Kind::UserMessageCommitted:
            if (opts.json) emit_json_event(ev, "");
            break;
        case Event::Kind::Done:
            if (opts.json) emit_json_event(ev, "");
            break;
    }
}

int run_turn(AgentSession& session, const std::string& prompt, const CliOptions& opts, const Config& cfg,
             TurnStats& st) {
    auto res = session.send_prompt(prompt);
    if (!res.ok) {
        std::fprintf(stderr, "greencode-cli: %s\n", res.err.c_str());
        if (opts.json) rpc_send(json_obj({{"type", "error"}, {"message", res.err}}));
        return 1;
    }
    bool done = false;
    int idle_polls = 0;
    while (!done) {
        Event ev;
        if (session.events().wait_pop(ev, 50)) {
            idle_polls = 0;
            handle_event(opts, cfg, ev, st);
            if (ev.kind == Event::Kind::Done) done = true;
            continue;
        }
        if (!session.is_running()) {
            // Grace period so a worker that has not started yet is not mistaken
            // for a finished turn.
            if (++idle_polls >= 4) {
                for (const auto& rest : session.events().drain()) {
                    handle_event(opts, cfg, rest, st);
                    if (rest.kind == Event::Kind::Done) done = true;
                }
                done = true;
            }
        } else {
            idle_polls = 0;
        }
    }
    session.wait_idle();
    return st.had_error ? 1 : 0;
}

}  // namespace

int run_headless(const CliOptions& opts, const Config& cfg) {
    std::vector<std::string> prompts;
    bool line_mode = opts.text && !opts.prompt.has_value();

    if (opts.prompt.has_value() && *opts.prompt != "-") {
        prompts.push_back(*opts.prompt);
    } else if (opts.prompt.has_value()) {
        std::string all = read_all_stdin();
        while (!all.empty() && (all.back() == '\n' || all.back() == '\r')) all.pop_back();
        if (!all.empty()) prompts.push_back(all);
    } else if (!line_mode && !stdin_is_tty()) {
        std::string all = read_all_stdin();
        while (!all.empty() && (all.back() == '\n' || all.back() == '\r')) all.pop_back();
        if (!all.empty()) prompts.push_back(all);
    }

    if (!line_mode && prompts.empty()) {
        std::fprintf(stderr,
                     "greencode-cli: no prompt given (use -p <text>, pipe a prompt on stdin, or run without flags "
                     "for the TUI)\n");
        return 2;
    }

    auto store = std::make_shared<SessionStore>();
    auto meta = resolve_session_meta(opts, cfg, *store);
    if (!meta.ok) {
        std::fprintf(stderr, "greencode-cli: %s\n", meta.err.c_str());
        return 1;
    }

    auto session = std::make_unique<AgentSession>(cfg, meta.value(), store);
    std::string current_id = meta.value().id;
    // No set_mode here: the AgentSession constructor already resolves the mode
    // (a resumed thread keeps its own persisted mode; a new thread inherits
    // the configured one), so overriding with cfg.mode would clobber it.

    int rc = 0;
    if (line_mode) {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (trim_copy(line).empty()) continue;
            TurnStats st;
            rc = run_turn(*session, line, opts, cfg, st);
            if (!opts.json && st.wrote_text) std::fputc('\n', stdout);
            if (rc == 0 && st.switch_to.has_value() && *st.switch_to != current_id) {
                // /fork or /resume mid-stream: subsequent lines belong to the
                // new session, so swap the AgentSession before reading on.
                auto switched = store->load_meta(*st.switch_to);
                if (switched.ok) {
                    session = std::make_unique<AgentSession>(cfg, switched.value(), store);
                    current_id = switched.value().id;
                } else {
                    std::fprintf(stderr, "greencode-cli: cannot switch to session %s: %s\n",
                                 st.switch_to->c_str(), switched.err.c_str());
                }
            }
            if (rc != 0) break;
        }
    } else {
        TurnStats st;
        rc = run_turn(*session, prompts.front(), opts, cfg, st);
        if (!opts.json && st.wrote_text) std::fputc('\n', stdout);
    }
    std::fflush(stdout);
    return rc;
}

}  // namespace greencode::cli
