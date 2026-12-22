#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "greencode/core/json.hpp"

namespace greencode {

// Lets an external agent call back into the session that runs it. The agent starts
// `greencode-cli mcp-helpers`, which passes each tool call to this private Unix socket: one JSON
// line in ({"tool", "arguments"}), one out ({"text", "error"}).
class HelperBridge {
public:
    using Handler = std::function<Json(const std::string& tool, const Json& arguments)>;

    static std::unique_ptr<HelperBridge> open();
    ~HelperBridge();

    const std::string& path() const { return path_; }
    // Only a running turn answers; null between turns.
    void set_handler(Handler handler);

private:
    HelperBridge() = default;
    void serve();
    void answer(int fd);

    std::string dir_, path_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mu_;
    std::shared_ptr<const Handler> handler_;
    std::vector<std::thread> calls_;  // serve() thread, then the destructor
};

// One call from the other side of the socket.
Json call_helper_bridge(const std::string& path, const std::string& tool, const Json& arguments);

}  // namespace greencode
