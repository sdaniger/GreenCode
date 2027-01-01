#include "greencode/core/session.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>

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
        for (const auto& q : queue) {
            if (q.images.empty()) {
                arr.push_back(q.text);
                continue;
            }
            Json item = Json::object();
            item["text"] = q.text;
            Json images = Json::array();
            for (const ImageAttachment& image : q.images) {
                Json saved = Json::object();
                saved["mime_type"] = image.mime_type;
                saved["data_base64"] = image.data_base64;
                saved["name"] = image.name;
                images.push_back(std::move(saved));
            }
            item["images"] = std::move(images);
            arr.push_back(std::move(item));
        }
        j["queue"] = std::move(arr);
    }
    j["pinned"] = pinned;
    j["archived"] = archived;
    j["unread"] = unread;
    if (failed) j["failed"] = true;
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
    if (goal && !goal->criteria.empty()) {
        Json state = Json::object();
        state["criteria"] = goal->criteria;
        state["paused"] = goal->paused;
        state["updated"] = static_cast<int64_t>(goal->updated);
        j["goal"] = std::move(state);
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
                if (item.is_string()) {
                    meta.queue.emplace_back(item.as_string());
                    continue;
                }
                if (!item.is_object()) continue;
                QueuedTurn turn;
                turn.text = item.get_str("text");
                for (const Json& image_json : item["images"].as_array()) {
                    if (!image_json.is_object()) continue;
                    ImageAttachment image;
                    image.mime_type = image_json.get_str("mime_type");
                    image.data_base64 = image_json.get_str("data_base64");
                    image.name = image_json.get_str("name");
                    turn.images.push_back(std::move(image));
                }
                meta.queue.push_back(std::move(turn));
            }
        }
    }
    meta.pinned = j.get_bool("pinned", false);
    meta.archived = j.get_bool("archived", false);
    meta.unread = j.get_bool("unread", false);
    meta.failed = j.get_bool("failed", false);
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
    if (j.contains("goal") && j["goal"].is_object()) {
        const Json& state = j["goal"];
        GoalState goal;
        goal.criteria = state.get_str("criteria");
        goal.paused = state.get_bool("paused", false);
        goal.updated = static_cast<uint64_t>(state.get_int("updated", 0));
        if (!goal.criteria.empty()) meta.goal = std::move(goal);
    }
    return meta;
}

// ---------------------------------------------------------------------------
// SessionStore
// ---------------------------------------------------------------------------

SessionStore::SessionStore(size_t max_cached_transcripts, size_t max_cached_bytes)
    : max_cached_(max_cached_transcripts), max_cached_bytes_(max_cached_bytes) {}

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
    if (ec) return false;

    // Session metadata is a generation record shared by UI, agent workers and
    // cross-process queue/goal writers. Never truncate the live generation in
    // place: a short write, ENOSPC or crash must leave the previous complete
    // meta available for recovery. The temp is in the same directory so rename
    // is atomic, and is 0600 from birth before any payload is written.
    mode_t mode = 0600;
    struct stat existing {};
    if (::stat(path.c_str(), &existing) == 0) {
        // rename(2) is governed by the directory, not the target's write bits.
        // Honour the old in-place writer's read-only/ACL behavior explicitly so
        // atomic replacement cannot bypass a user's read-only meta file.
        if (::access(path.c_str(), W_OK) != 0) return false;
        mode = existing.st_mode & 0777;
    } else if (errno != ENOENT) {
        return false;
    }
    std::string pattern = path.string() + ".tmp-XXXXXX";
    std::vector<char> temporary_name(pattern.begin(), pattern.end());
    temporary_name.push_back('\0');
    int fd = ::mkstemp(temporary_name.data());
    if (fd < 0) return false;
    const std::filesystem::path temporary(temporary_name.data());
    auto fail = [&]() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        ::unlink(temporary.c_str());
        return false;
    };

    if (::fchmod(fd, mode) != 0) return fail();
    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t written = ::write(fd, content.data() + offset, content.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return fail();
        offset += static_cast<size_t>(written);
    }
    int sync_result = 0;
    do {
        sync_result = ::fsync(fd);
    } while (sync_result != 0 && errno == EINTR);
    if (sync_result != 0) return fail();
    if (::close(fd) != 0) {
        fd = -1;  // close EINTR has unspecified descriptor state; never retry
        return fail();
    }
    fd = -1;
    if (::rename(temporary.c_str(), path.c_str()) != 0) return fail();
    return true;
}

}  // namespace

