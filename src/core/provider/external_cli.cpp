#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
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
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "greencode/core/crypto.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/core/tools.hpp"
#include "internal.hpp"

namespace greencode::provider::detail {
namespace {

struct PipePair {
    int read_fd = -1;
    int write_fd = -1;

    bool open() {
        int fds[2];
        if (pipe(fds) != 0) return false;
        read_fd = fds[0];
        write_fd = fds[1];
        return true;
    }
    void close_read() { if (read_fd >= 0) { close(read_fd); read_fd = -1; } }
    void close_write() { if (write_fd >= 0) { close(write_fd); write_fd = -1; } }
    ~PipePair() { close_read(); close_write(); }
};

bool set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool is_read_only(PermissionMode mode) {
    return mode == PermissionMode::Plan || mode == PermissionMode::ReadOnly;
}

// These CLIs keep stdin open for the turn: approvals, questions, images and steering go through it.
bool is_duplex(std::string_view backend) { return backend == "claude" || backend == "codex"; }

// claude and codex take bare ids; a thread moved here from a native provider may carry its prefix.
std::string cli_model(std::string_view backend, std::string model) {
    if (is_duplex(backend)) {
        const std::string_view vendor = backend == "claude" ? "anthropic/" : "openai/";
        if (model.starts_with(vendor)) model.erase(0, vendor.size());
        else if (model.find('/') != std::string::npos) model.clear();
    }
    return model;
}

std::string cli_effort(const BackendTurn& turn) {
    static const std::vector<std::string> kLevels(std::begin(kEffortLevels), std::end(kEffortLevels));
    return nearest_effort(kLevels, turn.effort);
}

}  // namespace
}  // namespace greencode::provider::detail

namespace greencode {

std::string greencode_cli_path() {
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            std::error_code ec;
            const auto exe = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
            if (!ec) {
                const auto sibling = exe.parent_path() / "greencode-cli";
                if (std::filesystem::exists(sibling, ec) && ::access(sibling.c_str(), X_OK) == 0) {
                    return sibling.string();
                }
            }
        }
    }
    if (auto found = Config::find_executable("greencode-cli")) {
        return found->string();
    }
#endif
    return {};
}

bool is_helper_tool(std::string_view name) {
    // Whole names only: a shell command that merely mentions one must still ask.
    for (const char* tool : {"spawn_subagent", "wait_subagent"})
        for (const char* prefix : {"mcp__greencode__", "mcp_greencode.", "mcp_greencode_", "greencode_", "greencode.",
                                   "greencode/", "MCP Tool "})
            if (name == std::string(prefix) + tool) return true;
    return false;
}

}  // namespace greencode

