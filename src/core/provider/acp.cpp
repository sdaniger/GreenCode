#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "greencode/core/provider.hpp"
#include "internal.hpp"

namespace greencode::provider::detail {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// POSIX pipe helpers
// ---------------------------------------------------------------------------

struct PipePair {
    int read_fd = -1;
    int write_fd = -1;

    bool open() {
        int fds[2];
        if (pipe(fds) != 0) return false;
        read_fd = fds[0];
        write_fd = fds[1];
        // Other children spawned meanwhile must not inherit these ends (dup2 clears the flag).
        fcntl(read_fd, F_SETFD, FD_CLOEXEC);
        fcntl(write_fd, F_SETFD, FD_CLOEXEC);
        return true;
    }

    void close_read() {
        if (read_fd >= 0) { close(read_fd); read_fd = -1; }
    }
    void close_write() {
        if (write_fd >= 0) { close(write_fd); write_fd = -1; }
    }
    ~PipePair() {
        close_read();
        close_write();
    }
};

bool write_all(int fd, std::string_view data) {
    // An agent that stops reading must not hold the write lock (and the UI) forever.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (std::chrono::steady_clock::now() >= deadline) return false;
                pollfd pfd{fd, POLLOUT, 0};
                if (poll(&pfd, 1, 100) > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                continue;
            }
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

// ---------------------------------------------------------------------------
// JSON-RPC 2.0 message framing (newline-delimited)
// ---------------------------------------------------------------------------

std::string make_jsonrpc_request(int64_t id, std::string_view method, const Json& params) {
    Json req = Json::object();
    req["jsonrpc"] = "2.0";
    req["id"] = id;
    req["method"] = std::string(method);
    req["params"] = params;
    return req.dump() + "\n";
}

std::string make_jsonrpc_notification(std::string_view method, const Json& params) {
    Json req = Json::object();
    req["jsonrpc"] = "2.0";
    req["method"] = std::string(method);
    req["params"] = params;
    return req.dump() + "\n";
}

// Reply to a request from the agent; `id` is echoed as sent (agents use strings or numbers).
std::string make_jsonrpc_reply(const Json& id, const char* key, Json value) {
    Json msg = Json::object();
    msg["jsonrpc"] = "2.0";
    msg["id"] = id;
    msg[key] = std::move(value);
    return msg.dump() + "\n";
}

std::string error_message(const Json& error) {
    std::string m = error.get_str("message");
    return m.empty() ? error.dump() : m;
}

// Models a session result advertises: the ACP "model" config option, or the older
// `models.availableModels` (selected with session/set_model, signalled by an empty config_id).
struct SessionModels {
    std::vector<std::string> ids;
    std::map<std::string, std::string> labels;
    std::string current;
    std::string config_id;
};

SessionModels session_models(const Json& result) {
    SessionModels out;
    for (const Json& opt : result["configOptions"].as_array()) {
        if (opt.get_str("category") != "model" && opt.get_str("id") != "model") continue;
        out.config_id = opt.get_str("id");
        out.current = opt.get_str("currentValue");
        for (const Json& o : opt["options"].as_array()) {
            if (!o.contains("options")) {
                const std::string v = o.get_str("value");
                const std::string n = o.get_str("name");
                out.ids.push_back(v);
                if (!v.empty() && !n.empty()) out.labels[v] = n;
                continue;
            }
            for (const Json& g : o["options"].as_array()) {
                const std::string v = g.get_str("value");
                const std::string n = g.get_str("name");
                out.ids.push_back(v);
                if (!v.empty() && !n.empty()) out.labels[v] = n;
            }
        }
        return out;
    }
    const Json& legacy = result["models"];
    out.current = legacy.get_str("currentModelId");
    for (const Json& m : legacy["availableModels"].as_array()) {
        const std::string id = m.get_str("modelId");
        const std::string n = m.get_str("name");
        out.ids.push_back(id);
        if (!id.empty() && !n.empty()) out.labels[id] = n;
    }
    return out;
}

bool supports_antigravity_live_steer(const Json& init_result) {
    const Json& info = init_result["agentInfo"];
    if (!info.is_object()) return false;
    std::string nm = info.get_str("name");
    std::transform(nm.begin(), nm.end(), nm.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (nm.find("antigravity") == std::string::npos && nm != "agy" &&
        nm.find(" agy") == std::string::npos && nm.find("agy ") == std::string::npos) {
        return false;
    }
    std::string ver = info.get_str("version");
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V')) ver.erase(0, 1);
    const size_t d1 = ver.find('.');
    if (d1 == std::string::npos) return false;
    const size_t d2 = ver.find('.', d1 + 1);
    if (d2 == std::string::npos) return false;
    auto parse_num = [](std::string_view s) -> int {
        if (s.empty()) return -1;
        int v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return -1;
            v = v * 10 + (c - '0');
        }
        return v;
    };
    const int major = parse_num(std::string_view(ver).substr(0, d1));
    const int minor = parse_num(std::string_view(ver).substr(d1 + 1, d2 - d1 - 1));
    return major > 1 || (major == 1 && minor >= 5);
}

bool is_standard_permission_kind(std::string_view kind) {
    return kind == "allow_once" || kind == "allow_always" ||
           kind == "reject_once" || kind == "reject_always";
}

std::vector<std::pair<std::string, std::string>> extract_elicitation_options(const Json& prop) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!prop.is_object()) return out;
    const std::string ptype = prop.get_str("type");
    if (ptype == "string") {
        if (prop["oneOf"].is_array()) {
            for (const Json& opt : prop["oneOf"].as_array()) {
                if (!opt.is_object()) continue;
                const std::string val = opt.get_str("const");
                if (val.empty()) continue;
                const std::string title = opt.get_str("title");
                out.emplace_back(title.empty() ? val : title, val);
            }
        } else if (prop["enum"].is_array()) {
            for (const Json& v : prop["enum"].as_array()) {
                if (v.is_string() && !v.as_string().empty()) out.emplace_back(v.as_string(), v.as_string());
            }
        }
    } else if (ptype == "array" && prop["items"].is_object()) {
        const Json& items = prop["items"];
        if (items["enum"].is_array()) {
            for (const Json& v : items["enum"].as_array()) {
                if (v.is_string() && !v.as_string().empty()) out.emplace_back(v.as_string(), v.as_string());
            }
        } else if (items["anyOf"].is_array()) {
            for (const Json& opt : items["anyOf"].as_array()) {
                if (!opt.is_object()) continue;
                const std::string val = opt.get_str("const");
                if (val.empty()) continue;
                const std::string title = opt.get_str("title");
                out.emplace_back(title.empty() ? val : title, val);
            }
        }
    } else if (ptype == "boolean") {
        out.emplace_back("Yes", "true");
        out.emplace_back("No", "false");
    }
    return out;
}

// Session modes, same two shapes: the "mode" config option or the older `modes` (session/set_mode).
struct SessionModes {
    std::vector<std::string> ids;
    std::string current;
    std::string config_id;
};

SessionModes session_modes(const Json& result) {
    SessionModes out;
    for (const Json& opt : result["configOptions"].as_array()) {
        if (opt.get_str("category") != "mode" && opt.get_str("id") != "mode") continue;
        out.config_id = opt.get_str("id");
        out.current = opt.get_str("currentValue");
        for (const Json& o : opt["options"].as_array()) out.ids.push_back(o.get_str("value"));
        return out;
    }
    const Json& legacy = result["modes"];
    out.current = legacy.get_str("currentModeId");
    for (const Json& m : legacy["availableModes"].as_array()) out.ids.push_back(m.get_str("id"));
    return out;
}

// The "thought_level" config option (reasoning effort). config_id is empty when the agent has none.
struct SessionEffort {
    std::vector<std::string> ids;
    std::string current;
    std::string config_id;
};

