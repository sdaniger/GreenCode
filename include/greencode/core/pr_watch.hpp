#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/git.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

inline constexpr uint64_t kDefaultPrWatchIntervalMs = 120000;
inline constexpr uint64_t kDefaultPrWatchMaxConsecutiveErrors = 3;
inline constexpr uint64_t kMaxPrWatchUint64 = 9223372036854775807ull;  // INT64_MAX
inline constexpr size_t kMaxSeenCommentIds = 4096;
inline constexpr size_t kMaxNumericIdRanges = 4096;  // per comment/review kind
// Opt-in desktop journal embedded in each atomically-written watch record.
// Reaching the cap fails the poll visibly, preserves prior events and poll
// state, and saves exponential backoff so a full journal cannot hammer gh.
inline constexpr size_t kMaxDesktopPendingEvents = 256;
inline constexpr int kPrWatchCommandTimeoutSec = 30;

// Accepted target forms: owner/repo#123 and
// https://github.com/owner/repo/pull/123 (query/fragment suffixes allowed).
struct PrTarget {
    std::string repository;  // owner/repo
    int pr_number = 0;
};

struct PrWatchCheck {
    std::string id;
    std::string name;
    std::string status;
    std::string conclusion;
    std::string url;

    Json to_json() const;
    static PrWatchCheck from_json(const Json& j);
};

struct PrWatchComment {
    std::string id;
    std::string database_id;  // optional numeric GitHub database ID, decoded as decimal
    std::string kind;  // "comment" | "review"
    std::string author;
    std::string body;
    std::string url;
    std::string created_at;

    Json to_json() const;
    static PrWatchComment from_json(const Json& j);
};

// Normalized subset of `gh pr view --json ...`. The complete snapshot is
// persisted so a fresh process can compare the next poll with the last one.
struct PrWatchSnapshot {
    std::string state;  // OPEN | CLOSED | MERGED
    std::string title;
    std::string url;
    std::string head_oid;
    std::string mergeable;
    std::string merge_state_status;
    std::string updated_at;
    uint64_t fetched_at = 0;
    std::vector<PrWatchCheck> checks;
    std::vector<PrWatchComment> comments;  // issue comments and reviews

    Json to_json() const;
    static Result<PrWatchSnapshot> from_json(const Json& j);
};

// Inclusive numeric ID interval. Persisted vectors are sorted, disjoint, and
// nonadjacent; insertion coalesces overlap/adjacency without per-ID growth for
// contiguous IDs. Capacity exhaustion fails stopped rather than losing exactness.
struct PrWatchIdRange {
    uint64_t first = 0;
    uint64_t last = 0;

    Json to_json() const;
    static Result<PrWatchIdRange> from_json(const Json& j);
};

struct PrWatchEvent;

struct PrWatchRecord {
    std::string id;
    // Zero is create-only for new public save calls. Persisted records start at
    // revision 1; every successful mutation increments it for CAS conflict checks.
    uint64_t revision = 0;
    std::string repository;  // owner/repo
    int pr_number = 0;
    std::filesystem::path project_path;
    std::string thread_id;

    uint64_t interval_ms = kDefaultPrWatchIntervalMs;
    uint64_t created_at = 0;
    uint64_t next_poll_at = 0;
    uint64_t last_polled_at = 0;           // last attempt, including failures
    uint64_t last_successful_poll_at = 0;  // last successful gh+parse attempt

    bool active = true;
    // merged | closed | checks_failed | merge_conflicts | consecutive_poll_errors |
    // comment_dedup_overflow | comment_dedup_migration_required
    std::string stop_reason;
    std::string last_error;
    uint64_t consecutive_errors = 0;

    // Merged/closed always stop. These two optional rules default to false.
    bool stop_on_checks_failed = false;
    bool stop_on_merge_conflicts = false;
    // Stop after this many consecutive command/parse failures; 0 disables.
    uint64_t max_consecutive_errors = kDefaultPrWatchMaxConsecutiveErrors;