namespace greencode::provider::detail {
namespace {

std::string json_escape_str(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

// Command line for one turn; fails when the CLI cannot honor Plan / Read-only.
Result<std::vector<std::string>> build_cli_command(std::string_view backend, const std::string& prompt,
                                                   const BackendTurn& turn, const BackendCfg& cfg,
                                                   const std::vector<std::string>& image_files) {
    const bool read_only = is_read_only(turn.mode);
    const bool full = turn.mode == PermissionMode::Full;
    const std::string model = cli_model(backend, std::string(turn.model));
    const std::string cli_path = turn.computer_use ? greencode_cli_path() : std::string{};

    std::vector<std::string> cmd;
    auto add = [&cmd](std::initializer_list<std::string> args) { cmd.insert(cmd.end(), args); };
    auto add_effort = [&](const char* flag) {
        if (const std::string level = cli_effort(turn); !level.empty()) add({flag, level});
    };
    bool honors_read_only = true;

    if (backend == "vibe") {
        honors_read_only = false;
        add({"vibe", "-p", prompt, "--output", "streaming", "--approval-policy", "auto-approve"});
        if (!turn.cwd.empty()) add({"--workdir", turn.cwd.string()});
        if (!model.empty()) add({"--model", model});
    } else if (backend == "claude") {
        add({"claude", "-p", "--input-format", "stream-json", "--output-format", "stream-json", "--verbose",
             "--include-partial-messages", "--replay-user-messages"});
        if (!model.empty()) add({"--model", model});
        add_effort("--effort");
        if (read_only) add({"--permission-mode", "plan"});
        // "stdio" sends permission prompts and questions to us as control requests.
        else add({"--permission-mode", "default", "--permission-prompt-tool", "stdio"});
        if (full) add({"--allowedTools", "*"});
        if (!turn.instructions.empty()) add({"--append-system-prompt", std::string(turn.instructions)});
        Json servers = Json::object();
        auto serve = [&servers](const char* name, const std::string& cli, const char* command) -> Json& {
            Json one = Json::object();
            one["command"] = cli;
            one["args"] = Json::array();
            one["args"].push_back(command);
            return servers[name] = std::move(one);
        };
        if (!cli_path.empty()) serve("greencode-computer", cli_path, "mcp-computer");
        if (!turn.helper_socket.empty()) {
            Json env = Json::object();
            env["GREENCODE_HELPER_SOCKET"] = turn.helper_socket;
            serve("greencode", greencode_cli_path(), "mcp-helpers")["env"] = std::move(env);
            add({"--disallowedTools", "Agent,Task"});  // its own helpers would ignore the chosen models
        }
        if (!servers.as_object().empty()) {
            Json mcp = Json::object();
            mcp["mcpServers"] = std::move(servers);
            add({"--mcp-config", mcp.dump()});
        }
    } else if (backend == "codex") {
        add({"codex", "app-server"});  // model, effort and sandbox go in the requests
        if (!cli_path.empty()) {
            add({"-c", "mcp_servers.greencode_computer.command=\"" + json_escape_str(cli_path) + "\""});
            add({"-c", "mcp_servers.greencode_computer.args=[\"mcp-computer\"]"});
        }
    } else if (backend == "pi") {
        add({"pi", "--mode", "json"});
        if (!model.empty()) add({"--model", model});
        add_effort("--thinking");
        if (read_only) add({"--tools", "read,grep,find,ls"});
        add({"-p"});
        for (const std::string& file : image_files) add({"@" + file});
        add({"--", prompt});
    } else if (backend == "opencode") {
        honors_read_only = false;
        add({"opencode", "run", "--format", "json"});
        if (!model.empty()) add({"--model", model});
        add({prompt});
    } else if (backend == "hermes") {
        honors_read_only = false;
        add({"hermes", "chat", "--format", "stream-json"});
        if (!model.empty()) add({"--model", model});
        add_effort("--reasoning");
        if (full) add({"--yolo"});
        add({"--query=" + prompt});
    } else {
        honors_read_only = false;
        cmd = cfg.command;
        if (cmd.empty()) cmd = {std::string(backend)};
        add({prompt});
    }
    if (read_only && !honors_read_only)
        return Result<std::vector<std::string>>::failure(
            std::string(backend) + " has no plan or approval mode, so it cannot run read-only; "
                                   "switch this thread to Ask or Full access");
    if (!cfg.command.empty()) cmd[0] = cfg.command[0];  // the configured executable
    return Result<std::vector<std::string>>::success(std::move(cmd));
}

// An approval or answer the agent waits for.
struct PendingAsk {
    Event event;
    bool shown = false;
    std::future<Decision> decision;
    std::future<std::string> answer;
    std::function<void(std::optional<Decision>, const std::string&)> done;
};

struct CliStreamState {
    EventQueue* events = nullptr;
    std::string backend_name;

    // Two-way agents (is_duplex) only.
    const BackendTurn* turn = nullptr;
    std::string prompt;
    std::set<std::string>* always_allowed = nullptr;
    std::string outgoing;    // waiting to be written to the agent's stdin
    bool turn_over = false;  // the agent finished everything it was sent
    std::deque<PendingAsk> asks;
    std::set<std::string> streamed;  // messages already shown through deltas
    std::string streaming_id;
    int messages_sent = 0;
    int messages_seen = 0;
    int64_t next_request = 1;
    std::map<int64_t, std::string> requests;  // codex: open requests (method, or the steered text)
    std::string thread_id;
    std::string turn_id;
    std::map<std::string, std::string> edit_paths;  // codex: files of each edit, for its approval

    // Claude's background helpers outlive a `result`: each one that ends wakes it for another.
    std::map<std::string, std::string> agent_root;  // helper's tool call -> the top-level one shown
    std::map<std::string, int> agent_steps;
    std::map<std::string, std::string> helper_reply;  // codex: a helper's last message
    std::set<std::string> background_agents;        // still working
    bool wake_pending = false;  // a helper ended after the current round began
    bool may_wake = false;      // the round ended; over unless another one starts soon
    std::string last_text_id;   // message that wrote the latest text, "" after a tool
    bool text_open = false;     // the reply is mid-sentence, so helpers' edits wait in `held`
    std::vector<Event> held;

    void send(const Json& message) { outgoing += message.dump() + "\n"; }

    // Lets the mode or an earlier "Always" decide; otherwise the user does.
    void ask_permission(const std::string& id, const std::string& name, const Json& input,
                        std::function<void(bool)> reply) {
        if (turn->mode == PermissionMode::Full || is_helper_tool(name)) return reply(true);
        if (turn->mode == PermissionMode::AutoApprove) {
            const std::string summary = input.is_object()
                ? (input.contains("command") ? input.get_str("command")
                                             : input.get_str("file_path", input.get_str("path")))
                : std::string();
            if (PermissionEngine::is_safe_auto_approve(name, summary)) return reply(true);
        } else if (turn->mode != PermissionMode::Ask) {
            return reply(false);
        }
        PendingAsk ask;
        ask.event.kind = Event::Kind::PermissionRequest;
        ask.event.id = id;
        ask.event.name = name;
        ask.event.input = input;
        ask.event.permission_reply = std::make_shared<std::promise<Decision>>();
        ask.decision = ask.event.permission_reply->get_future();
        ask.done = [this, name, reply = std::move(reply)](std::optional<Decision> d, const std::string&) {
            if (d == Decision::Always) always_allowed->insert(name);
            reply(d && *d != Decision::Deny);
        };
        asks.push_back(std::move(ask));
    }

    // Asks `questions` ({question, options}) in turn; `reply` gets one answer each ("" = dismissed).
    void ask_questions(const Json& questions, std::function<void(const std::vector<std::string>&)> reply) {
        const size_t total = questions.as_array().size();
        if (total == 0) return reply({});
        auto answers = std::make_shared<std::vector<std::string>>();
        for (const Json& q : questions.as_array()) {
            PendingAsk ask;
            ask.event.kind = Event::Kind::QuestionRequest;
            ask.event.text = q.get_str("question");
            ask.event.input = Json::object();
            ask.event.input["options"] = q["options"].is_array() ? q["options"] : Json::array();
            ask.event.input["allow_custom"] = true;
            ask.event.question_reply = std::make_shared<std::promise<std::string>>();
            ask.answer = ask.event.question_reply->get_future();
            ask.done = [answers, total, reply](std::optional<Decision>, const std::string& answer) {
                answers->push_back(answer);
                if (answers->size() == total) reply(*answers);
            };
            asks.push_back(std::move(ask));
        }
    }

    // Shows one ask at a time (the UI has a single card) and hands finished ones back.
    void service_asks() {
        while (!asks.empty()) {
            PendingAsk& ask = asks.front();
            const bool permission = ask.event.kind == Event::Kind::PermissionRequest;
            std::optional<Decision> decision;
            std::string answer;
            if (permission && !ask.shown && always_allowed->count(ask.event.name) > 0) {
                decision = Decision::Allow;
            } else {
                if (!ask.shown) {
                    ask.shown = true;
                    Event event = ask.event;  // the ask keeps its kind and name for the checks here
                    ask.event.permission_reply.reset();
                    ask.event.question_reply.reset();
                    events->push(std::move(event));
                }
                const auto now = std::chrono::seconds(0);
                if (permission ? ask.decision.wait_for(now) != std::future_status::ready
                               : ask.answer.wait_for(now) != std::future_status::ready)
                    return;
                try {
                    if (permission) decision = ask.decision.get();
                    else answer = ask.answer.get();
                } catch (const std::future_error&) {  // dropped unanswered: denied / dismissed
                }
            }
            auto done = std::move(ask.done);
            asks.pop_front();
            done(decision, answer);
        }
    }

    bool in_tool_call = false;
    std::string current_tool_id;
    std::string current_tool_name;
    bool failed = false;     // an error was shown; the exit code adds nothing
    std::string last_error;  // reported only if the run then fails
    std::set<std::string> open_items;
    int tool_seq = 0;
    uint64_t context_tokens = 0;  // claude: its totals add up every request of the round

    void emit_usage(uint64_t input, uint64_t output, uint64_t cache_read, uint64_t cache_write) {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::UsageUpdate;
        ev.usage.input = input;
        ev.usage.output = output;
        ev.usage.cache_read = cache_read;
        ev.usage.cache_write = cache_write;
        ev.context_tokens = context_tokens;
        events->push(std::move(ev));
    }

    void emit_text(const std::string& text) {
        if (text.empty() || !events) return;
        Event ev;
        ev.kind = Event::Kind::TextDelta;
        ev.text = text;
        events->push(std::move(ev));
    }

    void emit_thinking(const std::string& text) {
        if (text.empty() || !events) return;
        Event ev;
        ev.kind = Event::Kind::ThinkingDelta;
        ev.text = text;
        events->push(std::move(ev));
    }

    void emit_tool_start(const std::string& id, const std::string& name, const Json& input) {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::ToolStart;
        ev.id = id;
        ev.name = name;
        ev.input = input;
        events->push(std::move(ev));
        in_tool_call = true;
        current_tool_id = id;
        current_tool_name = name;
    }

    void emit_tool_end(const std::string& id, const std::string& output, bool is_error) {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::ToolEnd;
        ev.id = id;
        ev.text = output;
        ev.is_error = is_error;
        events->push(std::move(ev));
        in_tool_call = false;
        current_tool_id.clear();
        current_tool_name.clear();
    }

    void emit_committed(const std::string& text) {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::UserMessageCommitted;
        ev.text = text;
        events->push(std::move(ev));
    }

    void emit_done() {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::Done;
        events->push(std::move(ev));
    }

    void emit_error(const std::string& msg) {
        failed = true;
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::Error;
        ev.text = msg;
        events->push(std::move(ev));
    }
};

void parse_vibe_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (type == "message" || type == "assistant") {
        const std::string role = j.get_str("role");
        if (role == "assistant") {
            if (j.contains("content")) {
                const Json& content = j["content"];
                if (content.is_string()) {
                    st.emit_text(content.as_string());
                } else if (content.is_array()) {
                    for (const auto& part : content.as_array()) {
                        const std::string ptype = part.get_str("type");
                        if (ptype == "text") {
                            st.emit_text(part.get_str("text"));
                        } else if (ptype == "thinking") {
                            st.emit_thinking(part.get_str("thinking"));
                        } else if (ptype == "tool_use") {
                            st.emit_tool_start(part.get_str("id"), part.get_str("name"),
                                               part["input"]);
                        } else if (ptype == "tool_result") {
                            st.emit_tool_end(part.get_str("tool_use_id"),
                                             part.get_str("content"),
                                             part.get_bool("is_error", false));
                        }
                    }
                }
            }
        }
    } else if (type == "content_block_delta") {
        const Json& delta = j["delta"];
        const std::string dtype = delta.get_str("type");
        if (dtype == "text_delta") {
            st.emit_text(delta.get_str("text"));
        } else if (dtype == "thinking_delta") {
            st.emit_thinking(delta.get_str("thinking"));
        }
    } else if (type == "tool_use") {
        st.emit_tool_start(j.get_str("id"), j.get_str("name"), j["input"]);
    } else if (type == "tool_result") {
        st.emit_tool_end(j.get_str("tool_use_id"), j.get_str("content"),
                         j.get_bool("is_error", false));
    } else if (type == "done" || type == "result") {
        st.emit_done();
    } else if (type == "error") {
        st.emit_error(j.get_str("message", j.get_str("error")));
    }
}

// Tool output is a plain string or an array of text blocks.
std::string content_text(const Json& content) {
    if (content.is_string()) return content.as_string();
    std::string out;
    if (content.is_array())
        for (const Json& part : content.as_array()) out += part.get_str("text");
    return out;
}

uint64_t token_count(const Json& usage, std::string_view key) {
    return static_cast<uint64_t>(std::max<int64_t>(0, usage.get_int(key)));
}

void claude_send(CliStreamState& st, const std::string& text, const std::vector<ImageAttachment>& images) {
    Json content = Json::array();
    Json block = Json::object();
    block["type"] = "text";
    block["text"] = text;
    content.push_back(std::move(block));
    for (const ImageAttachment& image : images) {
        Json source = Json::object();
        source["type"] = "base64";
        source["media_type"] = image.mime_type;
        source["data"] = image.data_base64;
        Json part = Json::object();
        part["type"] = "image";
        part["source"] = std::move(source);
        content.push_back(std::move(part));
    }
    Json message = Json::object();
    message["role"] = "user";
    message["content"] = std::move(content);
    Json line = Json::object();
    line["type"] = "user";
    line["message"] = std::move(message);
    st.send(line);
    ++st.messages_sent;
}

void claude_control_request(CliStreamState& st, const Json& j) {
    const Json& request = j["request"];
    const std::string request_id = j.get_str("request_id");
    auto respond = [&st, request_id](Json body) {
        Json response = Json::object();
        response["subtype"] = "success";
        response["request_id"] = request_id;
        response["response"] = std::move(body);
        Json line = Json::object();
        line["type"] = "control_response";
        line["response"] = std::move(response);
        st.send(line);
    };
    auto decide = [respond](bool allow, const Json& input, const char* why) {
        Json body = Json::object();
        body["behavior"] = allow ? "allow" : "deny";
        if (allow) body["updatedInput"] = input;
        else body["message"] = why;
        respond(std::move(body));
    };
    if (request.get_str("subtype") != "can_use_tool") {
        Json response = Json::object();
        response["subtype"] = "error";
        response["request_id"] = request_id;
        response["error"] = "unsupported request";
        Json line = Json::object();
        line["type"] = "control_response";
        line["response"] = std::move(response);
        return st.send(line);
    }
    const std::string tool = request.get_str("tool_name");
    const Json input = request["input"];
    if (tool == "AskUserQuestion") {
        return st.ask_questions(input["questions"], [input, decide](const std::vector<std::string>& given) {
            Json answers = Json::object();
            for (size_t i = 0; i < given.size(); ++i)
                if (!given[i].empty()) answers[input["questions"].as_array()[i].get_str("question")] = given[i];
            Json updated = input;
            const bool any = !answers.as_object().empty();
            updated["answers"] = std::move(answers);
            decide(any, updated, "The user dismissed the question");
        });
    }
    st.ask_permission(request.get_str("tool_use_id"), tool, input,
                      [input, decide](bool allow) { decide(allow, input, "The user denied this"); });
}

bool is_claude_agent(std::string_view tool) { return tool == "Agent" || tool == "Task"; }

// Claude Code frames a helper's report with notes for the model; people only need the
// report, whose lines are indented by two spaces.
std::string claude_report(std::string text) {
    static constexpr std::string_view kStart = "The report follows:\n";
    const size_t frame = text.find("[Subagent hand-back]");
    const size_t start = frame == std::string::npos ? frame : text.find(kStart, frame);
    if (start == std::string::npos) return text;
    std::string out;
    for (size_t at = start + kStart.size(); text.compare(at, 2, "  ") == 0;) {
        const size_t end = std::min(text.find('\n', at), text.size());
        out += (out.empty() ? "" : "\n") + text.substr(at + 2, end - at - 2);
        if (end == text.size()) break;
        at = end + 1;
    }
    return out;
}

void claude_text(CliStreamState& st, const std::string& message_id, const std::string& text) {
    if (text.empty()) return;
    const bool new_message = !st.last_text_id.empty() && st.last_text_id != message_id;
    st.last_text_id = message_id;
    st.emit_text(new_message ? "\n\n" + text : text);
}

void claude_close_text(CliStreamState& st) {
    st.text_open = false;
    if (!st.held.empty()) st.last_text_id.clear();
    for (Event& ev : st.held) st.events->push(std::move(ev));
    st.held.clear();
}

// Messages of a helper. Its card shows the latest step; only file edits join the
// thread itself, because the turn's file list and undo are built from them.
void claude_helper_message(CliStreamState& st, const Json& j, const std::string& parent) {
    const auto found = st.agent_root.find(parent);
    const std::string root = found == st.agent_root.end() ? parent : found->second;
    const Json& content = j["message"]["content"];
    if (!st.events || !content.is_array()) return;
    auto pass = [&st](Event ev) {
        if (st.text_open) st.held.push_back(std::move(ev));
        else {
            st.last_text_id.clear();
            st.events->push(std::move(ev));
        }
    };
    for (const auto& block : content.as_array()) {
        const std::string btype = block.get_str("type");
        const std::string id = btype == "tool_use" ? block.get_str("id") : block.get_str("tool_use_id");
        if (btype == "tool_use") {
            const std::string name = block.get_str("name");
            const Json& input = block["input"];
            if (is_claude_agent(name)) st.agent_root[id] = root;
            if (name == "Edit" || name == "Write" || name == "MultiEdit" || name == "NotebookEdit") {
                Event ev;
                ev.kind = Event::Kind::ToolStart;
                ev.id = id;
                ev.name = name;
                ev.input = input;
                pass(std::move(ev));
                st.open_items.insert(id);
            }
            std::string detail;
            for (const char* key : {"command", "file_path", "pattern", "description"})
                if (detail.empty() && input.is_object()) detail = input.get_str(key);
            Event up;
            up.kind = Event::Kind::SubagentUpdate;
            up.id = root;
            up.text = name + (detail.empty() ? "" : " " + detail.substr(0, detail.find('\n')));
            up.input = Json::object();
            up.input["steps"] = static_cast<int64_t>(++st.agent_steps[root]);
            up.input["model"] = j["message"].get_str("model");
            st.events->push(std::move(up));
        } else if (btype == "tool_result" && st.open_items.erase(id) > 0) {
            Event ev;
            ev.kind = Event::Kind::ToolEnd;
            ev.id = id;
            ev.text = content_text(block["content"]);
            ev.is_error = block.get_bool("is_error", false);
            pass(std::move(ev));
        }
    }
}

void claude_system(CliStreamState& st, const Json& j) {
    const std::string subtype = j.get_str("subtype");
    const std::string call = j.get_str("tool_use_id");
    if (subtype == "init") {  // every round starts with one
        st.wake_pending = st.may_wake = false;
    } else if (subtype == "task_started" && j.get_str("task_type") == "local_agent" &&
               j.get_bool("is_backgrounded", false) && !j.get_bool("owned_by_subagent", false)) {
        st.background_agents.insert(call);
    } else if (subtype == "task_notification" && st.background_agents.erase(call) > 0) {
        const std::string status = j.get_str("status");
        claude_close_text(st);
        st.last_text_id.clear();
        st.emit_tool_end(call, j.get_str("summary"), !status.empty() && status != "completed");
        st.wake_pending = true;
    }
}

void parse_claude_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (const Json& parent = j["parent_tool_use_id"]; parent.is_string() && (type == "assistant" || type == "user")) {
        return claude_helper_message(st, j, parent.as_string());
    }
    if (type == "control_request") {
        claude_control_request(st, j);
    } else if (type == "stream_event") {
        if (j["parent_tool_use_id"].is_string()) return;  // a subagent's text is not the reply
        const Json& ev = j["event"];
        if (ev.get_str("type") == "message_start") {
            st.streaming_id = ev["message"].get_str("id");
            if (const Json& u = ev["message"]["usage"]; u.is_object())
                st.context_tokens = token_count(u, "input_tokens") + token_count(u, "cache_read_input_tokens") +
                                    token_count(u, "cache_creation_input_tokens");
        } else if (ev.get_str("type") == "content_block_start") {
            st.text_open = ev["content_block"].get_str("type") == "text";
        } else if (ev.get_str("type") == "content_block_stop" || ev.get_str("type") == "message_stop") {
            claude_close_text(st);
        } else if (ev.get_str("type") == "content_block_delta") {
            const std::string text = ev["delta"].get_str("text");
            const std::string thinking = ev["delta"].get_str("thinking");
            claude_text(st, st.streaming_id, text);
            if (!thinking.empty()) st.emit_thinking(thinking);
            if (!text.empty() || !thinking.empty()) st.streamed.insert(st.streaming_id);
        }
    } else if (type == "assistant") {
        const Json& msg = j["message"];
        const bool shown = st.streamed.count(msg.get_str("id")) > 0;
        if (msg.contains("content")) {
            for (const auto& block : msg["content"].as_array()) {
                const std::string btype = block.get_str("type");
                if (btype == "text") {
                    if (!shown) claude_text(st, msg.get_str("id"), block.get_str("text"));
                } else if (btype == "thinking") {
                    if (!shown) st.emit_thinking(block.get_str("thinking"));
                } else if (btype == "tool_use") {
                    Json input = block["input"];
                    if (is_claude_agent(block.get_str("name")) && input.is_object()) {
                        st.agent_root[block.get_str("id")] = block.get_str("id");
                        input["backend"] = "claude";
                    }
                    st.last_text_id.clear();
                    st.emit_tool_start(block.get_str("id"), block.get_str("name"), input);
                }
            }
        }
    } else if (type == "system") {
        claude_system(st, j);
    } else if (type == "user" && j.get_bool("isReplay", false)) {
        // Claude picked up a message we sent; the first is the prompt, the rest steered.
        if (++st.messages_seen > 1) {
            st.last_text_id.clear();
            st.emit_committed(content_text(j["message"]["content"]));
        }
    } else if (type == "user") {
        const Json& msg = j["message"];
        if (msg.contains("content")) {
            for (const auto& block : msg["content"].as_array()) {
                // "Launched" is no answer: a background helper ends with its notification.
                if (block.get_str("type") == "tool_result" &&
                    st.background_agents.count(block.get_str("tool_use_id")) == 0) {
                    const std::string id = block.get_str("tool_use_id");
                    const std::string text = content_text(block["content"]);
                    st.emit_tool_end(id, st.agent_root.count(id) > 0 ? claude_report(text) : text,
                                     block.get_bool("is_error", false));
                }
            }
        }
    } else if (type == "result") {
        claude_close_text(st);
        if (const Json& u = j["usage"]; u.is_object())
            st.emit_usage(token_count(u, "input_tokens"), token_count(u, "output_tokens"),
                          token_count(u, "cache_read_input_tokens"), token_count(u, "cache_creation_input_tokens"));
        const bool failed = j.get_bool("is_error", false);
        if (failed) st.emit_error("claude: " + j.get_str("result", j.get_str("subtype")));
        // A message steered in too late for this result starts another one.
        if (failed) st.turn_over = true;
        else if (st.messages_seen != 0 && st.messages_seen < st.messages_sent) return;
        else if (!st.background_agents.empty()) return;
        else if (st.wake_pending) st.may_wake = true;
        else st.turn_over = true;
    } else if (type == "error") {
        st.emit_error(j.get_str("message", "unknown claude error"));
    }
}

void codex_request(CliStreamState& st, const std::string& method, Json params, const std::string& steered = {}) {
    Json line = Json::object();
    line["id"] = st.next_request;
    line["method"] = method;
    line["params"] = std::move(params);
    st.requests[st.next_request++] = steered.empty() ? method : "steer:" + steered;
    st.send(line);
}

void codex_send(CliStreamState& st, const std::string& text, const std::vector<ImageAttachment>& images) {
    Json input = Json::array();
    Json part = Json::object();
    part["type"] = "text";
    part["text"] = text;
    part["text_elements"] = Json::array();
    input.push_back(std::move(part));
    for (const ImageAttachment& image : images) {
        Json picture = Json::object();
        picture["type"] = "image";
        picture["url"] = "data:" + image.mime_type + ";base64," + image.data_base64;
        input.push_back(std::move(picture));
    }
    Json params = Json::object();
    params["threadId"] = st.thread_id;
    params["input"] = std::move(input);
    if (!st.turn_id.empty()) {
        params["expectedTurnId"] = st.turn_id;
        return codex_request(st, "turn/steer", std::move(params), text);
    }
    if (const std::string effort = cli_effort(*st.turn); !effort.empty()) params["effort"] = effort;
    codex_request(st, "turn/start", std::move(params));
}

void codex_start(CliStreamState& st) {
    Json info = Json::object();
    info["name"] = "greencode";
    info["title"] = "GreenCode";
    info["version"] = GREENCODE_VERSION;
    Json params = Json::object();
    params["clientInfo"] = std::move(info);
    codex_request(st, "initialize", std::move(params));
}

void codex_response(CliStreamState& st, const Json& j) {
    const auto it = st.requests.find(j.get_int("id"));
    if (it == st.requests.end()) return;
    const std::string method = it->second;
    st.requests.erase(it);
    if (j.contains("error")) {
        if (method.starts_with("steer:")) {  // the turn had just ended
            st.turn_id.clear();
            return codex_send(st, method.substr(6), {});
        }
        st.emit_error("codex: " + j["error"].get_str("message", method + " failed"));
        st.turn_over = true;
        return;
    }
    if (method == "initialize") {
        Json ready = Json::object();
        ready["method"] = "initialized";
        st.send(ready);
        const PermissionMode mode = st.turn->mode;
        Json params = Json::object();
        params["cwd"] = st.turn->cwd.string();
        if (const std::string model = cli_model("codex", std::string(st.turn->model)); !model.empty()) params["model"] = model;
        params["sandbox"] = is_read_only(mode)              ? "read-only"
                            : mode == PermissionMode::Full ? "danger-full-access"
                                                           : "workspace-write";
        // "untrusted" asks before edits and before commands that are not plain reads.
        // AutoApprove uses "on-request" so safe workspace writes run while risky commands ask.
        params["approvalPolicy"] = mode == PermissionMode::Ask           ? "untrusted"
                                   : mode == PermissionMode::AutoApprove ? "on-request"
                                                                         : "never";
        if (const std::string helper = cli_model("codex", st.turn->subagent_model); !helper.empty()) {
            params["config"] = Json::object();
            params["config"]["agents.default_subagent_model"] = helper;
        }
        if (!st.turn->helper_socket.empty()) {
            Json server = Json::object();
            server["command"] = greencode_cli_path();
            server["args"] = Json::array();
            server["args"].push_back("mcp-helpers");
            server["env"] = Json::object();
            server["env"]["GREENCODE_HELPER_SOCKET"] = st.turn->helper_socket;
            server["tool_timeout_sec"] = static_cast<int64_t>(3600);
            server["default_tools_approval_mode"] = "approve";
            if (!params.contains("config")) params["config"] = Json::object();
            params["config"]["mcp_servers.greencode"] = std::move(server);
            params["config"]["agents.enabled"] = false;  // its own helpers would ignore the chosen models
        }
        if (!st.turn->instructions.empty()) params["developerInstructions"] = std::string(st.turn->instructions);
        codex_request(st, "thread/start", std::move(params));
    } else if (method == "thread/start") {
        st.thread_id = j["result"]["thread"].get_str("id");
        codex_send(st, st.prompt, st.turn->images);
    } else if (method == "turn/start") {
        st.turn_id = j["result"]["turn"].get_str("id");
    } else if (method.starts_with("steer:") && st.turn_id.empty() && st.requests.empty()) {
        st.turn_over = true;  // accepted, but the turn's end was reported first
    }
}

void codex_server_request(CliStreamState& st, const Json& j) {
    const std::string method = j.get_str("method");
    const Json& params = j["params"];
    const Json id = j["id"];
    auto respond = [&st, id](Json result) {
        Json line = Json::object();
        line["id"] = id;
        line["result"] = std::move(result);
        st.send(line);
    };
    if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval") {
        const bool command = method == "item/commandExecution/requestApproval";
        const std::string item = params.get_str("itemId");
        Json input = Json::object();
        if (command) input["command"] = params.get_str("command");
        else if (const auto edit = st.edit_paths.find(item); edit != st.edit_paths.end()) input["path"] = edit->second;
        if (const std::string reason = params.get_str("reason"); !reason.empty()) input["reason"] = reason;
        st.ask_permission(item, command ? "shell" : "edit", input, [respond](bool allow) {
            Json result = Json::object();
            result["decision"] = allow ? "accept" : "decline";
            respond(std::move(result));
        });
    } else if (method == "item/permissions/requestApproval") {
        const Json wanted = params["permissions"];
        Json input = Json::object();
        input["reason"] = params.get_str("reason");
        input["permissions"] = wanted;
        st.ask_permission(params.get_str("itemId"), "extra permissions", input, [respond, wanted](bool allow) {
            Json result = Json::object();
            result["permissions"] = allow ? wanted : Json::object();
            result["scope"] = "turn";
            respond(std::move(result));
        });
    } else if (method == "item/tool/requestUserInput") {
        const Json questions = params["questions"];
        st.ask_questions(questions, [respond, questions](const std::vector<std::string>& given) {
            Json answers = Json::object();
            for (size_t i = 0; i < given.size(); ++i) {
                Json one = Json::object();
                one["answers"] = Json::array();
                if (!given[i].empty()) one["answers"].push_back(given[i]);
                answers[questions.as_array()[i].get_str("id")] = std::move(one);
            }
            Json result = Json::object();
            result["answers"] = std::move(answers);
            respond(std::move(result));
        });
    } else if (method == "mcpServer/elicitation/request") {
        Json result = Json::object();
        result["action"] = "decline";
        respond(std::move(result));
    } else {
        Json error = Json::object();
        error["code"] = -32601;
        error["message"] = "Method not found: " + method;
        Json line = Json::object();
        line["id"] = id;
        line["error"] = std::move(error);
        st.send(line);
    }
}

