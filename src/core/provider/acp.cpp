#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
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

bool set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool write_all(int fd, std::string_view data, const std::atomic<bool>* stop_flag = nullptr) {
    size_t off = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (off < data.size()) {
        if (stop_flag && stop_flag->load(std::memory_order_relaxed)) return false;
        const ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (std::chrono::steady_clock::now() >= deadline) return false;
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                int pr = poll(&pfd, 1, 100);
                if (pr < 0 && errno != EINTR) return false;
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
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

}  // namespace

// ---------------------------------------------------------------------------
// AcpBackend
// ---------------------------------------------------------------------------

class AcpBackend final : public IBackend {
public:
    explicit AcpBackend(BackendCfg cfg) : cfg_(std::move(cfg)) {}
    ~AcpBackend() override { shutdown(); }

    std::string name() const override { return cfg_.name.empty() ? "acp" : cfg_.name; }

    Result<void> run_prompt(
        std::string_view prompt,
        const std::filesystem::path& cwd,
        std::string_view model,
        EventQueue& events,
        const std::atomic<bool>& cancel_flag) override {
        shutdown();  // Clean up any previous session

        if (cfg_.command.empty()) {
            return Result<void>::failure("ACP backend '" + name() + "' has no command configured");
        }

        PipePair stdin_pipe;
        PipePair stdout_pipe;

        if (!stdin_pipe.open() || !stdout_pipe.open()) {
            return Result<void>::failure("failed to create pipes for ACP backend");
        }

        const pid_t pid = fork();
        if (pid < 0) {
            return Result<void>::failure("fork failed: " + std::string(std::strerror(errno)));
        }

        if (pid == 0) {
            // Child process: isolate process group and silence stderr to prevent pipe/TUI hangs
            setpgid(0, 0);
            dup2(stdin_pipe.read_fd, STDIN_FILENO);
            dup2(stdout_pipe.write_fd, STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }

            stdin_pipe.close_read();
            stdin_pipe.close_write();
            stdout_pipe.close_read();
            stdout_pipe.close_write();

            if (!cwd.empty()) {
                if (chdir(cwd.c_str()) != 0) {
                    _exit(127);
                }
            }

            for (const auto& [k, v] : cfg_.env) {
                setenv(k.c_str(), v.c_str(), 1);
            }

            std::vector<char*> argv;
            argv.reserve(cfg_.command.size() + 1);
            for (const auto& arg : cfg_.command) {
                argv.push_back(const_cast<char*>(arg.c_str()));
            }
            argv.push_back(nullptr);

            execvp(argv[0], argv.data());
            _exit(127);
        }

        // Parent process
        pid_ = pid;
        setpgid(pid, pid);
        stdin_pipe.close_read();
        stdout_pipe.close_write();

        {
            std::lock_guard<std::mutex> lk(io_->write_mu);
            io_->stdin_fd = stdin_pipe.write_fd;
            io_->stopped.store(false, std::memory_order_release);
        }
        stdout_fd_ = stdout_pipe.read_fd;
        stdin_pipe.write_fd = -1;
        stdout_pipe.read_fd = -1;

        set_nonblocking(stdout_fd_);

        reader_stop_ = false;
        reader_thread_ = std::thread([this, &events, &cancel_flag] {
            reader_loop(events, cancel_flag);
        });

        // JSON-RPC handshake: initialize
        {
            Json params = Json::object();
            params["protocolVersion"] = 1;
            // We don't serve fs/* requests, so advertise no client capabilities.
            Json client_caps = Json::object();
            client_caps["fs"] = Json::object();
            client_caps["fs"]["readTextFile"] = false;
            client_caps["fs"]["writeTextFile"] = false;
            params["clientCapabilities"] = std::move(client_caps);
            Json client_info = Json::object();
            client_info["name"] = "greencode";
            client_info["version"] = "0.2.0";
            params["clientInfo"] = std::move(client_info);

            if (!send_request(1, "initialize", params)) {
                shutdown();
                return Result<void>::failure("failed to send initialize to ACP backend");
            }
        }

        if (!wait_for_response(1, std::chrono::seconds(30))) {
            shutdown();
            return Result<void>::failure("timeout waiting for ACP initialize response");
        }

        // Create session
        int64_t session_req_id = 2;
        {
            Json params = Json::object();
            params["cwd"] = cwd.string();
            params["mcpServers"] = Json::array();

            if (!send_request(session_req_id, "session/new", params)) {
                shutdown();
                return Result<void>::failure("failed to send session/new to ACP backend");
            }
        }

        std::string session_id;
        if (!wait_for_response(session_req_id, std::chrono::seconds(30), &session_id)) {
            shutdown();
            return Result<void>::failure("timeout waiting for ACP session/new response");
        }
        if (session_id.empty()) {
            std::string err = response_error(session_req_id);
            shutdown();
            return Result<void>::failure(name() + ": " + (err.empty() ? "session/new failed" : err) +
                                         " (sign in from Settings > Providers)");
        }
        session_id_ = session_id;

        // Apply requested model via ACP config option if specified (non-fatal if unsupported).
        int64_t next_req_id = 3;
        if (!model.empty()) {
            Json mparams = Json::object();
            mparams["sessionId"] = session_id_;
            mparams["configId"] = "model";
            mparams["value"] = std::string(model);
            if (send_request(next_req_id, "session/set_config_option", mparams)) {
                (void)wait_for_response(next_req_id, std::chrono::seconds(5));
            }
            ++next_req_id;
        }

        // Send prompt
        int64_t prompt_req_id = next_req_id;
        {
            Json params = Json::object();
            params["sessionId"] = session_id_;
            Json content = Json::array();
            Json text_block = Json::object();
            text_block["type"] = "text";
            text_block["text"] = std::string(prompt);
            content.push_back(std::move(text_block));
            params["prompt"] = std::move(content);

            if (!send_request(prompt_req_id, "session/prompt", params)) {
                shutdown();
                return Result<void>::failure("failed to send session/prompt to ACP backend");
            }
        }

        // Wait for prompt completion or cancellation
        const auto start = std::chrono::steady_clock::now();
        while (true) {
            if (cancel_flag.load()) {
                Json params = Json::object();
                params["sessionId"] = session_id_;
                send_notification("session/cancel", params);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                break;
            }

            {
                std::lock_guard<std::mutex> lk(resp_mu_);
                if (completed_requests_.count(prompt_req_id) > 0) {
                    break;
                }
            }

            int status = 0;
            const pid_t result = waitpid(pid_, &status, WNOHANG);
            if (result == pid_ || (result < 0 && errno != EINTR)) {
                break;
            }

            if (std::chrono::steady_clock::now() - start > std::chrono::minutes(10)) {
                break;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        std::string err = response_error(prompt_req_id);
        shutdown();
        if (!err.empty()) return Result<void>::failure(name() + ": " + err);

        Event done;
        done.kind = Event::Kind::Done;
        events.push(std::move(done));
        return Result<void>::success();
    }

    void steer(std::string_view text) override {
        std::string sid;
        {
            std::lock_guard<std::mutex> lk(io_->write_mu);
            if (io_->stdin_fd < 0 || session_id_.empty()) return;
            sid = session_id_;
        }
        Json params = Json::object();
        params["sessionId"] = std::move(sid);
        Json content = Json::array();
        Json text_block = Json::object();
        text_block["type"] = "text";
        text_block["text"] = std::string(text);
        content.push_back(std::move(text_block));
        params["prompt"] = std::move(content);

        // send_request acquires io_->write_mu internally (avoid recursive self-deadlock)
        send_request(100, "session/prompt", params);
    }

private:
    struct SharedIo {
        std::mutex write_mu;
        int stdin_fd = -1;
        std::atomic<bool> stopped{false};
    };

    BackendCfg cfg_;
    pid_t pid_ = -1;
    std::shared_ptr<SharedIo> io_ = std::make_shared<SharedIo>();
    int stdout_fd_ = -1;
    std::string session_id_;

    std::thread reader_thread_;
    std::atomic<bool> reader_stop_{false};

    std::mutex resp_mu_;
    std::map<int64_t, Json> pending_responses_;
    std::set<int64_t> completed_requests_;
    std::condition_variable resp_cv_;

    void shutdown() {
        reader_stop_ = true;
        io_->stopped.store(true, std::memory_order_release);
        if (reader_thread_.joinable()) {
            reader_thread_.join();
        }
        {
            std::lock_guard<std::mutex> lk(io_->write_mu);
            if (io_->stdin_fd >= 0) {
                close(io_->stdin_fd);
                io_->stdin_fd = -1;
            }
            session_id_.clear();
        }
        if (stdout_fd_ >= 0) {
            close(stdout_fd_);
            stdout_fd_ = -1;
        }
        if (pid_ > 0) {
            int status = 0;
            pid_t r = waitpid(pid_, &status, WNOHANG);
            if (r == 0) {
                kill(-pid_, SIGTERM);
                bool reaped = false;
                for (int i = 0; i < 20; ++i) {
                    r = waitpid(pid_, &status, WNOHANG);
                    if (r == pid_ || (r < 0 && errno != EINTR)) {
                        reaped = true;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (!reaped) {
                    kill(-pid_, SIGKILL);
                    while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
                }
            }
            pid_ = -1;
        }
    }

    bool send_request(int64_t id, std::string_view method, const Json& params) {
        const std::string msg = make_jsonrpc_request(id, method, params);
        std::lock_guard<std::mutex> lk(io_->write_mu);
        if (io_->stdin_fd < 0) return false;
        return write_all(io_->stdin_fd, msg, &io_->stopped);
    }

    bool send_notification(std::string_view method, const Json& params) {
        const std::string msg = make_jsonrpc_notification(method, params);
        std::lock_guard<std::mutex> lk(io_->write_mu);
        if (io_->stdin_fd < 0) return false;
        return write_all(io_->stdin_fd, msg, &io_->stopped);
    }

    // JSON-RPC error message of a finished request, or "" when it succeeded.
    std::string response_error(int64_t id) {
        std::lock_guard<std::mutex> lk(resp_mu_);
        auto it = pending_responses_.find(id);
        if (it == pending_responses_.end() || !it->second.contains("error")) return "";
        const Json& e = it->second["error"];
        std::string m = e.get_str("message");
        return m.empty() ? e.dump() : m;
    }

    bool wait_for_response(int64_t id, std::chrono::seconds timeout,
                           std::string* session_id_out = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock<std::mutex> lk(resp_mu_);
        while (std::chrono::steady_clock::now() < deadline) {
            if (completed_requests_.count(id) > 0) {
                auto it = pending_responses_.find(id);
                if (it != pending_responses_.end()) {
                    if (session_id_out && it->second.contains("result")) {
                        const Json& result = it->second["result"];
                        if (result.contains("sessionId")) {
                            *session_id_out = result.get_str("sessionId");
                        }
                    }
                    return true;
                }
                return true;
            }
            resp_cv_.wait_for(lk, std::chrono::milliseconds(100));
        }
        return false;
    }

    void reader_loop(EventQueue& events, const std::atomic<bool>& cancel_flag) {
        std::string buf;
        char chunk[8192];

        while (!reader_stop_.load()) {
            const ssize_t n = read(stdout_fd_, chunk, sizeof(chunk));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                break;
            }
            if (n == 0) break;

            buf.append(chunk, static_cast<size_t>(n));

            size_t pos = 0;
            while (true) {
                const auto nl = buf.find('\n', pos);
                if (nl == std::string::npos) break;
                std::string_view line(buf.data() + pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (!line.empty()) {
                    handle_message(line, events);
                }
                pos = nl + 1;
            }
            if (pos > 0) buf.erase(0, pos);
        }
    }

    void handle_message(std::string_view line, EventQueue& events) {
        std::string err;
        auto json = Json::parse(line, &err);
        if (!json.has_value()) return;

        const Json& msg = *json;

        if (msg.contains("id") && !msg.contains("method")) {
            const int64_t id = msg.get_int("id", -1);
            if (id >= 0) {
                std::lock_guard<std::mutex> lk(resp_mu_);
                pending_responses_[id] = msg;
                completed_requests_.insert(id);
                resp_cv_.notify_all();
            }
            return;
        }

        if (!msg.contains("method")) return;
        const std::string method = msg.get_str("method");
        const Json& params = msg["params"];

        if (method == "session/update") {
            handle_session_update(params, events);
        } else if (method == "session/request_permission") {
            handle_permission_request(msg, params, events);
        }
    }

    void handle_session_update(const Json& params, EventQueue& events) {
        const Json& update = params["update"];  // ACP: params.update.sessionUpdate
        const std::string update_type = update.get_str("sessionUpdate");

        if (update_type == "agent_message_chunk") {
            const Json& content = update["content"];
            if (content.get_str("type") == "text") {
                Event ev;
                ev.kind = Event::Kind::TextDelta;
                ev.text = content.get_str("text");
                events.push(std::move(ev));
            }
        } else if (update_type == "agent_thought_chunk") {
            const Json& content = update["content"];
            if (content.get_str("type") == "text") {
                Event ev;
                ev.kind = Event::Kind::ThinkingDelta;
                ev.text = content.get_str("text");
                events.push(std::move(ev));
            }
        } else if (update_type == "tool_call") {
            Event ev;
            ev.kind = Event::Kind::ToolStart;
            ev.id = update.get_str("toolCallId");
            ev.name = update.get_str("title");
            if (update.contains("rawInput")) {
                ev.input = update["rawInput"];
            }
            events.push(std::move(ev));
        } else if (update_type == "tool_call_update") {
            const std::string status = update.get_str("status");
            if (status == "completed" || status == "failed") {
                Event ev;
                ev.kind = Event::Kind::ToolEnd;
                ev.id = update.get_str("toolCallId");
                ev.is_error = (status == "failed");
                if (update.contains("content")) {
                    for (const auto& c : update["content"].as_array()) {
                        if (c.get_str("type") == "content" && c.contains("content")) {
                            const Json& inner = c["content"];
                            if (inner.get_str("type") == "text") {
                                ev.text = inner.get_str("text");
                                break;
                            }
                        }
                    }
                }
                events.push(std::move(ev));
            }
        } else if (update_type == "usage_update") {
            Event ev;
            ev.kind = Event::Kind::UsageUpdate;
            if (update.contains("_meta") && update["_meta"].is_object()) {
                const Json& meta = update["_meta"];
                ev.usage.input = static_cast<uint64_t>(meta.get_int("promptTokens", 0));
                ev.usage.output = static_cast<uint64_t>(meta.get_int("completionTokens", 0));
                ev.usage.cache_read = static_cast<uint64_t>(meta.get_int("cachedTokens", 0));
            } else {
                ev.usage.input = static_cast<uint64_t>(update.get_int("used", 0));
            }
            if (ev.usage.input > 0 || ev.usage.output > 0 || ev.usage.cache_read > 0) {
                events.push(std::move(ev));
            }
        }
    }

    void handle_permission_request(const Json& msg, const Json& params, EventQueue& events) {
        const int64_t id = msg.get_int("id", -1);
        if (id < 0) return;

        Event ev;
        ev.kind = Event::Kind::PermissionRequest;
        ev.id = params.get_str("toolCallId");
        ev.name = params.get_str("title");
        if (params.contains("options")) {
            ev.input = params["options"];
        }
        ev.permission_reply = std::make_shared<std::promise<Decision>>();
        events.push(ev);

        auto io = io_;
        std::thread([io = std::move(io), id, reply = ev.permission_reply]() mutable {
            auto future = reply->get_future();
            while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
                if (io->stopped.load(std::memory_order_acquire)) return;
            }
            Decision decision = Decision::Deny;
            try {
                decision = future.get();
            } catch (...) {
                return;
            }

            Json result = Json::object();
            Json outcome = Json::object();
            if (decision == Decision::Deny) {
                outcome["outcome"] = "cancelled";
            } else {
                outcome["outcome"] = "selected";
                outcome["optionId"] = (decision == Decision::Always) ? "allow-always" : "allow-once";
            }
            result["outcome"] = std::move(outcome);

            Json resp = Json::object();
            resp["jsonrpc"] = "2.0";
            resp["id"] = id;
            resp["result"] = std::move(result);
            const std::string msg_str = resp.dump() + "\n";

            std::lock_guard<std::mutex> lk(io->write_mu);
            if (!io->stopped.load(std::memory_order_acquire) && io->stdin_fd >= 0) {
                write_all(io->stdin_fd, msg_str, &io->stopped);
            }
        }).detach();
    }
};

std::unique_ptr<IBackend> make_acp_backend(const BackendCfg& cfg) {
    return std::make_unique<AcpBackend>(cfg);
}

}  // namespace greencode::provider::detail
