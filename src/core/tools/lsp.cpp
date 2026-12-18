#include "greencode/core/tools.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <sstream>
#include <thread>

namespace greencode {
namespace {

constexpr int kLspTimeoutMs = 10000;
constexpr size_t kMaxLspMessageBytes = 16 * 1024 * 1024;

struct LspProcess {
    pid_t pid = -1;
    int input = -1;
    int output = -1;
    int errors = -1;
};

void lsp_close_fd(int& fd) {
    if (fd >= 0) {
        (void)::close(fd);
        fd = -1;
    }
}

void lsp_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

Result<LspProcess> spawn_lsp(
    const std::vector<std::string>& command,
    const std::filesystem::path& root) {
    if (command.empty() || command[0].empty()) return Result<LspProcess>::failure("LSP server command is empty");
    int input_pipe[2] = {-1, -1};
    int output_pipe[2] = {-1, -1};
    int error_pipe[2] = {-1, -1};
    if (::pipe(input_pipe) != 0 || ::pipe(output_pipe) != 0 || ::pipe(error_pipe) != 0) {
        const std::string error = std::strerror(errno);
        lsp_close_fd(input_pipe[0]); lsp_close_fd(input_pipe[1]);
        lsp_close_fd(output_pipe[0]); lsp_close_fd(output_pipe[1]);
        lsp_close_fd(error_pipe[0]); lsp_close_fd(error_pipe[1]);
        return Result<LspProcess>::failure("Unable to create LSP pipes: " + error);
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        const std::string error = std::strerror(errno);
        lsp_close_fd(input_pipe[0]); lsp_close_fd(input_pipe[1]);
        lsp_close_fd(output_pipe[0]); lsp_close_fd(output_pipe[1]);
        lsp_close_fd(error_pipe[0]); lsp_close_fd(error_pipe[1]);
        return Result<LspProcess>::failure("Unable to fork LSP server: " + error);
    }
    if (pid == 0) {
        (void)::setpgid(0, 0);
        (void)::dup2(input_pipe[0], STDIN_FILENO);
        (void)::dup2(output_pipe[1], STDOUT_FILENO);
        (void)::dup2(error_pipe[1], STDERR_FILENO);
        ::close(input_pipe[0]); ::close(input_pipe[1]);
        ::close(output_pipe[0]); ::close(output_pipe[1]);
        ::close(error_pipe[0]); ::close(error_pipe[1]);
        if (!root.empty()) (void)::chdir(root.c_str());
        std::vector<char*> argv;
        argv.reserve(command.size() + 1);
        for (const auto& argument : command) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        (void)::write(STDERR_FILENO, "execvp failed\n", 14);
        _exit(127);
    }
    lsp_close_fd(input_pipe[0]);
    lsp_close_fd(output_pipe[1]);
    lsp_close_fd(error_pipe[1]);
    LspProcess process{pid, input_pipe[1], output_pipe[0], error_pipe[0]};
    lsp_nonblocking(process.input);
    lsp_nonblocking(process.output);
    lsp_nonblocking(process.errors);
    return Result<LspProcess>::success(process);
}

Result<void> lsp_write_all(int fd, std::string_view bytes) {
    size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLspTimeoutMs);
    while (offset < bytes.size()) {
        const ssize_t count = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (count > 0) {
            offset += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (std::chrono::steady_clock::now() >= deadline)
                return Result<void>::failure("Timed out writing to LSP server");
            pollfd descriptor{fd, POLLOUT, 0};
            (void)::poll(&descriptor, 1, 50);
            continue;
        }
        return Result<void>::failure("Unable to write to LSP server: " + std::string(std::strerror(errno)));
    }
    return Result<void>::success();
}

std::string lsp_lower(std::string_view value) {
    std::string result(value);
    for (char& c : result) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return result;
}

std::string file_uri(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::path absolute = std::filesystem::absolute(root, ec);
    if (ec) absolute = root;
    const std::string path = absolute.lexically_normal().generic_string();
    std::string uri = "file://";
    const char* hex = "0123456789ABCDEF";
    for (const unsigned char c : path) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' ||
            c == '.' || c == '~' || c == ':') {
            uri.push_back(static_cast<char>(c));
        } else {
            uri.push_back('%');
            uri.push_back(hex[c >> 4]);
            uri.push_back(hex[c & 15]);
        }
    }
    return uri;
}