// A codex helper is a thread of its own; its card is keyed by that thread's id.
void codex_helper_activity(CliStreamState& st, const Json& item) {
    const std::string thread = item.get_str("agentThreadId");
    const std::string kind = item.get_str("kind");
    if (kind == "started") {
        if (!st.background_agents.insert(thread).second) return;  // reported again when the item completes
        std::string role = item.get_str("agentPath");
        role.erase(0, role.rfind('/') + 1);
        std::replace(role.begin(), role.end(), '_', ' ');
        Json input = Json::object();
        input["backend"] = "codex";
        input["role"] = role;
        input["model"] = item.get_str("model");
        st.emit_tool_start(thread, "spawn_subagent", input);
    } else if ((kind == "completed" || kind == "interrupted") && st.background_agents.erase(thread) > 0) {
        st.emit_tool_end(thread, st.helper_reply[thread], kind == "interrupted");
    }
}

void codex_item(CliStreamState& st, const Json& item, bool done) {
    const std::string id = item.get_str("id");
    const std::string kind = item.get_str("type");
    if (kind == "userMessage") {
        // The first is the prompt, the rest steered.
        if (done && ++st.messages_seen > 1) st.emit_committed(content_text(item["content"]));
        return;
    }
    if (kind == "agentMessage" || kind == "reasoning") {
        if (!done || st.streamed.count(id) > 0) return;
        if (kind == "agentMessage") return st.emit_text(item.get_str("text"));
        for (const Json& part : item["summary"].as_array()) st.emit_thinking(part.as_string() + "\n");
        return;
    }
    if (kind == "subAgentActivity") return codex_helper_activity(st, item);
    std::string name;
    Json input = Json::object();
    std::string output;
    if (kind == "commandExecution") {
        name = "shell";
        input["command"] = item.get_str("command");
        output = item.get_str("aggregatedOutput");
    } else if (kind == "fileChange") {
        name = "edit";
        std::string paths;
        for (const Json& change : item["changes"].as_array()) {
            if (!output.empty()) output += "\n";
            output += change["kind"].get_str("type") + " " + change.get_str("path");
            paths += (paths.empty() ? "" : ", ") + change.get_str("path");
        }
        st.edit_paths[id] = paths;
        input["path"] = item["changes"].as_array().empty() ? "" : item["changes"].as_array()[0].get_str("path");
    } else if (kind == "mcpToolCall") {
        name = item.get_str("server") + "." + item.get_str("tool");
        input = item["arguments"];
        output = item["error"].is_object() ? item["error"].get_str("message") : content_text(item["result"]["content"]);
    } else if (kind == "webSearch") {
        name = "web_search";
        input["query"] = item.get_str("query");
    } else {
        return;
    }
    // Short items may complete without a start event.
    if (!done || st.open_items.count(id) == 0) st.emit_tool_start(id, name, input);
    if (!done) {
        st.open_items.insert(id);
        return;
    }
    st.open_items.erase(id);
    const std::string status = item.get_str("status");
    st.emit_tool_end(id, output, status == "failed" || status == "declined" || item.get_int("exitCode") != 0);
}

