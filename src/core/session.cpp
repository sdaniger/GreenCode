#include "greencode/core/session.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <optional>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#include <unistd.h>
#include <signal.h>

#include "greencode/core/crypto.hpp"
#include "greencode/core/json.hpp"

namespace greencode {

// ---------------------------------------------------------------------------
// SessionMeta
// ---------------------------------------------------------------------------

SessionMeta SessionMeta::create_new(std::filesystem::path cwd, std::string model, std::string backend) {
    SessionMeta meta;
    meta.id = crypto::generate_uuid_v4();
    meta.cwd = std::move(cwd);
    meta.model = std::move(model);
    meta.backend = std::move(backend);
    meta.created = unix_time_ms();
    meta.updated = meta.created;
    return meta;
}

Json SessionMeta::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["cwd"] = cwd.string();
    j["title"] = title;
    j["model"] = model;
    if (subagent_model) j["subagent_model"] = *subagent_model;
    j["backend"] = backend;
    if (!backend_session.empty()) j["backend_session"] = backend_session;
    j["created"] = static_cast<int64_t>(created);
    j["updated"] = static_cast<int64_t>(updated);
    if (repo) j["repo"] = repo->string();
    if (parent) j["parent"] = *parent;
    if (worktree) {
        Json wt = Json::object();
        wt["repo_root"] = worktree->repo_root.string();
        wt["worktree_path"] = worktree->worktree_path.string();
        wt["branch"] = worktree->branch;
        wt["base_branch"] = worktree->base_branch;
        wt["auto_cleanup"] = worktree->auto_cleanup;
        j["worktree"] = std::move(wt);
    }
    if (orchestration_run_id) j["orchestration_run_id"] = *orchestration_run_id;
    j["draft"] = draft;
    if (!queue.empty()) {
        Json arr = Json::array();
        for (const auto& q : queue) arr.push_back(q);
        j["queue"] = std::move(arr);
    }
    j["pinned"] = pinned;
    j["archived"] = archived;
    j["unread"] = unread;
    if (sidebar_color) j["sidebar_color"] = static_cast<int64_t>(*sidebar_color);
    if (sidebar_project) j["sidebar_project"] = sidebar_project->string();
    j["mode"] = permission_mode_to_str(mode);
    j["snoozed_until"] = static_cast<int64_t>(snoozed_until);
    // Usage
    Json usage = Json::object();
    usage["input"] = static_cast<int64_t>(total_usage.input);
    usage["output"] = static_cast<int64_t>(total_usage.output);
    usage["cache_read"] = static_cast<int64_t>(total_usage.cache_read);
    usage["cache_write"] = static_cast<int64_t>(total_usage.cache_write);
    j["total_usage"] = std::move(usage);
    if (linked_pr) {
        Json pr = Json::object();
        pr["number"] = static_cast<int64_t>(linked_pr->number);
        pr["state"] = linked_pr->state;
        pr["changed_at"] = static_cast<int64_t>(linked_pr->changed_at);
        j["linked_pr"] = std::move(pr);
    }
    return j;
}

