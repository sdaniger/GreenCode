#include "greencode/core/tools.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cstring>
#include <set>
#include <thread>

namespace greencode {
namespace {

constexpr int kRpcTimeoutMs = 10000;
constexpr size_t kMaxMessageBytes = 16 * 1024 * 1024;

struct SpawnedProcess {
    pid_t pid = -1;
    int input = -1;
    int output = -1;
    int errors = -1;
};

void close_fd(int& fd) {
    if (fd >= 0) {
        (void)::close(fd);
        fd = -1;
    }
}

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

Result<SpawnedProcess> spawn_process(
    const std::vector<std::string>& command,
    const std::map<std::string, std::string>& env) {
    if (command.empty() || command[0].empty()) return Result<SpawnedProcess>::failure("MCP server command is empty");
    int input_pipe[2] = {-1, -1};
    int output_pipe[2] = {-1, -1};
    int error_pipe[2] = {-1, -1};
    if (::pipe(input_pipe) != 0 || ::pipe(output_pipe) != 0 || ::pipe(error_pipe) != 0) {
        const std::string error = std::strerror(errno);
        close_fd(input_pipe[0]); close_fd(input_pipe[1]);
        close_fd(output_pipe[0]); close_fd(output_pipe[1]);
        close_fd(error_pipe[0]); close_fd(error_pipe[1]);
        return Result<SpawnedProcess>::failure("Unable to create MCP pipes: " + error);
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const std::string error = std::strerror(errno);
        close_fd(input_pipe[0]); close_fd(input_pipe[1]);
        close_fd(output_pipe[0]); close_fd(output_pipe[1]);
        close_fd(error_pipe[0]); close_fd(error_pipe[1]);
        return Result<SpawnedProcess>::failure("Unable to fork MCP server: " + error);
    }
    if (pid == 0) {
        (void)::setpgid(0, 0);
        (void)::dup2(input_pipe[0], STDIN_FILENO);
        (void)::dup2(output_pipe[1], STDOUT_FILENO);
        (void)::dup2(error_pipe[1], STDERR_FILENO);
        ::close(input_pipe[0]); ::close(input_pipe[1]);
        ::close(output_pipe[0]); ::close(output_pipe[1]);
        ::close(error_pipe[0]); ::close(error_pipe[1]);
        for (const auto& entry : env) {
            if (!entry.first.empty() && entry.first.find('=') == std::string::npos)
                (void)::setenv(entry.first.c_str(), entry.second.c_str(), 1);
        }
        std::vector<char*> argv;
        argv.reserve(command.size() + 1);
        for (const auto& argument : command) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        (void)::write(STDERR_FILENO, "execvp failed\n", 14);
        _exit(127);
    }

    close_fd(input_pipe[0]);
    close_fd(output_pipe[1]);
    close_fd(error_pipe[1]);
    SpawnedProcess process{pid, input_pipe[1], output_pipe[0], error_pipe[0]};
    set_nonblocking(process.input);
    set_nonblocking(process.output);
    set_nonblocking(process.errors);
    return Result<SpawnedProcess>::success(process);
}

Result<void> write_all(int fd, std::string_view bytes) {
    size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRpcTimeoutMs);
    while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (std::chrono::steady_clock::now() >= deadline)
                return Result<void>::failure("Timed out writing to MCP server");
            pollfd descriptor{fd, POLLOUT, 0};
            (void)::poll(&descriptor, 1, 50);
            continue;
        }
        return Result<void>::failure("Unable to write to MCP server: " + std::string(std::strerror(errno)));
    }
    return Result<void>::success();
}

std::string rpc_error_message(const Json& message) {
    const Json& error = message["error"];
    if (error.is_object()) {
        const std::string text = error.get_str("message");
        if (!text.empty()) return text;
    }
    return error.is_null() ? "Unknown JSON-RPC error" : error.dump();
}

}  // namespace

struct McpClient::Impl {
    pid_t pid = -1;
    int input = -1;
    int output = -1;
    int errors = -1;
    bool reaped = false;
    bool initialized = false;
    int child_status = 0;
    uint64_t next_id = 1;
    std::string input_buffer;
    std::string error_buffer;
    std::mutex mutex;