// As with claude, only a helper's file edits join the thread; its card shows the latest step.
void codex_helper_item(CliStreamState& st, const std::string& thread, const Json& item, bool done) {
    const std::string kind = item.get_str("type");
    if (kind == "agentMessage") {
        if (done) st.helper_reply[thread] = item.get_str("text");
        return;
    }
    if (kind == "fileChange") codex_item(st, item, done);
    if (done || (kind != "fileChange" && kind != "commandExecution")) return;
    Event up;
    up.kind = Event::Kind::SubagentUpdate;
    up.id = thread;
    up.text = kind == "fileChange" ? "edit " + st.edit_paths[item.get_str("id")] : "shell " + item.get_str("command");
    up.text.resize(std::min(up.text.size(), up.text.find('\n')));
    up.input = Json::object();
    up.input["steps"] = static_cast<int64_t>(++st.agent_steps[thread]);
    st.events->push(std::move(up));
}

// `codex app-server`: JSON-RPC over stdio, one thread and usually one turn per run.
void parse_codex_line(CliStreamState& st, const Json& j) {
    const std::string method = j.get_str("method");
    if (method.empty()) return codex_response(st, j);
    if (j.contains("id")) return codex_server_request(st, j);
    const Json& params = j["params"];
    if (const std::string thread = params.get_str("threadId"); thread != st.thread_id) {
        if (st.background_agents.count(thread) > 0 && (method == "item/started" || method == "item/completed"))
            codex_helper_item(st, thread, params["item"], method == "item/completed");
        return;
    }
    if (method == "item/started" || method == "item/completed") {
        codex_item(st, params["item"], method == "item/completed");
    } else if (method == "item/agentMessage/delta") {
        st.streamed.insert(params.get_str("itemId"));
        st.emit_text(params.get_str("delta"));
    } else if (method == "item/reasoning/summaryTextDelta") {
        st.streamed.insert(params.get_str("itemId"));
        st.emit_thinking(params.get_str("delta"));
    } else if (method == "thread/tokenUsage/updated") {
        const Json& u = params["tokenUsage"]["last"];
        const uint64_t cached = token_count(u, "cachedInputTokens");
        const uint64_t input = token_count(u, "inputTokens");  // includes the cached part
        st.emit_usage(input > cached ? input - cached : 0, token_count(u, "outputTokens"), cached,
                      token_count(u, "cacheWriteInputTokens"));
    } else if (method == "turn/completed") {
        st.turn_id.clear();
        if (params["turn"].get_str("status") == "failed")
            st.emit_error("codex: " + params["turn"]["error"].get_str("message", "the turn failed"));
        // An unanswered turn/steer may still come back as "too late" and start another turn.
        st.turn_over = st.failed || st.requests.empty();
    }
}

