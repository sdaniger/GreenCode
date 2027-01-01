#pragma once

#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "greencode/core/types.hpp"

namespace greencode {

struct LinkedPr {
    uint64_t number = 0;
    std::string state;  // "open", "merged", "closed"
    uint64_t changed_at = 0;
};

struct WorktreeBinding {
    std::filesystem::path repo_root;
    std::filesystem::path worktree_path;
    std::string branch;
    std::string base_branch;
    bool auto_cleanup = false;
};

// A persistent, user-owned objective for one session. `updated` is the goal
// state's own modification time (unix milliseconds), not the session's.
// Paused goals remain persisted and visible but never auto-continue. Active
// goals loaded from disk are waiting/unarmed until explicitly resumed.
struct GoalState {
    std::string criteria;
    bool paused = false;
    uint64_t updated = 0;
};

// One user follow-up waiting for a turn boundary. Text-only entries keep the
// legacy JSON representation; entries with images are persisted as objects so
// queue/edit/steer/recall never separates a prompt from its attachments.
struct QueuedTurn {
    std::string text;
    std::vector<ImageAttachment> images;

    QueuedTurn() = default;
    QueuedTurn(const char* value) : text(value) {}
    QueuedTurn(std::string value, std::vector<ImageAttachment> attachments = {})
        : text(std::move(value)), images(std::move(attachments)) {}

    bool operator==(const QueuedTurn&) const = default;
    friend bool operator==(const QueuedTurn& turn, const char* value) { return value && turn.text == value; }
    friend bool operator==(const char* value, const QueuedTurn& turn) { return value && turn.text == value; }
    friend bool operator!=(const QueuedTurn& turn, const char* value) { return !value || turn.text != value; }
    friend bool operator!=(const char* value, const QueuedTurn& turn) { return !value || turn.text != value; }
    friend bool operator==(const QueuedTurn& turn, const std::string& value) { return turn.text == value; }
    friend bool operator==(const std::string& value, const QueuedTurn& turn) { return turn.text == value; }
    friend bool operator!=(const QueuedTurn& turn, const std::string& value) { return turn.text != value; }
    friend bool operator!=(const std::string& value, const QueuedTurn& turn) { return turn.text != value; }
    friend bool operator==(const QueuedTurn& turn, std::string_view value) { return turn.text == value; }
    friend bool operator==(std::string_view value, const QueuedTurn& turn) { return turn.text == value; }
    friend bool operator!=(const QueuedTurn& turn, std::string_view value) { return turn.text != value; }
    friend bool operator!=(std::string_view value, const QueuedTurn& turn) { return turn.text != value; }
};

struct SessionMeta {
    std::string id;
    std::filesystem::path cwd;
    std::string title;
    std::string model;
    std::optional<std::string> subagent_model;
    std::string backend = "native";
    std::string backend_session;  // the external agent's own session id, for resuming it
    uint64_t created = 0;
    uint64_t updated = 0;
    std::optional<std::filesystem::path> repo;
    std::optional<std::string> parent;
    std::optional<WorktreeBinding> worktree;
    std::optional<std::string> orchestration_run_id;

    // UI metadata
    std::string draft;
    std::vector<QueuedTurn> queue;
    bool pinned = false;
    bool archived = false;
    bool unread = false;
    bool failed = false;  // the last turn ended in an error
    std::optional<uint32_t> sidebar_color;
    std::optional<std::filesystem::path> sidebar_project;
    PermissionMode mode = PermissionMode::Ask;
    uint64_t snoozed_until = 0;
    Usage total_usage;
    std::optional<LinkedPr> linked_pr;
    std::optional<GoalState> goal;
    bool temporary = false;  // runtime-only temporary chat; never persisted to disk

    static SessionMeta create_new(std::filesystem::path cwd, std::string model, std::string backend = "native");
    Json to_json() const;
    static SessionMeta from_json(const Json& j);
};

struct SessionRecord {
    SessionMeta meta;
    std::vector<Message> messages;
};

// A composer draft saved through the prompt-stash shortcut. Entries are kept
// oldest-first; the newest entry is the one restored by the shortcut in an
// empty composer. Image payloads are stored inline so attachments survive a
// restart just like the draft text.
struct PromptStashEntry {
    std::string text;
    std::vector<ImageAttachment> images;
};

inline constexpr size_t kPromptStashLimit = 100;

// Prompt stash persisted under home_dir(), independent of the active thread so
// a draft can be stashed in one thread and restored in another. Loading removes
// stale temp files, quarantines an unloadable original with mode 0600, and
// clamps over-limit files to the newest 100 entries. After a failed load, saves
// for that path are refused until a later load succeeds.
// Atomically replaces a file through a synced temp file beside it, keeping its
// permissions. The previous contents survive any failure.
bool replace_file_contents(const std::filesystem::path& path, std::string_view content);

std::filesystem::path prompt_stash_path();
Result<std::vector<PromptStashEntry>> load_prompt_stash();
Result<void> save_prompt_stash(const std::vector<PromptStashEntry>& entries);

// Thread-safe session repository with metadata-only directory scans and
// an LRU-bounded message hydration cache (default max 6 full transcripts in RAM).
class SessionStore {
public:
    static constexpr size_t kDefaultMaxCachedBytes = 8 * 1024 * 1024;