SessionMeta SessionMeta::from_json(const Json& j) {
    SessionMeta meta;
    meta.id = j.get_str("id");
    meta.cwd = j.get_str("cwd");
    meta.title = j.get_str("title");
    meta.model = j.get_str("model");
    if (j.contains("subagent_model")) meta.subagent_model = j.get_str("subagent_model");
    meta.backend = j.get_str("backend", "native");
    meta.backend_session = j.get_str("backend_session");
    meta.created = static_cast<uint64_t>(j.get_int("created", 0));
    meta.updated = static_cast<uint64_t>(j.get_int("updated", 0));
    if (j.contains("repo")) {
        std::string r = j.get_str("repo");
        if (!r.empty()) meta.repo = std::filesystem::path(r);
    }
    if (j.contains("parent")) meta.parent = j.get_str("parent");
    if (j.contains("worktree") && j["worktree"].is_object()) {
        const Json& wt = j["worktree"];
        WorktreeBinding wb;
        wb.repo_root = wt.get_str("repo_root");
        wb.worktree_path = wt.get_str("worktree_path");
        wb.branch = wt.get_str("branch");
        wb.base_branch = wt.get_str("base_branch");
        wb.auto_cleanup = wt.get_bool("auto_cleanup", false);
        if (!wb.worktree_path.empty()) meta.worktree = std::move(wb);
    }
    if (j.contains("orchestration_run_id")) {
        std::string rid = j.get_str("orchestration_run_id");
        if (!rid.empty()) meta.orchestration_run_id = std::move(rid);
    }
    meta.draft = j.get_str("draft");
    if (j.contains("queue")) {
        const Json& q = j["queue"];
        if (q.is_array()) {
            for (const auto& item : q.as_array()) {
                if (item.is_string()) meta.queue.push_back(item.as_string());
            }
        }
    }
    meta.pinned = j.get_bool("pinned", false);
    meta.archived = j.get_bool("archived", false);
    meta.unread = j.get_bool("unread", false);
    if (j.contains("sidebar_color")) {
        meta.sidebar_color = static_cast<uint32_t>(j.get_int("sidebar_color", 0));
    }
    if (j.contains("sidebar_project")) {
        std::string sp = j.get_str("sidebar_project");
        if (!sp.empty()) meta.sidebar_project = std::filesystem::path(sp);
    }
    meta.mode = permission_mode_from_str(j.get_str("mode", "ask"));
    meta.snoozed_until = static_cast<uint64_t>(j.get_int("snoozed_until", 0));
    const Json& usage = j["total_usage"];
    if (usage.is_object()) {
        meta.total_usage.input = static_cast<uint64_t>(usage.get_int("input", 0));
        meta.total_usage.output = static_cast<uint64_t>(usage.get_int("output", 0));
        meta.total_usage.cache_read = static_cast<uint64_t>(usage.get_int("cache_read", 0));
        meta.total_usage.cache_write = static_cast<uint64_t>(usage.get_int("cache_write", 0));
    }
    if (j.contains("linked_pr")) {
        const Json& pr = j["linked_pr"];
        if (pr.is_object()) {
            LinkedPr lp;
            lp.number = static_cast<uint64_t>(pr.get_int("number", 0));
            lp.state = pr.get_str("state");
            lp.changed_at = static_cast<uint64_t>(pr.get_int("changed_at", 0));
            meta.linked_pr = std::move(lp);
        }
    }
    return meta;
}

// ---------------------------------------------------------------------------
// SessionStore
// ---------------------------------------------------------------------------

SessionStore::SessionStore(size_t max_cached_transcripts)
    : max_cached_(max_cached_transcripts) {}

std::filesystem::path SessionStore::sessions_dir() {
    return home_dir() / "sessions";
}

namespace {

std::filesystem::path meta_path_for(const std::string& id) {
    return SessionStore::sessions_dir() / (id + ".meta.json");
}

std::filesystem::path jsonl_path_for(const std::string& id) {
    return SessionStore::sessions_dir() / (id + ".jsonl");
}

std::filesystem::path legacy_path_for(const std::string& id) {
    return SessionStore::sessions_dir() / (id + ".json");
}

bool read_file_to_string(const std::filesystem::path& path, std::string& out) {
    std::ifstream file(path);
    if (!file) return false;
    std::stringstream ss;
    ss << file.rdbuf();
    out = ss.str();
    return true;
}

// Threads written by the Rust GreenCode: sessions/<id>.jsonl starts with {"meta":{...}}
// (created in seconds) and UI flags live in threads/<id>.json.
std::optional<SessionMeta> read_legacy_jsonl_meta(const std::string& id) {
    const auto path = jsonl_path_for(id);
    std::ifstream file(path);
    std::string first;
    if (!file || !std::getline(file, first)) return std::nullopt;
    auto j = Json::parse(first);
    if (!j || !j->is_object() || !(*j)["meta"].is_object()) return std::nullopt;
    SessionMeta meta = SessionMeta::from_json((*j)["meta"]);
    if (meta.id.empty()) meta.id = id;
    if (meta.created > 0 && meta.created < 100000000000ULL) meta.created *= 1000;  // s -> ms
    if (meta.updated == 0) {
        std::error_code ec;
        const auto t = std::filesystem::last_write_time(path, ec);
        if (!ec) {
            meta.updated = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::filesystem::file_time_type::clock::to_sys(t).time_since_epoch())
                    .count());
        }
        if (meta.updated == 0) meta.updated = meta.created;
    }
    std::string ui;
    if (read_file_to_string(home_dir() / "threads" / (id + ".json"), ui)) {
        if (auto t = Json::parse(ui); t && t->is_object()) {
            meta.pinned = t->get_bool("pinned", false);
            meta.archived = t->get_bool("archived", false);
            meta.mode = permission_mode_from_str(t->get_str("mode", "ask"));
        }
    }
    if (meta.title.empty()) meta.title = "Untitled thread";
    return meta;
}

