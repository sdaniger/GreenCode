#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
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
    std::string status = "pending";  // pending, in_progress, completed, cancelled
    std::string priority = "medium";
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

    Result<void> save_todos(std::string_view session_id, const std::vector<TodoItem>& items);
    Result<std::vector<TodoItem>> load_todos(std::string_view session_id) const;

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