    explicit SessionStore(size_t max_cached_transcripts = 6,
                          size_t max_cached_bytes = kDefaultMaxCachedBytes);

    // Serializes transcript/metadata mutations across SessionStore instances
    // and processes. The guard is reentrant on the owning thread so a caller
    // can hold one generation-stable transaction while using the public load,
    // append, rewrite, and save methods below.
    class MutationGuard {
    public:
        explicit MutationGuard(std::string session_id);
        ~MutationGuard();
        MutationGuard(MutationGuard&&) noexcept;
        MutationGuard& operator=(MutationGuard&&) noexcept;
        MutationGuard(const MutationGuard&) = delete;
        MutationGuard& operator=(const MutationGuard&) = delete;

        bool ok() const noexcept;
        const std::string& error() const noexcept;
        void reset() noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    static MutationGuard lock_mutation(std::string_view id);
    static std::filesystem::path sessions_dir();

    // Fast metadata-only scan (never loads message bodies into memory).
    Result<std::vector<SessionMeta>> list_metas(bool include_archived = false) const;
    Result<std::optional<SessionMeta>> latest_for_cwd(const std::filesystem::path& cwd) const;

    Result<SessionMeta> load_meta(std::string_view id) const;
    Result<void> save_meta(const SessionMeta& meta);
    // Create-only metadata write used for first-promotion of an unsaved draft.
    // The existence check and write share one reentrant mutation guard, so a
    // concurrent publisher cannot have its record overwritten by the draft.
    Result<void> create_meta(const SessionMeta& meta);

    // Resolves an exact session id or an unambiguous id prefix to the full id.
    // Fails when nothing matches or when the prefix matches several sessions.
    Result<std::string> resolve_id(std::string_view id_or_prefix) const;

    // Lazy transcript loading backed by bounded LRU cache.
    Result<SessionRecord> load_full(std::string_view id);
    // Loads a transcript without inserting into the LRU cache on cache miss.
    Result<SessionRecord> load_full_uncached(std::string_view id);
    Result<void> append_message(std::string_view id, const Message& msg);
    Result<void> rewrite_messages(std::string_view id, const std::vector<Message>& messages);

    Result<SessionMeta> fork_session(std::string_view source_id, std::optional<size_t> up_to_message = std::nullopt);
    Result<void> delete_session(std::string_view id);

    void evict_from_cache(std::string_view id);
    void clear_cache();
    size_t cached_count() const;
    size_t cached_bytes() const;

private:
    struct CacheEntry {
        std::string id;
        std::vector<Message> messages;
        size_t approx_bytes = 0;
    };

    size_t max_cached_;
    size_t max_cached_bytes_;
    size_t cached_bytes_ = 0;
    mutable std::mutex mu_;
    std::list<CacheEntry> lru_;
    std::unordered_map<std::string, std::list<CacheEntry>::iterator> index_;