bool write_string_to_file(const std::filesystem::path& path, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::trunc);
    if (!file) return false;
    file << content;
    return file.good();
}

}  // namespace

Result<std::vector<SessionMeta>> SessionStore::list_metas(bool include_archived) const {
    std::vector<SessionMeta> metas;
    auto dir = sessions_dir();
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return Result<std::vector<SessionMeta>>::success(std::move(metas));
    }

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        const auto& path = entry.path();
        std::string filename = path.filename().string();
        if (path.extension() == ".jsonl") {
            const std::string id = path.stem().string();
            std::error_code mec;
            if (std::filesystem::exists(meta_path_for(id), mec)) continue;  // listed via .meta.json
            if (auto legacy = read_legacy_jsonl_meta(id)) {
                if (include_archived || !legacy->archived) metas.push_back(std::move(*legacy));
            }
            continue;
        }
        // Only read *.meta.json files
        if (filename.size() < 10) continue;
        if (filename.compare(filename.size() - 10, 10, ".meta.json") != 0) continue;

        std::string content;
        if (!read_file_to_string(path, content)) continue;
        auto j = Json::parse(content);
        if (!j) continue;

        SessionMeta meta = SessionMeta::from_json(*j);
        if (meta.id.empty()) {
            // Derive id from filename
            meta.id = filename.substr(0, filename.size() - 10);
        }
        if (!include_archived && meta.archived) continue;
        metas.push_back(std::move(meta));
    }

    // Sort newest first (by updated, then created)
    std::sort(metas.begin(), metas.end(), [](const SessionMeta& a, const SessionMeta& b) {
        if (a.updated != b.updated) return a.updated > b.updated;
        return a.created > b.created;
    });

    return Result<std::vector<SessionMeta>>::success(std::move(metas));
}

Result<std::optional<SessionMeta>> SessionStore::latest_for_cwd(const std::filesystem::path& cwd) const {
    auto metas_result = list_metas(false);
    if (!metas_result) {
        return Result<std::optional<SessionMeta>>::failure(metas_result.err);
    }
    std::string cwd_str = cwd.string();
    for (const auto& meta : metas_result.value()) {
        if (meta.cwd.string() == cwd_str) {
            return Result<std::optional<SessionMeta>>::success(meta);
        }
    }
    return Result<std::optional<SessionMeta>>::success(std::nullopt);
}

Result<std::string> SessionStore::resolve_id(std::string_view id_or_prefix) const {
    const std::string needle(id_or_prefix);
    if (needle.empty()) return Result<std::string>::failure("empty session id");
    if (load_meta(needle).ok) return Result<std::string>::success(needle);
    auto metas = list_metas(true);
    if (!metas) return Result<std::string>::failure(metas.err);
    std::vector<std::string> matches;
    for (const SessionMeta& m : metas.value()) {
        if (m.id.size() > needle.size() && m.id.compare(0, needle.size(), needle) == 0) {
            matches.push_back(m.id);
        }
    }
    if (matches.empty()) return Result<std::string>::failure("session not found: " + needle);
    if (matches.size() > 1) {
        return Result<std::string>::failure("ambiguous session prefix '" + needle + "' (" +
                                            std::to_string(matches.size()) + " matches)");
    }
    return Result<std::string>::success(matches.front());
}

