#include "internal.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <limits>

namespace greencode::tools_internal {
namespace {

class HeadTailBuffer {
public:
    void append(std::string_view chunk) {
        if (chunk.empty()) return;
        if (chunk.size() > std::numeric_limits<size_t>::max() - total_)
            total_ = std::numeric_limits<size_t>::max();
        else
            total_ += chunk.size();

        if (head_.size() < kOutputCap) {
            const size_t take = std::min(chunk.size(), kOutputCap - head_.size());
            head_.append(chunk.substr(0, take));
        }
        if (chunk.size() >= kOutputCap) {
            tail_ = std::string(chunk.substr(chunk.size() - kOutputCap));
        } else {
            tail_.append(chunk);
            if (tail_.size() > kOutputCap) tail_.erase(0, tail_.size() - kOutputCap);
        }
    }

    std::string finish() const {
        if (total_ <= kOutputCap) return head_;
        const std::string marker = "\n... [" + std::to_string(total_) + " bytes truncated] ...\n";
        if (marker.size() >= kOutputCap) return utf8_prefix(marker, kOutputCap);
        const size_t available = kOutputCap - marker.size();
        size_t head_size = std::min(head_.size(), available / 2);
        size_t tail_size = std::min(tail_.size(), available - head_size);
        head_size = utf8_floor(head_, head_size);
        size_t tail_start = tail_.size() - tail_size;
        tail_start = utf8_ceiling(tail_, tail_start);
        std::string output = head_.substr(0, head_size);
        output += marker;
        output += tail_.substr(tail_start);
        if (output.size() > kOutputCap) output = utf8_prefix(output, kOutputCap);
        return output;
    }

private:
    std::string head_;
    std::string tail_;
    size_t total_ = 0;
};

void close_fd(int& fd) {
    if (fd >= 0) {
        while (::close(fd) < 0 && errno == EINTR) {}
        fd = -1;
    }
}

void make_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void kill_process_group(pid_t pid) {
    if (pid <= 0) return;
    (void)::kill(-pid, SIGKILL);
    (void)::kill(pid, SIGKILL);
}

std::string exit_status_text(int status, bool& exited) {
    exited = true;
    if (WIFEXITED(status)) return "exit code " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return "signal " + std::to_string(WTERMSIG(status));
    exited = false;
    return "unknown exit status";
}

ToolOutput execute_bash(const Json& input, ToolContext& ctx) {
    const auto command = required_string(input, {"command", "cmd"});
    if (!command) return tool_error("bash requires a non-empty command");
    if (cancelled(ctx)) return tool_error("Command cancelled before execution");

    const fs::path cwd = context_cwd(ctx);
    std::error_code cwd_ec;
    if (!fs::is_directory(cwd, cwd_ec) || cwd_ec) {
        return tool_error("Working directory is not accessible: " + cwd.string());
    }

    int64_t timeout_ms = input.get_int("timeout_ms", -1);
    if (timeout_ms < 0) {
        const int64_t seconds = input.get_int("timeout", 120);
        if (seconds <= 0) return tool_error("timeout must be a positive number of seconds");
        if (seconds > std::numeric_limits<int64_t>::max() / 1000)
            timeout_ms = std::numeric_limits<int64_t>::max();
        else
            timeout_ms = seconds * 1000;
    }
    if (timeout_ms <= 0) return tool_error("timeout_ms must be positive");

    const bool sandbox = ctx.config != nullptr && ctx.config->sandbox;
    const std::vector<std::string> arguments = ShellSandbox::wrap_command(*command, cwd, sandbox);
    if (arguments.empty()) return tool_error("Unable to construct shell command");

    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    if (::pipe(stdout_pipe) != 0) return tool_error("Unable to create stdout pipe: " + std::string(std::strerror(errno)));
    if (::pipe(stderr_pipe) != 0) {
        close_fd(stdout_pipe[0]);
        close_fd(stdout_pipe[1]);
        return tool_error("Unable to create stderr pipe: " + std::string(std::strerror(errno)));
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        close_fd(stdout_pipe[0]); close_fd(stdout_pipe[1]);
        close_fd(stderr_pipe[0]); close_fd(stderr_pipe[1]);
        return tool_error("Unable to fork shell: " + std::string(std::strerror(errno)));
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        ::close(stdout_pipe[0]);
        ::close(stderr_pipe[0]);
        if (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 || ::dup2(stderr_pipe[1], STDERR_FILENO) < 0) _exit(126);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[1]);
        if (::chdir(cwd.c_str()) != 0) {
            (void)::write(STDERR_FILENO, "chdir failed\n", 13);
            _exit(126);
        }
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        (void)::write(STDERR_FILENO, "execvp failed\n", 14);
        _exit(127);
    }