// `pi --mode json`: message_update carries the deltas, message_end the usage and any error.
void parse_pi_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (type == "message_update") {
        const Json& ev = j["assistantMessageEvent"];
        const std::string kind = ev.get_str("type");
        if (kind == "text_delta") st.emit_text(ev.get_str("delta"));
        else if (kind == "thinking_delta") st.emit_thinking(ev.get_str("delta"));
    } else if (type == "tool_execution_start") {
        st.emit_tool_start(j.get_str("toolCallId"), j.get_str("toolName"), j["args"]);
    } else if (type == "tool_execution_end") {
        st.emit_tool_end(j.get_str("toolCallId"), content_text(j["result"]["content"]), j.get_bool("isError", false));
    } else if (type == "message_end" && j["message"].get_str("role") == "assistant") {
        const Json& message = j["message"];
        const Json& u = message["usage"];
        st.emit_usage(token_count(u, "input"), token_count(u, "output"), token_count(u, "cacheRead"),
                      token_count(u, "cacheWrite"));
        // pi retries some failures itself, so only the last message decides.
        st.last_error = message.get_str("stopReason") == "error" ? message.get_str("errorMessage", "request failed") : "";
    } else if (type == "agent_end" && !st.last_error.empty() && !j.get_bool("willRetry", false)) {
        st.emit_error("pi: " + st.last_error);
    }
}

