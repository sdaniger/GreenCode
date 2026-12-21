#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "greencode/core/json.hpp"

namespace greencode {

// Lightweight Result<T> avoiding exception-heavy control flow while preserving error context.
template <typename T>
struct Result {
    bool ok = false;
    std::optional<T> val;
    std::string err;

    static Result success(T v) {
        Result r;
        r.ok = true;
        r.val.emplace(std::move(v));
        return r;
    }

    static Result failure(std::string msg) {
        Result r;
        r.ok = false;
        r.err = std::move(msg);
        return r;
    }

    explicit operator bool() const noexcept { return ok; }
    T& value() & { return *val; }
    const T& value() const& { return *val; }
    T&& value() && { return std::move(*val); }
};

template <>
struct Result<void> {
    bool ok = false;
    std::string err;

    static Result success() { return Result{true, {}}; }
    static Result failure(std::string msg) { return Result{false, std::move(msg)}; }
    explicit operator bool() const noexcept { return ok; }
};

enum class Role : uint8_t {
    User,
    Assistant,
};

inline const char* role_to_str(Role r) noexcept {
    return r == Role::User ? "user" : "assistant";
}

inline Role role_from_str(std::string_view s) noexcept {
    return s == "assistant" ? Role::Assistant : Role::User;
}

struct Block {
    enum class Kind : uint8_t {
        Text,
        Thinking,
        ToolUse,
        ToolResult,
        Image,
        Other,
    };

    Kind kind = Kind::Text;
    std::string text;          // Text / Thinking / ToolResult content
    std::string id;            // ToolUse id
    std::string name;          // ToolUse name
    std::string tool_use_id;   // ToolResult tool_use_id
    Json input;                // ToolUse input object
    bool is_error = false;     // ToolResult error flag
    std::string mime_type;     // Image mime type
    std::string data_base64;   // Image base64 payload (or path reference)
    Json raw;                  // Verbatim wire payload for Kind::Other
    // ToolResult only: images returned by the tool alongside the text content.
    // Each entry is (mime_type, base64_data).
    std::vector<std::pair<std::string, std::string>> images;

    static Block make_text(std::string t) {
        Block b;
        b.kind = Kind::Text;
        b.text = std::move(t);
        return b;
    }

    static Block make_thinking(std::string t) {
        Block b;
        b.kind = Kind::Thinking;
        b.text = std::move(t);
        return b;
    }

    static Block make_tool_use(std::string id_, std::string name_, Json input_) {
        Block b;
        b.kind = Kind::ToolUse;
        b.id = std::move(id_);
        b.name = std::move(name_);
        b.input = std::move(input_);
        return b;
    }

    static Block make_tool_result(std::string id_, std::string content_, bool err_ = false) {
        Block b;
        b.kind = Kind::ToolResult;
        b.tool_use_id = std::move(id_);
        b.text = std::move(content_);
        b.is_error = err_;
        return b;
    }

    static Block make_image(std::string mime, std::string data_b64) {
        Block b;
        b.kind = Kind::Image;
        b.mime_type = std::move(mime);
        b.data_base64 = std::move(data_b64);
        return b;
    }

    Json to_json() const;
    static Block from_json(const Json& j);
};

// An image attached to an outgoing user prompt (composer paste / attach button).
// Carried alongside the prompt text until the agent loop folds it into the
// user Message as Block::Kind::Image blocks.
struct ImageAttachment {
    std::string mime_type;   // "image/png", "image/jpeg", ...
    std::string data_base64;  // base64-encoded image bytes
    std::string name;        // display name (optional)

    bool operator==(const ImageAttachment&) const = default;
};

struct Message {
    Role role = Role::User;
    std::vector<Block> content;
    uint64_t timestamp_ms = 0;
    // UI annotation for a failed turn (provider error, persistence failure).
    // Set on an appended assistant-role message with empty content so the
    // transcript shows why a user message got no reply, even after reload.
    // Never sent to providers: history building filters these out.
    std::string error;

    static Message user(std::string text) {
        Message m;
        m.role = Role::User;
        m.content.push_back(Block::make_text(std::move(text)));
        return m;
    }

    static Message assistant_text(std::string text) {
        Message m;
        m.role = Role::Assistant;
        m.content.push_back(Block::make_text(std::move(text)));
        return m;
    }

    Json to_json() const;
    static Message from_json(const Json& j);
};

inline Message make_user_message(const std::string& text,
                                 const std::vector<ImageAttachment>& images) {
    Message message;
    message.role = Role::User;
    if (!text.empty()) message.content.push_back(Block::make_text(text));
    for (const auto& image : images) {
        message.content.push_back(Block::make_image(image.mime_type, image.data_base64));
    }
    if (message.content.empty()) message.content.push_back(Block::make_text(std::string()));
    return message;
}

struct ToolDef {
    std::string name;
    std::string description;
    Json schema;
};

struct Usage {
    uint64_t input = 0;
    uint64_t output = 0;
    uint64_t cache_read = 0;
    uint64_t cache_write = 0;

