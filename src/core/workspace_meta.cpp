#include "greencode/core/workspace_meta.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

#include <sqlite3.h>

namespace greencode {

// ---------------------------------------------------------------------------
// WorkspaceDb (SQLite-backed)
// ---------------------------------------------------------------------------

struct WorkspaceDb::Impl {
    sqlite3* db = nullptr;

    ~Impl() {
        if (db) sqlite3_close(db);
    }

    bool exec(const char* sql) {
        char* err = nullptr;
        int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            if (err) sqlite3_free(err);
            return false;
        }
        return true;
    }
};

std::filesystem::path WorkspaceDb::default_path() {
    return home_dir() / "state.db";
}

WorkspaceDb::WorkspaceDb(std::filesystem::path db_path)
    : impl_(std::make_unique<Impl>()) {
    std::error_code ec;
    auto parent = db_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }

    if (sqlite3_open(db_path.c_str(), &impl_->db) != SQLITE_OK) {
        return;
    }

    // Enable WAL mode for better concurrency
    impl_->exec("PRAGMA journal_mode=WAL");
    impl_->exec("PRAGMA synchronous=NORMAL");
    impl_->exec("PRAGMA busy_timeout=5000");

    // Create tables if missing
    impl_->exec(R"SQL(
        CREATE TABLE IF NOT EXISTS usage_history (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id TEXT NOT NULL,
            model TEXT NOT NULL,
            timestamp INTEGER NOT NULL,
            input_tokens INTEGER NOT NULL DEFAULT 0,
            output_tokens INTEGER NOT NULL DEFAULT 0,
            cache_read_tokens INTEGER NOT NULL DEFAULT 0,
            cache_write_tokens INTEGER NOT NULL DEFAULT 0
        )
    )SQL");

    impl_->exec(R"SQL(
        CREATE TABLE IF NOT EXISTS todos (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id TEXT NOT NULL,
            item_id TEXT NOT NULL,
            content TEXT NOT NULL,
            status TEXT NOT NULL DEFAULT 'pending',
            priority TEXT NOT NULL DEFAULT 'medium',
            position INTEGER NOT NULL DEFAULT 0,
            UNIQUE(session_id, item_id)
        )
    )SQL");

    impl_->exec(R"SQL(
        CREATE TABLE IF NOT EXISTS memories (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            key TEXT NOT NULL UNIQUE,
            value TEXT NOT NULL,
            scope TEXT NOT NULL DEFAULT 'global',
            updated_at INTEGER NOT NULL
        )
    )SQL");

    impl_->exec("CREATE INDEX IF NOT EXISTS idx_usage_session ON usage_history(session_id)");
    impl_->exec("CREATE INDEX IF NOT EXISTS idx_usage_timestamp ON usage_history(timestamp)");
    impl_->exec("CREATE INDEX IF NOT EXISTS idx_todos_session ON todos(session_id)");
    impl_->exec("CREATE INDEX IF NOT EXISTS idx_memories_scope ON memories(scope)");
}

WorkspaceDb::~WorkspaceDb() = default;

Result<void> WorkspaceDb::record_usage(std::string_view session_id, std::string_view model, const Usage& usage) {
    if (!impl_->db) return Result<void>::failure("database not open");

    const char* sql = R"SQL(
        INSERT INTO usage_history (session_id, model, timestamp, input_tokens, output_tokens, cache_read_tokens, cache_write_tokens)
        VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<void>::failure("failed to prepare statement");
    }

    sqlite3_bind_text(stmt, 1, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, model.data(), static_cast<int>(model.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(unix_time_s()));
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(usage.input));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(usage.output));
    sqlite3_bind_int64(stmt, 6, static_cast<sqlite3_int64>(usage.cache_read));
    sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(usage.cache_write));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        return Result<void>::failure("failed to insert usage record");
    }
    return Result<void>::success();
}

Result<UsageSummary> WorkspaceDb::summarize_usage(uint64_t since_unix_s) const {
    UsageSummary summary;
    if (!impl_->db) return Result<UsageSummary>::failure("database not open");

    const char* sql = R"SQL(
        SELECT model,
               SUM(input_tokens), SUM(output_tokens),
               SUM(cache_read_tokens), SUM(cache_write_tokens)
        FROM usage_history
        WHERE timestamp >= ?1
        GROUP BY model
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<UsageSummary>::failure("failed to prepare statement");
    }

    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(since_unix_s));

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* model = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        Usage u;
        u.input = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
        u.output = static_cast<uint64_t>(sqlite3_column_int64(stmt, 2));
        u.cache_read = static_cast<uint64_t>(sqlite3_column_int64(stmt, 3));
        u.cache_write = static_cast<uint64_t>(sqlite3_column_int64(stmt, 4));

        summary.total.add(u);
        summary.by_model.emplace_back(model ? model : "", u);
    }

    sqlite3_finalize(stmt);
    return Result<UsageSummary>::success(std::move(summary));
}