SessionEffort session_effort(const Json& result) {
    SessionEffort out;
    for (const Json& opt : result["configOptions"].as_array()) {
        if (opt.get_str("category") != "thought_level") continue;
        out.config_id = opt.get_str("id");
        out.current = opt.get_str("currentValue");
        for (const Json& o : opt["options"].as_array()) out.ids.push_back(o.get_str("value"));
        break;
    }
    return out;
}

bool same_id(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

// First advertised mode matching a preference, in preference order.
std::string pick_mode(const std::vector<std::string>& ids, std::initializer_list<std::string_view> prefs) {
    for (std::string_view p : prefs)
        for (const std::string& id : ids)
            if (same_id(id, p)) return id;
    return {};
}

// Tool kinds that cannot change anything; the rest are refused in Plan / Read-only.
bool read_only_kind(std::string_view kind) {
    return kind == "read" || kind == "search" || kind == "think" || kind == "fetch";
}

// The agent's option for a decision (matched by ACP option kind); "" when it offers none.
std::string option_for(const Json& options, Decision d) {
    static constexpr std::string_view kAllow[] = {"allow_once", "allow_always"};
    static constexpr std::string_view kAlways[] = {"allow_always", "allow_once"};
    static constexpr std::string_view kReject[] = {"reject_once", "reject_always"};
    const std::string_view* kinds = d == Decision::Deny ? kReject : d == Decision::Always ? kAlways : kAllow;
    for (int i = 0; i < 2; ++i)
        for (const Json& o : options.as_array())
            if (o.get_str("kind") == kinds[i]) return o.get_str("optionId");
    return {};
}

std::string tool_content_text(const Json& update) {
    std::string out;
    for (const Json& c : update["content"].as_array()) {
        std::string piece;
        const std::string type = c.get_str("type");
        if (type == "content" && c["content"].get_str("type") == "text") piece = c["content"].get_str("text");
        else if (type == "diff") piece = "Edited " + c.get_str("path");
        if (piece.empty()) continue;
        if (!out.empty()) out += "\n";
        out += piece;
    }
    if (out.empty() && update["rawOutput"].is_string()) out = update["rawOutput"].as_string();
    return out;
}

std::string plan_text(const Json& entries) {
    std::string out;
    for (const Json& e : entries.as_array()) {
        const std::string status = e.get_str("status");
        out += status == "completed" ? "[x] " : status == "in_progress" ? "[~] " : "[ ] ";
        out += e.get_str("content");
        out += "\n";
    }
    if (!out.empty()) out.pop_back();
    return out;
}

std::string update_steps_plan_text(const Json& raw_input) {
    if (!raw_input.is_object() || !raw_input["steps"].is_array()) return {};
    std::string out;
    for (const Json& e : raw_input["steps"].as_array()) {
        if (!e.is_object()) continue;
        std::string title = e.get_str("title");
        if (title.empty()) title = e.get_str("content");
        if (title.empty()) continue;
        const std::string status = e.get_str("status");
        out += (status == "done" || status == "completed") ? "[x] "
             : (status == "in_progress")                  ? "[~] "
                                                          : "[ ] ";
        out += title;
        out += "\n";
    }
    if (!out.empty()) out.pop_back();
    return out;
}

void merge_acp_tool_update(Json& dst, const Json& src) {
    if (!dst.is_object()) dst = Json::object();
    if (!src.is_object()) return;
    for (const char* key : {"toolCallId", "title", "kind", "name", "status"}) {
        const std::string v = src.get_str(key);
        if (!v.empty()) dst[key] = v;
    }
    if (src["locations"].is_array() && !src["locations"].as_array().empty()) {
        dst["locations"] = src["locations"];
    }
    if (src["content"].is_array() && !src["content"].as_array().empty()) {
        dst["content"] = src["content"];
    }
    if (src["rawOutput"].is_object() || src["rawOutput"].is_string() || src["rawOutput"].is_array()) {
        dst["rawOutput"] = src["rawOutput"];
    }
    if (src["rawInput"].is_object()) {
        if (!dst["rawInput"].is_object()) {
            dst["rawInput"] = src["rawInput"];
        } else {
            for (const auto& [k, v] : src["rawInput"].as_object()) {
                dst["rawInput"][k] = v;
            }
        }
    }
}

std::string normalize_mcp_tool_name(const std::string& name, const Json& raw_input,
                                    const std::vector<std::string>& server_names) {
    if (name == "call_mcp_tool") {
        const std::string server = raw_input.get_str("ServerName");
        const std::string tool = raw_input.get_str("ToolName");
        if (!server.empty() && !tool.empty()) return "mcp__" + server + "__" + tool;
        return {};
    }
    if (name.rfind("mcp_", 0) != 0 || name.rfind("mcp__", 0) == 0) return {};
    const std::string_view rest(name.data() + 4, name.size() - 4);
    std::string_view best;
    for (const std::string& cand : server_names) {
        if (rest.size() > cand.size() + 1 && rest.rfind(cand, 0) == 0 && rest[cand.size()] == '_' &&
            cand.size() > best.size()) {
            best = cand;
        }
    }
    if (best.empty()) return {};
    return "mcp__" + std::string(best) + "__" + std::string(rest.substr(best.size() + 1));
}

bool is_write_like_acp_tool(const std::string& name, const Json& input) {
    if (name == "write_file" || name == "write" || name == "create_file") return true;
    const bool has_edit_fields = input.contains("Target") || input.contains("Edits") ||
                                 input.contains("old_string") || input.contains("old_str") ||
                                 input.contains("TargetContent") || input.contains("ReplacementChunks");
    return !has_edit_fields && (input.contains("Content") || input.contains("content"));
}

void normalize_acp_tool(const Json& merged, const std::vector<std::string>& server_names,
                        std::string& out_name, Json& out_input) {
    out_input = merged["rawInput"].is_object() ? merged["rawInput"] : Json::object();
    if (!out_input.contains("command")) {
        const std::string cmd = out_input.get_str("CommandLine");
        if (!cmd.empty()) out_input["command"] = cmd;
    }
    if (!out_input.contains("path")) {
        std::string p = out_input.get_str("Path");
        if (p.empty() && merged["locations"].is_array() && !merged["locations"].as_array().empty()) {
            p = merged["locations"].as_array()[0].get_str("path");
        }
        if (!p.empty()) out_input["path"] = p;
    }
    Json diffs = Json::array();
    for (const Json& c : merged["content"].as_array()) {
        if (c.get_str("type") != "diff") continue;
        const std::string p = c.get_str("path");
        if (p.empty()) continue;
        Json d = Json::object();
        d["path"] = p;
        if (c["oldText"].is_string()) d["oldText"] = c["oldText"];
        if (c["newText"].is_string()) d["newText"] = c["newText"];
        diffs.push_back(std::move(d));
    }
    if (!diffs.as_array().empty()) out_input["_acp_diffs"] = std::move(diffs);

    const std::string kind = merged.get_str("kind");
    const std::string name = merged.get_str("name");
    const std::string title = merged.get_str("title");
    const std::string mcp_name = normalize_mcp_tool_name(name, out_input, server_names);

    if (!mcp_name.empty()) {
        out_name = mcp_name;
    } else if (kind == "execute" || name == "run_command" || out_input.contains("command")) {
        out_name = "bash";
        if (out_input.get_str("command").empty() && !title.empty()) out_input["command"] = title;
    } else if (kind == "read" || name == "read_file" || name == "view_file") {
        out_name = "read";
    } else if (kind == "edit" || kind == "delete" || kind == "move" || name == "edit_file" ||
               name == "write_file" || name == "replace_file_content" ||
               name == "multi_replace_file_content") {
        out_name = is_write_like_acp_tool(name, out_input) ? "write_file" : "edit_file";
    } else if (name == "search_web" ||
               (kind == "fetch" && (out_input.contains("query") || out_input.contains("Query")))) {
        out_name = "web_search";
    } else if (kind == "search" || name == "grep_search" || name == "find_by_name") {
        out_name = "grep";
    } else if (kind == "fetch" || name == "read_url_content") {
        out_name = "web_fetch";
    } else if (name == "invoke_subagent") {
        out_name = "invoke_subagent";
    } else if (!name.empty() && title == "Run " + name) {
        out_name = name;
    } else if (!title.empty()) {
        out_name = title;
    } else if (!name.empty()) {
        out_name = name;
    } else {
        out_name = kind.empty() ? "tool" : kind;
    }
}

std::string join_lines(std::vector<std::string>& parts) {
    std::string out;
    for (std::string& p : parts) {
        if (!out.empty()) out += "\n\n";
        out += p;
    }
    parts.clear();
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// AcpBackend: one agent process and session, kept alive across a thread's turns.
// ---------------------------------------------------------------------------

class AcpBackend final : public IBackend {
public:
    explicit AcpBackend(BackendCfg cfg) : cfg_(std::move(cfg)) {}
    ~AcpBackend() override { shutdown(); }

    std::string name() const override { return cfg_.name.empty() ? "acp" : cfg_.name; }
    std::string session_id() const override { return session_id_; }

    Result<void> run_prompt(
        const BackendTurn& turn,
        EventQueue& events,
        const std::atomic<bool>& cancel_flag) override {
        set_sink(&events);
        mode_ = turn.mode;
        Result<void> status = run_turn(turn, events, cancel_flag);
        cancel_permissions();
        finish_turn(status.ok && !cancel_flag.load());
        set_sink(nullptr);
        if (!status) return status;
        Event done;
        done.kind = Event::Kind::Done;
        events.push(std::move(done));
        return status;
    }

    // Uses native session/prompt injection on Antigravity >= 1.5.0; otherwise queues for next turn.
    bool can_steer() const override { return true; }
    void steer(std::string_view text) override {
        if (supports_live_steer_.load() && in_prompt_.load()) {
            std::string sid_copy;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                sid_copy = session_id_;
            }
            if (!sid_copy.empty()) {
                Json params = Json::object();
                params["sessionId"] = sid_copy;
                Json block = Json::object();
                block["type"] = "text";
                block["text"] = std::string(text);
                Json content = Json::array();
                content.push_back(std::move(block));
                params["prompt"] = std::move(content);
                const int64_t req_id = next_id_++;
                {
                    std::lock_guard<std::mutex> lk(resp_mu_);
                    live_steer_ids_.insert(req_id);
                }
                if (send_raw(make_jsonrpc_request(req_id, "session/prompt", params))) {
                    Event committed;
                    committed.kind = Event::Kind::UserMessageCommitted;
                    committed.text = std::string(text);
                    emit(std::move(committed));
                    return;
                }
                std::lock_guard<std::mutex> lk(resp_mu_);
                live_steer_ids_.erase(req_id);
            }
        }
        std::lock_guard<std::mutex> lk(steer_mu_);
        steer_queue_.emplace_back(text);
    }

    // Starts the agent and a throwaway session just to read the models it offers.
    std::vector<std::string> probe(const std::filesystem::path& cwd) {
        if (!start(cwd)) return {};
        Json params = Json::object();
        params["cwd"] = cwd.string();
        params["mcpServers"] = Json::array();
        auto created = request("session/new", params, 60s);
        if (!created) return {};
        SessionModels sm = session_models(created.value());
        if (!sm.labels.empty()) save_backend_model_labels(name(), sm.labels);
        // Do not leave a probe session behind in the agent's history.
        const std::string sid = created.value().get_str("sessionId");
        if (!sid.empty() && caps_["sessionCapabilities"].contains("close")) {
            Json close = Json::object();
            close["sessionId"] = sid;
            (void)request("session/close", close, 5s);
        }
        shutdown();
        return sm.ids;
    }

private:
    struct PendingPermission {
        Json id;
        Json options;
        std::future<Decision> decision;
        Event event;  // until shown
        bool shown = false;
    };

    struct PendingQuestionReq {
        Json id;
        bool is_permission_choice = false;
        std::string field_id;
        std::string companion_id;
        std::string field_type;
        std::vector<std::pair<std::string, std::string>> options;  // {label, value/optionId}
        std::future<std::string> answer;
        Event event;  // until shown
        bool shown = false;
    };

    BackendCfg cfg_;

    // Process + session; touched by the turn thread only (and the destructor).
    pid_t pid_ = -1;
    int stdout_fd_ = -1;
    int stderr_fd_ = -1;
    std::atomic<int64_t> next_id_{1};
    Json caps_;
    std::string session_id_;
    std::filesystem::path cwd_;
    bool fresh_ = false;  // session started without the thread's earlier turns
    bool opencode_asks_ = false;  // the running OpenCode was started asking for approval
    std::atomic<bool> supports_live_steer_{false};
    std::atomic<bool> in_prompt_{false};
    std::string model_notice_;
    std::thread reader_thread_;
    std::atomic<bool> reader_stop_{false};
    std::atomic<bool> replaying_{false};  // session/load replays history; do not show it again
    std::atomic<PermissionMode> mode_{PermissionMode::Ask};

    std::mutex write_mu_;
    int stdin_fd_ = -1;  // guarded by write_mu_

    std::mutex resp_mu_;
    std::condition_variable resp_cv_;
    std::map<int64_t, Json> responses_;  // guarded by resp_mu_
    std::set<int64_t> live_steer_ids_;   // guarded by resp_mu_
    bool exited_ = false;                // guarded by resp_mu_: the agent closed its stdout

    std::mutex err_mu_;
    std::string stderr_;  // last few KB of the agent's stderr

    std::mutex sink_mu_;
    EventQueue* sink_ = nullptr;  // current turn's events; null between turns

    std::mutex perm_mu_;
    std::vector<PendingPermission> permissions_;
    std::vector<PendingQuestionReq> questions_;

    std::mutex state_mu_;  // shared by the reader (updates) and the turn thread
    SessionModes modes_;
    SessionModels models_;
    SessionEffort effort_;
    std::map<std::string, std::string> tool_titles_;  // this turn's normalized tool names by id
    std::map<std::string, Json> tool_calls_;  // merged raw updates per toolCallId
    std::set<std::string> open_tools_;
    std::set<std::string> skipped_plan_tools_;  // update_steps calls mapped to PlanUpdate
    std::string plan_;
    std::string helper_socket_;
    std::string sent_instructions_;
    std::string plan_id_;  // stable per turn so live updates and the final entry match

    std::mutex steer_mu_;
    std::vector<std::string> steer_queue_;

    Result<void> run_turn(const BackendTurn& turn, EventQueue& events, const std::atomic<bool>& cancel_flag) {
        // OpenCode only asks when its own settings say so, and it reads them at startup.
        const bool opencode_asks = cfg_.name == "opencode" && turn.mode == PermissionMode::Ask;
        if (opencode_asks && !opencode_asks_) shutdown();
        opencode_asks_ = opencode_asks || (opencode_asks_ && pid_ > 0);
        // Tools can only be given to a session as it opens.
        if (!turn.helper_socket.empty() && turn.helper_socket != helper_socket_) shutdown();
        helper_socket_ = turn.helper_socket.empty() ? helper_socket_ : turn.helper_socket;
        if (auto ready = ensure_session(turn.cwd, turn.resume_id); !ready) return ready;
        if (auto moded = apply_mode(turn.mode); !moded) return moded;
        if (auto modeled = apply_model(turn.model, events); !modeled) return modeled;
        apply_effort(turn.effort, events);

        std::string text(turn.prompt);
        // ACP has no system prompt; send <instructions> only when changed on this live session.
        bool sending_instructions = false;
        if (turn.instructions.empty()) {
            sent_instructions_.clear();
        } else if (turn.instructions != sent_instructions_) {
            text = "<instructions>\n" + std::string(turn.instructions) + "\n</instructions>\n\n" + text;
            sending_instructions = true;
        }
        if (fresh_ && !turn.history.empty())
            text = "Earlier conversation in this thread, for context:\n" + std::string(turn.history) +
                   "\n\nCurrent request:\n" + text;
        fresh_ = false;
        std::vector<ImageAttachment> images = turn.images;
        if (!images.empty() && !caps_["promptCapabilities"].get_bool("image", false)) {
            images.clear();
            Event ev;
            ev.kind = Event::Kind::Notify;
            ev.text = name() + " takes text only; the image stays in this thread but was not sent to it";
            events.push(std::move(ev));
        }

        while (true) {
            if (auto r = prompt_once(text, images, events, cancel_flag); !r || cancel_flag.load()) return r;
            if (sending_instructions) {
                sent_instructions_ = std::string(turn.instructions);
                sending_instructions = false;
            }
            images.clear();
            std::lock_guard<std::mutex> lk(steer_mu_);
            if (steer_queue_.empty()) return Result<void>::success();
            text = join_lines(steer_queue_);
            Event committed;
            committed.kind = Event::Kind::UserMessageCommitted;
            committed.text = text;
            events.push(std::move(committed));
        }
    }

    Result<void> prompt_once(const std::string& text, const std::vector<ImageAttachment>& images, EventQueue& events,
                             const std::atomic<bool>& cancel_flag) {
        Json params = Json::object();
        params["sessionId"] = session_id_;
        Json block = Json::object();
        block["type"] = "text";
        block["text"] = text;
        Json content = Json::array();
        content.push_back(std::move(block));
        for (const ImageAttachment& image : images) {
            Json part = Json::object();
            part["type"] = "image";
            part["mimeType"] = image.mime_type;
            part["data"] = image.data_base64;
            content.push_back(std::move(part));
        }
        params["prompt"] = std::move(content);
        const int64_t id = next_id_++;
        if (!send_raw(make_jsonrpc_request(id, "session/prompt", params))) return died();

        struct InPromptGuard {
            std::atomic<bool>& flag;
            explicit InPromptGuard(std::atomic<bool>& f) : flag(f) { flag.store(true); }
            ~InPromptGuard() { flag.store(false); }
        } prompt_guard(in_prompt_);

        bool cancel_sent = false;
        auto deadline = Clock::time_point::max();
        while (true) {
            {
                std::unique_lock<std::mutex> lk(resp_mu_);
                resp_cv_.wait_for(lk, 20ms, [&] { return responses_.count(id) > 0 || exited_; });
                if (responses_.count(id) > 0) break;
                if (exited_) {
                    lk.unlock();
                    if (cancel_sent) {
                        shutdown();
                        return Result<void>::success();
                    }
                    return died();
                }
            }
            service_permissions();
            if (cancel_flag.load() && !cancel_sent) {
                cancel_sent = true;
                Json cancel = Json::object();
                cancel["sessionId"] = session_id_;
                send_raw(make_jsonrpc_notification("session/cancel", cancel));
                cancel_permissions();  // ACP: a cancelled turn answers open prompts with "cancelled"
                deadline = Clock::now() + 10s;
            }
            if (Clock::now() > deadline) {  // the agent ignored the cancel
                shutdown();
                return Result<void>::success();
            }
        }

        const Json resp = take_response(id);
        if (cancel_sent) return Result<void>::success();
        if (resp.contains("error")) return Result<void>::failure(name() + ": " + error_message(resp["error"]));
        const Json& result = resp["result"];
        if (const Json& u = result["usage"]; u.is_object()) {
            Event ev;
            ev.kind = Event::Kind::UsageUpdate;
            ev.usage.input = static_cast<uint64_t>(u.get_int("inputTokens"));
            ev.usage.output = static_cast<uint64_t>(u.get_int("outputTokens"));
            ev.usage.cache_read = static_cast<uint64_t>(u.get_int("cachedReadTokens"));
            ev.usage.cache_write = static_cast<uint64_t>(u.get_int("cachedWriteTokens"));
            events.push(std::move(ev));
        }
        const std::string stop = result.get_str("stopReason");
        if (stop == "refusal") return Result<void>::failure(name() + " refused the request");
        if (stop == "max_tokens") return Result<void>::failure(name() + " stopped: output token limit reached");
        if (stop == "max_turn_requests")
            return Result<void>::failure(name() + " stopped: model request limit for one turn reached");
        return Result<void>::success();
    }

    // Reuses the live session; otherwise starts the agent and resumes `resume_id` or opens a new one.
    Result<void> ensure_session(const std::filesystem::path& cwd, std::string_view resume_id) {
        if (pid_ > 0 && !has_exited() && !session_id_.empty() && cwd == cwd_) return Result<void>::success();
        sent_instructions_.clear();
        if (auto started = start(cwd); !started) return started;

        Json params = Json::object();
        params["cwd"] = cwd.string();
        params["mcpServers"] = Json::array();
        if (!helper_socket_.empty()) {
            Json env = Json::object();
            env["name"] = "GREENCODE_HELPER_SOCKET";
            env["value"] = helper_socket_;
            Json server = Json::object();
            server["name"] = "greencode";
            server["command"] = greencode_cli_path();
            server["args"] = Json::array();
            server["args"].push_back("mcp-helpers");
            server["env"] = Json::array();
            server["env"].push_back(std::move(env));
            params["mcpServers"].push_back(std::move(server));
        }
        Json result;
        if (!resume_id.empty()) {
            // session/resume restores without replaying; session/load replays the history as updates.
            const bool resume = caps_["sessionCapabilities"].contains("resume");
            if (resume || caps_.get_bool("loadSession")) {
                Json p = params;
                p["sessionId"] = std::string(resume_id);
                replaying_ = !resume;
                auto r = request(resume ? "session/resume" : "session/load", p, 60s);
                replaying_ = false;
                if (r) {
                    session_id_ = std::string(resume_id);
                    result = std::move(r.value());
                    fresh_ = false;
                } else if (has_exited()) {
                    return Result<void>::failure(r.err);
                }
            }
        }
        if (session_id_.empty()) {
            auto r = request("session/new", params, 60s);
            if (!r) {
                shutdown();
                return Result<void>::failure(r.err + " (sign in from Settings > Providers)");
            }
            result = std::move(r.value());
            session_id_ = result.get_str("sessionId");
            if (session_id_.empty()) {
                shutdown();
                return Result<void>::failure(name() + ": session/new returned no session id");
            }
            fresh_ = true;
        }
        cwd_ = cwd;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            modes_ = session_modes(result);
            models_ = session_models(result);
            effort_ = session_effort(result);
        }
        if (!models_.ids.empty()) save_backend_models(name(), models_.ids);
        if (!models_.labels.empty()) save_backend_model_labels(name(), models_.labels);
        return Result<void>::success();
    }

    // Puts the agent in the mode matching GreenCode's permission mode. Plan and Read-only fail
    // closed: an agent without a plan or approval mode would edit freely.
    Result<void> apply_mode(PermissionMode mode) {
        SessionModes modes;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            modes = modes_;
        }
        std::string target;
        switch (mode) {
            case PermissionMode::Full:
                target = pick_mode(modes.ids, {"bypassPermissions", "auto-approve", "yolo", "full-access", "full", "auto"});
                break;
            case PermissionMode::AutoApprove:
                target = pick_mode(modes.ids, {"auto", "acceptEdits", "default", "ask"});
                break;
            case PermissionMode::Ask:
                target = pick_mode(modes.ids, {"ask", "default"});
                break;
            case PermissionMode::Plan:
            case PermissionMode::ReadOnly:
                target = pick_mode(modes.ids, {"plan", "read-only", "readonly", "ask"});
                if (target.empty())
                    return Result<void>::failure(name() +
                                                 " has no plan or approval mode, so it cannot run read-only; "
                                                 "switch this thread to Ask or Full access");
                break;
        }
        if (target.empty() || target == modes.current) return Result<void>::success();
        Json params = Json::object();
        params["sessionId"] = session_id_;
        const char* method = "session/set_mode";
        if (modes.config_id.empty()) {
            params["modeId"] = target;
        } else {
            method = "session/set_config_option";
            params["configId"] = modes.config_id;
            params["value"] = target;
        }
        auto r = request(method, params, 30s);
        if (!r) return Result<void>::failure(name() + ": could not switch to " + target + " mode: " + r.err);
        std::lock_guard<std::mutex> lk(state_mu_);
        modes_.current = target;
        return Result<void>::success();
    }

    // Switches to `model` when the agent offers it; otherwise says which model runs instead.
    Result<void> apply_model(std::string_view model, EventQueue& events) {
        if (model.empty()) return Result<void>::success();
        SessionModels models;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            models = models_;
        }
        if (std::find(models.ids.begin(), models.ids.end(), model) == models.ids.end()) {
            if (!models.ids.empty() && model_notice_ != model) {
                model_notice_ = std::string(model);
                Event ev;
                ev.kind = Event::Kind::Notify;
                ev.text = name() + " does not offer " + std::string(model) + "; using " +
                          (models.current.empty() ? "its default model" : models.current);
                events.push(std::move(ev));
            }
            return Result<void>::success();
        }
        if (model == models.current) return Result<void>::success();
        Json params = Json::object();
        params["sessionId"] = session_id_;
        const char* method = "session/set_model";
        if (models.config_id.empty()) {
            params["modelId"] = std::string(model);
        } else {
            method = "session/set_config_option";
            params["configId"] = models.config_id;
            params["value"] = std::string(model);
        }
        auto r = request(method, params, 30s);
        if (!r) return Result<void>::failure(name() + ": could not select model " + std::string(model) + ": " + r.err);
        std::lock_guard<std::mutex> lk(state_mu_);
        models_.current = std::string(model);
        // Each model has its own effort levels; the reply lists the new ones.
        if (r.value()["configOptions"].is_array()) effort_ = session_effort(r.value());
        return Result<void>::success();
    }

    // Sets the closest effort the agent offers. Effort never blocks a turn: a refusal is only reported.
    void apply_effort(const std::string& wanted, EventQueue& events) {
        SessionEffort effort;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            effort = effort_;
        }
        const std::string target = nearest_effort(effort.ids, wanted);
        if (target.empty() || target == effort.current) return;
        Json params = Json::object();
        params["sessionId"] = session_id_;
        params["configId"] = effort.config_id;
        params["value"] = target;
        auto r = request("session/set_config_option", params, 30s);
        if (!r) {
            Event ev;
            ev.kind = Event::Kind::Notify;
            ev.text = name() + ": could not set effort " + target + ": " + r.err;
            events.push(std::move(ev));
            return;
        }
        std::lock_guard<std::mutex> lk(state_mu_);
        effort_.current = target;
    }

    // Spawns the agent in its own process group and runs initialize.
    Result<void> start(const std::filesystem::path& cwd) {
        shutdown();
        if (cfg_.command.empty())
            return Result<void>::failure("ACP backend '" + name() + "' has no command configured");
        // A write to an agent that just died must fail with EPIPE, not kill GreenCode.
        std::signal(SIGPIPE, SIG_IGN);

        PipePair in, out, err;
        if (!in.open() || !out.open() || !err.open())
            return Result<void>::failure("failed to create pipes for ACP backend");
        std::vector<char*> argv;
        for (const auto& arg : cfg_.command) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);

        const pid_t pid = fork();
        if (pid < 0) return Result<void>::failure("fork failed: " + std::string(std::strerror(errno)));
        if (pid == 0) {
            setpgid(0, 0);  // so shutdown also stops the agent's own children
            dup2(in.read_fd, STDIN_FILENO);
            dup2(out.write_fd, STDOUT_FILENO);
            dup2(err.write_fd, STDERR_FILENO);
            if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
            if (opencode_asks_) setenv("OPENCODE_CONFIG_CONTENT", R"({"permission":{"edit":"ask","bash":"ask"}})", 1);
            for (const auto& [k, v] : cfg_.env) setenv(k.c_str(), v.c_str(), 1);
            execvp(argv[0], argv.data());
            _exit(127);
        }

        pid_ = pid;
        {
            std::lock_guard<std::mutex> lk(write_mu_);
            stdin_fd_ = in.write_fd;
        }
        in.write_fd = -1;
        stdout_fd_ = out.read_fd;
        out.read_fd = -1;
        stderr_fd_ = err.read_fd;
        err.read_fd = -1;
        // Our copies of the agent's ends would hide its exit until this function returns.
        in.close_read();
        out.close_write();
        err.close_write();
        next_id_ = 1;
        {
            std::lock_guard<std::mutex> lk(resp_mu_);
            exited_ = false;
            responses_.clear();
            live_steer_ids_.clear();
        }
        {
            std::lock_guard<std::mutex> lk(err_mu_);
            stderr_.clear();
        }
        reader_stop_ = false;
        reader_thread_ = std::thread([this] { reader_loop(); });

        Json params = Json::object();
        params["protocolVersion"] = 1;
        // We serve no fs/* or terminal/* requests; the agent uses its own tools.
        Json caps = Json::object();
        caps["fs"] = Json::object();
        caps["fs"]["readTextFile"] = false;
        caps["fs"]["writeTextFile"] = false;
        caps["terminal"] = false;
        caps["elicitation"] = Json::object();
        caps["elicitation"]["form"] = Json::object();
        params["clientCapabilities"] = std::move(caps);
        Json info = Json::object();
        info["name"] = "greencode";
        info["version"] = GREENCODE_VERSION;
        params["clientInfo"] = std::move(info);
        auto r = request("initialize", params, 30s);
        if (!r) {
            shutdown();
            return Result<void>::failure(r.err);
        }
        caps_ = r.value()["agentCapabilities"];
        supports_live_steer_.store(supports_antigravity_live_steer(r.value()));
        return Result<void>::success();
    }

    void shutdown() {
        reader_stop_ = true;
        {
            std::lock_guard<std::mutex> lk(write_mu_);
            if (stdin_fd_ >= 0) close(stdin_fd_);  // EOF lets the agent exit on its own
            stdin_fd_ = -1;
        }
        if (pid_ > 0) {
            auto reaped = [this](int ms) {
                int status = 0;
                for (int waited = 0; waited <= ms; waited += 20) {
                    if (waitpid(pid_, &status, WNOHANG) == pid_) return true;
                    std::this_thread::sleep_for(20ms);
                }
                return false;
            };
            if (!reaped(300)) {
                kill(-pid_, SIGTERM);
                if (!reaped(1000)) {
                    kill(-pid_, SIGKILL);
                    int status = 0;
                    waitpid(pid_, &status, 0);
                }
            }
            kill(-pid_, SIGTERM);  // leftovers of the agent's process group
            pid_ = -1;
        }
        if (reader_thread_.joinable()) reader_thread_.join();
        if (stdout_fd_ >= 0) close(stdout_fd_);
        if (stderr_fd_ >= 0) close(stderr_fd_);
        stdout_fd_ = stderr_fd_ = -1;
        session_id_.clear();
        cwd_.clear();
        sent_instructions_.clear();
    }

    bool has_exited() {
        std::lock_guard<std::mutex> lk(resp_mu_);
        return exited_;
    }

    Result<void> died() {
        std::string tail = stderr_tail();
        shutdown();
        return Result<void>::failure(name() + " exited unexpectedly" + (tail.empty() ? "" : ": " + tail));
    }

    std::string stderr_tail() {
        std::lock_guard<std::mutex> lk(err_mu_);
        std::string s = stderr_;
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        if (s.size() > 600) s = "..." + s.substr(s.size() - 600);
        return s;
    }

    bool send_raw(const std::string& msg) {
        std::lock_guard<std::mutex> lk(write_mu_);
        return stdin_fd_ >= 0 && write_all(stdin_fd_, msg);
    }

    Json take_response(int64_t id) {
        std::lock_guard<std::mutex> lk(resp_mu_);
        auto it = responses_.find(id);
        if (it == responses_.end()) return Json();
        Json out = std::move(it->second);
        responses_.erase(it);
        return out;
    }

    // Sends a request and waits for its result.
    Result<Json> request(std::string_view method, const Json& params, std::chrono::seconds timeout) {
        const int64_t id = next_id_++;
        const std::string what(method);
        if (!send_raw(make_jsonrpc_request(id, method, params))) {
            std::string tail = stderr_tail();
            return Result<Json>::failure(name() + " is not running" + (tail.empty() ? "" : ": " + tail));
        }
        {
            std::unique_lock<std::mutex> lk(resp_mu_);
            resp_cv_.wait_for(lk, timeout, [&] { return responses_.count(id) > 0 || exited_; });
            if (responses_.count(id) == 0) {
                const bool gone = exited_;
                lk.unlock();
                std::string tail = stderr_tail();
                return Result<Json>::failure(name() + (gone ? " exited during " : ": timed out waiting for ") + what +
                                             (tail.empty() ? "" : ": " + tail));
            }
        }
        Json resp = take_response(id);
        if (resp.contains("error")) return Result<Json>::failure(name() + ": " + error_message(resp["error"]));
        return Result<Json>::success(resp["result"]);
    }

    void reader_loop() {
        std::string out_buf;
        char chunk[8192];
        pollfd fds[2] = {{stdout_fd_, POLLIN, 0}, {stderr_fd_, POLLIN, 0}};
        while (!reader_stop_.load() && fds[0].fd >= 0) {
            const int ready = poll(fds, 2, 100);
            if (ready < 0 && errno != EINTR) break;
            if (ready <= 0) continue;
            for (int i = 0; i < 2; ++i) {
                if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                const ssize_t n = read(fds[i].fd, chunk, sizeof(chunk));
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                if (n <= 0) {
                    fds[i].fd = -1;  // poll ignores negative fds
                    continue;
                }
                if (i == 1) {
                    std::lock_guard<std::mutex> lk(err_mu_);
                    stderr_.append(chunk, static_cast<size_t>(n));
                    if (stderr_.size() > 8192) stderr_.erase(0, stderr_.size() - 4096);
                    continue;
                }
                out_buf.append(chunk, static_cast<size_t>(n));
                size_t pos = 0;
                for (size_t nl; (nl = out_buf.find('\n', pos)) != std::string::npos; pos = nl + 1) {
                    std::string_view line(out_buf.data() + pos, nl - pos);
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    if (!line.empty()) handle_message(line);
                }
                out_buf.erase(0, pos);
            }
        }
        if (fds[0].fd < 0) {
            // Last words on stderr usually explain the exit.
            if (fds[1].fd >= 0) {
                for (int i = 0; i < 5 && poll(&fds[1], 1, 20) > 0; ++i) {
                    const ssize_t n = read(fds[1].fd, chunk, sizeof(chunk));
                    if (n <= 0) break;
                    std::lock_guard<std::mutex> lk(err_mu_);
                    stderr_.append(chunk, static_cast<size_t>(n));
                }
            }
            std::lock_guard<std::mutex> lk(resp_mu_);
            exited_ = true;
            resp_cv_.notify_all();
        }
    }

    void handle_message(std::string_view line) {
        auto json = Json::parse(line);
        if (!json || !json->is_object()) return;  // agents may log non-JSON lines to stdout
        const Json& msg = *json;

        if (!msg.contains("method")) {  // a response to one of our requests
            const int64_t id = msg.get_int("id", -1);
            if (id < 0) return;
            std::lock_guard<std::mutex> lk(resp_mu_);
            if (live_steer_ids_.erase(id) > 0) return;
            responses_[id] = msg;
            resp_cv_.notify_all();
            return;
        }
        const std::string method = msg.get_str("method");
        if (msg.contains("id")) {  // a request from the agent: every one gets an answer
            if (method == "session/request_permission") {
                on_permission_request(msg);
            } else if (method == "elicitation/create") {
                on_elicitation_request(msg);
            } else {
                Json error = Json::object();
                error["code"] = -32601;
                error["message"] = "Method not found: " + method;
                send_raw(make_jsonrpc_reply(msg["id"], "error", std::move(error)));
            }
            return;
        }
        if (method == "session/update" && !replaying_.load()) on_update(msg["params"]["update"]);
    }

    void emit(Event ev) {
        std::lock_guard<std::mutex> lk(sink_mu_);
        if (sink_) sink_->push(std::move(ev));
    }

    void set_sink(EventQueue* sink) {
        std::lock_guard<std::mutex> lk(sink_mu_);
        sink_ = sink;
    }

    void on_update(const Json& update) {
        const std::string type = update.get_str("sessionUpdate");
        if (type == "agent_message_chunk" || type == "agent_thought_chunk") {
            const Json& content = update["content"];
            if (content.get_str("type") != "text") return;
            Event ev;
            ev.kind = type == "agent_message_chunk" ? Event::Kind::TextDelta : Event::Kind::ThinkingDelta;
            ev.text = content.get_str("text");
            emit(std::move(ev));
        } else if (type == "tool_call" || type == "tool_call_update") {
            on_tool(update);
        } else if (type == "plan") {
            Event ev;
            ev.kind = Event::Kind::PlanUpdate;
            ev.name = "Plan";
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                plan_ = plan_text(update["entries"]);
                if (plan_id_.empty()) plan_id_ = "acp-plan-" + std::to_string(next_id_);
                ev.id = plan_id_;
                ev.text = plan_;
            }
            emit(std::move(ev));
        } else if (type == "available_commands_update") {
            std::vector<BackendCommand> cmds;
            for (const Json& entry : update["availableCommands"].as_array()) {
                std::string cmd_name = entry.get_str("name");
                if (cmd_name.empty()) continue;
                BackendCommand cmd;
                cmd.name = cmd_name;
                cmd.description = entry.get_str("description");
                std::string hint;
                if (entry.contains("input") && entry["input"].is_object()) {
                    hint = entry["input"].get_str("hint");
                }
                cmd.usage = "/" + cmd_name + (hint.empty() ? "" : " " + hint);
                cmds.push_back(std::move(cmd));
            }
            if (!cmds.empty()) save_backend_commands(name(), cmds);
        } else if (type == "current_mode_update") {
            std::lock_guard<std::mutex> lk(state_mu_);
            modes_.current = update.get_str("currentModeId");
        } else if (type == "usage_update") {
            const int64_t used = update.get_int("used", 0);
            if (used > 0) {
                Event ev;
                ev.kind = Event::Kind::UsageUpdate;
                ev.context_tokens = static_cast<uint64_t>(used);
                emit(std::move(ev));
            }
        } else if (type == "config_option_update") {
            Json wrapped = Json::object();
            wrapped["configOptions"] = update["configOptions"];
            const SessionModes modes = session_modes(wrapped);
            const SessionModels models = session_models(wrapped);
            const SessionEffort effort = session_effort(wrapped);
            std::lock_guard<std::mutex> lk(state_mu_);
            if (!modes.config_id.empty()) modes_.current = modes.current;
            if (!models.config_id.empty()) models_.current = models.current;
            if (!effort.config_id.empty()) effort_ = effort;
        }
    }

    void on_tool(const Json& update) {
        const std::string id = update.get_str("toolCallId");
        const std::string status = update.get_str("status");
        std::vector<std::string> mcp_servers = {"synara"};
        std::string norm_name;
        Json norm_input = Json::object();
        std::string plan_txt;
        std::string plan_id;
        std::string output_text;
        bool emit_plan = false;
        bool start = false;
        bool end = false;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            if (!helper_socket_.empty()) mcp_servers.push_back("greencode");
            Json& merged = tool_calls_[id];
            merge_acp_tool_update(merged, update);
            const std::string raw_name = merged.get_str("name");
            const std::string raw_title = merged.get_str("title");
            const bool is_steps =
                raw_name == "update_steps" || raw_title == "Run update_steps" || skipped_plan_tools_.count(id) > 0;
            if (is_steps) {
                skipped_plan_tools_.insert(id);
                open_tools_.erase(id);
                plan_txt = update_steps_plan_text(merged["rawInput"]);
                if (!plan_txt.empty()) {
                    plan_ = plan_txt;
                    if (plan_id_.empty()) plan_id_ = "acp-plan-" + std::to_string(next_id_);
                    plan_id = plan_id_;
                    emit_plan = true;
                }
            } else {
                normalize_acp_tool(merged, mcp_servers, norm_name, norm_input);
                if (tool_titles_.find(id) == tool_titles_.end()) {
                    open_tools_.insert(id);
                    start = true;
                }
                tool_titles_[id] = norm_name;
                if ((status == "completed" || status == "failed") && open_tools_.erase(id) > 0) {
                    end = true;
                    output_text = tool_content_text(update);
                    if (output_text.empty()) output_text = tool_content_text(merged);
                }
            }
        }
        if (emit_plan) {
            Event ev;
            ev.kind = Event::Kind::PlanUpdate;
            ev.name = "Plan";
            ev.id = plan_id;
            ev.text = std::move(plan_txt);
            emit(std::move(ev));
            return;
        }
        if (start) {
            Event ev;
            ev.kind = Event::Kind::ToolStart;
            ev.id = id;
            ev.name = norm_name;
            ev.input = norm_input;
            emit(std::move(ev));
        }
        if (end) {
            Event ev;
            ev.kind = Event::Kind::ToolEnd;
            ev.id = id;
            ev.name = norm_name;
            ev.input = std::move(norm_input);
            ev.text = std::move(output_text);
            ev.is_error = status == "failed";
            emit(std::move(ev));
        }
    }

    // Closes tool rows the agent left open (agents skip the final update for some tools) and
    // shows the final plan.
    void finish_turn(bool completed) {
        std::set<std::string> open;
        std::map<std::string, std::string> titles;
        std::map<std::string, Json> calls;
        std::vector<std::string> mcp_servers = {"synara"};
        std::string plan;
        std::string plan_id;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            if (!helper_socket_.empty()) mcp_servers.push_back("greencode");
            open.swap(open_tools_);
            titles.swap(tool_titles_);
            calls.swap(tool_calls_);
            skipped_plan_tools_.clear();
            plan.swap(plan_);
            plan_id.swap(plan_id_);
        }
        for (const std::string& id : open) {
            Event ev;
            ev.kind = Event::Kind::ToolEnd;
            ev.id = id;
            ev.name = titles[id];
            if (auto it = calls.find(id); it != calls.end()) {
                std::string norm_name;
                Json norm_input;
                normalize_acp_tool(it->second, mcp_servers, norm_name, norm_input);
                if (!norm_name.empty()) ev.name = std::move(norm_name);
                ev.input = std::move(norm_input);
            }
            if (!completed) ev.text = "Interrupted";
            ev.is_error = !completed;
            emit(std::move(ev));
        }
        if (plan.empty()) return;
        const std::string id = plan_id.empty() ? "acp-plan-" + std::to_string(next_id_) : std::move(plan_id);
        Event start;
        start.kind = Event::Kind::ToolStart;
        start.id = id;
        start.name = "Plan";
        emit(std::move(start));
        Event end;
        end.kind = Event::Kind::ToolEnd;
        end.id = id;
        end.name = "Plan";
        end.text = std::move(plan);
        emit(std::move(end));
    }

    void on_elicitation_request(const Json& msg) {
        const Json& params = msg["params"];
        auto decline = [&] {
            Json res = Json::object();
            res["action"] = "decline";
            send_raw(make_jsonrpc_reply(msg["id"], "result", std::move(res)));
        };
        if (params.get_str("mode") != "form" || !params["requestedSchema"].is_object() ||
            !params["requestedSchema"]["properties"].is_object()) {
            return decline();
        }
        const Json& schema = params["requestedSchema"];
        const Json& props = schema["properties"];

        std::string field_id;
        std::string companion_id;
        const Json* chosen = nullptr;
        for (const auto& [k, prop] : props.as_object()) {
            if (!prop.is_object()) continue;
            // Skip Antigravity's companion "<id>_other" string input.
            if (k.size() > 6 && k.compare(k.size() - 6, 6, "_other") == 0) {
                const std::string base = k.substr(0, k.size() - 6);
                if (props.contains(base) && prop.get_str("type") == "string" &&
                    prop.get_str("title") == "Other" &&
                    extract_elicitation_options(prop).empty()) {
                    continue;
                }
            }
            field_id = k;
            chosen = &prop;
            break;
        }
        if (!chosen) return decline();

        const std::string maybe_comp = field_id + "_other";
        if (props.contains(maybe_comp) && props[maybe_comp].is_object() &&
            props[maybe_comp].get_str("type") == "string" &&
            props[maybe_comp].get_str("title") == "Other" &&
            extract_elicitation_options(props[maybe_comp]).empty()) {
            companion_id = maybe_comp;
        }
        auto options = extract_elicitation_options(*chosen);
        std::string question = chosen->get_str("description");
        if (question.empty()) question = chosen->get_str("title");
        if (question.empty()) question = params.get_str("message");
        if (question.empty()) question = "Choose an option.";

        Event ev;
        ev.kind = Event::Kind::QuestionRequest;
        ev.id = field_id;
        ev.text = question;
        Json input = Json::object();
        Json opts_arr = Json::array();
        for (const auto& [lbl, _] : options) opts_arr.push_back(lbl);
        input["options"] = std::move(opts_arr);
        input["allow_custom"] = !companion_id.empty() || options.empty();
        ev.input = std::move(input);
        ev.question_reply = std::make_shared<std::promise<std::string>>();

        std::lock_guard<std::mutex> lk(sink_mu_);
        if (!sink_) return decline();
        PendingQuestionReq req;
        req.id = msg["id"];
        req.is_permission_choice = false;
        req.field_id = field_id;
        req.companion_id = companion_id;
        req.field_type = chosen->get_str("type", "string");
        req.options = std::move(options);
        req.answer = ev.question_reply->get_future();
        req.event = std::move(ev);
        std::lock_guard<std::mutex> plk(perm_mu_);
        questions_.push_back(std::move(req));
    }

    // Answers what the mode decides at once; otherwise asks the user and answers on the turn thread.
    void on_permission_request(const Json& msg) {
        const Json& params = msg["params"];
        Json call = params["toolCall"];
        {
            // Some agents (Vibe) send only the id here; the tool_call update carried the rest.
            std::lock_guard<std::mutex> lk(state_mu_);
            if (auto known = tool_calls_.find(call.get_str("toolCallId")); known != tool_calls_.end())
                for (const char* key : {"title", "kind", "rawInput"})
                    if (!call.contains(key)) call[key] = known->second[key];
        }
        // Antigravity sends native choice questions via request_permission even in Full mode.
        const auto& raw_opts = params["options"].as_array();
        bool has_perm_kind = false;
        for (const Json& o : raw_opts) {
            if (is_standard_permission_kind(o.get_str("kind"))) {
                has_perm_kind = true;
                break;
            }
        }
        if (!raw_opts.empty() && !has_perm_kind) {
            std::vector<std::pair<std::string, std::string>> opts;
            Json opt_labels = Json::array();
            for (const Json& o : raw_opts) {
                const std::string oid = o.get_str("optionId");
                if (oid.empty()) continue;
                std::string label = o.get_str("name");
                if (label.empty()) label = oid;
                opts.emplace_back(label, oid);
                opt_labels.push_back(label);
            }
            if (!opts.empty()) {
                Event ev;
                ev.kind = Event::Kind::QuestionRequest;
                ev.id = call.get_str("toolCallId");
                ev.text = call.get_str("title");
                if (ev.text.empty()) ev.text = "Choose an option.";
                Json input = Json::object();
                input["options"] = std::move(opt_labels);
                input["allow_custom"] = false;
                ev.input = std::move(input);
                ev.question_reply = std::make_shared<std::promise<std::string>>();
                std::lock_guard<std::mutex> lk(sink_mu_);
                if (!sink_) return reply_permission(msg["id"], params["options"], std::nullopt);
                PendingQuestionReq req;
                req.id = msg["id"];
                req.is_permission_choice = true;
                req.options = std::move(opts);
                req.answer = ev.question_reply->get_future();
                req.event = std::move(ev);
                std::lock_guard<std::mutex> plk(perm_mu_);
                questions_.push_back(std::move(req));
                return;
            }
        }

        const PermissionMode mode = mode_.load();
        if (mode == PermissionMode::Full || is_helper_tool(call.get_str("title")))
            return reply_permission(msg["id"], params["options"], Decision::Allow);
        if (mode == PermissionMode::AutoApprove) {
            const std::string kind = call.get_str("kind");
            if (read_only_kind(kind) || kind == "edit" || kind == "write")
                return reply_permission(msg["id"], params["options"], Decision::Allow);
        }
        if ((mode == PermissionMode::Plan || mode == PermissionMode::ReadOnly) &&
            !read_only_kind(call.get_str("kind")))
            return reply_permission(msg["id"], params["options"], Decision::Deny);

        Event ev;
        ev.kind = Event::Kind::PermissionRequest;
        ev.id = call.get_str("toolCallId");
        ev.name = call.get_str("title");
        ev.input = call["rawInput"];
        if (ev.name.empty()) ev.name = call.get_str("kind", "tool");
        ev.permission_reply = std::make_shared<std::promise<Decision>>();
        std::lock_guard<std::mutex> lk(sink_mu_);
        if (!sink_) return reply_permission(msg["id"], params["options"], std::nullopt);  // no turn to ask in
        {
            std::lock_guard<std::mutex> plk(perm_mu_);
            auto decision = ev.permission_reply->get_future();
            permissions_.push_back(PendingPermission{msg["id"], params["options"], std::move(decision), std::move(ev)});
        }
    }

    // nullopt answers "cancelled".
    void reply_permission(const Json& id, const Json& options, std::optional<Decision> decision) {
        const std::string option = decision ? option_for(options, *decision) : std::string();
        Json outcome = Json::object();
        if (option.empty()) {
            outcome["outcome"] = "cancelled";
        } else {
            outcome["outcome"] = "selected";
            outcome["optionId"] = option;
        }
        Json result = Json::object();
        result["outcome"] = std::move(outcome);
        send_raw(make_jsonrpc_reply(id, "result", std::move(result)));
    }

    void reply_question(const PendingQuestionReq& q, const std::string& answer) {
        if (q.is_permission_choice) {
            std::string chosen_id;
            for (const auto& [lbl, oid] : q.options) {
                if (lbl == answer || oid == answer) {
                    chosen_id = oid;
                    break;
                }
            }
            Json outcome = Json::object();
            if (answer.empty() || chosen_id.empty()) {
                outcome["outcome"] = "cancelled";
            } else {
                outcome["outcome"] = "selected";
                outcome["optionId"] = chosen_id;
            }
            Json res = Json::object();
            res["outcome"] = std::move(outcome);
            send_raw(make_jsonrpc_reply(q.id, "result", std::move(res)));
            return;
        }
        if (answer.empty()) {
            Json res = Json::object();
            res["action"] = "decline";
            send_raw(make_jsonrpc_reply(q.id, "result", std::move(res)));
            return;
        }
        Json content = Json::object();
        bool matched = false;
        std::string matched_val;
        for (const auto& [lbl, val] : q.options) {
            if (lbl == answer || val == answer) {
                matched = true;
                matched_val = val;
                break;
            }
        }
        if (matched) {
            if (q.field_type == "array") {
                Json arr = Json::array();
                arr.push_back(matched_val);
                content[q.field_id] = std::move(arr);
            } else if (q.field_type == "boolean") {
                content[q.field_id] = (matched_val == "true");
            } else {
                content[q.field_id] = matched_val;
            }
        } else if (!q.companion_id.empty()) {
            content[q.companion_id] = answer;
        } else if (q.field_type == "array") {
            Json arr = Json::array();
            arr.push_back(answer);
            content[q.field_id] = std::move(arr);
        } else {
            content[q.field_id] = answer;
        }
        Json res = Json::object();
        res["action"] = "accept";
        res["content"] = std::move(content);
        send_raw(make_jsonrpc_reply(q.id, "result", std::move(res)));
    }

    void service_permissions() {
        std::vector<PendingPermission> ready;
        std::vector<PendingQuestionReq> ready_q;
        std::optional<Event> show;
        {
            std::lock_guard<std::mutex> lk(perm_mu_);
            // Frontends have a single card, so parallel requests are shown one after another.
            while (!permissions_.empty()) {
                PendingPermission& p = permissions_.front();
                if (!p.shown) {
                    p.shown = true;
                    show = std::exchange(p.event, Event{});
                    break;
                }
                if (p.decision.wait_for(0s) != std::future_status::ready) break;
                ready.push_back(std::move(p));
                permissions_.erase(permissions_.begin());
            }
            if (!show && permissions_.empty()) {
                while (!questions_.empty()) {
                    PendingQuestionReq& q = questions_.front();
                    if (!q.shown) {
                        q.shown = true;
                        show = std::exchange(q.event, Event{});
                        break;
                    }
                    if (q.answer.wait_for(0s) != std::future_status::ready) break;
                    ready_q.push_back(std::move(q));
                    questions_.erase(questions_.begin());
                }
            }
        }
        if (show) emit(std::move(*show));
        for (PendingPermission& p : ready) {
            std::optional<Decision> d;
            try {
                d = p.decision.get();
            } catch (const std::future_error&) {  // the prompt was dropped unanswered
            }
            reply_permission(p.id, p.options, d);
        }
        for (PendingQuestionReq& q : ready_q) {
            std::string ans;
            try {
                ans = q.answer.get();
            } catch (const std::future_error&) {
            }
            reply_question(q, ans);
        }
    }

    void cancel_permissions() {
        std::vector<PendingPermission> open;
        std::vector<PendingQuestionReq> open_q;
        {
            std::lock_guard<std::mutex> lk(perm_mu_);
            open.swap(permissions_);
            open_q.swap(questions_);
        }
        for (PendingPermission& p : open) reply_permission(p.id, p.options, std::nullopt);
        for (PendingQuestionReq& q : open_q) reply_question(q, "");
    }
};

std::unique_ptr<IBackend> make_acp_backend(const BackendCfg& cfg) {
    return std::make_unique<AcpBackend>(cfg);
}

}  // namespace greencode::provider::detail

namespace greencode {

std::vector<std::string> probe_acp_models(const BackendCfg& cfg, const std::filesystem::path& cwd) {
    provider::detail::AcpBackend backend(cfg);
    std::vector<std::string> ids = backend.probe(cwd);
    if (!ids.empty()) save_backend_models(backend.name(), ids);
    return ids;
}

}  // namespace greencode