    void poll_child() {
        if (pid <= 0 || reaped) return;
        const pid_t result = ::waitpid(pid, &child_status, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) reaped = true;
    }

    Result<void> send(const Json& message) {
        if (input < 0) return Result<void>::failure("MCP server is not connected");
        return write_all(input, message.dump() + "\n");
    }

    Result<Json> read_message() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRpcTimeoutMs);
        for (;;) {
            const size_t newline = input_buffer.find('\n');
            if (newline != std::string::npos) {
                std::string line = input_buffer.substr(0, newline);
                input_buffer.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                std::string parse_error;
                auto parsed = Json::parse(line, &parse_error);
                if (!parsed) return Result<Json>::failure("Invalid JSON from MCP server: " + parse_error);
                return Result<Json>::success(std::move(*parsed));
            }
            if (input_buffer.size() > kMaxMessageBytes)
                return Result<Json>::failure("MCP server message exceeds the size limit");
            if (std::chrono::steady_clock::now() >= deadline)
                return Result<Json>::failure("Timed out waiting for MCP server response");

            poll_child();
            pollfd descriptors[2]{{output, POLLIN | POLLHUP, 0}, {errors, POLLIN | POLLHUP, 0}};
            const int ready = ::poll(descriptors, 2, 50);
            if (ready < 0 && errno != EINTR)
                return Result<Json>::failure("Unable to poll MCP server: " + std::string(std::strerror(errno)));
            for (size_t index = 0; index < 2; ++index) {
                int& fd = index == 0 ? output : errors;
                if (fd < 0 || descriptors[index].revents == 0) continue;
                char buffer[8192];
                for (;;) {
                    const ssize_t count = ::read(fd, buffer, sizeof(buffer));
                    if (count > 0) {
                        if (index == 0) {
                            input_buffer.append(buffer, static_cast<size_t>(count));
                        } else if (error_buffer.size() < 8192) {
                            const size_t take = std::min<size_t>(static_cast<size_t>(count), 8192 - error_buffer.size());
                            error_buffer.append(buffer, take);
                        }
                        if (count < static_cast<ssize_t>(sizeof(buffer))) break;
                        continue;
                    }
                    if (count == 0) {
                        close_fd(fd);
                    } else if (errno == EINTR) {
                        continue;
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        close_fd(fd);
                    }
                    break;
                }
            }
            if (reaped && input_buffer.find('\n') == std::string::npos && output < 0) {
                const std::string detail = error_buffer.empty() ? "" : ": " + error_buffer;
                return Result<Json>::failure("MCP server exited before responding" + detail);
            }
        }
    }

    Result<Json> request(std::string_view method, const Json& params) {
        if (pid <= 0 || input < 0 || output < 0) return Result<Json>::failure("MCP server is not connected");
        const uint64_t id = next_id++;
        Json message = Json::object();
        message["jsonrpc"] = "2.0";
        message["id"] = Json(static_cast<int64_t>(id));
        message["method"] = std::string(method);
        message["params"] = params;
        auto written = send(message);
        if (!written) return Result<Json>::failure(written.err);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15000);
        for (;;) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return Result<Json>::failure("MCP request timed out: " + std::string(method));
            }
            auto incoming = read_message();
            if (!incoming) return incoming;
            const Json& response = incoming.value();
            if (!response.is_object() || response.contains("method")) continue;
            const Json& response_id = response["id"];
            const bool matches = (response_id.is_number() && response_id.as_int(-1) == static_cast<int64_t>(id)) ||
                (response_id.is_string() && response_id.as_string() == std::to_string(id));
            if (!matches) continue;
            if (!response["error"].is_null()) return Result<Json>::failure(rpc_error_message(response));
            return Result<Json>::success(response["result"]);
        }
    }

    void close() {
        initialized = false;
        close_fd(input);
        close_fd(output);
        close_fd(errors);
        if (pid > 0 && !reaped) {
            (void)::kill(-pid, SIGTERM);
            (void)::kill(pid, SIGTERM);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (std::chrono::steady_clock::now() < deadline) {
                const pid_t result = ::waitpid(pid, &child_status, WNOHANG);
                if (result == pid || (result < 0 && errno == ECHILD)) {
                    reaped = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!reaped) {
                (void)::kill(-pid, SIGKILL);
                (void)::kill(pid, SIGKILL);
                while (::waitpid(pid, &child_status, 0) < 0 && errno == EINTR) {}
                reaped = true;
            }
        }
        pid = -1;
        reaped = false;
        child_status = 0;
        next_id = 1;
        input_buffer.clear();
        error_buffer.clear();
    }
};