// `hermes chat --format stream-json`.
void parse_hermes_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (type == "text") {
        st.emit_text(j.get_str("text"));
    } else if (type == "tool_use") {
        // Older versions send no id; a result then belongs to the latest call.
        st.emit_tool_start(j.get_str("tool_call_id", "hermes-" + std::to_string(++st.tool_seq)), j.get_str("name"), j["input"]);
    } else if (type == "tool_result") {
        st.emit_tool_end(j.get_str("tool_call_id", st.current_tool_id), j.get_str("output"),
                         j.get_bool("is_error", false));
    } else if (type == "result") {
        const Json& u = j["tokens"];
        st.emit_usage(token_count(u, "input"), token_count(u, "output"), token_count(u, "cache_read"),
                      token_count(u, "cache_write"));
        if (j.get_int("exit_code") != 0) st.emit_error("hermes: " + j.get_str("error", j.get_str("text")));
        st.emit_done();
    }
}

void parse_generic_json_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");

    if (type == "text" || type == "message" || type == "assistant" ||
        type == "content" || type == "delta") {
        if (j.contains("text")) {
            st.emit_text(j.get_str("text"));
        } else if (j.contains("content")) {
            const Json& c = j["content"];
            if (c.is_string()) {
                st.emit_text(c.as_string());
            }
        } else if (j.contains("delta")) {
            const Json& d = j["delta"];
            if (d.is_string()) {
                st.emit_text(d.as_string());
            } else if (d.contains("content")) {
                st.emit_text(d.get_str("content"));
            }
        }
    } else if (type == "tool_use" || type == "tool_call" || type == "function_call") {
        st.emit_tool_start(j.get_str("id", j.get_str("call_id")),
                           j.get_str("name"),
                           j["input"].is_null() ? j["arguments"] : j["input"]);
    } else if (type == "tool_result" || type == "tool_output" ||
               type == "function_call_output") {
        st.emit_tool_end(j.get_str("tool_use_id", j.get_str("call_id")),
                         j.get_str("content", j.get_str("output")),
                         j.get_bool("is_error", false));
    } else if (type == "done" || type == "complete" || type == "result" ||
               type == "turn.completed") {
        st.emit_done();
    } else if (type == "error") {
        st.emit_error(j.get_str("message", j.get_str("error")));
    } else if (type == "thinking" || type == "reasoning") {
        st.emit_thinking(j.get_str("text", j.get_str("thinking")));
    }
}