Result<SessionMeta> SessionStore::load_meta(std::string_view id) const {
    std::string id_str(id);
    auto path = meta_path_for(id_str);

    std::string content;
    if (!read_file_to_string(path, content)) {
        // Fall back to legacy .json
        auto legacy = legacy_path_for(id_str);
        if (!read_file_to_string(legacy, content)) {
            if (auto m = read_legacy_jsonl_meta(id_str)) return Result<SessionMeta>::success(std::move(*m));
            return Result<SessionMeta>::failure("session not found: " + id_str);
        }
    }

    auto j = Json::parse(content);
    if (!j) {
        return Result<SessionMeta>::failure("failed to parse session meta: " + id_str);
    }
    SessionMeta meta = SessionMeta::from_json(*j);
    if (meta.id.empty()) meta.id = id_str;
    return Result<SessionMeta>::success(std::move(meta));
}

Result<void> SessionStore::save_meta(const SessionMeta& meta) {
    auto path = meta_path_for(meta.id);
    std::string content = meta.to_json().dump(2);
    if (!write_string_to_file(path, content)) {
        return Result<void>::failure("failed to write session meta: " + meta.id);
    }
    return Result<void>::success();
}

void SessionStore::cache_put_locked(const std::string& id, std::vector<Message> msgs) {
    // Remove existing entry if present
    auto it = index_.find(id);
    if (it != index_.end()) {
        lru_.erase(it->second);
        index_.erase(it);
    }

    // Evict LRU if at capacity
    while (lru_.size() >= max_cached_ && !lru_.empty()) {
        const auto& lru_id = lru_.back().first;
        index_.erase(lru_id);
        lru_.pop_back();
        // Release memory pressure after eviction
        release_unused_memory();
    }

    lru_.emplace_front(id, std::move(msgs));
    index_[id] = lru_.begin();
}

Result<SessionRecord> SessionStore::load_full(std::string_view id) {
    std::string id_str(id);

    // Load meta first
    auto meta_result = load_meta(id_str);
    if (!meta_result) {
        return Result<SessionRecord>::failure(meta_result.err);
    }

    SessionRecord record;
    record.meta = std::move(meta_result.value());

    // Check LRU cache
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = index_.find(id_str);
        if (it != index_.end()) {
            // Move to front (most recently used)
            lru_.splice(lru_.begin(), lru_, it->second);
            it->second = lru_.begin();
            record.messages = it->second->second;
            return Result<SessionRecord>::success(std::move(record));
        }
    }

    // Cache miss: parse JSONL file
    std::vector<Message> messages;
    auto jsonl_path = jsonl_path_for(id_str);
    std::error_code ec;

    if (std::filesystem::exists(jsonl_path, ec)) {
        std::ifstream file(jsonl_path);
        if (file) {
            std::string line;
            while (std::getline(file, line)) {
                if (line.empty()) continue;
                auto j = Json::parse(line);
                if (j && !(j->is_object() && j->contains("meta"))) {  // skip legacy header line
                    messages.push_back(Message::from_json(*j));
                }
            }
        }
    } else {
        // Fall back to legacy .json (single JSON object with messages array)
        auto legacy = legacy_path_for(id_str);
        std::string content;
        if (read_file_to_string(legacy, content)) {
            auto j = Json::parse(content);
            if (j && j->is_object()) {
                const Json& msgs = (*j)["messages"];
                if (msgs.is_array()) {
                    for (const auto& m : msgs.as_array()) {
                        messages.push_back(Message::from_json(m));
                    }
                }
            }
        }
    }

    // Cache the result
    {
        std::lock_guard<std::mutex> lk(mu_);
        cache_put_locked(id_str, messages);
    }

    record.messages = std::move(messages);
    return Result<SessionRecord>::success(std::move(record));
}

