#include "internal.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

namespace greencode::ui::inspector {

PtySession::PtySession() = default;

PtySession::~PtySession() {
    close();
}

bool PtySession::spawn(const std::filesystem::path& cwd, int cols, int rows) {
    close();

    cols_ = cols > 0 ? cols : 80;
    rows_ = rows > 0 ? rows : 24;

    struct winsize ws {};
    ws.ws_col = static_cast<unsigned short>(cols_);
    ws.ws_row = static_cast<unsigned short>(rows_);
    ws.ws_xpixel = 0;
    ws.ws_ypixel = 0;

    const char* shell = std::getenv("SHELL");
    if (!shell || !*shell) shell = "/bin/zsh";

    pid_t pid = forkpty(&master_fd_, nullptr, nullptr, &ws);
    if (pid < 0) {
        master_fd_ = -1;
        return false;
    }

    if (pid == 0) {
        // Child: set up environment and exec shell.
        if (!cwd.empty()) {
            chdir(cwd.c_str());
        }
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        execlp(shell, shell, "-l", static_cast<char*>(nullptr));
        // Fallback: try without -l if that fails.
        execlp(shell, shell, static_cast<char*>(nullptr));
        _exit(127);
    }

    child_pid_ = pid;

    // Set master to non-blocking.
    int flags = fcntl(master_fd_, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(master_fd_, F_SETFL, flags | O_NONBLOCK);
    }

    return true;
}

void PtySession::close() {
    if (master_fd_ >= 0) {
        ::close(master_fd_);
        master_fd_ = -1;
    }
    if (child_pid_ > 0) {
        pid_t pid = child_pid_;
        child_pid_ = -1;
        // Send SIGHUP immediately and reap non-blockingly; if still alive,
        // escalate to SIGKILL on a tiny background reaper so UI never freezes.
        kill(-pid, SIGHUP);
        kill(pid, SIGHUP);
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == 0) {
            std::thread([pid]() {
                int st = 0;
                for (int i = 0; i < 10; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    pid_t res = waitpid(pid, &st, WNOHANG);
                    if (res == pid || (res < 0 && errno != EINTR)) return;
                }
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            }).detach();
        }
    }
}

bool PtySession::child_exited() const noexcept {
    if (child_pid_ <= 0) return true;
    int status = 0;
    pid_t r = waitpid(child_pid_, &status, WNOHANG);
    return r == child_pid_;
}

size_t PtySession::read_available(char* buf, size_t cap) {
    if (master_fd_ < 0 || cap == 0) return 0;
    ssize_t n = ::read(master_fd_, buf, cap);
    if (n <= 0) return 0;
    return static_cast<size_t>(n);
}

bool PtySession::write_bytes(const char* data, size_t len) {
    if (master_fd_ < 0 || !data || len == 0) return false;
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(master_fd_, data + written, len - written);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // Buffer full; drop remaining (interactive use is low-bandwidth).
                break;
            }
            if (errno == EINTR) continue;
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return written > 0;
}

void PtySession::resize(int cols, int rows) {
    if (cols <= 0 || rows <= 0) return;
    cols_ = cols;
    rows_ = rows;
    if (master_fd_ < 0) return;
    struct winsize ws {};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    ioctl(master_fd_, TIOCSWINSZ, &ws);
    if (child_pid_ > 0) {
        kill(child_pid_, SIGWINCH);
    }
}

}  // namespace greencode::ui::inspector