    (void)::setpgid(pid, pid);
    close_fd(stdout_pipe[1]);
    close_fd(stderr_pipe[1]);
    make_nonblocking(stdout_pipe[0]);
    make_nonblocking(stderr_pipe[0]);

    HeadTailBuffer output;
    bool stdout_open = true;
    bool stderr_open = true;
    bool waited = false;
    bool killed = false;
    bool timed_out = false;
    bool was_cancelled = false;
    int status = 0;
    const auto started = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point killed_at{};

    while (stdout_open || stderr_open || !waited) {
        const auto now = std::chrono::steady_clock::now();
        if (!killed && was_cancelled == false && cancelled(ctx)) {
            was_cancelled = true;
            killed = true;
            killed_at = now;
            kill_process_group(pid);
        }
        if (!killed && now - started >= std::chrono::milliseconds(timeout_ms)) {
            timed_out = true;
            killed = true;
            killed_at = now;
            kill_process_group(pid);
        }

        if (!waited) {
            const pid_t result = ::waitpid(pid, &status, WNOHANG);
            if (result == pid) waited = true;
            else if (result < 0 && errno == ECHILD) waited = true;
        }

        if (killed && killed_at.time_since_epoch().count() != 0 &&
            now - killed_at > std::chrono::seconds(2)) {
            close_fd(stdout_pipe[0]);
            close_fd(stderr_pipe[0]);
            stdout_open = false;
            stderr_open = false;
            if (!waited) {
                kill_process_group(pid);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                waited = true;
            }
            break;
        }

        std::array<pollfd, 2> fds{{
            {stdout_open ? stdout_pipe[0] : -1, POLLIN | POLLHUP, 0},
            {stderr_open ? stderr_pipe[0] : -1, POLLIN | POLLHUP, 0},
        }};
        const int poll_result = ::poll(fds.data(), fds.size(), 50);
        if (poll_result < 0 && errno != EINTR) break;

        for (size_t index = 0; index < fds.size(); ++index) {
            int& fd = index == 0 ? stdout_pipe[0] : stderr_pipe[0];
            bool& open = index == 0 ? stdout_open : stderr_open;
            if (!open || fds[index].fd < 0 || fds[index].revents == 0) continue;
            std::array<char, 8192> buffer{};
            while (open) {
                const ssize_t count = ::read(fd, buffer.data(), buffer.size());
                if (count > 0) {
                    output.append(std::string_view(buffer.data(), static_cast<size_t>(count)));
                    if (count < static_cast<ssize_t>(buffer.size())) break;
                    continue;
                }
                if (count == 0) {
                    close_fd(fd);
                    open = false;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    close_fd(fd);
                    open = false;
                }
            }
        }

        if (waited && !stdout_open && !stderr_open) break;
        if (!waited && !stdout_open && !stderr_open) {
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            waited = true;
            break;
        }
    }

    close_fd(stdout_pipe[0]);
    close_fd(stderr_pipe[0]);
    if (!waited) {
        kill_process_group(pid);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    bool exited = false;
    const std::string status_text = exit_status_text(status, exited);
    int exit_code = -1;
    if (WIFEXITED(status)) exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) exit_code = 128 + WTERMSIG(status);

    std::string result = output.finish();
    std::string suffix;
    if (timed_out) suffix += "[command timed out]\n";
    if (was_cancelled) suffix += "[command cancelled]\n";
    if (!suffix.empty() || exit_code != 0) suffix += "[" + status_text + "]\n";
    if (!result.empty() && !suffix.empty() && result.back() != '\n') result += '\n';
    result += suffix;
    if (result.empty()) result = "[no output]\n";
    if (result.size() > kOutputCap) result = cap_head_tail(result, kOutputCap);
    return ToolOutput{std::move(result), timed_out || was_cancelled || exit_code != 0, {}};
}

}  // namespace

std::unique_ptr<ITool> make_bash_tool() {
    ToolDef def{"bash", "Run a shell command in the workspace. timeout is in seconds (default 120); output is capped with head and tail preserved.",
        make_schema({{"command", string_schema()}, {"timeout", integer_schema()}, {"timeout_ms", integer_schema()}}, {"command"})};
    return std::make_unique<BasicTool>(std::move(def), true, execute_bash, [](const Json& input) {
        const std::string command = first_string(input, {"command", "cmd"});
        return "bash " + (command.size() > 160 ? command.substr(0, 160) + "..." : command);
    });
}

}  // namespace greencode::tools_internal
