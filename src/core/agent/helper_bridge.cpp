#include "helper_bridge.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace greencode {
namespace {

constexpr size_t kMaxLine = 4 * 1024 * 1024;

Json reply(const std::string& text, bool error) {
    Json out = Json::object();
    out["text"] = text;
    out["error"] = error;
    return out;
}

bool write_all(int fd, const std::string& data) {
    for (size_t at = 0; at < data.size();) {
        const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += static_cast<size_t>(n);
    }
    return true;
}

// Up to the first newline; nullopt on EOF, error, an oversized line or `stop`.
std::optional<std::string> read_line(int fd, const std::atomic<bool>* stop) {
    std::string line;
    char buf[4096];
    while (line.size() <= kMaxLine) {
        pollfd p{fd, POLLIN, 0};
        const int ready = ::poll(&p, 1, 200);
        if (stop && stop->load()) return std::nullopt;
        if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return std::nullopt;
        line.append(buf, static_cast<size_t>(n));
        if (const size_t nl = line.find('\n'); nl != std::string::npos) return line.substr(0, nl);
    }
    return std::nullopt;
}

bool address(const std::string& path, sockaddr_un& addr) {
    addr = {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) return false;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return true;
}

}  // namespace

std::unique_ptr<HelperBridge> HelperBridge::open() {
    // /tmp, not $TMPDIR: socket paths are limited to about 100 bytes. mkdtemp makes it 0700.
    char dir[] = "/tmp/greencode-XXXXXX";
    if (!::mkdtemp(dir)) return nullptr;
    std::unique_ptr<HelperBridge> bridge(new HelperBridge());
    bridge->dir_ = dir;
    bridge->path_ = bridge->dir_ + "/s";
    sockaddr_un addr;
    bridge->listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (bridge->listen_fd_ < 0 || !address(bridge->path_, addr) ||
        ::bind(bridge->listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(bridge->listen_fd_, 16) != 0)
        return nullptr;
    ::fcntl(bridge->listen_fd_, F_SETFD, FD_CLOEXEC);
    std::signal(SIGPIPE, SIG_IGN);  // the caller may be gone before its answer
    bridge->thread_ = std::thread([b = bridge.get()] { b->serve(); });
    return bridge;
}

HelperBridge::~HelperBridge() {
    set_handler(nullptr);
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    for (std::thread& t : calls_) t.join();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    ::unlink(path_.c_str());
    ::rmdir(dir_.c_str());
}

void HelperBridge::set_handler(Handler handler) {
    std::lock_guard<std::mutex> lk(mu_);
    handler_ = handler ? std::make_shared<const Handler>(std::move(handler)) : nullptr;
}

void HelperBridge::serve() {
    while (!stop_) {
        pollfd p{listen_fd_, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0) continue;
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) continue;
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        // shortcut: finished threads are joined only when the thread closes, fine for a few hundred calls.
        calls_.emplace_back([this, fd] { answer(fd); });
    }
}

void HelperBridge::answer(int fd) {
    if (const auto line = read_line(fd, &stop_)) {
        const auto call = Json::parse(*line);
        std::shared_ptr<const Handler> handler;
        {
            std::lock_guard<std::mutex> lk(mu_);
            handler = handler_;
        }
        Json out;
        if (!call || !call->is_object()) out = reply("Malformed request", true);
        else if (!handler) out = reply("Orchestration is off for this turn; do the work yourself.", true);
        else out = (*handler)(call->get_str("tool"), (*call)["arguments"]);
        (void)write_all(fd, out.dump() + "\n");
    }
    ::close(fd);
}

Json call_helper_bridge(const std::string& path, const std::string& tool, const Json& arguments) {
    sockaddr_un addr;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return reply("Cannot reach GreenCode", true);
    Json call = Json::object();
    call["tool"] = tool;
    call["arguments"] = arguments;
    std::optional<std::string> line;
    if (address(path, addr) && ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
        write_all(fd, call.dump() + "\n"))
        line = read_line(fd, nullptr);
    ::close(fd);
    if (line)
        if (auto out = Json::parse(*line); out && out->is_object()) return *out;
    return reply("Cannot reach GreenCode", true);
}

}  // namespace greencode