void parse_stream_line(CliStreamState& st, std::string_view line) {
    if (line.empty()) return;

    std::string err;
    auto json = Json::parse(line, &err);
    if (json.has_value()) {
        if (st.backend_name == "vibe") {
            parse_vibe_line(st, *json);
        } else if (st.backend_name == "claude") {
            parse_claude_line(st, *json);
        } else if (st.backend_name == "codex") {
            parse_codex_line(st, *json);
        } else if (st.backend_name == "pi") {
            parse_pi_line(st, *json);
        } else if (st.backend_name == "hermes") {
            parse_hermes_line(st, *json);
        } else {
            parse_generic_json_line(st, *json);
        }
        return;
    }

    st.emit_text(std::string(line) + "\n");
}

}  // namespace

// Attachments written out for a CLI that takes image paths; removed after the turn.
class ImageFiles {
public:
    explicit ImageFiles(const std::vector<ImageAttachment>& images) {
        if (images.empty()) return;
        std::string pattern = (std::filesystem::temp_directory_path() / "greencode-img-XXXXXX").string();
        if (!mkdtemp(pattern.data())) return;
        dir_ = pattern;
        for (const ImageAttachment& image : images) {
            const auto bytes = crypto::base64_decode(image.data_base64);
            if (!bytes) continue;
            const std::string ext = image.mime_type == "image/jpeg" ? "jpg" : image.mime_type.substr(image.mime_type.find('/') + 1);
            const auto path = dir_ / (std::to_string(paths.size() + 1) + "." + ext);
            std::ofstream(path, std::ios::binary)
                .write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
            paths.push_back(path.string());
        }
    }
    ~ImageFiles() {
        std::error_code ec;
        if (!dir_.empty()) std::filesystem::remove_all(dir_, ec);
    }
    ImageFiles(const ImageFiles&) = delete;
    ImageFiles& operator=(const ImageFiles&) = delete;

    std::vector<std::string> paths;

private:
    std::filesystem::path dir_;
};

class ExternalCliBackend final : public IBackend {
public:
    explicit ExternalCliBackend(BackendCfg cfg) : cfg_(std::move(cfg)) {}

    bool can_steer() const override { return is_duplex(cfg_.name); }

    // Sent as soon as the agent can take it. Text that arrives as the turn ends opens the next one.
    void steer(std::string_view text) override {
        std::lock_guard<std::mutex> lock(steer_mu_);
        steers_.emplace_back(text);
    }
    ~ExternalCliBackend() override { shutdown(); }

    std::string name() const override { return cfg_.name.empty() ? "cli" : cfg_.name; }