bool replace_file_contents(const std::filesystem::path& path, std::string_view content) {
    return write_string_to_file(path, content);
}

// ---------------------------------------------------------------------------
// Persistent composer prompt stash
// ---------------------------------------------------------------------------

namespace {

// Process-local load state is a second line of defense behind ComposerState.
// A failed load blocks saves for that path until a later load succeeds. This
// prevents any caller from replacing the last unreadable/corrupted generation
// merely because the UI lost its in-memory copy.
std::mutex g_prompt_stash_state_mu;
std::map<std::string, bool> g_prompt_stash_load_failures;
std::atomic<uint64_t> g_prompt_stash_suffix_counter{0};

std::string prompt_stash_state_key(const std::filesystem::path& path) {
    return path.lexically_normal().generic_string();
}

void note_prompt_stash_load(const std::filesystem::path& path, bool succeeded) {
    std::lock_guard<std::mutex> lock(g_prompt_stash_state_mu);
    const std::string key = prompt_stash_state_key(path);
    if (succeeded) g_prompt_stash_load_failures.erase(key);
    else g_prompt_stash_load_failures[key] = true;
}

bool prompt_stash_save_blocked(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(g_prompt_stash_state_mu);
    return g_prompt_stash_load_failures.find(prompt_stash_state_key(path)) !=
           g_prompt_stash_load_failures.end();
}

std::string prompt_stash_errno_text(int error) {
    return std::error_code(error, std::generic_category()).message();
}

std::string prompt_stash_action_error(const std::string& action,
                                      const std::filesystem::path& path, int error) {
    return action + " " + path.string() + ": " + prompt_stash_errno_text(error);
}

// Temp files are never a source of truth. Remove leftovers before reading the
// committed generation; any cleanup error fails the load and blocks saves
// rather than leaving a sensitive temp behind while writes continue.
Result<void> clean_stale_prompt_stash_temps(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    const fs::path parent = path.parent_path();
    std::error_code ec;
    const bool exists = fs::exists(parent, ec);
    if (ec) return Result<void>::failure("cannot inspect " + parent.string() + ": " + ec.message());
    if (!exists) return Result<void>::success();

    const std::string prefix = path.filename().string() + ".tmp.";
    fs::directory_iterator it(parent, ec);
    const fs::directory_iterator end;
    if (ec) return Result<void>::failure("cannot scan " + parent.string() + ": " + ec.message());
    while (it != end) {
        const fs::path candidate = it->path();
        if (candidate.filename().string().rfind(prefix, 0) == 0) {
            if (::unlink(candidate.c_str()) != 0 && errno != ENOENT) {
                return Result<void>::failure(
                    prompt_stash_action_error("cannot remove stale temp", candidate, errno));
            }
        }
        it.increment(ec);
        if (ec) return Result<void>::failure("cannot scan " + parent.string() + ": " + ec.message());
    }
    return Result<void>::success();
}

// Move an unloadable generation aside without replacing any existing file.
// chmod+stat happen before rename, so the preserved inode is verifiably 0600;
// rename itself cannot change its mode. Failure leaves the original in place.
Result<std::filesystem::path> preserve_unloadable_prompt_stash(
    const std::filesystem::path& path) {
    if (::chmod(path.c_str(), 0600) != 0) {
        return Result<std::filesystem::path>::failure(
            prompt_stash_action_error("cannot secure unloadable original; left in place", path, errno));
    }
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return Result<std::filesystem::path>::failure(
            prompt_stash_action_error("cannot stat unloadable original; left in place", path, errno));
    }
    if ((st.st_mode & 0777) != 0600) {
        return Result<std::filesystem::path>::failure(
            "could not verify mode 0600 on unloadable original; left in place: " + path.string());
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        const uint64_t suffix = ++g_prompt_stash_suffix_counter;
        auto aside = path;
        aside += ".unloadable." + std::to_string(unix_time_ms()) + "." +
                 std::to_string(static_cast<long long>(::getpid())) + "." +
                 std::to_string(suffix);
        struct stat existing {};
        if (::lstat(aside.c_str(), &existing) == 0) continue;
        if (errno != ENOENT) {
            return Result<std::filesystem::path>::failure(
                prompt_stash_action_error("cannot inspect quarantine destination; original left in place",
                                          aside, errno));
        }
        if (::rename(path.c_str(), aside.c_str()) == 0) {
            return Result<std::filesystem::path>::success(std::move(aside));
        }
        const int rename_error = errno;
        if (rename_error == EEXIST) continue;
        return Result<std::filesystem::path>::failure(
            prompt_stash_action_error("cannot quarantine unloadable original; left in place", path,
                                      rename_error));
    }
    return Result<std::filesystem::path>::failure(
        "could not allocate a unique quarantine path; original left in place: " + path.string());
}

