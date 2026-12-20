#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

// Durable side-chat metadata.  answer_complete is deliberately separate from
// status: a partial or abandoned running turn must never become composer
// input merely because it produced text deltas.
struct SideChatRecord {
    std::string id;          // forked session id (registry key)
    std::string parent_id;   // SessionMeta.parent of the fork
    std::string prompt;
    std::optional<uint64_t> base_message_count;
    std::string answer;
    std::string quote;
    std::string status = "running";  // running|completed|failed|cancelled|timeout|stale
    std::string error;
    uint64_t created_at = 0;
    uint64_t updated_at = 0;

    // Recovery and ownership metadata.  The token is also embedded in the
    // fork title so reconciliation can find a fork after registry loss.
    std::string registration_token;
    std::string base_fingerprint;
    int64_t owner_pid = 0;
    uint64_t heartbeat_at = 0;
    std::optional<uint64_t> answer_message_index;
    std::string answer_fingerprint;
    bool answer_complete = false;
    std::string partial_answer;  // diagnostic only; never returned as answer
    std::string answer_source;   // transcript|stream|registry

    Json to_json() const;
    static SideChatRecord from_json(const Json& j);
};

enum class SideChatPermissionPolicy : uint8_t {
    Deny,
    ReadOnly,
    Ask,
};

struct SideChatResult {
    SessionMeta parent_meta;
    SessionMeta side_meta;
    SideChatRecord record;
    std::string parent_id;
    std::string side_chat_id;
    std::string answer;
    std::string quote;
    PermissionMode effective_mode = PermissionMode::Ask;
    SideChatPermissionPolicy permission_policy = SideChatPermissionPolicy::Ask;
    bool timed_out = false;
    bool cancelled = false;

    Json to_json() const;
};

struct SideChatBringBack {
    std::string parent_id;
    std::string side_chat_id;
    std::string answer;
    std::string quote;
    std::string composer_text;
    std::optional<uint64_t> answer_message_index;
    std::string answer_source;

    Json to_json() const;
};

using SideChat = SideChatRecord;
using SideChatBringBackResult = SideChatBringBack;

// Side chats never inherit PermissionMode::Full implicitly.  Deny disables
// tools, ReadOnly permits only non-mutating tools, and Ask permits
// non-mutating tools while requiring an explicit decision for each mutating
// request.  An empty Ask handler denies that request.
const char* side_chat_permission_policy_to_string(SideChatPermissionPolicy policy) noexcept;

struct SideChatRunOptions {
    // Zero disables the deadline.  Cancellation is cooperative and is also
    // forwarded to AgentSession::cancel() while the synchronous call waits.
    uint64_t timeout_ms = 0;
    const std::atomic<bool>* cancel_flag = nullptr;
    uint64_t cancel_grace_ms = 5000;

    SideChatPermissionPolicy permission_policy = SideChatPermissionPolicy::Ask;
    // Decision-only callback: do not call AgentSession, SessionStore, or any
    // side-chat registry API from this handler.  The worker may hold state_mu_
    // and its session MutationGuard while awaiting the reply; calling back into
    // those APIs can invert registry/session lock order and deadlock the run.
    std::function<Decision(const Event&)> permission_handler;

    // By default the caller's cfg.model is authoritative.  Set
    // inherit_parent_model to retain the fork's model instead; model wins
    // over both.  backend defaults to the fork's backend.
    std::optional<std::string> model;
    std::optional<std::string> backend;
    bool inherit_parent_model = false;
    // nullopt preserves the caller's compaction settings exactly.
    std::optional<bool> compaction_enabled;

    // Running records are heartbeated while the turn is active.  Reconciliation
    // quarantines dead-owner or expired-heartbeat running records.
    uint64_t heartbeat_interval_ms = 1000;
    uint64_t stale_after_ms = 30000;
};

struct SideChatReconciliationReport {
    size_t registered_orphans = 0;
    size_t stale_running = 0;
    size_t removed_pending = 0;
};

std::filesystem::path side_chats_dir();
std::filesystem::path side_chat_registry_path();
std::filesystem::path side_chat_registry_lock_path();

std::string side_chat_quote(std::string_view answer);