Result<void> SessionStore::append_message(std::string_view id, const Message& msg) {
    std::string id_str(id);
    auto path = jsonl_path_for(id_str);

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    std::ofstream file(path, std::ios::app);
    if (!file) {
        return Result<void>::failure("failed to open session jsonl: " + id_str);
    }
    file << msg.to_json().dump() << '\n';
    if (!file.good()) {
        return Result<void>::failure("failed to write session jsonl: " + id_str);
    }
    file.close();

    // Update cache if present
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = index_.find(id_str);
        if (it != index_.end()) {
            it->second->second.push_back(msg);
        }
    }

    // Update meta's updated timestamp
    auto meta_result = load_meta(id_str);
    if (meta_result) {
        SessionMeta meta = std::move(meta_result.value());
        meta.updated = unix_time_ms();
        save_meta(meta);
    }

    return Result<void>::success();
}

Result<void> SessionStore::rewrite_messages(std::string_view id, const std::vector<Message>& messages) {
    std::string id_str(id);
    auto path = jsonl_path_for(id_str);

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    auto tmp_path = path;
    tmp_path += ".tmp";
    {
        std::ofstream file(tmp_path, std::ios::trunc);
        if (!file) {
            return Result<void>::failure("failed to open temp session jsonl: " + id_str);
        }
        for (const auto& msg : messages) {
            file << msg.to_json().dump() << '\n';
        }
        if (!file.good()) {
            file.close();
            std::filesystem::remove(tmp_path, ec);
            return Result<void>::failure("failed to write temp session jsonl: " + id_str);
        }
    }
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return Result<void>::failure("failed to commit session jsonl: " + id_str);
    }

    // Update cache
    {
        std::lock_guard<std::mutex> lk(mu_);
        cache_put_locked(id_str, messages);
    }

    return Result<void>::success();
}

Result<SessionMeta> SessionStore::fork_session(std::string_view source_id, std::optional<size_t> up_to_message) {
    std::string src_id(source_id);

    auto full_result = load_full(src_id);
    if (!full_result) {
        return Result<SessionMeta>::failure(full_result.err);
    }

    SessionRecord& src = full_result.value();

    // Create new meta
    SessionMeta new_meta = src.meta;
    new_meta.id = crypto::generate_uuid_v4();
    new_meta.created = unix_time_ms();
    new_meta.updated = new_meta.created;
    new_meta.parent = src_id;
    new_meta.backend_session.clear();  // a fork must not continue the source's agent session
    new_meta.title = src.meta.title.empty() ? "Fork" : src.meta.title + " (fork)";

    // Copy messages up to the specified index
    std::vector<Message> msgs;
    size_t count = up_to_message.value_or(src.messages.size());
    count = std::min(count, src.messages.size());
    msgs.assign(src.messages.begin(), src.messages.begin() + static_cast<std::ptrdiff_t>(count));

    // Save new session
    auto save_result = save_meta(new_meta);
    if (!save_result) {
        return Result<SessionMeta>::failure(save_result.err);
    }
    auto rewrite_result = rewrite_messages(new_meta.id, msgs);
    if (!rewrite_result) {
        return Result<SessionMeta>::failure(rewrite_result.err);
    }

    return Result<SessionMeta>::success(std::move(new_meta));
}

Result<void> SessionStore::delete_session(std::string_view id) {
    std::string id_str(id);
    std::error_code ec;

    // Remove from cache
    evict_from_cache(id_str);

    // Delete files
    std::filesystem::remove(meta_path_for(id_str), ec);
    std::filesystem::remove(jsonl_path_for(id_str), ec);
    std::filesystem::remove(legacy_path_for(id_str), ec);

    return Result<void>::success();
}

void SessionStore::evict_from_cache(std::string_view id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = index_.find(std::string(id));
    if (it != index_.end()) {
        lru_.erase(it->second);
        index_.erase(it);
    }
}

void SessionStore::clear_cache() {
    std::lock_guard<std::mutex> lk(mu_);
    lru_.clear();
    index_.clear();
    release_unused_memory();
}