Result<std::vector<PromptStashEntry>> prompt_stash_load_success(
    const std::filesystem::path& path, std::vector<PromptStashEntry> entries) {
    note_prompt_stash_load(path, true);
    return Result<std::vector<PromptStashEntry>>::success(std::move(entries));
}

Result<std::vector<PromptStashEntry>> prompt_stash_load_failure(
    const std::filesystem::path& path, std::string reason, bool preserve_original) {
    // Block saves before any quarantine I/O, so even a slow/failing rename
    // cannot open a window in which the unreadable generation is replaced.
    note_prompt_stash_load(path, false);
    if (preserve_original) {
        auto aside = preserve_unloadable_prompt_stash(path);
        if (aside) reason += "; unloadable original preserved at " + aside.value().string();
        else reason += "; " + aside.err;
    }
    return Result<std::vector<PromptStashEntry>>::failure(std::move(reason));
}

}  // namespace

std::filesystem::path prompt_stash_path() {
    return home_dir() / "prompt-stash.json";
}

Result<std::vector<PromptStashEntry>> load_prompt_stash() {
    const auto path = prompt_stash_path();
    auto cleaned = clean_stale_prompt_stash_temps(path);
    if (!cleaned) return prompt_stash_load_failure(path, cleaned.err, false);

    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        const int open_error = errno;
        if (open_error == ENOENT) {
            return prompt_stash_load_success(path, {});
        }
        return prompt_stash_load_failure(
            path, prompt_stash_action_error("cannot read", path, open_error), true);
    }

    std::string content;
    int read_error = 0;
    while (true) {
        char buffer[16384];
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count > 0) {
            content.append(buffer, static_cast<size_t>(count));
            continue;
        }
        if (count == 0) break;
        if (errno == EINTR) continue;
        read_error = errno;
        break;
    }
    if (read_error != 0) {
        std::string reason = prompt_stash_action_error("cannot read", path, read_error);
        if (::close(fd) != 0) {
            reason += "; " + prompt_stash_action_error("close after read failure", path, errno);
        }
        return prompt_stash_load_failure(path, std::move(reason), true);
    }
    if (::close(fd) != 0) {
        return prompt_stash_load_failure(
            path, prompt_stash_action_error("close after reading", path, errno), true);
    }

    std::string error;
    const auto parsed = Json::parse(content, &error);
    if (!parsed || !parsed->is_object() || !(*parsed)["stashes"].is_array()) {
        return prompt_stash_load_failure(
            path, "cannot parse " + path.string() + (error.empty() ? "" : ": " + error), true);
    }

    std::vector<PromptStashEntry> entries;
    for (const Json& saved : (*parsed)["stashes"].as_array()) {
        if (!saved.is_object()) continue;
        PromptStashEntry entry;
        entry.text = saved.get_str("text");
        for (const Json& image_json : saved["images"].as_array()) {
            if (!image_json.is_object()) continue;
            ImageAttachment image;
            image.mime_type = image_json.get_str("mime_type");
            image.data_base64 = image_json.get_str("data_base64");
            image.name = image_json.get_str("name");
            entry.images.push_back(std::move(image));
        }
        // Empty entries carry no recoverable draft and are ignored.
        if (entry.text.empty() && entry.images.empty()) continue;
        entries.push_back(std::move(entry));
    }
    // Recover hand-written/older over-limit files to the newest usable window
    // so both restore (N-1) and subsequent saves remain below the hard cap.
    if (entries.size() > kPromptStashLimit) {
        entries.erase(entries.begin(),
                      entries.end() - static_cast<std::ptrdiff_t>(kPromptStashLimit));
    }
    return prompt_stash_load_success(path, std::move(entries));
}