    Result<void> run_prompt(
        const BackendTurn& turn,
        EventQueue& events,
        const std::atomic<bool>& cancel_flag) override {
        shutdown();

        const std::filesystem::path& cwd = turn.cwd;
        // Each run is a fresh CLI process, so it gets the thread so far as context.
        std::string prompt(turn.prompt);
        if (!turn.history.empty())
            prompt = "Earlier conversation in this thread, for context:\n" + std::string(turn.history) +
                     "\n\nCurrent request:\n" + prompt;
        const std::string backend_name = cfg_.name.empty() ? "cli" : cfg_.name;
        const bool duplex = is_duplex(backend_name);
        const ImageFiles image_files(backend_name == "pi" ? turn.images : std::vector<ImageAttachment>{});
        if (!turn.images.empty() && !duplex && image_files.paths.empty()) {
            Event ev;
            ev.kind = Event::Kind::Notify;
            ev.text = backend_name + " takes text only; the image stays in this thread but was not sent to it";
            events.push(std::move(ev));
        }
        if (backend_name == "pi" && turn.mode == PermissionMode::Ask && !ask_notice_) {
            ask_notice_ = true;
            Event ev;
            ev.kind = Event::Kind::Notify;
            ev.text = "Pi has no approval prompts: in Ask it still edits and runs commands. Use Plan or Read-only to prevent that";
            events.push(std::move(ev));
        }
        auto built = build_cli_command(backend_name, prompt, turn, cfg_, image_files.paths);
        if (!built) return Result<void>::failure(built.err);
        const std::vector<std::string>& cmd = built.value();
        const std::string helper_model =
            backend_name == "claude" ? cli_model(backend_name, turn.subagent_model) : std::string();

        PipePair stdout_pipe;
        PipePair stderr_pipe;
        PipePair stdin_pipe;
        if (!stdout_pipe.open() || !stderr_pipe.open() || (duplex && !stdin_pipe.open())) {
            return Result<void>::failure("failed to create pipes");
        }
        if (duplex) {
            // Another child started meanwhile must not hold the agent's stdin open.
            fcntl(stdin_pipe.write_fd, F_SETFD, FD_CLOEXEC);
            // Writing to an agent that just died must fail with EPIPE, not kill GreenCode.
            std::signal(SIGPIPE, SIG_IGN);
        }

        const pid_t pid = fork();
        if (pid < 0) {
            return Result<void>::failure("fork failed: " + std::string(std::strerror(errno)));
        }

        if (pid == 0) {
            setpgid(0, 0);
            if (duplex) {
                dup2(stdin_pipe.read_fd, STDIN_FILENO);
                stdin_pipe.close_read();
                stdin_pipe.close_write();
            } else if (const int null_fd = ::open("/dev/null", O_RDONLY); null_fd >= 0) {
                // The prompt is an argument; CLIs that also read stdin would wait on the terminal.
                dup2(null_fd, STDIN_FILENO);
            }
            dup2(stdout_pipe.write_fd, STDOUT_FILENO);
            dup2(stderr_pipe.write_fd, STDERR_FILENO);

            stdout_pipe.close_read();
            stdout_pipe.close_write();
            stderr_pipe.close_read();
            stderr_pipe.close_write();

            if (!cwd.empty()) {
                if (chdir(cwd.c_str()) != 0) {
                    _exit(127);
                }
            }

            for (const auto& [k, v] : cfg_.env) {
                setenv(k.c_str(), v.c_str(), 1);
            }
            if (!helper_model.empty()) {
                setenv("CLAUDE_CODE_SUBAGENT_MODEL", helper_model.c_str(), 1);
                // Without this an agent file or the main model may still pick another one.
                setenv("CLAUDE_CODE_SUBAGENT_MODEL_FORCE", "1", 1);
            }

            std::vector<char*> argv;
            argv.reserve(cmd.size() + 1);
            for (const auto& arg : cmd) {
                argv.push_back(const_cast<char*>(arg.c_str()));
            }
            argv.push_back(nullptr);

            execvp(argv[0], argv.data());
            _exit(127);
        }

        pid_ = pid;
        setpgid(pid, pid);
        stdout_pipe.close_write();
        stderr_pipe.close_write();
        stdout_fd_ = stdout_pipe.read_fd;
        stderr_fd_ = stderr_pipe.read_fd;
        stdout_pipe.read_fd = -1;
        stderr_pipe.read_fd = -1;
        stdin_pipe.close_read();
        if (duplex) set_nonblocking(stdin_pipe.write_fd);

        set_nonblocking(stdout_fd_);
        set_nonblocking(stderr_fd_);

        CliStreamState st;
        st.events = &events;
        st.backend_name = backend_name;
        st.turn = &turn;
        st.prompt = prompt;
        st.always_allowed = &always_allowed_;
        if (backend_name == "claude") claude_send(st, prompt, turn.images);
        if (backend_name == "codex") codex_start(st);

        std::string stdout_buf;
        std::string stderr_buf;
        char chunk[8192];

        bool done_sent = false;
        auto last_activity = std::chrono::steady_clock::now();

        while (true) {
            if (cancel_flag.load()) {
                terminate_process();
                Event ev;
                ev.kind = Event::Kind::Done;
                ev.text = "cancelled";
                events.push(std::move(ev));
                done_sent = true;
                break;
            }

            bool read_any = false;

            while (true) {
                const ssize_t n = read(stdout_fd_, chunk, sizeof(chunk));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;
                read_any = true;
                stdout_buf.append(chunk, static_cast<size_t>(n));
            }

            while (true) {
                const ssize_t n = read(stderr_fd_, chunk, sizeof(chunk));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;
                read_any = true;
                constexpr size_t kMaxStderrBytes = 64 * 1024;
                if (stderr_buf.size() < kMaxStderrBytes) {
                    const size_t take = std::min(static_cast<size_t>(n), kMaxStderrBytes - stderr_buf.size());
                    stderr_buf.append(chunk, take);
                }
            }

            size_t pos = 0;
            while (true) {
                const auto nl = stdout_buf.find('\n', pos);
                if (nl == std::string::npos) break;
                std::string_view line(stdout_buf.data() + pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                parse_stream_line(st, line);
                pos = nl + 1;
            }
            if (pos > 0) stdout_buf.erase(0, pos);
            if (read_any || !st.asks.empty()) last_activity = std::chrono::steady_clock::now();
            if (stdin_pipe.write_fd >= 0) service_input(st, stdin_pipe);

            int status = 0;
            const pid_t result = waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                // Drain any remaining bytes written before exit
                while (true) {
                    const ssize_t n = read(stdout_fd_, chunk, sizeof(chunk));
                    if (n > 0) stdout_buf.append(chunk, static_cast<size_t>(n));
                    else if (n < 0 && errno == EINTR) continue;
                    else break;
                }
                while (true) {
                    const ssize_t n = read(stderr_fd_, chunk, sizeof(chunk));
                    if (n > 0 && stderr_buf.size() < 64 * 1024) {
                        stderr_buf.append(chunk, std::min(static_cast<size_t>(n), 64 * 1024 - stderr_buf.size()));
                    } else if (n < 0 && errno == EINTR) continue;
                    else break;
                }
                size_t dpos = 0;
                while (true) {
                    const auto nl = stdout_buf.find('\n', dpos);
                    if (nl == std::string::npos) break;
                    std::string_view line(stdout_buf.data() + dpos, nl - dpos);
                    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                    parse_stream_line(st, line);
                    dpos = nl + 1;
                }
                if (dpos > 0) stdout_buf.erase(0, dpos);
                if (!stdout_buf.empty()) {
                    parse_stream_line(st, stdout_buf);
                    stdout_buf.clear();
                }
                if (!done_sent) {
                    if (!st.failed && !st.turn_over && WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                        std::string err_msg = "CLI exited with code " +
                                              std::to_string(WEXITSTATUS(status));
                        if (!st.last_error.empty()) {
                            err_msg += ": " + st.last_error;
                        } else if (!stderr_buf.empty()) {
                            size_t cap = std::min<size_t>(stderr_buf.size(), 500);
                            while (cap > 0 && (static_cast<unsigned char>(stderr_buf[cap]) & 0xC0) == 0x80) {
                                --cap;
                            }
                            err_msg += ": " + stderr_buf.substr(0, cap);
                        }
                        st.emit_error(err_msg);
                    }
                    st.emit_done();
                    done_sent = true;
                }
                pid_ = -1;
                break;
            }
            if (result < 0 && errno != EINTR) {
                if (!done_sent) {
                    st.emit_done();
                    done_sent = true;
                }
                pid_ = -1;
                break;
            }

            const auto idle = std::chrono::steady_clock::now() - last_activity;
            if (st.may_wake && idle > std::chrono::seconds(5)) st.turn_over = true;
            // The turn is complete; an agent that lingers after its input closed is just stopped.
            const bool lingering = st.turn_over && stdin_pipe.write_fd < 0 && idle > std::chrono::seconds(10);
            if (lingering || idle > std::chrono::minutes(30)) {
                terminate_process();
                if (!lingering) st.emit_error("Stopped: no output from the agent for 30 minutes");
                if (!done_sent) {
                    st.emit_done();
                    done_sent = true;
                }
                break;
            }

            if (!read_any) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }

        if (!stdout_buf.empty() && !done_sent) {
            parse_stream_line(st, stdout_buf);
        }

        shutdown();
        return Result<void>::success();
    }

private:
    BackendCfg cfg_;
    pid_t pid_ = -1;
    int stdout_fd_ = -1;
    int stderr_fd_ = -1;
    std::set<std::string> always_allowed_;  // tools the user answered "Always" for in this thread
    bool ask_notice_ = false;
    std::mutex steer_mu_;
    std::vector<std::string> steers_;

    // Two-way agents: answers approvals, passes steering on and closes stdin once the turn is over.
    void service_input(CliStreamState& st, PipePair& in) {
        st.service_asks();
        {
            std::lock_guard<std::mutex> lock(steer_mu_);
            const bool codex = st.backend_name == "codex";
            const bool ready = !codex || !st.turn_id.empty() || (!st.thread_id.empty() && st.requests.empty());
            if (ready && !st.failed && !steers_.empty()) {
                std::string text;
                for (const std::string& steer : steers_) text += (text.empty() ? "" : "\n") + steer;
                steers_.clear();
                if (codex) codex_send(st, text, {});
                else claude_send(st, text, {});
                st.turn_over = false;
            }
        }
        while (!st.outgoing.empty()) {
            const ssize_t n = write(in.write_fd, st.outgoing.data(), st.outgoing.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno != EAGAIN) return in.close_write();  // it exited; stdout says why
            if (n <= 0) return;
            st.outgoing.erase(0, static_cast<size_t>(n));
        }
        if (st.turn_over) in.close_write();
    }

    void terminate_process() {
        if (pid_ <= 0) return;
        kill(-pid_, SIGTERM);
        for (int i = 0; i < 20; ++i) {
            int status = 0;
            const pid_t r = waitpid(pid_, &status, WNOHANG);
            if (r == pid_ || (r < 0 && errno != EINTR)) {
                pid_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        kill(-pid_, SIGKILL);
        int status = 0;
        while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
    }

    void shutdown() {
        if (stdout_fd_ >= 0) { close(stdout_fd_); stdout_fd_ = -1; }
        if (stderr_fd_ >= 0) { close(stderr_fd_); stderr_fd_ = -1; }
        if (pid_ > 0) {
            terminate_process();
        }
    }
};

std::unique_ptr<IBackend> make_external_cli_backend(const BackendCfg& cfg) {
    return std::make_unique<ExternalCliBackend>(cfg);
}

}  // namespace greencode::provider::detail