size_t SessionStore::cached_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return lru_.size();
}

namespace {

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Flat text of a message (text blocks only; tool payloads are skipped).
std::string message_text(const Message& m) {
    std::string out;
    for (const Block& b : m.content) {
        if (b.kind != Block::Kind::Text) continue;
        if (!out.empty()) out += '\n';
        out += b.text;
    }
    return out;
}

// One-line excerpt around the first case-insensitive match of `needle`.
std::string make_snippet(const std::string& text, const std::string& lower_needle) {
    const std::string lower = lower_copy(text);
    const size_t at = lower.find(lower_needle);
    if (at == std::string::npos) return {};
    constexpr size_t kContext = 40;
    const size_t begin = at > kContext ? at - kContext : 0;
    size_t end = std::min(text.size(), at + lower_needle.size() + kContext);
    std::string snippet = text.substr(begin, end - begin);
    for (char& c : snippet) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    return (begin > 0 ? "..." : "") + snippet + (end < text.size() ? "..." : "");
}

}  // namespace

Result<std::vector<ThreadSearchHit>> search_threads(SessionStore& store, const std::string& query,
                                                    size_t limit, size_t content_scan_cap) {
    const std::string trimmed = [](std::string q) {
        size_t b = 0;
        while (b < q.size() && std::isspace(static_cast<unsigned char>(q[b]))) ++b;
        size_t e = q.size();
        while (e > b && std::isspace(static_cast<unsigned char>(q[e - 1]))) --e;
        return q.substr(b, e - b);
    }(query);
    if (trimmed.empty()) return Result<std::vector<ThreadSearchHit>>::failure("empty query");
    if (limit == 0) limit = 20;
    if (limit > 100) limit = 100;
    const std::string needle = lower_copy(trimmed);

    auto metas = store.list_metas(true);
    if (!metas) return Result<std::vector<ThreadSearchHit>>::failure(metas.err);
    std::vector<SessionMeta> all = std::move(metas.value());
    std::sort(all.begin(), all.end(), [](const SessionMeta& a, const SessionMeta& b) {
        return a.updated > b.updated;
    });

    std::vector<ThreadSearchHit> hits;
    // Pass 1: titles and working directories of every session (cheap).
    for (const SessionMeta& m : all) {
        if (hits.size() >= limit) break;
        if (lower_copy(m.title).find(needle) != std::string::npos ||
            lower_copy(m.cwd.string()).find(needle) != std::string::npos) {
            hits.push_back(ThreadSearchHit{m, ""});
        }
    }
    // Pass 2: message content of the most recently updated sessions.
    size_t scanned = 0;
    for (const SessionMeta& m : all) {
        if (hits.size() >= limit) break;
        if (scanned >= content_scan_cap) break;
        bool already = false;
        for (const ThreadSearchHit& h : hits) {
            if (h.meta.id == m.id) {
                already = true;
                break;
            }
        }
        if (already) continue;
        ++scanned;
        auto full = store.load_full(m.id);
        if (!full) continue;
        for (const Message& msg : full.value().messages) {
            const std::string text = message_text(msg);
            if (text.empty()) continue;
            std::string snippet = make_snippet(text, needle);
            if (snippet.empty()) continue;
            hits.push_back(ThreadSearchHit{m, std::move(snippet)});
            break;
        }
    }
    return Result<std::vector<ThreadSearchHit>>::success(std::move(hits));
}

std::filesystem::path turn_marker_path(const std::string& session_id) {
    return SessionStore::sessions_dir() / (session_id + ".running");
}

void write_turn_marker(const std::string& session_id) {
    if (session_id.empty()) return;
    const auto path = turn_marker_path(session_id);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return;
    file << static_cast<long long>(::getpid()) << " "
         << static_cast<long long>(unix_time_ms()) << "\n";
    file.close();
    // A new turn starts clean: drop any cancel request left over from a
    // previous turn that ended before consuming it.
    std::filesystem::remove(cancel_request_path(session_id), ec);
}