std::string lsp_rpc_error(const Json& message) {
    const Json& error = message["error"];
    if (error.is_object()) {
        const std::string text = error.get_str("message");
        if (!text.empty()) return text;
    }
    return error.is_null() ? "Unknown JSON-RPC error" : error.dump();
}

}  // namespace

struct LspClient::Impl {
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
        if (input < 0) return Result<void>::failure("LSP server is not connected");
        const std::string body = message.dump();
        const std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        return lsp_write_all(input, frame);
    }

    Result<Json> read_message(int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            size_t header_end = input_buffer.find("\r\n\r\n");
            size_t delimiter_size = 4;
            const size_t lf_end = input_buffer.find("\n\n");
            if (lf_end != std::string::npos && (header_end == std::string::npos || lf_end < header_end)) {
                header_end = lf_end;
                delimiter_size = 2;
            }
            if (header_end != std::string::npos) {
                size_t content_length = 0;
                bool have_length = false;
                std::istringstream headers(input_buffer.substr(0, header_end));
                std::string line;
                while (std::getline(headers, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    const size_t colon = line.find(':');
                    if (colon == std::string::npos) continue;
                    if (lsp_lower(line.substr(0, colon)) != "content-length") continue;
                    try {
                        const std::string value = line.substr(colon + 1);
                        size_t consumed = 0;
                        const unsigned long long parsed = std::stoull(value, &consumed);
                        if (consumed != value.size() && value.find_first_not_of(" \t", consumed) != std::string::npos)
                            continue;
                        if (parsed > kMaxLspMessageBytes) return Result<Json>::failure("LSP message exceeds the size limit");
                        content_length = static_cast<size_t>(parsed);
                        have_length = true;
                    } catch (const std::exception&) {
                        return Result<Json>::failure("Invalid LSP Content-Length header");
                    }
                }
                if (!have_length) return Result<Json>::failure("LSP response is missing Content-Length");
                const size_t body_start = header_end + delimiter_size;
                if (body_start <= input_buffer.size() && content_length <= input_buffer.size() - body_start) {
                    const std::string body = input_buffer.substr(body_start, content_length);
                    input_buffer.erase(0, body_start + content_length);
                    std::string parse_error;
                    auto parsed = Json::parse(body, &parse_error);
                    if (!parsed) return Result<Json>::failure("Invalid JSON from LSP server: " + parse_error);
                    return Result<Json>::success(std::move(*parsed));
                }
            }
            if (input_buffer.size() > kMaxLspMessageBytes)
                return Result<Json>::failure("LSP server message exceeds the size limit");
            if (std::chrono::steady_clock::now() >= deadline)
                return Result<Json>::failure("Timed out waiting for LSP server response");

            poll_child();
            pollfd descriptors[2]{{output, POLLIN | POLLHUP, 0}, {errors, POLLIN | POLLHUP, 0}};
            const int ready = ::poll(descriptors, 2, 50);
            if (ready < 0 && errno != EINTR)
                return Result<Json>::failure("Unable to poll LSP server: " + std::string(std::strerror(errno)));
            for (size_t index = 0; index < 2; ++index) {
                int& fd = index == 0 ? output : errors;
                if (fd < 0 || descriptors[index].revents == 0) continue;
                char buffer[8192];
                for (;;) {
                    const ssize_t count = ::read(fd, buffer, sizeof(buffer));
                    if (count > 0) {
                        if (index == 0) input_buffer.append(buffer, static_cast<size_t>(count));
                        else if (error_buffer.size() < 8192) {
                            const size_t take = std::min<size_t>(static_cast<size_t>(count), 8192 - error_buffer.size());
                            error_buffer.append(buffer, take);
                        }
                        if (count < static_cast<ssize_t>(sizeof(buffer))) break;
                        continue;
                    }
                    if (count == 0) lsp_close_fd(fd);
                    else if (errno == EINTR) continue;
                    else if (errno != EAGAIN && errno != EWOULDBLOCK) lsp_close_fd(fd);
                    break;
                }
            }
            if (reaped && output < 0 && header_end == std::string::npos) {
                const std::string detail = error_buffer.empty() ? "" : ": " + error_buffer;
                return Result<Json>::failure("LSP server exited before responding" + detail);
            }
        }
    }

    Result<Json> request(std::string_view method, const Json& params, int timeout_ms = kLspTimeoutMs) {
        if (pid <= 0 || input < 0 || output < 0) return Result<Json>::failure("LSP server is not connected");
        const uint64_t id = next_id++;
        Json message = Json::object();
        message["jsonrpc"] = "2.0";
        message["id"] = Json(static_cast<int64_t>(id));
        message["method"] = std::string(method);
        message["params"] = params;
        auto written = send(message);
        if (!written) return Result<Json>::failure(written.err);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return Result<Json>::failure("LSP request timed out: " + std::string(method));
            const int remaining_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            auto incoming = read_message(std::max(1, remaining_ms));
            if (!incoming) return incoming;
            const Json& response = incoming.value();
            if (!response.is_object()) continue;
            if (response.contains("method")) {
                // Answer server-to-client requests so servers which wait for a
                // response do not deadlock the client request being processed.
                if (response.contains("id")) {
                    Json reply = Json::object();
                    reply["jsonrpc"] = "2.0";
                    reply["id"] = response["id"];
                    reply["result"] = nullptr;
                    (void)send(reply);
                }
                continue;
            }
            const Json& response_id = response["id"];
            const bool matches = (response_id.is_number() && response_id.as_int(-1) == static_cast<int64_t>(id)) ||
                (response_id.is_string() && response_id.as_string() == std::to_string(id));
            if (!matches) continue;
            if (!response["error"].is_null()) return Result<Json>::failure(lsp_rpc_error(response));
            return Result<Json>::success(response["result"]);
        }
    }

    void close() {
        initialized = false;
        lsp_close_fd(input);
        lsp_close_fd(output);
        lsp_close_fd(errors);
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

LspClient::LspClient() : impl_(std::make_unique<Impl>()) {}
LspClient::~LspClient() { stop(); }

Result<void> LspClient::start(const std::vector<std::string>& command, const std::filesystem::path& root) {
    stop();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto spawned = spawn_lsp(command, root);
    if (!spawned) return Result<void>::failure(spawned.err);
    impl_->pid = spawned.value().pid;
    impl_->input = spawned.value().input;
    impl_->output = spawned.value().output;
    impl_->errors = spawned.value().errors;
    impl_->reaped = false;
    impl_->initialized = false;
    impl_->next_id = 1;

    Json params = Json::object();
    params["processId"] = Json(static_cast<int64_t>(::getpid()));
    params["rootUri"] = file_uri(root);
    params["capabilities"] = Json::object();
    params["workspaceFolders"] = Json::array();
    auto initialized = impl_->request("initialize", params);
    if (!initialized) {
        const std::string error = initialized.err;
        impl_->close();
        return Result<void>::failure("LSP initialize failed: " + error);
    }
    Json notification = Json::object();
    notification["jsonrpc"] = "2.0";
    notification["method"] = "initialized";
    notification["params"] = Json::object();
    auto sent = impl_->send(notification);
    if (!sent) {
        impl_->close();
        return Result<void>::failure("LSP initialized notification failed: " + sent.err);
    }
    impl_->initialized = true;
    return Result<void>::success();
}

Result<Json> LspClient::request(std::string_view method, const Json& params) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return Result<Json>::failure("LSP server is not connected");
    return impl_->request(method, params);
}

void LspClient::stop() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->pid > 0 && impl_->initialized) {
        (void)impl_->request("shutdown", Json::object(), 2000);
        Json exit = Json::object();
        exit["jsonrpc"] = "2.0";
        exit["method"] = "exit";
        exit["params"] = Json::object();
        (void)impl_->send(exit);
    }
    impl_->close();
}

}  // namespace greencode
