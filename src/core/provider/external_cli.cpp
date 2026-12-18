#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "greencode/core/provider.hpp"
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

std::vector<std::string> build_cli_command(
    std::string_view backend_name,
    std::string_view prompt,
    const std::filesystem::path& cwd,
    std::string_view model,
    const BackendCfg& cfg) {
    std::vector<std::string> cmd;

    if (backend_name == "vibe") {
        cmd = {"vibe", "-p", std::string(prompt), "--output", "streaming",
               "--approval-policy", "auto-approve"};
        if (!cwd.empty()) {
            cmd.push_back("--workdir");
            cmd.push_back(cwd.string());
        }
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
    } else if (backend_name == "claude") {
        cmd = {"claude", "-p", std::string(prompt),
               "--output-format", "stream-json", "--verbose"};
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
        cmd.push_back("--allowedTools");
        cmd.push_back("*");
    } else if (backend_name == "codex") {
        cmd = {"codex", "exec", "--json"};
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
        if (!cwd.empty()) {
            cmd.push_back("--cwd");
            cmd.push_back(cwd.string());
        }
        cmd.push_back("--");
        cmd.push_back(std::string(prompt));
    } else if (backend_name == "pi") {
        cmd = {"pi", "--mode", "json"};
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
        if (!cwd.empty()) {
            cmd.push_back("--cwd");
            cmd.push_back(cwd.string());
        }
        cmd.push_back("-p");
        cmd.push_back(std::string(prompt));
    } else if (backend_name == "opencode") {
        cmd = {"opencode", "run", "--format", "json"};
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
        cmd.push_back(std::string(prompt));
    } else if (backend_name == "hermes") {
        cmd = {"hermes", "chat", "--json"};
        if (!model.empty()) {
            cmd.push_back("--model");
            cmd.push_back(std::string(model));
        }
        cmd.push_back("-p");
        cmd.push_back(std::string(prompt));
    } else {
        cmd = cfg.command;
        if (cmd.empty()) {
            cmd = {std::string(backend_name)};
        }
        cmd.push_back(std::string(prompt));
    }

    return cmd;
}

struct CliStreamState {
    EventQueue* events = nullptr;
    std::string backend_name;

    bool in_tool_call = false;
    std::string current_tool_id;
    std::string current_tool_name;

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

    void emit_done() {
        if (!events) return;
        Event ev;
        ev.kind = Event::Kind::Done;
        events->push(std::move(ev));
    }

    void emit_error(const std::string& msg) {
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

void parse_claude_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (type == "assistant") {
        const Json& msg = j["message"];
        if (msg.contains("content")) {
            for (const auto& block : msg["content"].as_array()) {
                const std::string btype = block.get_str("type");
                if (btype == "text") {
                    st.emit_text(block.get_str("text"));
                } else if (btype == "thinking") {
                    st.emit_thinking(block.get_str("thinking"));
                } else if (btype == "tool_use") {
                    st.emit_tool_start(block.get_str("id"), block.get_str("name"),
                                       block["input"]);
                }
            }
        }
    } else if (type == "user") {
        const Json& msg = j["message"];
        if (msg.contains("content")) {
            for (const auto& block : msg["content"].as_array()) {
                if (block.get_str("type") == "tool_result") {
                    st.emit_tool_end(block.get_str("tool_use_id"),
                                     block.get_str("content"),
                                     block.get_bool("is_error", false));
                }
            }
        }
    } else if (type == "result") {
        st.emit_done();
    } else if (type == "error") {
        st.emit_error(j.get_str("message", "unknown claude error"));
    }
}

void parse_codex_line(CliStreamState& st, const Json& j) {
    const std::string type = j.get_str("type");
    if (type == "message") {
        const std::string role = j.get_str("role");
        if (role == "assistant") {
            st.emit_text(j.get_str("content"));
        }
    } else if (type == "function_call") {
        st.emit_tool_start(j.get_str("call_id"), j.get_str("name"), j["arguments"]);
    } else if (type == "function_call_output") {
        st.emit_tool_end(j.get_str("call_id"), j.get_str("output"), false);
    } else if (type == "turn.completed" || type == "task.complete") {
        st.emit_done();
    } else if (type == "error") {
        st.emit_error(j.get_str("message", "unknown codex error"));
    } else if (type == "agent_message") {
        st.emit_text(j.get_str("text", j.get_str("message")));
    } else if (type == "agent_reasoning") {
        st.emit_thinking(j.get_str("text", j.get_str("message")));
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
        } else {
            parse_generic_json_line(st, *json);
        }
        return;
    }

    st.emit_text(std::string(line) + "\n");
}

}  // namespace

class ExternalCliBackend final : public IBackend {
public:
    explicit ExternalCliBackend(BackendCfg cfg) : cfg_(std::move(cfg)) {}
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
        std::vector<std::string> cmd =
            build_cli_command(backend_name, prompt, cwd, turn.model, cfg_);

        if (cmd.empty()) {
            return Result<void>::failure("no command configured for backend '" + backend_name + "'");
        }

        PipePair stdout_pipe;
        PipePair stderr_pipe;
        if (!stdout_pipe.open() || !stderr_pipe.open()) {
            return Result<void>::failure("failed to create pipes");
        }

        const pid_t pid = fork();
        if (pid < 0) {
            return Result<void>::failure("fork failed: " + std::string(std::strerror(errno)));
        }

        if (pid == 0) {
            setpgid(0, 0);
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

        set_nonblocking(stdout_fd_);
        set_nonblocking(stderr_fd_);

        CliStreamState st;
        st.events = &events;
        st.backend_name = backend_name;

        std::string stdout_buf;
        std::string stderr_buf;
        char chunk[8192];

        bool done_sent = false;
        const auto start = std::chrono::steady_clock::now();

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
                    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                        std::string err_msg = "CLI exited with code " +
                                              std::to_string(WEXITSTATUS(status));
                        if (!stderr_buf.empty()) {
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

            if (std::chrono::steady_clock::now() - start > std::chrono::minutes(30)) {
                terminate_process();
                st.emit_error("CLI timeout after 30 minutes");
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