    bool has_last_seen = false;
    PrWatchSnapshot last_seen;

    // Exact kind-specific numeric membership. Late lower IDs and reintroduced
    // IDs are resolved from these ranges, never inferred from a high-water mark.
    std::vector<PrWatchIdRange> comment_id_ranges;
    std::vector<PrWatchIdRange> review_id_ranges;
    // Deprecated compatibility/observability maxima; never used for membership.
    uint64_t comment_id_high_water = 0;
    uint64_t review_id_high_water = 0;
    // Legacy high-water or inconsistent range/snapshot state cannot reconstruct
    // exact membership. Active records stop visibly before polling until reset.
    bool dedup_migration_uncertain = false;

    // Legacy numeric raw IDs use snapshot kind evidence when available. Unknown
    // kinds default to comment state (the legacy field name), favoring no missed
    // notifications over possible duplicate delivery for an unmarked old review.
    // Bounded exact set for nonnumeric raw IDs; migrated numeric IDs leave it.
    // Numeric range capacity or raw-ID capacity exhaustion preserves the prior
    // snapshot/history, stops the watch, and emits an operational PollError with
    // details.policy = "stop_without_eviction".
    std::vector<std::string> seen_comment_ids;
    // Opt-in desktop delivery journal. poll_one appends in the same atomic
    // record write as last_seen/dedup state; the desktop acknowledges entries
    // only after its own durable receipt/wake exists. Default CLI sweeps leave
    // this empty and omit it from JSON.
    std::vector<PrWatchEvent> desktop_pending_events;
    bool dedup_overflow = false;
    std::string dedup_overflow_id;  // first unseen ID that exhausted exact state

    Json to_json() const;
    static Result<PrWatchRecord> from_json(const Json& j);
};

struct PrWatchCreateOptions {
    std::string repository;
    int pr_number = 0;
    std::filesystem::path project_path;
    std::string thread_id;
    uint64_t interval_ms = kDefaultPrWatchIntervalMs;
    bool stop_on_checks_failed = false;
    bool stop_on_merge_conflicts = false;
    uint64_t max_consecutive_errors = kDefaultPrWatchMaxConsecutiveErrors;
};

enum class PrWatchEventKind : uint8_t {
    ChecksFailed,
    NewComment,
    MergeConflict,
    Merged,
    Closed,
    PollError,
};

const char* pr_watch_event_kind_to_str(PrWatchEventKind kind) noexcept;
bool pr_watch_check_failed(const PrWatchCheck& check) noexcept;
bool pr_watch_snapshot_has_conflict(const PrWatchSnapshot& snapshot) noexcept;

// A routing-ready notification. project_path/thread_id identify the wake
// destination; details carries normalized check/comment/state payloads.
struct PrWatchEvent {
    PrWatchEventKind kind = PrWatchEventKind::PollError;
    std::string watch_id;
    std::string repository;
    int pr_number = 0;
    std::filesystem::path project_path;
    std::string thread_id;
    std::string message;
    uint64_t created_at = 0;
    bool auto_stopped = false;
    Json details = Json::object();

    Json to_json() const;
    static Result<PrWatchEvent> from_json(const Json& j);
};

// Stable identity shared by the core journal and desktop outbox. It is the
// SHA256 of the versioned canonical mirror (kind/thread/message/full JSON).
std::string pr_watch_event_key(const PrWatchEvent& event);

struct PrWatchPollOutcome {
    std::string watch_id;
    // False for gh/parse/persistence failures and operational dedup overflow or
    // ambiguous-legacy stops. Ordinary failed-check/conflict detections stay true.
    bool ok = false;
    std::string error;
    PrWatchRecord record;
    std::vector<PrWatchEvent> events;

    Json to_json() const;
};