Result<void> save_prompt_stash(const std::vector<PromptStashEntry>& entries) {
    const auto path = prompt_stash_path();
    if (prompt_stash_save_blocked(path)) {
        return Result<void>::failure(
            "refusing to save prompt stash after a failed load; retry the load first: " +
            path.string());
    }
    if (entries.size() > kPromptStashLimit) {
        return Result<void>::failure("prompt stash holds at most " +
                                     std::to_string(kPromptStashLimit) + " prompts");
    }

    Json array = Json::array();
    for (const PromptStashEntry& entry : entries) {
        Json saved = Json::object();
        saved["text"] = entry.text;
        Json images = Json::array();
        for (const ImageAttachment& image : entry.images) {
            Json item = Json::object();
            item["mime_type"] = image.mime_type;
            item["data_base64"] = image.data_base64;
            item["name"] = image.name;
            images.push_back(std::move(item));
        }
        saved["images"] = std::move(images);
        array.push_back(std::move(saved));
    }
    Json root = Json::object();
    root["version"] = 1;
    root["stashes"] = std::move(array);
    const std::string payload = root.dump(2) + "\n";

    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return Result<void>::failure("cannot create " + parent.string() + ": " + ec.message());
    }

    // O_EXCL prevents clobbering another writer's temp. The mode is 0600 from
    // creation (before any payload write), then fchmod/fstat make it exact and
    // verify it even under a restrictive or unusual umask.
    int fd = -1;
    std::filesystem::path temporary;
    int open_error = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const uint64_t suffix = ++g_prompt_stash_suffix_counter;
        temporary = path;
        temporary += ".tmp." + std::to_string(static_cast<long long>(::getpid())) + "." +
                     std::to_string(unix_time_ms()) + "." + std::to_string(suffix);
        fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) break;
        open_error = errno;
        if (open_error != EEXIST) break;
    }
    if (fd < 0) {
        return Result<void>::failure(
            prompt_stash_action_error("cannot create exclusive temp", temporary, open_error));
    }

    bool fd_open = true;
    auto fail = [&](const std::string& action, int error) -> Result<void> {
        std::string message = prompt_stash_action_error(action, temporary, error);
        if (fd_open) {
            if (::close(fd) != 0) {
                message += "; cleanup " +
                           prompt_stash_action_error("close failed", temporary, errno);
            }
            fd_open = false;  // never retry close: EINTR leaves fd state unspecified
        }
        if (::unlink(temporary.c_str()) != 0 && errno != ENOENT) {
            message += "; cleanup " +
                       prompt_stash_action_error("unlink failed", temporary, errno);
        }
        return Result<void>::failure(std::move(message));
    };

    if (::fchmod(fd, 0600) != 0) return fail("fchmod temp", errno);
    struct stat st {};
    if (::fstat(fd, &st) != 0) return fail("fstat temp", errno);
    if ((st.st_mode & 0777) != 0600) return fail("verify temp mode 0600", EPERM);

    size_t written = 0;
    while (written < payload.size()) {
        const ssize_t count = ::write(fd, payload.data() + written, payload.size() - written);
        if (count > 0) {
            written += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        return fail("write temp", count < 0 ? errno : EIO);
    }

    int sync_result = 0;
    do {
        sync_result = ::fsync(fd);
    } while (sync_result != 0 && errno == EINTR);
    if (sync_result != 0) return fail("fsync temp", errno);

    if (::close(fd) != 0) {
        const int close_error = errno;
        fd_open = false;  // do not close a second time after an error/EINTR
        return fail("close temp", close_error);
    }
    fd_open = false;
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        return fail("rename temp into place", errno);
    }
    return Result<void>::success();
}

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

