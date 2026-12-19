#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "greencode/core/types.hpp"

namespace greencode {

struct Skill {
    std::string name;
    std::string description;
    std::filesystem::path path;
    std::string body;
};

struct Rule {
    std::string name;
    std::filesystem::path path;
    std::string content;
};

struct TodoItem {
    std::string id;
    std::string content;
    // pending, in_progress, needs_you, completed, cancelled. needs_you is the
    // Tasks route's review/attention column; older writers may not emit it.
    std::string status = "pending";
    std::string priority = "medium";
    // Delegated agent thread (SessionMeta::id), empty for an undelegated todo.
    std::string thread_id;

    // Keeps every existing zero-through-four-field brace call site working
    // without missing-field warnings; new code may supply the link as field five.
    TodoItem(std::string id_value = "", std::string content_value = "",
             std::string status_value = "pending", std::string priority_value = "medium",
             std::string thread_id_value = "")
        : id(std::move(id_value)),
          content(std::move(content_value)),
          status(std::move(status_value)),
          priority(std::move(priority_value)),
          thread_id(std::move(thread_id_value)) {}
};

struct MemoryEntry {
    int64_t id = 0;
    std::string key;
    std::string value;
    std::string scope;
    uint64_t updated_at = 0;
};

struct UsageRow {
    std::string session_id;
    std::string model;
    uint64_t timestamp = 0;
    Usage usage;
};

struct UsageSummary {
    Usage total;
    std::vector<std::pair<std::string, Usage>> by_model;
};

// SQLite-backed ~/.greencode/state.db store for usage history, todos, durable memories,
// plus workspace skills/rules discovery and secret redaction.
class WorkspaceDb {
public:
    explicit WorkspaceDb(std::filesystem::path db_path = default_path());
    ~WorkspaceDb();

    WorkspaceDb(const WorkspaceDb&) = delete;
    WorkspaceDb& operator=(const WorkspaceDb&) = delete;

    static std::filesystem::path default_path();

    Result<void> record_usage(std::string_view session_id, std::string_view model, const Usage& usage);
    Result<UsageSummary> summarize_usage(uint64_t since_unix_s = 0) const;

    // Full-list replacement used by the agent todo_write tool. Empty incoming
    // thread_id values preserve a link only through validated identity: the same
    // non-positional stable ID (including content edits), identical ID+content,
    // or an exact content match unique on both sides for positional/id-less
    // reorders. Different stable IDs and ambiguous duplicate content never
    // inherit a link. Use update_todo_thread_id for an explicit clear.
    Result<void> save_todos(std::string_view session_id, const std::vector<TodoItem>& items);
    Result<std::vector<TodoItem>> load_todos(std::string_view session_id) const;

    // Atomic single-row updates used by the Tasks route. The optional expected
    // value provides compare-and-swap semantics; the returned bool is false when
    // no row matched (stale frame, deleted todo, or another writer won the race).
    Result<bool> update_todo_status(
        std::string_view session_id, std::string_view item_id, std::string_view status,
        std::optional<std::string_view> expected_status = std::nullopt);
    Result<bool> update_todo_thread_id(
        std::string_view session_id, std::string_view item_id, std::string_view thread_id,
        std::optional<std::string_view> expected_thread_id = std::nullopt);

    Result<void> upsert_memory(std::string_view key, std::string_view value, std::string_view scope = "global");
    Result<std::vector<MemoryEntry>> search_memories(std::string_view query, size_t limit = 20) const;
    Result<void> delete_memory(std::string_view key);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

std::vector<Skill> discover_skills(const std::filesystem::path& cwd);
std::vector<Rule> discover_rules(const std::filesystem::path& cwd);

class SecretRedactor {
public:
    static std::string redact(std::string_view input);
};

}  // namespace greencode