void clear_turn_marker(const std::string& session_id) {
    if (session_id.empty()) return;
    std::error_code ec;
    std::filesystem::remove(turn_marker_path(session_id), ec);
}

bool session_turn_active(const std::string& session_id) {
    if (session_id.empty()) return false;
    const auto path = turn_marker_path(session_id);
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    long long pid = 0;
    long long started = 0;
    file >> pid >> started;
    auto remove_stale = [&path]() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    };
    if (pid <= 0) {
        remove_stale();
        return false;
    }
    // Age cap: a marker older than a day is stale regardless of pid reuse.
    const long long now = static_cast<long long>(unix_time_ms());
    if (started > 0 && now - started > 24LL * 60 * 60 * 1000) {
        remove_stale();
        return false;
    }
    // kill(pid, 0): 0 = alive, EPERM = alive but not ours, ESRCH = dead.
    if (::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM) return true;
    remove_stale();
    return false;
}

std::filesystem::path cancel_request_path(const std::string& session_id) {
    return SessionStore::sessions_dir() / (session_id + ".cancel");
}

void request_turn_cancel(const std::string& session_id) {
    if (session_id.empty()) return;
    const auto path = cancel_request_path(session_id);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return;
    file << static_cast<long long>(::getpid()) << " "
         << static_cast<long long>(unix_time_ms()) << "\n";
}

bool cancel_file_requested(const std::string& session_id) {
    if (session_id.empty()) return false;
    const auto path = cancel_request_path(session_id);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;
    // Consume on read: one request cancels one turn boundary crossing.
    std::filesystem::remove(path, ec);
    return true;
}

// ---------------------------------------------------------------------------
// Cross-process queue commands (<id>.queue, JSON lines)
// ---------------------------------------------------------------------------

std::filesystem::path queue_command_path(const std::string& session_id) {
    return SessionStore::sessions_dir() / (session_id + ".queue");
}

std::filesystem::path session_meta_path(const std::string& session_id) {
    return meta_path_for(session_id);
}

namespace {

std::string queue_command_line(const QueueCommand& cmd) {
    Json j = Json::object();
    j["op"] = cmd.op;
    if (cmd.op == "remove" || cmd.op == "edit" || cmd.op == "steer_at")
        j["index"] = static_cast<int64_t>(cmd.index);
    if (!cmd.text.empty()) j["text"] = cmd.text;
    return j.dump();
}

std::vector<QueueCommand> parse_queue_command_lines(const std::string& content) {
    std::vector<QueueCommand> out;
    size_t start = 0;
    while (start < content.size()) {
        const size_t nl = content.find('\n', start);
        std::string line = content.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        start = nl == std::string::npos ? content.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const auto parsed = Json::parse(line);
        if (!parsed.has_value() || !parsed->is_object()) continue;  // skip malformed lines
        QueueCommand cmd;
        cmd.op = parsed->get_str("op");
        if (cmd.op.empty()) continue;
        cmd.index = static_cast<size_t>(std::max<int64_t>(0, parsed->get_int("index", 0)));
        cmd.text = parsed->get_str("text");
        out.push_back(std::move(cmd));
    }
    return out;
}

std::string queue_index_range_error(size_t index, size_t size) {
    return "item " + std::to_string(index + 1) + " out of range (queue has " +
           std::to_string(size) + " item(s)), skipped";
}

}  // namespace

bool post_queue_command(const std::string& session_id, const QueueCommand& cmd) {
    if (session_id.empty() || cmd.op.empty()) return false;
    const auto path = queue_command_path(session_id);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // One O_APPEND write per command: concurrent posters cannot interleave.
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return false;
    const std::string line = queue_command_line(cmd) + "\n";
    const ssize_t written = ::write(fd, line.data(), line.size());
    ::close(fd);
    return written == static_cast<ssize_t>(line.size());
}

std::vector<QueueCommand> peek_queue_commands(const std::string& session_id) {
    if (session_id.empty()) return {};
    std::ifstream in(queue_command_path(session_id), std::ios::binary);
    if (!in) return {};
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse_queue_command_lines(content);
}