Result<void> WorkspaceDb::save_todos(std::string_view session_id, const std::vector<TodoItem>& items) {
    if (!impl_->db) return Result<void>::failure("database not open");

    // Delete existing todos for this session
    {
        const char* del_sql = "DELETE FROM todos WHERE session_id = ?1";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(impl_->db, del_sql, -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    // Insert new todos
    const char* sql = R"SQL(
        INSERT INTO todos (session_id, item_id, content, status, priority, position)
        VALUES (?1, ?2, ?3, ?4, ?5, ?6)
    )SQL";

    for (size_t i = 0; i < items.size(); ++i) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return Result<void>::failure("failed to prepare statement");
        }
        const auto& item = items[i];
        sqlite3_bind_text(stmt, 1, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, item.id.data(), static_cast<int>(item.id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, item.content.data(), static_cast<int>(item.content.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, item.status.data(), static_cast<int>(item.status.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, item.priority.data(), static_cast<int>(item.priority.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 6, static_cast<int>(i));

        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            return Result<void>::failure("failed to insert todo");
        }
    }

    return Result<void>::success();
}

Result<std::vector<TodoItem>> WorkspaceDb::load_todos(std::string_view session_id) const {
    std::vector<TodoItem> items;
    if (!impl_->db) return Result<std::vector<TodoItem>>::failure("database not open");

    const char* sql = R"SQL(
        SELECT item_id, content, status, priority
        FROM todos
        WHERE session_id = ?1
        ORDER BY position ASC
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<std::vector<TodoItem>>::failure("failed to prepare statement");
    }

    sqlite3_bind_text(stmt, 1, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        TodoItem item;
        const char* id = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const char* content = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const char* status = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const char* priority = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        item.id = id ? id : "";
        item.content = content ? content : "";
        item.status = status ? status : "pending";
        item.priority = priority ? priority : "medium";
        items.push_back(std::move(item));
    }

    sqlite3_finalize(stmt);
    return Result<std::vector<TodoItem>>::success(std::move(items));
}

Result<void> WorkspaceDb::upsert_memory(std::string_view key, std::string_view value, std::string_view scope) {
    if (!impl_->db) return Result<void>::failure("database not open");

    const char* sql = R"SQL(
        INSERT INTO memories (key, value, scope, updated_at)
        VALUES (?1, ?2, ?3, ?4)
        ON CONFLICT(key) DO UPDATE SET
            value = excluded.value,
            scope = excluded.scope,
            updated_at = excluded.updated_at
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<void>::failure("failed to prepare statement");
    }

    sqlite3_bind_text(stmt, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, scope.data(), static_cast<int>(scope.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(unix_time_s()));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        return Result<void>::failure("failed to upsert memory");
    }
    return Result<void>::success();
}

Result<std::vector<MemoryEntry>> WorkspaceDb::search_memories(std::string_view query, size_t limit) const {
    std::vector<MemoryEntry> entries;
    if (!impl_->db) return Result<std::vector<MemoryEntry>>::failure("database not open");

    std::string query_str(query);
    std::string like_query = "%" + query_str + "%";

    const char* sql = R"SQL(
        SELECT id, key, value, scope, updated_at
        FROM memories
        WHERE key LIKE ?1 OR value LIKE ?1
        ORDER BY updated_at DESC
        LIMIT ?2
    )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<std::vector<MemoryEntry>>::failure("failed to prepare statement");
    }

    sqlite3_bind_text(stmt, 1, like_query.c_str(), static_cast<int>(like_query.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, static_cast<int>(limit));

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MemoryEntry entry;
        entry.id = sqlite3_column_int64(stmt, 0);
        const char* key = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const char* value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        const char* scope = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        entry.key = key ? key : "";
        entry.value = value ? value : "";
        entry.scope = scope ? scope : "global";
        entry.updated_at = static_cast<uint64_t>(sqlite3_column_int64(stmt, 4));
        entries.push_back(std::move(entry));
    }

    sqlite3_finalize(stmt);
    return Result<std::vector<MemoryEntry>>::success(std::move(entries));
}

Result<void> WorkspaceDb::delete_memory(std::string_view key) {
    if (!impl_->db) return Result<void>::failure("database not open");

    const char* sql = "DELETE FROM memories WHERE key = ?1";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(impl_->db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return Result<void>::failure("failed to prepare statement");
    }

    sqlite3_bind_text(stmt, 1, key.data(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) {
        return Result<void>::failure("failed to delete memory");
    }
    return Result<void>::success();
}

// ---------------------------------------------------------------------------
// Skills discovery
// ---------------------------------------------------------------------------

namespace {

// Parse YAML frontmatter from a markdown file.
// Returns (name, description, body_after_frontmatter).
std::tuple<std::string, std::string, std::string> parse_frontmatter(const std::string& content) {
    std::string name;
    std::string description;
    std::string body = content;

    // Check for YAML frontmatter delimited by ---
    if (content.size() >= 4 && content.substr(0, 4) == "---\n") {
        size_t end = content.find("\n---", 4);
        if (end != std::string::npos) {
            std::string fm = content.substr(4, end - 4);
            body = content.substr(end + 4);
            // Skip leading newline of body
            if (!body.empty() && body[0] == '\n') body = body.substr(1);

            // Simple YAML parsing: look for name: and description: keys
            std::stringstream ss(fm);
            std::string line;
            while (std::getline(ss, line)) {
                // Trim
                size_t start = line.find_first_not_of(" \t");
                if (start == std::string::npos) continue;
                size_t end_pos = line.find_last_not_of(" \t\r");
                line = line.substr(start, end_pos - start + 1);

                if (line.rfind("name:", 0) == 0) {
                    std::string val = line.substr(5);
                    // Trim and remove quotes
                    size_t vs = val.find_first_not_of(" \t");
                    if (vs != std::string::npos) {
                        val = val.substr(vs);
                        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                                                 (val.front() == '\'' && val.back() == '\''))) {
                            val = val.substr(1, val.size() - 2);
                        }
                        name = val;
                    }
                } else if (line.rfind("description:", 0) == 0) {
                    std::string val = line.substr(12);
                    size_t vs = val.find_first_not_of(" \t");
                    if (vs != std::string::npos) {
                        val = val.substr(vs);
                        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                                                 (val.front() == '\'' && val.back() == '\''))) {
                            val = val.substr(1, val.size() - 2);
                        }
                        description = val;
                    }
                }
            }
        }
    }

    return {name, description, body};
}