struct PrWatchFileError {
    std::string path;   // original record path; corruption handling never moves/removes it
    std::string error;  // why the file was excluded from valid records
    // Deprecated compatibility field: always empty because automatic original
    // quarantine moves are forbidden.
    std::string quarantine_path;
    // Optional mode-0600 evidence COPY of independently validated corrupt bytes.
    // This is not the original and never replaces/removes the original path.
    // Identical reports reuse the same non-clobbering copy; differing bytes use
    // a fresh unique name rather than overwriting prior evidence.
    std::string evidence_path;
    // True only for retryable I/O/change/confirmation failures. Confirmed stable
    // corruption is reported in place with transient=false for manual fix/removal.
    bool transient = false;

    Json to_json() const;
};

struct PrWatchListResult {
    std::vector<PrWatchRecord> records;
    std::vector<PrWatchFileError> file_errors;

    Json to_json() const;
};

struct PrWatchSweepResult {
    // One outcome per active watch whose next_poll_at <= now. Watches that are
    // inactive or not yet due do not appear. events is the flattened outcome
    // event list, after each corresponding record was saved successfully.
    std::vector<PrWatchPollOutcome> outcomes;
    std::vector<PrWatchEvent> events;
    std::vector<PrWatchFileError> file_errors;

    // Populated only for opt-in desktop_pending sweeps: the valid record
    // generations read under the sweep lock, updated with each poll outcome.
    // Consumers can recover/ack without a second blocking directory/list lock.
    std::vector<PrWatchRecord> desktop_records;

    // Contention is a clean skip, not an operational error. A skipped sweep
    // performs no listing, polling, saving, or event emission.
    bool lock_acquired = true;
    bool skipped = false;
    std::string skip_reason;

    Json to_json() const;
};

std::filesystem::path pr_watches_dir();
Result<PrTarget> parse_pr_target(std::string_view text);

// Creates a durable record without invoking gh. The one-argument overload uses
// unix_time_ms(); the two-argument overload accepts any explicit timestamp,
// including 0. The first poll establishes the comment baseline, but immediately
// reports existing failed checks/conflicts and merged/closed state.
Result<PrWatchRecord> add_pr_watch(const PrWatchCreateOptions& options);
Result<PrWatchRecord> add_pr_watch(const PrWatchCreateOptions& options, uint64_t now_ms);
// Mutations and list/evidence-copy operations use the same per-home flock as a
// sweep. Sweep acquisition is nonblocking; other public operations wait.
// Same-thread reentry is rejected with an error: runner and mutation callbacks
// must not call add/save/mutate/list/load/remove/run-due store APIs. EventQueue
// callbacks run after unlock and may use those APIs. Cross-thread/process
// contention still uses flock. save_pr_watch is CAS, not an unconditional overwrite: revision 0 creates a
// missing record at revision 1; otherwise record.revision must equal the current
// persisted revision. Missing nonzero-revision records and conflicts fail.
// Reload after success, or prefer mutate_pr_watch to receive the new revision.
// New records cannot seed desktop_pending_events. Routing changes require the
// existing journal to be drained/acknowledged first.
Result<void> save_pr_watch(const PrWatchRecord& record);
using PrWatchMutation = std::function<Result<void>(PrWatchRecord&)>;
// Atomic read-modify-write under the same lock. expected_revision is checked
// before invoking mutation. The callback must be fast, must not call any
// PR-watch store API (same-thread reentry fails), and must not wait for another
// thread/process that needs this lock. ID/revision are managed by the store;
// the returned record contains the incremented revision.
Result<PrWatchRecord> mutate_pr_watch(const std::string& id_or_prefix,
                                      uint64_t expected_revision,
                                      const PrWatchMutation& mutation);