std::vector<QueueCommand> consume_queue_commands(const std::string& session_id) {
    if (session_id.empty()) return {};
    const auto path = queue_command_path(session_id);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) return {};
    // Claim atomically: exactly one consumer wins the rename; posters that
    // race in afterwards recreate <id>.queue for the next consume.
    const auto claimed = path.string() + ".consuming." + std::to_string(static_cast<long long>(::getpid()));
    std::filesystem::rename(path, claimed, ec);
    if (ec) return {};
    std::ifstream in(claimed, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(claimed, ec);
    return parse_queue_command_lines(content);
}

QueueApplyResult apply_queue_commands(std::vector<std::string>& queue,
                                      const std::vector<QueueCommand>& commands,
                                      bool turn_running) {
    QueueApplyResult result;
    for (const QueueCommand& cmd : commands) {
        QueueCommandOutcome outcome;
        outcome.op = cmd.op;
        if (cmd.op == "add") {
            if (cmd.text.empty()) {
                outcome.detail = "empty text, skipped";
            } else {
                queue.push_back(cmd.text);
                result.changed = true;
                outcome.ok = true;
                outcome.detail = "queued as item " + std::to_string(queue.size());
            }
        } else if (cmd.op == "remove") {
            if (cmd.index >= queue.size()) {
                outcome.detail = queue_index_range_error(cmd.index, queue.size());
            } else {
                queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(cmd.index));
                result.changed = true;
                outcome.ok = true;
                outcome.detail = "removed item " + std::to_string(cmd.index + 1);
            }
        } else if (cmd.op == "edit") {
            if (cmd.text.empty()) {
                outcome.detail = "empty text, skipped";
            } else if (cmd.index >= queue.size()) {
                outcome.detail = queue_index_range_error(cmd.index, queue.size());
            } else {
                queue[cmd.index] = cmd.text;
                result.changed = true;
                outcome.ok = true;
                outcome.detail = "updated item " + std::to_string(cmd.index + 1);
            }
        } else if (cmd.op == "clear") {
            outcome.ok = true;
            if (queue.empty()) {
                outcome.detail = "queue already empty";
            } else {
                outcome.detail = "cleared " + std::to_string(queue.size()) + " item(s)";
                queue.clear();
                result.changed = true;
            }
        } else if (cmd.op == "steer" || cmd.op == "steer_at") {
            std::string text = cmd.text;
            if (cmd.op == "steer_at" && cmd.index >= queue.size()) {
                outcome.detail = queue_index_range_error(cmd.index, queue.size());
                result.outcomes.push_back(std::move(outcome));
                continue;
            }
            if (cmd.op == "steer_at") {
                text = queue[cmd.index];
                if (turn_running) {
                    // Promote: the item leaves the queue and steers now.
                    queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(cmd.index));
                    result.changed = true;
                }
            }
            if (text.empty()) {
                outcome.detail = "empty text, skipped";
            } else if (turn_running) {
                result.steers.push_back(std::move(text));
                outcome.ok = true;
                outcome.detail = cmd.op == "steer_at"
                    ? "promoted item " + std::to_string(cmd.index + 1) + " into the running turn"
                    : "steering the running turn";
            } else if (cmd.op == "steer_at") {
                // No turn to steer into; the item already is a queued follow-up.
                outcome.ok = true;
                outcome.detail = "no turn running; item " + std::to_string(cmd.index + 1) +
                                 " left queued (runs as a follow-up turn)";
            } else {
                // No turn to steer into: convert to a durable queued follow-up
                // instead of the memory-only steer queue, so the text is
                // persisted, visible in /queue and queue_list, and survives
                // restarts rather than being lost silently.
                queue.push_back(std::move(text));
                result.changed = true;
                outcome.ok = true;
                outcome.detail = "no turn running; converted to queued follow-up item " +
                                 std::to_string(queue.size());
            }
        } else {
            outcome.detail = "unknown op, skipped";
        }
        result.outcomes.push_back(std::move(outcome));
    }
    return result;
}

}  // namespace greencode