void scan_skills_dir(const std::filesystem::path& dir, std::vector<Skill>& out) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;

        auto skill_file = entry.path() / "SKILL.md";
        if (!std::filesystem::exists(skill_file, ec)) continue;

        std::ifstream file(skill_file);
        if (!file) continue;
        std::stringstream ss;
        ss << file.rdbuf();
        std::string content = ss.str();

        auto [name, description, body] = parse_frontmatter(content);

        Skill skill;
        skill.name = name.empty() ? entry.path().filename().string() : name;
        skill.description = description;
        skill.path = skill_file;
        skill.body = body;
        out.push_back(std::move(skill));
    }
}

void scan_rules_dir(const std::filesystem::path& dir, std::vector<Rule>& out) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;

        auto path = entry.path();
        if (path.extension() != ".md") continue;

        std::ifstream file(path);
        if (!file) continue;
        std::stringstream ss;
        ss << file.rdbuf();

        Rule rule;
        rule.name = path.stem().string();
        rule.path = path;
        rule.content = ss.str();
        out.push_back(std::move(rule));
    }
}

}  // namespace

std::vector<Skill> discover_skills(const std::filesystem::path& cwd) {
    std::vector<Skill> skills;

    // Project-local: .greencode/skills/*/SKILL.md
    scan_skills_dir(cwd / ".greencode" / "skills", skills);
    // Project-local: .agents/skills/*/SKILL.md
    scan_skills_dir(cwd / ".agents" / "skills", skills);
    // User-level: ~/.agents/skills/*/SKILL.md
    scan_skills_dir(user_home_dir() / ".agents" / "skills", skills);
    // User-level: ~/.greencode/skills/*/SKILL.md
    scan_skills_dir(home_dir() / "skills", skills);

    return skills;
}

std::vector<Rule> discover_rules(const std::filesystem::path& cwd) {
    std::vector<Rule> rules;

    // Project-local: .greencode/rules/*.md
    scan_rules_dir(cwd / ".greencode" / "rules", rules);
    // User-level: ~/.greencode/rules/*.md
    scan_rules_dir(home_dir() / "rules", rules);

    return rules;
}

// ---------------------------------------------------------------------------
// SecretRedactor
// ---------------------------------------------------------------------------

std::string SecretRedactor::redact(std::string_view input) {
    std::string result(input);

    // Pattern list: (regex, replacement)
    static const std::vector<std::pair<std::regex, std::string>> patterns = {
        // Anthropic: sk-ant-...
        {std::regex(R"(sk-ant-[a-zA-Z0-9_-]{8,})"), "[REDACTED_ANTHROPIC]"},
        // OpenAI project keys: sk-proj-...
        {std::regex(R"(sk-proj-[a-zA-Z0-9_-]{8,})"), "[REDACTED_OPENAI]"},
        // Generic OpenAI: sk-...
        {std::regex(R"(sk-[a-zA-Z0-9_-]{16,})"), "[REDACTED_OPENAI]"},
        // GitHub personal access token: ghp_...
        {std::regex(R"(ghp_[a-zA-Z0-9]{20,})"), "[REDACTED_GITHUB]"},
        // GitHub fine-grained PAT: github_pat_...
        {std::regex(R"(github_pat_[a-zA-Z0-9_]{20,})"), "[REDACTED_GITHUB]"},
        // Google API key: AIza...
        {std::regex(R"(AIza[a-zA-Z0-9_-]{20,})"), "[REDACTED_GOOGLE]"},
        // Slack bot token: xoxb-...
        {std::regex(R"(xoxb-[a-zA-Z0-9-]{10,})"), "[REDACTED_SLACK]"},
        // Bearer tokens
        {std::regex(R"(Bearer\s+[a-zA-Z0-9_\-.=]+)"), "Bearer [REDACTED]"},
    };

    for (const auto& [re, replacement] : patterns) {
        result = std::regex_replace(result, re, replacement);
    }

    return result;
}

}  // namespace greencode