    uint64_t context() const noexcept {
        return input + cache_read + cache_write;
    }

    void add(const Usage& other) noexcept {
        input += other.input;
        output += other.output;
        cache_read += other.cache_read;
        cache_write += other.cache_write;
    }
};

enum class Decision : uint8_t {
    Allow,
    Always,
    Deny,
};

enum class PermissionMode : uint8_t {
    Full,
    Ask,
    Plan,
    ReadOnly,
    AutoApprove,
};

inline const char* permission_mode_to_str(PermissionMode m) noexcept {
    switch (m) {
        case PermissionMode::Full: return "full";
        case PermissionMode::Ask: return "ask";
        case PermissionMode::Plan: return "plan";
        case PermissionMode::ReadOnly: return "readonly";
        case PermissionMode::AutoApprove: return "auto";
    }
    return "ask";
}

inline PermissionMode permission_mode_from_str(std::string_view s) noexcept {
    if (s == "full" || s == "full-access" || s == "auto-approve" || s == "yolo") return PermissionMode::Full;
    if (s == "auto" || s == "approve-for-me") return PermissionMode::AutoApprove;
    if (s == "plan") return PermissionMode::Plan;
    if (s == "readonly" || s == "read-only") return PermissionMode::ReadOnly;
    return PermissionMode::Ask;
}

struct Event {
    enum class Kind : uint8_t {
        TextDelta,
        ThinkingDelta,
        ToolStart,
        ToolEnd,
        PermissionRequest,
        UsageUpdate,
        UsageAux,
        Notify,
        Error,
        UserMessageCommitted,
        Done,
        // Output of a core slash command (e.g. /help, /usage). Frontends render
        // it as command output (stdout in headless, a transcript entry on the
        // desktop) rather than a transient toast.
        CommandResult,
        // The core performed a session-replacing command (/fork, /resume):
        // `id` is the session to switch to and `text` the confirmation to
        // show after the switch. Frontends swap their session object / view;
        // the emitting agent is done (Done follows).
        SessionSwitch,
        // Live plan snapshot (ACP `plan`): `id` names the plan entry, `text` is
        // "[x] "/"[~] "/"[ ] " lines. Display only; the final plan still ends as a
        // ToolStart/ToolEnd pair with the same id so history records it once.
        PlanUpdate,
        // Interactive clarifying question (`ask_user` tool): `text` is the
        // question, `input` is {"options": [...], "allow_custom": bool}, and
        // `question_reply` receives the user's answer ("" when dismissed).
        QuestionRequest,
        // Live subagent progress telemetry (desktop card & CLI ignore):
        // `id` is the parent tool call id, `name` is the child session id,
        // `text` is the latest action line, and `input` carries metadata
        // ({role, backend, model, session_id, branch, steps, status}).
        SubagentUpdate,
    };

    Kind kind = Kind::Notify;
    std::string text;
    std::string id;
    std::string name;
    Json input;
    bool is_error = false;
    Usage usage;
    uint64_t context_tokens = 0;  // UsageUpdate: size of the latest request, when `usage` sums several
    std::shared_ptr<std::promise<Decision>> permission_reply;
    std::shared_ptr<std::promise<std::string>> question_reply;
};

class EventQueue {
public:
    void push(Event ev) {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.push_back(std::move(ev));
            cb = on_notify_;
        }
        cv_.notify_one();
        if (cb) cb();
    }

    std::vector<Event> drain() {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<Event> out;
        out.reserve(queue_.size());
        while (!queue_.empty()) {
            out.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
        return out;
    }

    bool wait_pop(Event& out, uint32_t timeout_ms = 50) {
        std::unique_lock<std::mutex> lk(mu_);
        if (queue_.empty()) {
            cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !queue_.empty(); });
        }
        if (queue_.empty()) return false;
        out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    void set_notify_callback(std::function<void()> cb) {
        std::lock_guard<std::mutex> lk(mu_);
        on_notify_ = std::move(cb);
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Event> queue_;
    std::function<void()> on_notify_;
};

// Paths & process memory pressure helpers (defined in config.cpp)
std::filesystem::path user_home_dir();
std::filesystem::path home_dir();
void set_test_home_override(std::optional<std::filesystem::path> dir);
void release_unused_memory();
uint64_t unix_time_ms();
uint64_t unix_time_s();

}  // namespace greencode