// Idempotently removes journal entries whose pr_watch_event_key is listed.
// expected_revision is CAS-checked; an already-acknowledged key is a no-op.
// Ordinary save/mutate calls must preserve desktop_pending_events exactly.
Result<PrWatchRecord> ack_pr_watch_desktop_events(
    const std::string& id_or_prefix,
    uint64_t expected_revision,
    const std::vector<std::string>& event_keys,
    bool wait_for_lock = true);
// Safe explicit recovery from comment_dedup_overflow or ambiguous legacy /
// inconsistent dedup migration. Clears raw IDs, both range sets and compatibility
// maxima, overflow/migration flags, snapshot/baseline and error timestamps,
// then reactivates at next_poll_at with a fresh baseline. Terminal merged/closed
// watches remain immutable; remove and recreate those instead. Generic partial
// flag clears are rejected. Remove/recreate is also valid for any overflow record
// when a fresh watch identity is desired.
Result<PrWatchRecord> reset_pr_watch_dedup(const std::string& id_or_prefix,
                                           uint64_t expected_revision,
                                           uint64_t next_poll_at);
// Compatibility view containing valid records only. Confirmed-corrupt and
// transient files are reported in place by the extended form; corruption handling
// never automatically moves/removes originals. Operators must fix/remove them manually.
Result<std::vector<PrWatchRecord>> list_pr_watches();
// Valid records plus one in-place error for each unreadable/corrupt record file.
// Confirmed corruption requires two byte-identical full-stat-stable reads and
// may produce a separate mode-0600 evidence copy under pr-watches/quarantine.
Result<PrWatchListResult> list_pr_watches_ex();
// Exact ID or unambiguous prefix. Missing/ambiguous IDs are failures.
Result<PrWatchRecord> load_pr_watch(const std::string& id_or_prefix);
// success(false) means no match; ambiguous prefixes and I/O errors fail.
// Removal fails closed while desktop_pending_events is nonempty, so an explicit
// remove cannot drop the core-commit -> frontend-outbox recovery window.
Result<bool> remove_pr_watch(const std::string& id_or_prefix);

// Fetches and normalizes one PR. An empty runner selects git::run_command and
// therefore real `gh`; tests should always provide a fake runner.
Result<PrWatchSnapshot> fetch_pr_snapshot(const PrWatchRecord& record,
                                          const git::CommandRunner& runner = {});

// Explicit polling sweep; no thread, daemon, or system scheduler is created.
// The one-argument form uses real `gh`. The overload accepts an injected
// runner and optionally mirrors every saved event to an EventQueue as a Notify
// event (Event::id = thread_id, Event::name = "pr_watch.<kind>", input =
// PrWatchEvent::to_json()). Individual poll/save failures are represented in
// outcomes; the outer Result fails only for lock/directory-enumeration errors
// or now_ms > INT64_MAX. Lock contention returns ok with skipped=true; schedulers
// must inspect skipped, file_errors, events, outcome.ok, and record.stop_reason.
// Corruption proven by two identical stable reads is reported in place, never
// moved/removed automatically; an optional separate evidence copy may be written.
// Transient I/O/change/confirmation errors also stay in place for retry. Both are
// reported in file_errors without blocking other valid watches or valid replacements. The injected command runner
// executes under the sweep lock, must not call PR-watch store APIs, and must not
// wait for another thread/process that needs the same lock. EventQueue
// notification callbacks run synchronously after the sweep lock has been
// released and may use store APIs. When desktop_pending is true, every emitted
// event is also appended to record.desktop_pending_events in the SAME atomic
// record write, closing the core-commit/frontend-outbox crash window. Desktop
// consumers recover those entries with list_pr_watches_ex() and acknowledge
// them only after their durable receipt exists. The original three-argument
// overload passes false, preserving CLI/library behavior and JSON shape.
Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms);
Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms,
                                              const git::CommandRunner& runner,
                                              EventQueue* events = nullptr);
Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms,
                                              const git::CommandRunner& runner,
                                              EventQueue* events,
                                              bool desktop_pending);

}  // namespace greencode