McpClient::McpClient() : impl_(std::make_unique<Impl>()) {}
McpClient::~McpClient() { close(); }

Result<void> McpClient::connect_stdio(
    const std::vector<std::string>& command,
    const std::map<std::string, std::string>& env) {
    close();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto spawned = spawn_process(command, env);
    if (!spawned) return Result<void>::failure(spawned.err);
    impl_->pid = spawned.value().pid;
    impl_->input = spawned.value().input;
    impl_->output = spawned.value().output;
    impl_->errors = spawned.value().errors;
    impl_->reaped = false;
    impl_->initialized = false;
    impl_->next_id = 1;

    Json params = Json::object();
    params["protocolVersion"] = "2024-11-05";
    params["capabilities"] = Json::object();
    params["clientInfo"] = Json::object();
    params["clientInfo"]["name"] = "greencode";
    params["clientInfo"]["version"] = "0.2.0";
    auto initialized = impl_->request("initialize", params);
    if (!initialized) {
        const std::string error = initialized.err;
        impl_->close();
        return Result<void>::failure("MCP initialize failed: " + error);
    }
    Json notification = Json::object();
    notification["jsonrpc"] = "2.0";
    notification["method"] = "notifications/initialized";
    notification["params"] = Json::object();
    auto sent = impl_->send(notification);
    if (!sent) {
        impl_->close();
        return Result<void>::failure("MCP initialized notification failed: " + sent.err);
    }
    impl_->initialized = true;
    return Result<void>::success();
}

Result<std::vector<ToolDef>> McpClient::list_tools() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return Result<std::vector<ToolDef>>::failure("MCP server is not connected");
    std::vector<ToolDef> tools;
    std::set<std::string> cursors;
    std::string cursor;
    for (size_t page = 0; page < 100; ++page) {
        Json params = Json::object();
        if (!cursor.empty()) params["cursor"] = cursor;
        auto response = impl_->request("tools/list", params);
        if (!response) return Result<std::vector<ToolDef>>::failure(response.err);
        const Json& result = response.value();
        for (const Json& tool : result["tools"].as_array()) {
            const std::string name = tool.get_str("name");
            if (name.empty()) continue;
            ToolDef definition;
            definition.name = name;
            definition.description = tool.get_str("description");
            definition.schema = tool["inputSchema"].is_object() ? tool["inputSchema"] : Json::object();
            if (definition.schema.is_object() && !definition.schema.contains("type")) definition.schema["type"] = "object";
            tools.push_back(std::move(definition));
        }
        const std::string next = result.get_str("nextCursor");
        if (next.empty() || !cursors.insert(next).second) break;
        cursor = next;
    }
    return Result<std::vector<ToolDef>>::success(std::move(tools));
}

Result<ToolOutput> McpClient::call_tool(std::string_view name, const Json& arguments) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return Result<ToolOutput>::failure("MCP server is not connected");
    if (name.empty()) return Result<ToolOutput>::failure("MCP tool name is empty");
    Json params = Json::object();
    params["name"] = std::string(name);
    params["arguments"] = arguments.is_null() ? Json::object() : arguments;
    auto response = impl_->request("tools/call", params);
    if (!response) return Result<ToolOutput>::failure(response.err);
    const Json& result = response.value();
    std::string text;
    for (const Json& content : result["content"].as_array()) {
        if (content["text"].is_string()) {
            if (!text.empty()) text += "\n";
            text += content["text"].as_string();
        }
    }
    if (text.empty() && !result["structuredContent"].is_null()) text = result["structuredContent"].dump();
    if (text.empty() && result.is_string()) text = result.as_string();
    if (text.empty()) text = result.dump();
    return Result<ToolOutput>::success(ToolOutput{std::move(text), result.get_bool("isError", false)});
}

void McpClient::close() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->close();
}

}  // namespace greencode