namespace {

struct SessionMutationMutex {
    std::mutex mu;
};

std::mutex g_session_mutation_mutexes_mu;
std::unordered_map<std::string, std::weak_ptr<SessionMutationMutex>> g_session_mutation_mutexes;

std::shared_ptr<SessionMutationMutex> session_mutation_mutex(const std::string& id) {
    std::lock_guard<std::mutex> lock(g_session_mutation_mutexes_mu);
    auto& weak = g_session_mutation_mutexes[id];
    auto shared = weak.lock();
    if (!shared) {
        shared = std::make_shared<SessionMutationMutex>();
        weak = shared;
    }
    return shared;
}

std::unordered_map<std::string, size_t>& held_session_mutations() {
    static thread_local std::unordered_map<std::string, size_t> held;
    return held;
}

void release_held_session_mutation(const std::string& id) {
    auto& held = held_session_mutations();
    auto it = held.find(id);
    if (it == held.end()) return;
    if (--it->second == 0) held.erase(it);
}

std::filesystem::path mutation_lock_path_for(const std::string& id) {
    // Never lock the transcript inode: rewrite_messages replaces it with
    // rename. This stable sidecar is also never unlinked, since unlinking a
    // lock file would let a new opener lock a different inode than a waiter.
    return SessionStore::sessions_dir() / (id + ".mutation.lock");
}

}  // namespace

struct SessionStore::MutationGuard::Impl {
    std::string id;
    std::shared_ptr<SessionMutationMutex> mutex;
    int fd = -1;
    bool armed = false;
    bool reentrant = false;
    bool ok = false;
    std::string error;

    explicit Impl(std::string session_id) : id(std::move(session_id)) {
        auto& held = held_session_mutations();
        auto existing = held.find(id);
        if (existing != held.end()) {
            ++existing->second;
            reentrant = true;
            ok = true;
            return;
        }

        mutex = session_mutation_mutex(id);
        mutex->mu.lock();
        std::error_code ec;
        std::filesystem::create_directories(SessionStore::sessions_dir(), ec);
        if (ec) {
            fail_locked("cannot create session lock directory", ec.value());
            return;
        }
        const auto path = mutation_lock_path_for(id);
        fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd < 0) {
            fail_locked("cannot open session mutation lock", errno);
            return;
        }
        while (::flock(fd, LOCK_EX) != 0) {
            if (errno == EINTR) continue;
            fail_locked("cannot acquire session mutation lock", errno);
            return;
        }
        held[id] = 1;
        armed = true;
        ok = true;
    }

    ~Impl() { reset(); }

    void fail_locked(const std::string& action, int code) {
        error = action + " for session " + id + ": " +
                std::error_code(code, std::generic_category()).message();
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        mutex->mu.unlock();
        mutex.reset();
    }

    void reset() noexcept {
        if (reentrant) {
            release_held_session_mutation(id);
            reentrant = false;
            ok = false;
            return;
        }
        if (!armed) return;
        release_held_session_mutation(id);
        if (fd >= 0) {
            while (::flock(fd, LOCK_UN) != 0 && errno == EINTR) {}
            ::close(fd);
            fd = -1;
        }
        mutex->mu.unlock();
        mutex.reset();
        armed = false;
        ok = false;
    }
};

SessionStore::MutationGuard::MutationGuard(std::string session_id)
    : impl_(std::make_unique<Impl>(std::move(session_id))) {}
SessionStore::MutationGuard::~MutationGuard() = default;
SessionStore::MutationGuard::MutationGuard(MutationGuard&&) noexcept = default;
SessionStore::MutationGuard& SessionStore::MutationGuard::operator=(MutationGuard&&) noexcept = default;

bool SessionStore::MutationGuard::ok() const noexcept {
    return impl_ && impl_->ok;
}

const std::string& SessionStore::MutationGuard::error() const noexcept {
    static const std::string empty;
    return impl_ ? impl_->error : empty;
}

void SessionStore::MutationGuard::reset() noexcept {
    impl_.reset();
}

SessionStore::MutationGuard SessionStore::lock_mutation(std::string_view id) {
    return MutationGuard(std::string(id));
}

Result<SessionMeta> SessionStore::load_meta(std::string_view id) const {
    std::string id_str(id);
    auto mutation = lock_mutation(id_str);
    if (!mutation.ok()) return Result<SessionMeta>::failure(mutation.error());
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
    auto mutation = lock_mutation(meta.id);
    if (!mutation.ok()) return Result<void>::failure(mutation.error());
    auto path = meta_path_for(meta.id);
    std::string content = meta.to_json().dump(2);
    if (!write_string_to_file(path, content)) {
        return Result<void>::failure("failed to write session meta: " + meta.id);
    }
    return Result<void>::success();
}