// All public registry operations use an interprocess exclusive flock around
// the complete read/modify/write transaction, not just the final write.
// Lock contract: registry -> SessionStore::MutationGuard.  Callers must not
// hold a MutationGuard or AgentSession state lock when entering these APIs.
// Registration uses registry -> parent -> side; bring-back uses registry ->
// side; heartbeat/finalization are registry-only.  Side forks always clear
// SessionMeta.goal so they never inherit autonomous goal continuation.
Result<void> save_side_chat(const SideChatRecord& record);
Result<std::vector<SideChatRecord>> list_side_chats();
Result<std::optional<SideChatRecord>> find_side_chat(std::string_view id_or_prefix);
Result<SideChatRecord> load_side_chat(std::string_view id_or_prefix);

// Scans for write-ahead registrations and token-marked forks missing from the
// registry, removes abandoned pending intents, and quarantines stale running
// records.  It is safe to call at startup and is also used by registry reads.
Result<SideChatReconciliationReport> reconcile_side_chats(
    SessionStore& store,
    uint64_t stale_after_ms = 30000);

Result<void> validate_side_chat_parent(SessionStore& store, std::string_view parent_id);

// Backward-compatible synchronous entry points use SideChatRunOptions{}.
Result<SideChatResult> run_side_chat(
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    std::shared_ptr<SessionStore> store = nullptr);
Result<SideChatResult> run_side_chat(
    std::shared_ptr<SessionStore> store,
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt);

inline Result<SideChatResult> run_side_chat(
    const Config& cfg,
    std::shared_ptr<SessionStore> store,
    std::string_view parent_id,
    std::string prompt) {
    return run_side_chat(std::move(store), cfg, parent_id, std::move(prompt));
}

// Explicit timeout/cancellation/configuration entry points.
Result<SideChatResult> run_side_chat_with_options(
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    const SideChatRunOptions& options,
    std::shared_ptr<SessionStore> store = nullptr);
Result<SideChatResult> run_side_chat_with_options(
    std::shared_ptr<SessionStore> store,
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    const SideChatRunOptions& options);

inline Result<SideChatResult> run_side_chat_with_options(
    const Config& cfg,
    std::shared_ptr<SessionStore> store,
    std::string_view parent_id,
    std::string prompt,
    const SideChatRunOptions& options) {
    return run_side_chat_with_options(
        std::move(store), cfg, parent_id, std::move(prompt), options);
}

// The registry lock remains held across record lookup, transcript inspection,
// and any answer refresh write.  Only complete answers are eligible.
Result<SideChatBringBack> bring_back_side_chat(
    std::string_view side_chat_id,
    std::shared_ptr<SessionStore> store = nullptr);
Result<SideChatBringBack> bring_back_side_chat(
    std::shared_ptr<SessionStore> store,
    std::string_view side_chat_id);

inline Result<SideChatBringBack> bring_back_side_chat(
    std::shared_ptr<SessionStore> store,
    std::string_view parent_id,
    std::string_view side_chat_id) {
    if (!store) store = std::make_shared<SessionStore>();
    auto validated = validate_side_chat_parent(*store, parent_id);
    if (!validated) return Result<SideChatBringBack>::failure(validated.err);
    auto resolved = store->resolve_id(parent_id);
    if (!resolved) return Result<SideChatBringBack>::failure(resolved.err);
    auto result = bring_back_side_chat(std::move(store), side_chat_id);
    if (!result.ok) return result;
    if (result.value().parent_id != resolved.value()) {
        return Result<SideChatBringBack>::failure(
            "side chat does not belong to parent: " + std::string(parent_id));
    }
    return result;
}

inline Result<SideChatResult> create_side_chat(
    const Config& cfg,
    std::string_view parent_id,
    std::string prompt,
    std::shared_ptr<SessionStore> store = nullptr) {
    return run_side_chat(cfg, parent_id, std::move(prompt), std::move(store));
}

inline Result<SideChatBringBack> side_chat_bring_back(
    std::string_view side_chat_id,
    std::shared_ptr<SessionStore> store = nullptr) {
    return bring_back_side_chat(side_chat_id, std::move(store));
}

}  // namespace greencode
