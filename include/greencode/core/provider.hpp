#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

struct HttpResponse {
    long status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string error;
};

class HttpClient {
public:
    static HttpResponse post_json(
        std::string_view url,
        const std::map<std::string, std::string>& headers,
        std::string_view json_body,
        uint32_t timeout_ms = 120000);

    static HttpResponse get(
        std::string_view url,
        const std::map<std::string, std::string>& headers = {},
        uint32_t timeout_ms = 30000);

    // Streams HTTP POST response line-by-line (for SSE `data: ...` streams).
    // Returns HTTP status or error; aborts immediately if `cancel_flag` turns true.
    static HttpResponse post_sse(
        std::string_view url,
        const std::map<std::string, std::string>& headers,
        std::string_view json_body,
        const std::function<bool(std::string_view line)>& on_line,
        const std::atomic<bool>* cancel_flag = nullptr,
        uint32_t timeout_ms = 300000);
};

struct CompletionRequest {
    std::string model;
    std::string system;
    std::vector<Message> messages;
    std::vector<ToolDef> tools;
    uint32_t max_tokens = 16384;
    std::optional<std::string> effort;
};

struct CompletionReply {
    std::vector<Block> blocks;
    Usage usage;
    std::string stop_reason = "end_turn";  // end_turn | tool_use | max_tokens | cancelled
};

class IProvider {
public:
    virtual ~IProvider() = default;
    virtual std::string name() const = 0;
    virtual Result<CompletionReply> complete(
        const CompletionRequest& req,
        const std::function<void(std::string_view)>& on_text,
        const std::function<void(std::string_view)>& on_thinking,
        const std::atomic<bool>* cancel_flag = nullptr) = 0;
};

// One turn handed to an external agent.
struct BackendTurn {
    std::string_view prompt;
    std::filesystem::path cwd;
    std::string_view model;
    PermissionMode mode = PermissionMode::Ask;
    std::string effort;  // "" = the agent's own default
    std::string_view resume_id;  // agent session saved by an earlier turn ("" = none)
    std::string_view history;    // earlier transcript, for an agent that starts without it
    std::vector<ImageAttachment> images;
    std::string subagent_model;     // model for its helpers ("" = the agent decides); claude and codex
    std::string_view instructions;  // added to the agent's system prompt
    std::string helper_socket;      // where the agent's spawn_subagent calls go ("" = not orchestrating)
    bool computer_use = false;   // inject greencode-cli mcp-computer when supported on macOS
};

// The greencode-cli next to this program (or on PATH), "" when missing.
std::string greencode_cli_path();
// How agents name the tools of `greencode-cli mcp-helpers`: "mcp__greencode__spawn_subagent", ...
bool is_helper_tool(std::string_view name);

class IBackend {
public:
    virtual ~IBackend() = default;
    virtual std::string name() const = 0;
    virtual Result<void> run_prompt(
        const BackendTurn& turn,
        EventQueue& events,
        const std::atomic<bool>& cancel_flag) = 0;
    // Queues text for the agent while a turn runs; only called when can_steer().
    virtual bool can_steer() const { return false; }
    virtual void steer(std::string_view text) { (void)text; }
    // Agent-side session to resume in a later process ("" when the agent has none).
    virtual std::string session_id() const { return {}; }
};

class ProviderRegistry {
public:
    // Splits "provider/model" or infers provider from model prefix (e.g. claude-*, gpt-*, mistral-*, gemini-*).
    static std::pair<std::string, std::string> split_model_spec(std::string_view spec);

    static Result<std::unique_ptr<IProvider>> create_provider(
        const Config& cfg,
        std::string_view model_spec);

    static Result<std::unique_ptr<IBackend>> create_external_backend(
        const Config& cfg,
        std::string_view backend_name);

    // Chat model ids (without the provider prefix) from a configured provider's /models endpoint.
    static Result<std::vector<std::string>> list_models(const Config& cfg, std::string_view provider_name);
};

// Starts an ACP agent session just to read the models it advertises; caches and returns them.
std::vector<std::string> probe_acp_models(const BackendCfg& cfg, const std::filesystem::path& cwd);

// Optional detail about the strategy actually used by ContextCompactor::compact.
// In particular, summary compaction historically falls back to snap; callers
// that must not hide that fallback can inspect this report.
struct CompactionReport {
    bool summary_used = false;
    bool snap_used = false;
    bool snap_fallback = false;
    bool content_truncated = false;
    bool cancelled = false;
    std::string summary_error;
    // Output-message index -> input-message index. Summary/ack entries point
    // into the summarized range; recent and snap entries point to their source.
    std::vector<size_t> message_sources;
};

struct ContextTransferReport {
    std::vector<Message> messages;
    uint64_t token_budget = 0;
    uint64_t before_tokens = 0;
    uint64_t after_tokens = 0;
    size_t before_messages = 0;
    size_t after_messages = 0;
    std::string method = "none";  // none | summary | snap | summary+snap
    bool truncated = false;       // snap truncation or image omission, always reported
    bool cancelled = false;
    std::vector<std::string> warnings;
    std::vector<size_t> message_sources;
};

class ContextCompactor {
public:
    static uint64_t estimate_tokens(const std::string& system, const std::vector<Message>& messages);
    static Result<std::vector<Message>> compact(
        IProvider* provider,
        std::string_view model,
        const std::vector<Message>& messages,
        std::string_view method = "summary",
        CompactionReport* report = nullptr,
        const std::atomic<bool>* cancel_flag = nullptr);

    // Transfers a conversation into an explicit total token budget (system +
    // messages). Existing summary/snap compaction is reused. If the best
    // compaction still exceeds the budget, this fails rather than cutting the
    // context silently. Any snap truncation or image omission is reported.
    static Result<ContextTransferReport> transfer(
        IProvider* provider,
        std::string_view model,
        const std::string& system,
        const std::vector<Message>& messages,
        uint64_t token_budget,
        std::string_view method = "summary",
        const std::atomic<bool>* cancel_flag = nullptr,
        ContextTransferReport* failure_report = nullptr);
    // `failure_report`, when supplied, receives the best-effort method, token
    // counts, cancellation state, and warnings even when the returned Result
    // is a failure. This lets frontends report the actual failed transfer.
};

}  // namespace greencode