Result<void> SessionStore::create_meta(const SessionMeta& meta) {
    if (meta.id.empty()) return Result<void>::failure("session id is empty");
    auto mutation = lock_mutation(meta.id);
    if (!mutation.ok()) return Result<void>::failure(mutation.error());
    // load_meta/save_meta reenter this same owning-thread guard. Keep it held
    // across both operations so the check-and-create is one transaction across
    // store instances and processes, not a racy existence preflight.
    auto existing = load_meta(meta.id);
    if (existing.ok) return Result<void>::failure("session already exists: " + meta.id);
    if (existing.err.rfind("session not found:", 0) != 0)
        return Result<void>::failure(existing.err);
    return save_meta(meta);
}

namespace {

size_t estimate_json_bytes(const Json& j) {
    if (j.is_string()) return sizeof(Json) + j.as_string().capacity();
    if (j.is_array()) {
        size_t total = sizeof(Json) + j.as_array().capacity() * sizeof(Json);
        for (const auto& el : j.as_array()) total += estimate_json_bytes(el);
        return total;
    }
    if (j.is_object()) {
        size_t total = sizeof(Json);
        for (const auto& [k, v] : j.as_object()) {
            total += sizeof(std::string) + k.capacity() + 32 + estimate_json_bytes(v);
        }
        return total;
    }
    return sizeof(Json);
}

size_t estimate_message_bytes(const Message& m) {
    size_t total = sizeof(Message) + m.error.capacity() + m.content.capacity() * sizeof(Block);
    for (const auto& b : m.content) {
        total += b.text.capacity() + b.id.capacity() + b.name.capacity() +
                 b.tool_use_id.capacity() + b.mime_type.capacity() +
                 b.data_base64.capacity();
        if (!b.input.is_null()) total += estimate_json_bytes(b.input);
        if (!b.raw.is_null()) total += estimate_json_bytes(b.raw);
        total += b.images.capacity() * sizeof(std::pair<std::string, std::string>);
        for (const auto& [mime, data] : b.images) {
            total += mime.capacity() + data.capacity();
        }
    }
    return total;
}

size_t estimate_messages_bytes(const std::vector<Message>& msgs) {
    size_t total = msgs.capacity() * sizeof(Message);
    for (const auto& m : msgs) total += estimate_message_bytes(m);
    return total;
}

}  // namespace

void SessionStore::cache_put_locked(const std::string& id, std::vector<Message> msgs) {
    // Remove existing entry if present
    auto it = index_.find(id);
    if (it != index_.end()) {
        cached_bytes_ -= std::min(cached_bytes_, it->second->approx_bytes);
        lru_.erase(it->second);
        index_.erase(it);
    }

    const size_t entry_bytes = estimate_messages_bytes(msgs);
    if (max_cached_ == 0 || entry_bytes > max_cached_bytes_) {
        release_unused_memory();
        return;
    }

    // Evict LRU if at count or byte capacity
    bool evicted = false;
    while (!lru_.empty() &&
           (lru_.size() >= max_cached_ || cached_bytes_ + entry_bytes > max_cached_bytes_)) {
        const auto& back = lru_.back();
        cached_bytes_ -= std::min(cached_bytes_, back.approx_bytes);
        index_.erase(back.id);
        lru_.pop_back();
        evicted = true;
    }
    if (evicted) release_unused_memory();

    lru_.push_front(CacheEntry{id, std::move(msgs), entry_bytes});
    index_[id] = lru_.begin();
    cached_bytes_ += entry_bytes;
}

Result<SessionRecord> SessionStore::load_full(std::string_view id) {
    return load_full_impl(id, true);
}

Result<SessionRecord> SessionStore::load_full_uncached(std::string_view id) {
    return load_full_impl(id, false);
}

Result<SessionRecord> SessionStore::load_full_impl(std::string_view id, bool cache_on_miss) {
    std::string id_str(id);
    auto mutation = lock_mutation(id_str);
    if (!mutation.ok()) return Result<SessionRecord>::failure(mutation.error());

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
            record.messages = it->second->messages;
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

    // Cache the result when requested
    if (cache_on_miss) {
        std::lock_guard<std::mutex> lk(mu_);
        cache_put_locked(id_str, messages);
    }

    record.messages = std::move(messages);
    return Result<SessionRecord>::success(std::move(record));
}

