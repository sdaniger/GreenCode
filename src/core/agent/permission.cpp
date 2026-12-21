#include "greencode/core/tools.hpp"

#include <chrono>
#include <future>

namespace greencode {

PermissionEngine::PermissionEngine(PermissionMode initial) : mode_(initial) {}

PermissionMode PermissionEngine::mode() const noexcept {
    return mode_.load(std::memory_order_acquire);
}

void PermissionEngine::set_mode(PermissionMode mode) noexcept {
    mode_.store(mode, std::memory_order_release);
}

bool PermissionEngine::is_always_allowed(std::string_view tool_name) const {
    std::lock_guard<std::mutex> lock(mu_);
    return always_allowed_.find(tool_name) != always_allowed_.end();
}

void PermissionEngine::allow_always(std::string_view tool_name) {
    if (tool_name.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    always_allowed_.emplace(tool_name);
}

Decision PermissionEngine::authorize(
    std::string_view tool_name,
    std::string_view summary,
    bool is_mutating,
    EventQueue& events,
    const std::atomic<bool>& cancel_flag,
    std::string_view permission_key) {
    if (cancel_flag.load(std::memory_order_acquire)) return Decision::Deny;
    const PermissionMode current = mode();
    if (current == PermissionMode::Full) return Decision::Allow;
    if (current == PermissionMode::ReadOnly || current == PermissionMode::Plan)
        return is_mutating ? Decision::Deny : Decision::Allow;
    if (!is_mutating) return Decision::Allow;
    const std::string allow_key = permission_key.empty()
        ? std::string(tool_name) : std::string(permission_key);
    if (is_always_allowed(allow_key)) return Decision::Allow;

    auto reply = std::make_shared<std::promise<Decision>>();
    std::future<Decision> future = reply->get_future();
    Event request;
    request.kind = Event::Kind::PermissionRequest;
    request.name = std::string(tool_name);
    request.id = request.name;
    request.text = summary.empty() ? std::string(tool_name) : std::string(summary);
    request.input = Json::object();
    request.input["tool"] = request.name;
    request.input["summary"] = request.text;
    request.input["permission_key"] = allow_key;
    request.permission_reply = std::move(reply);
    events.push(std::move(request));

    while (future.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (cancel_flag.load(std::memory_order_acquire)) return Decision::Deny;
    }
    if (cancel_flag.load(std::memory_order_acquire)) return Decision::Deny;
    const Decision decision = future.get();
    if (decision == Decision::Always) allow_always(allow_key);
    return decision;
}

}  // namespace greencode