    Result<SessionRecord> load_full_impl(std::string_view id, bool cache_on_miss);
    void cache_put_locked(const std::string& id, std::vector<Message> msgs);
};

// One thread matched by search_threads.
struct ThreadSearchHit {
    SessionMeta meta;
    std::string snippet;  // matching excerpt when the hit came from message content
};

// Case-insensitive substring search over saved threads: titles and working
// directories of every session, plus the message text of the most recently
// updated `content_scan_cap` sessions. Results are newest-first and capped at
// `limit`. Fails on an empty query.
Result<std::vector<ThreadSearchHit>> search_threads(SessionStore& store, const std::string& query,
                                                    size_t limit = 20, size_t content_scan_cap = 100);

// Transcript export renderers shared by the /export slash command and the
// CLI --export flag. export_transcript_file picks Markdown or self-contained
// HTML by the path extension (.html/.htm, case-insensitive) and never
// overwrites an existing file.
std::string transcript_markdown(const SessionMeta& meta, const std::vector<Message>& messages);
std::string transcript_html(const SessionMeta& meta, const std::vector<Message>& messages);
Result<void> export_transcript_file(const SessionMeta& meta, const std::vector<Message>& messages,
                                    const std::filesystem::path& path);

// Cross-process turn-activity markers. AgentSession writes a marker file
// while a turn runs so other processes (e.g. the MCP wait_thread tool) can
// observe it. Markers naming a dead process or older than a day are stale:
// session_turn_active reports false and removes them. These files are activity
// hints, not ownership tokens; marker publication never removes cancel requests.
std::filesystem::path turn_marker_path(const std::string& session_id);
void write_turn_marker(const std::string& session_id);
void clear_turn_marker(const std::string& session_id);
bool session_turn_active(const std::string& session_id);

// Cooperative cross-process cancellation. Publication uses a temporary file
// plus atomic rename; consumption claims the request by renaming it to a unique
// observed path before unlinking that claim. Thus a reader cannot erase a newer
// request through a check-then-remove race. The session mutation guard is used
// when available (and is reentrant), with the same atomic operation as a
// fail-closed fallback when the guard itself cannot be acquired.
// request_turn_cancel reports publication failure instead of silently dropping
// the request. cancel_file_requested reports observation/claim failures; an
// empty result is not permission to dispatch when the guard failed.
std::filesystem::path cancel_request_path(const std::string& session_id);
Result<void> request_turn_cancel(const std::string& session_id);
Result<bool> cancel_file_requested(const std::string& session_id);

// ---------------------------------------------------------------------------
// Cross-process turn-queue commands (<id>.queue, JSON lines)
// ---------------------------------------------------------------------------
//
// Processes that do not own a session (e.g. the MCP stdio server) append one
// JSON object per line to <id>.queue in the sessions directory; the process
// that owns the session applies them inside AgentSession's queue accessors
// and turn loop and persists the result via SessionStore::save_meta. Mirrors
// the <id>.cancel pattern above. Indices are 0-based here and interpreted at
// apply time against the queue as it stands when each command is applied.
struct QueueCommand {
    std::string op;      // "add" | "remove" | "edit" | "clear" | "steer" | "steer_at"
    size_t index = 0;    // remove/edit/steer_at: position in the queue
    std::string text;    // add/edit/steer: message text
};

struct QueueCommandOutcome {
    std::string op;
    bool ok = false;
    std::string detail;  // human-readable result, including why an op was skipped
};

struct QueueApplyResult {
    bool changed = false;                      // the queue vector was modified
    std::vector<QueuedTurn> steers;            // prompts to inject into the running turn
    std::vector<QueueCommandOutcome> outcomes; // one per command, in file order
};

std::filesystem::path queue_command_path(const std::string& session_id);
// Path of the persisted metadata file, so callers can notice cross-process
// rewrites cheaply via last_write_time before reloading.
std::filesystem::path session_meta_path(const std::string& session_id);

// Appends one command as a single O_APPEND write so concurrent posters never
// interleave lines. Returns false when the line could not be written.
bool post_queue_command(const std::string& session_id, const QueueCommand& cmd);
// Reads pending commands without consuming them (queue_list preview).
std::vector<QueueCommand> peek_queue_commands(const std::string& session_id);
// Consume-on-read: atomically claims the pending file with rename() so exactly
// one reader applies each command, then parses and deletes the claimed copy.
// Commands appended after the claim land in a fresh <id>.queue and are picked
// up by the next consume.
std::vector<QueueCommand> consume_queue_commands(const std::string& session_id);

// Applies commands in file order to `queue`. steer/steer_at route their text
// to result.steers while `turn_running`; with no running turn a plain steer is
// converted into a queued follow-up appended to `queue` (persisted and visible
// in /queue, unlike the memory-only steer queue) and steer_at leaves the item
// queued in place. No command is ever dropped silently: every outcome is
// reported in result.outcomes.
QueueApplyResult apply_queue_commands(std::vector<QueuedTurn>& queue,
                                      const std::vector<QueueCommand>& commands,
                                      bool turn_running);

// Read-only guest links for `serve`: a token grants GET access to one
// thread until it expires (default 24h). Stored in ~/.greencode/guest-links.json
// (mode 600); expired entries are pruned on create/list.
struct GuestLink {
    std::string token;
    std::string thread_id;
    uint64_t created_ms = 0;
    uint64_t expires_ms = 0;
};
Result<GuestLink> create_guest_link(const std::string& thread_id, uint64_t ttl_ms);
Result<std::vector<GuestLink>> list_guest_links();
std::optional<GuestLink> find_guest_link(const std::string& token);
Result<bool> revoke_guest_link(const std::string& token_prefix);

}  // namespace greencode