Result<void> SessionStore::append_message(std::string_view id, const Message& msg) {
    std::string id_str(id);
    auto mutation = lock_mutation(id_str);
    if (!mutation.ok()) return Result<void>::failure(mutation.error());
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
            auto& entry = *it->second;
            const size_t delta = estimate_message_bytes(msg);
            entry.messages.push_back(msg);
            entry.approx_bytes += delta;
            cached_bytes_ += delta;
            if (entry.approx_bytes > max_cached_bytes_) {
                cached_bytes_ -= std::min(cached_bytes_, entry.approx_bytes);
                lru_.erase(it->second);
                index_.erase(it);
                release_unused_memory();
            } else {
                while (lru_.size() > 1 && cached_bytes_ > max_cached_bytes_) {
                    auto back_it = std::prev(lru_.end());
                    if (back_it->id == id_str) {
                        if (lru_.size() < 2) break;
                        back_it = std::prev(back_it);
                    }
                    cached_bytes_ -= std::min(cached_bytes_, back_it->approx_bytes);
                    index_.erase(back_it->id);
                    lru_.erase(back_it);
                }
            }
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
    auto mutation = lock_mutation(id_str);
    if (!mutation.ok()) return Result<void>::failure(mutation.error());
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
    auto mutation = lock_mutation(id_str);
    if (!mutation.ok()) return Result<void>::failure(mutation.error());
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
        cached_bytes_ -= std::min(cached_bytes_, it->second->approx_bytes);
        lru_.erase(it->second);
        index_.erase(it);
    }
}

void SessionStore::clear_cache() {
    std::lock_guard<std::mutex> lk(mu_);
    lru_.clear();
    index_.clear();
    cached_bytes_ = 0;
    release_unused_memory();
}

size_t SessionStore::cached_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return lru_.size();
}

size_t SessionStore::cached_bytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cached_bytes_;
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
        auto jsonl_path = jsonl_path_for(m.id);
        std::error_code ec;
        if (std::filesystem::exists(jsonl_path, ec)) {
            std::ifstream file(jsonl_path);
            if (!file) continue;
            std::string line;
            while (std::getline(file, line)) {
                if (line.empty()) continue;
                auto j = Json::parse(line);
                if (!j || (j->is_object() && j->contains("meta"))) continue;
                const Message msg = Message::from_json(*j);
                const std::string text = message_text(msg);
                if (text.empty()) continue;
                std::string snippet = make_snippet(text, needle);
                if (snippet.empty()) continue;
                hits.push_back(ThreadSearchHit{m, std::move(snippet)});
                break;
            }
            continue;
        }
        auto full = store.load_full_uncached(m.id);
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
    // Marker publication is not cancel acknowledgement. In particular, never
    // erase <id>.cancel here: a request present at this boundary must remain
    // visible to the worker's checked observation. Explicit user sends acknowledge
    // stale requests separately; automatic continuations must not do so.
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

namespace {

std::atomic<uint64_t> cancel_sidecar_sequence{0};

std::filesystem::path cancel_sidecar_path(const std::filesystem::path& path,
                                          std::string_view kind) {
    const auto sequence = cancel_sidecar_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    return std::filesystem::path(path.string() + "." + std::string(kind) + "." +
                                 std::to_string(static_cast<long long>(::getpid())) + "." +
                                 std::to_string(static_cast<unsigned long long>(sequence)) + "." +
                                 crypto::random_hex(6));
}

std::string cancel_io_error(const std::string& action,
                            const std::filesystem::path& path, int code) {
    return action + " " + path.string() + ": " +
           std::error_code(code, std::generic_category()).message();
}

Result<void> publish_cancel_request(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return Result<void>::failure("cannot create cancel request directory: " + ec.message());

    const std::string payload = std::to_string(static_cast<long long>(::getpid())) + " " +
                                std::to_string(static_cast<long long>(unix_time_ms())) + "\n";
    for (int attempt = 0; attempt < 16; ++attempt) {
        const auto temporary = cancel_sidecar_path(path, "publish");
        const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return Result<void>::failure(cancel_io_error("cannot create cancel request", temporary, errno));
        }
        size_t written = 0;
        int write_error = 0;
        while (written < payload.size()) {
            const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            write_error = n < 0 ? errno : EIO;
            break;
        }
        if (::close(fd) != 0 && write_error == 0) write_error = errno;
        if (write_error != 0) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return Result<void>::failure(cancel_io_error("cannot write cancel request", temporary,
                                                          write_error));
        }
        if (::rename(temporary.c_str(), path.c_str()) != 0) {
            const int rename_error = errno;
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return Result<void>::failure(cancel_io_error("cannot publish cancel request", path,
                                                          rename_error));
        }
        return Result<void>::success();
    }
    return Result<void>::failure("cannot allocate a unique cancel request temporary file");
}

