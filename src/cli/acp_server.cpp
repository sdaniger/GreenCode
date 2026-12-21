#include "internal.hpp"

#include <chrono>
#include <cstdio>

namespace greencode::cli {
namespace {

struct AcpSessionState {
    std::unique_ptr<AgentSession> session;
    std::string model;
    bool turn_active = false;
    bool turn_done = false;
};

struct PendingPrompt {
    Json rpc_id;
    std::string session_id;
    bool cancelled = false;
    bool had_error = false;
    std::string error_text;
    int idle_polls = 0;
};

struct PendingPermission {
    std::shared_ptr<std::promise<Decision>> promise;
    std::string session_id;
    std::chrono::steady_clock::time_point deadline;
};

struct AcpServer {
    Config cfg;
    PermissionMode mode = PermissionMode::Ask;
    std::filesystem::path cwd;
    std::shared_ptr<SessionStore> store;
    std::map<std::string, AcpSessionState> sessions;
    std::map<std::string, PendingPrompt> pendings;        // key: session id
    std::map<std::string, PendingPermission> permissions;  // key: our request id
    uint64_t next_request_id = 0;
};

std::string acp_tool_kind(const std::string& name) {
    if (name == "read" || name == "ls") return "read";
    if (name == "write" || name == "edit") return "edit";
    if (name == "glob" || name == "grep") return "search";
    if (name == "bash" || name == "shell" || name == "execute") return "execute";
    return "other";
}

std::string tool_title(const Event& ev) {
    std::string summary = summarize_tool_input(ev.input);
    if (summary.empty()) summary = ev.text;
    std::string title = ev.name;
    if (!summary.empty()) title += ": " + truncate_text(summary, 80);
    return title;
}

void emit_text_chunk(const std::string& session_id, const std::string& text) {
    rpc_send_notify("session/update", json_obj({
        {"sessionId", session_id},
        {"update", json_obj({
            {"sessionUpdate", "agent_message_chunk"},
            {"content", json_obj({{"type", "text"}, {"text", text}})}
        })}
    }));
}

void emit_thought_chunk(const std::string& session_id, const std::string& text) {
    rpc_send_notify("session/update", json_obj({
        {"sessionId", session_id},
        {"update", json_obj({
            {"sessionUpdate", "agent_thought_chunk"},
            {"content", json_obj({{"type", "text"}, {"text", text}})}
        })}
    }));
}

void emit_tool_call(const std::string& session_id, const Event& ev) {
    rpc_send_notify("session/update", json_obj({
        {"sessionId", session_id},
        {"update", json_obj({
            {"sessionUpdate", "tool_call"},
            {"toolCallId", ev.id},
            {"title", tool_title(ev)},
            {"kind", acp_tool_kind(ev.name)},
            {"status", "in_progress"},
            {"rawInput", ev.input}
        })}
    }));
}

void emit_tool_update(const std::string& session_id, const std::string& tool_call_id, const std::string& status,
                      const std::string& text) {
    Json update = json_obj({
        {"sessionUpdate", "tool_call_update"},
        {"toolCallId", tool_call_id},
        {"status", status}
    });
    if (!text.empty()) {
        update["content"] = json_arr({json_obj({
            {"type", "content"},
            {"content", json_obj({{"type", "text"}, {"text", text}})}
        })});
    }
    rpc_send_notify("session/update", json_obj({{"sessionId", session_id}, {"update", update}}));
}

void handle_permission_request(AcpServer& srv, const std::string& session_id, const Event& ev) {
    emit_tool_update(session_id, ev.id, "waiting", "");
    std::string req_id = "gc-" + std::to_string(++srv.next_request_id);
    Json params = json_obj({
        {"sessionId", session_id},
        {"toolCall", json_obj({
            {"toolCallId", ev.id},
            {"title", tool_title(ev)},
            {"kind", acp_tool_kind(ev.name)},
            {"status", "waiting"},
            {"rawInput", ev.input}
        })},
        {"options", json_arr({
            json_obj({{"optionId", "allow-once"}, {"name", "Allow"}, {"kind", "allow_once"}}),
            json_obj({{"optionId", "allow-always"}, {"name", "Always allow"}, {"kind", "allow_always"}}),
            json_obj({{"optionId", "reject-once"}, {"name", "Deny"}, {"kind", "reject_once"}})
        })}
    });
    rpc_send(json_obj({{"jsonrpc", "2.0"}, {"id", req_id}, {"method", "session/request_permission"}, {"params", params}}));
    PendingPermission pp;
    pp.promise = ev.permission_reply;
    pp.session_id = session_id;
    pp.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    srv.permissions[req_id] = std::move(pp);
}

void handle_session_event(AcpServer& srv, const std::string& session_id, AcpSessionState& st, const Event& ev) {
    switch (ev.kind) {
        case Event::Kind::TextDelta:
            emit_text_chunk(session_id, ev.text);
            break;
        case Event::Kind::ThinkingDelta:
            emit_thought_chunk(session_id, ev.text);
            break;
        case Event::Kind::ToolStart:
            emit_tool_call(session_id, ev);
            break;
        case Event::Kind::ToolEnd:
            emit_tool_update(session_id, ev.id, ev.is_error ? "failed" : "completed", ev.text);
            break;
        case Event::Kind::PermissionRequest:
            handle_permission_request(srv, session_id, ev);
            break;
        case Event::Kind::Error: {
            auto it = srv.pendings.find(session_id);
            if (it != srv.pendings.end()) {
                it->second.had_error = true;
                it->second.error_text = ev.text;
            }
            break;
        }
        case Event::Kind::Done:
            st.turn_done = true;
            st.turn_active = false;
            break;
        case Event::Kind::UsageUpdate:
        case Event::Kind::UsageAux:
        case Event::Kind::PlanUpdate:  // desktop-only live plan
        case Event::Kind::SubagentUpdate:  // desktop-only live subagent card
        case Event::Kind::Notify:
        case Event::Kind::CommandResult:
        case Event::Kind::SessionSwitch:
        case Event::Kind::UserMessageCommitted:
            break;
        case Event::Kind::QuestionRequest:
            if (ev.question_reply) {
                try {
                    ev.question_reply->set_value("");
                } catch (const std::future_error&) {}
            }
            break;
    }
}

// Answers our session/request_permission request. Parsing is defensive: the
// outcome shape has varied across ACP versions, so unknown shapes deny.
void handle_permission_response(AcpServer& srv, const Json& id, const Json& msg) {
    std::string key = id.is_string() ? id.as_string() : id.dump();
    auto it = srv.permissions.find(key);
    if (it == srv.permissions.end()) return;
    Decision d = Decision::Deny;
    if (msg.contains("result")) {
        const Json& result = msg["result"];
        const Json& outcome = result["outcome"];
        std::string outcome_id = outcome.get_str("outcomeId");
        if (outcome_id.empty()) outcome_id = outcome.get_str("outcome");
        std::string option = outcome.get_str("optionId");
        if (option.empty()) option = result.get_str("optionId");
        if (outcome_id.find("cancel") == std::string::npos) {
            if (option == "allow-once" || option == "allow_once") d = Decision::Allow;
            else if (option == "allow-always" || option == "allow_always") d = Decision::Always;
        }
    }
    if (it->second.promise) it->second.promise->set_value(d);
    srv.permissions.erase(it);
}

void cancel_session(AcpServer& srv, const Json& params) {
    std::string sid = params.get_str("sessionId");
    auto it = srv.sessions.find(sid);
    if (it != srv.sessions.end() && it->second.session) it->second.session->cancel();
    auto pit = srv.pendings.find(sid);
    if (pit != srv.pendings.end()) pit->second.cancelled = true;
}

void handle_message(AcpServer& srv, const std::string& line) {
    auto parsed = Json::parse(line);
    if (!parsed.has_value()) {
        rpc_send_error(Json(), -32700, "parse error");
        return;
    }
    const Json& msg = *parsed;
    if (!msg.is_object()) return;
    std::string method = msg.get_str("method");
    bool has_id = msg.contains("id");
    Json id = msg["id"];

    if (method.empty()) {
        if (has_id) handle_permission_response(srv, id, msg);
        return;
    }
    const Json& params = msg["params"];

    if (!has_id) {
        if (method == "session/cancel") cancel_session(srv, params);
        return;  // other notifications need no reply
    }

    if (method == "initialize") {
        std::string proto = params.get_str("protocolVersion", "1");
        rpc_send_response(id, json_obj({
            {"protocolVersion", proto},
            {"agentCapabilities", json_obj({
                {"loadSession", true},
                {"promptCapabilities", json_obj({{"image", false}, {"audio", false}, {"embeddedContext", false}})}
            })},
            {"authMethods", Json::array()},
            {"agentInfo", json_obj({{"name", "greencode-cli"}, {"version", GREENCODE_VERSION}})}
        }));
        return;
    }
    if (method == "ping") {
        rpc_send_response(id, Json::object());
        return;
    }
    if (method == "session/new") {
        std::string cwd_str = params.get_str("cwd");
        std::filesystem::path cwd = srv.cwd;
        if (!cwd_str.empty()) {
            std::error_code ec;
            std::filesystem::path p(cwd_str);
            if (std::filesystem::is_directory(p, ec)) cwd = p;
        }
        SessionMeta meta = SessionMeta::create_new(cwd, srv.cfg.model, "native");
        meta.mode = srv.mode;
        auto saved = srv.store->save_meta(meta);
        if (!saved.ok) {
            rpc_send_error(id, -32000, saved.err);
            return;
        }
        auto session = std::make_unique<AgentSession>(srv.cfg, meta, srv.store);
        session->set_mode(srv.mode);
        AcpSessionState st;
        st.session = std::move(session);
        st.model = srv.cfg.model;
        srv.sessions[meta.id] = std::move(st);
        rpc_send_response(id, json_obj({{"sessionId", meta.id}}));
        return;
    }
    if (method == "session/load") {
        std::string sid = params.get_str("sessionId");
        auto meta = srv.store->load_meta(sid);
        if (!meta.ok) {
            rpc_send_error(id, -32001, "session not found: " + sid);
            return;
        }
        auto session = std::make_unique<AgentSession>(srv.cfg, meta.value(), srv.store);
        session->set_mode(srv.mode);
        AcpSessionState st;
        st.session = std::move(session);
        st.model = meta.value().model;
        srv.sessions[sid] = std::move(st);
        rpc_send_response(id, Json());
        return;
    }
    if (method == "session/prompt") {
        std::string sid = params.get_str("sessionId");
        auto it = srv.sessions.find(sid);
        if (it == srv.sessions.end() || !it->second.session) {
            rpc_send_error(id, -32001, "unknown session: " + sid);
            return;
        }
        if (srv.pendings.find(sid) != srv.pendings.end()) {
            rpc_send_error(id, -32000, "session busy");
            return;
        }
        std::string text;
        const Json& prompt = params["prompt"];
        if (prompt.is_array()) {
            for (const auto& part : prompt.as_array()) {
                if (part.get_str("type") == "text") text += part.get_str("text");
            }
        } else if (prompt.is_string()) {
            text = prompt.as_string();
        }
        if (trim_copy(text).empty()) {
            rpc_send_error(id, -32602, "empty prompt");
            return;
        }
        auto res = it->second.session->send_prompt(text);
        if (!res.ok) {
            rpc_send_error(id, -32000, res.err);
            return;
        }
        PendingPrompt p;
        p.rpc_id = id;
        p.session_id = sid;
        srv.pendings[sid] = std::move(p);
        it->second.turn_active = true;
        it->second.turn_done = false;
        return;
    }
    if (method == "session/cancel") {
        cancel_session(srv, params);
        rpc_send_response(id, Json::object());
        return;
    }
    rpc_send_error(id, -32601, "method not found: " + method);
}

void drain_events(AcpServer& srv) {
    for (auto& entry : srv.sessions) {
        if (!entry.second.session) continue;
        for (const auto& ev : entry.second.session->events().drain()) {
            handle_session_event(srv, entry.first, entry.second, ev);
        }
    }
}

void expire_permissions(AcpServer& srv) {
    auto now = std::chrono::steady_clock::now();
    for (auto it = srv.permissions.begin(); it != srv.permissions.end();) {
        if (now >= it->second.deadline) {
            if (it->second.promise) it->second.promise->set_value(Decision::Deny);
            it = srv.permissions.erase(it);
        } else {
            ++it;
        }
    }
}

void check_pending_completions(AcpServer& srv) {
    for (auto it = srv.pendings.begin(); it != srv.pendings.end();) {
        const std::string sid = it->first;
        auto sit = srv.sessions.find(sid);
        bool done = false;
        if (sit == srv.sessions.end() || !sit->second.session) {
            done = true;
        } else if (sit->second.turn_done) {
            done = true;
        } else if (!sit->second.session->is_running()) {
            if (++it->second.idle_polls >= 4) done = true;  // grace period, as in headless
        } else {
            it->second.idle_polls = 0;
        }
        if (!done) {
            ++it;
            continue;
        }
        if (sit != srv.sessions.end() && sit->second.session) {
            for (const auto& ev : sit->second.session->events().drain()) {
                handle_session_event(srv, sid, sit->second, ev);
            }
        }
        PendingPrompt p = std::move(it->second);
        it = srv.pendings.erase(it);
        if (p.had_error) {
            rpc_send_error(p.rpc_id, -32000, p.error_text.empty() ? "turn failed" : p.error_text);
        } else {
            rpc_send_response(p.rpc_id, json_obj({{"stopReason", p.cancelled ? "cancelled" : "end_turn"}}));
        }
    }
}

}  // namespace

int run_acp_server(const CliOptions& opts, const Config& cfg) {
    AcpServer srv;
    srv.cfg = cfg;
    srv.mode = opts.mode.value_or(cfg.mode);
    if (!opts.mode.has_value() && srv.mode == PermissionMode::Full) {
        // Over ACP a "full" mode defaults to "ask" unless explicitly requested.
        srv.mode = PermissionMode::Ask;
    }
    srv.cfg.mode = srv.mode;
    srv.cwd = opts.cwd.empty() ? std::filesystem::current_path() : opts.cwd;
    srv.store = std::make_shared<SessionStore>();

    StdinLines lines;
    while (true) {
        expire_permissions(srv);
        drain_events(srv);
        check_pending_completions(srv);

        std::string line;
        if (srv.pendings.empty()) {
            if (!lines.read_line(line)) break;  // EOF: client disconnected
            handle_message(srv, line);
        } else {
            if (lines.try_read_line(line, 30)) {
                handle_message(srv, line);
            } else if (lines.eof()) {
                for (auto& entry : srv.pendings) {
                    auto sit = srv.sessions.find(entry.first);
                    if (sit != srv.sessions.end() && sit->second.session) {
                        sit->second.session->cancel();
                        sit->second.session->wait_idle();
                    }
                }
                break;
            }
        }
    }
    for (auto& entry : srv.sessions) {
        if (entry.second.session) {
            if (entry.second.session->is_running()) entry.second.session->cancel();
            entry.second.session->wait_idle();
        }
    }
    return 0;
}

}  // namespace greencode::cli
