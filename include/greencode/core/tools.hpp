#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

class PermissionEngine {
public:
    explicit PermissionEngine(PermissionMode initial = PermissionMode::Ask);

    PermissionMode mode() const noexcept;
    void set_mode(PermissionMode m) noexcept;

    bool is_always_allowed(std::string_view tool_name) const;
    void allow_always(std::string_view tool_name);

    // Non-blocking predicate used by PermissionMode::AutoApprove to allow
    // routine edits and non-destructive shell commands without prompting.
    static bool is_safe_auto_approve(std::string_view tool_name, std::string_view summary);

    // Evaluates permission: auto-allows read-only tools in Ask/Plan, checks allowlist,
    // or pushes Event::PermissionRequest onto EventQueue and waits for UI/CLI decision.
    Decision authorize(
        std::string_view tool_name,
        std::string_view summary,
        bool is_mutating,
        EventQueue& events,
        const std::atomic<bool>& cancel_flag,
        std::string_view permission_key = "");

private:
    std::atomic<PermissionMode> mode_;
    mutable std::mutex mu_;
    std::set<std::string, std::less<>> always_allowed_;
};

struct ToolContext {
    std::filesystem::path cwd;
    const Config* config = nullptr;
    PermissionEngine* permissions = nullptr;
    EventQueue* events = nullptr;
    std::string session_id;
    const std::atomic<bool>* cancel_flag = nullptr;
    std::string tool_call_id;
};

// An image produced by a tool call: (mime_type, base64-encoded data).
struct ToolImage {
    std::string mime_type;
    std::string data_base64;
};

struct ToolOutput {
    std::string content;
    bool is_error = false;
    std::vector<ToolImage> images;
};

class ITool {
public:
    virtual ~ITool() = default;
    virtual ToolDef definition() const = 0;
    virtual bool is_mutating() const noexcept = 0;
    // Some tools (notably computer) contain both read-only and mutating
    // operations behind one name. The registry uses this input-aware hook for
    // authorization while retaining is_mutating() as the conservative default.
    virtual bool is_mutating_call(const Json& input) const {
        (void)input;
        return is_mutating();
    }
    // Optional allowlist scope within one tool name. Empty preserves the
    // legacy per-tool behavior; computer uses this to separate actions.
    virtual std::string permission_key(const Json& input) const {
        (void)input;
        return {};
    }
    // Optional cheap validation before an Ask-mode permission card is shown.
    virtual std::string validation_error(const Json& input) const {
        (void)input;
        return {};
    }
    virtual std::string summarize_call(const Json& input) const = 0;
    virtual ToolOutput execute(const Json& input, ToolContext& ctx) = 0;
};

class ShellSandbox {
public:
    // Wraps a bash command with macOS sandbox-exec (disables network, restricts writes to cwd & /tmp)
    // when sandbox is enabled.
    static std::vector<std::string> wrap_command(
        std::string_view shell_cmd,
        const std::filesystem::path& cwd,
        bool enable_sandbox);
};

class McpClient {
public:
    McpClient();
    ~McpClient();

    Result<void> connect_stdio(const std::vector<std::string>& command, const std::map<std::string, std::string>& env = {});
    Result<std::vector<ToolDef>> list_tools();
    Result<ToolOutput> call_tool(std::string_view name, const Json& arguments);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class LspClient {
public:
    LspClient();
    ~LspClient();

    Result<void> start(const std::vector<std::string>& command, const std::filesystem::path& root);
    Result<Json> request(std::string_view method, const Json& params);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class ToolRegistry {
public:
    ToolRegistry();
    ~ToolRegistry();

    void register_tool(std::unique_ptr<ITool> tool);
    std::vector<ToolDef> definitions(const Config& cfg) const;
    ITool* find(std::string_view name) const;
    ToolOutput invoke(std::string_view name, const Json& input, ToolContext& ctx);

    static std::unique_ptr<ToolRegistry> create_default(const Config& cfg);

private:
    std::map<std::string, std::unique_ptr<ITool>, std::less<>> tools_;
};

}  // namespace greencode