Result<bool> claim_cancel_request(const std::filesystem::path& path, bool guarded,
                                  const std::string& guard_error) {
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
        const int error = errno;
        if (error == ENOENT && guarded) return Result<bool>::success(false);
        std::string message = cancel_io_error("cannot observe cancel request", path, error);
        if (!guarded && !guard_error.empty()) message += "; " + guard_error;
        return Result<bool>::failure(message);
    }
    if (!S_ISREG(info.st_mode)) {
        return Result<bool>::failure("cancel request is not a regular file: " + path.string());
    }

    // rename() is the consumption linearization point. A publisher either
    // replaces the canonical path before this claim (and is observed here), or
    // publishes a fresh canonical path afterwards (and remains for the next
    // boundary). The unique claim prevents a later unlink from removing that
    // newer request.
    const auto observed = cancel_sidecar_path(path, "observed");
    if (::rename(path.c_str(), observed.c_str()) != 0) {
        const int error = errno;
        if (error == ENOENT && guarded) return Result<bool>::success(false);
        std::string message = cancel_io_error("cannot claim cancel request", path, error);
        if (!guarded && !guard_error.empty()) message += "; " + guard_error;
        return Result<bool>::failure(message);
    }
    if (::unlink(observed.c_str()) != 0) {
        return Result<bool>::failure(cancel_io_error("cannot remove observed cancel request", observed,
                                                      errno));
    }
    return Result<bool>::success(true);
}

}  // namespace

Result<void> request_turn_cancel(const std::string& session_id) {
    if (session_id.empty()) return Result<void>::failure("cannot request cancellation without a session id");
    auto mutation = SessionStore::lock_mutation(session_id);
    auto published = publish_cancel_request(cancel_request_path(session_id));
    // Atomic publication remains useful when the lock sidecar itself is faulty.
    // Success means the canonical request was published; observers still fail
    // closed if they cannot serialize/claim it. If both operations fail, return
    // both errors so serve/MCP never report a false successful cancellation.
    if (!published && !mutation.ok() && !mutation.error().empty())
        published.err = mutation.error() + "; " + published.err;
    return published;
}

Result<bool> cancel_file_requested(const std::string& session_id) {
    if (session_id.empty()) return Result<bool>::failure("cannot observe cancellation without a session id");
    auto mutation = SessionStore::lock_mutation(session_id);
    return claim_cancel_request(cancel_request_path(session_id), mutation.ok(), mutation.error());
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

QueueApplyResult apply_queue_commands(std::vector<QueuedTurn>& queue,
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
                queue.emplace_back(cmd.text);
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
                queue[cmd.index].text = cmd.text;  // editing text preserves attachments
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
            QueuedTurn turn{cmd.text};
            if (cmd.op == "steer_at" && cmd.index >= queue.size()) {
                outcome.detail = queue_index_range_error(cmd.index, queue.size());
                result.outcomes.push_back(std::move(outcome));
                continue;
            }
            if (cmd.op == "steer_at") {
                turn = queue[cmd.index];
                if (turn_running) {
                    // Promote: the item leaves the queue and steers now.
                    queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(cmd.index));
                    result.changed = true;
                }
            }
            if (turn.text.empty() && turn.images.empty()) {
                outcome.detail = "empty text, skipped";
            } else if (turn_running) {
                result.steers.push_back(std::move(turn));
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
                queue.push_back(std::move(turn));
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
