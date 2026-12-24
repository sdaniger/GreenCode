#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/tools.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

// Hierarchical context builder (AGENTS.md, CLAUDE.md, skills, rules, git status hint).
std::string build_system_prompt(const Config& cfg, const std::filesystem::path& cwd);

// Cache-safe append-only read deduplication: if `raw_output` (>= 1 KB) matches verbatim
// an earlier non-error `read` ToolResult for the exact same normalized (path, offset, limit),
// returns a short pointer string instead of repeating the full bytes. Never mutates `history`.
std::string deduplicate_unchanged_read_output(
    const std::vector<Message>& history,
    const std::filesystem::path& cwd,
    const Json& read_input,
    const std::string& raw_output,
    const Message* current_round_results = nullptr);

// A slash command handled natively by the agent core (no model call).
struct SlashCommandInfo {
    std::string name;         // command name without the leading '/'
    std::string usage;        // e.g. "/model [spec]"
    std::string description;  // one line shown by /help
};

// Summary compaction inserts a synthetic user message whose text starts with
// "[Conversation summary]\n". It is context for the next model turn, not a
// real prompt that can be rewound and resent. These shared predicates let all
// frontends fail closed for that anchor without matching marker-like prose in
// the middle of an ordinary prompt. The Message overload flattens text blocks
// exactly as the retry paths do (joined with newlines).
bool is_synthetic_summary_anchor(std::string_view text) noexcept;
bool is_retry_anchor_valid(std::string_view text) noexcept;
bool is_retry_anchor_valid(const Message& message);

struct ModelHandoffReport {
    std::string session_id;
    std::string previous_model;
    std::string model;
    uint64_t token_budget = 0;
    uint64_t before_tokens = 0;
    uint64_t after_tokens = 0;
    size_t before_messages = 0;  // persisted messages, including UI annotations
    size_t after_messages = 0;
    size_t before_annotations = 0;
    size_t after_annotations = 0;
    std::string method = "none";
    bool truncated = false;
    bool rewritten = false;
    bool unchanged = false;
    bool cancelled = false;
    std::vector<std::string> warnings;
};

// Manages one live conversation thread (native agent loop or external ACP/CLI backend)
// on an asynchronous worker thread, emitting UI/CLI events via EventQueue.
class HelperBridge;

class AgentSession {
public:
    AgentSession(Config cfg, SessionMeta meta, std::shared_ptr<SessionStore> store,
                 bool ephemeral = false);
    ~AgentSession();

    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;

    SessionMeta meta() const;
    std::vector<Message> messages() const;
    bool is_running() const noexcept;

    // Desktop-only unsaved draft mode. Local commands avoid draft-ID store
    // reads/writes and provider turns. /resume may list/read OTHER persisted
    // sessions, but never hydrates or locks the draft ID itself. Promotion is
    // the only way to clear the flag: it serializes with send/handoff, refuses
    // active work, saves meta successfully, then updates meta and clears the
    // flag. The default is false for CLI/serve/orchestration/worktrees/forks.
    Result<void> promote_ephemeral(const SessionMeta& meta);
    bool is_ephemeral() const noexcept;
    void set_temporary(bool temporary);
    bool is_temporary() const noexcept;

    void set_model(std::string model);
    // Synchronously switches native provider/model in the same session, first
    // transferring context into `token_budget` (system + messages). Emits
    // structured `model_handoff` Notify/Error/CommandResult events. The caller
    // must be idle; interactive frontends should run it on their worker (the
    // core /model command does so) to avoid blocking their UI thread.
    Result<ModelHandoffReport> handoff_model(std::string model, uint64_t token_budget);
    void set_backend(std::string backend);
    void set_mode(PermissionMode mode);
    void set_effort(std::optional<std::string> effort);
    // Effort the next turn runs with, after harness defaults.
    std::optional<std::string> effective_effort() const;
    void update_config(Config cfg);
    // Turns a native session whose model really runs through an agent into one for that agent:
    // an "<agent>/<model>" spec, or a Claude model when the only sign-in is Claude Code's.
    static void route_to_agent(const Config& cfg, SessionMeta& meta);

    // Starts a new explicit-user turn asynchronously; emits Event::Done when
    // finished. This is a fresh cancellation generation: a cancel request that
    // predates this explicit action is acknowledged under the mutation guard,
    // while a request arriving afterwards is honored before dispatch. Calls
    // made while a turn or model handoff is active fail immediately; completed
    // workers are reaped without holding the state mutex during join. `images`
    // are attached to the user message (native providers only; external
    // backends receive the text prompt alone). Automatic pop→send callers must
    // use send_prompt_automatic, not this fresh-generation entry point.
    Result<void> send_prompt(std::string text, std::vector<ImageAttachment> images = {});
    // Starts a prompt returned by pop_next_queued_turn/pop_next_goal_continuation
    // without acknowledging its cancellation generation. A cancel observed
    // after the pop and before this call therefore produces a cancelled Done,
    // no user/provider dispatch, and goal pause rather than a fresh user turn.
    // The worker still re-checks cancellation at its start boundary. Frontends
    // must opt in explicitly; send_prompt remains the explicit-user API.
    Result<void> send_prompt_automatic(std::string text, std::vector<ImageAttachment> images = {});
    // Turn queue (t3code / Synara style): enqueue follow-up turns while running.
    // Images stay attached to the entry through persistence, editing and pop.
    void enqueue_turn(std::string text, std::vector<ImageAttachment> images = {});
    // Text-only preview for CLI/PR-marker callers. Use queued_turn_entries()
    // before sending, editing or recalling so attachments are not dropped.
    std::vector<std::string> queued_turns() const;
    std::vector<QueuedTurn> queued_turn_entries() const;
    bool remove_queued_turn(size_t index);
    // Replaces the text of the queued turn at `index` in place (t3code's
    // queue edit), preserving its images; returns false when the index is out
    // of range or the text is empty.
    bool set_queued_turn(size_t index, std::string text);
    void clear_queued_turns();
    // Automatic Done-drain pop: observes cancellation and leaves the queue
    // untouched when a cancel is latched or a cancel file is present.
    std::optional<QueuedTurn> pop_next_queued_turn();
    // Explicit Send-oldest-queued NOW/Resume pop only. This deliberately does
    // not observe or acknowledge cancellation and does not gate on cancel_flag;
    // the caller must immediately use fresh-generation send_prompt, which
    // acknowledges a stale file under the mutation guard. Never use this for
    // an automatic Done drain: that path must preserve queued work on cancel.
    std::optional<QueuedTurn> pop_next_queued_turn_explicit();

    // Atomically reload and modify the durable queue of an already-persisted
    // thread. The callback runs with state_mu_ and the cross-process mutation
    // guard held, in that order, and receives the latest metadata plus a mutable
    // copy of its queue. It may perform read/cache-invalidating calls on the same
    // SessionStore (the mutation guard is reentrant), but must not write session
    // state or call back into any AgentSession method. Only the queue and its
    // updated timestamp are written; unrelated latest metadata is preserved.
    // Memory is changed only after a required save succeeds. Ephemeral drafts
    // fail before command-file, lock, metadata, or transcript side effects.
    using QueueUpdate = std::function<Result<void>(std::vector<QueuedTurn>& queue,
                                                   const SessionMeta& latest)>;
    Result<SessionMeta> mutate_queue(const QueueUpdate& update);

    // Maximum number of automatic goal turns per activation. Set/resume arm
    // the first one; reaching the cap pauses instead of looping forever.
    static constexpr uint32_t kGoalContinuationCap = 8;
    // Returns the exact synthetic prompt for the next automatic goal turn.
    // User-queued turns always win; paused/cancelled goals never return one.
    // The call is single-consumer: a returned prompt is not returned again.
    std::optional<std::string> pop_next_goal_continuation();
    // True when a goal prompt is armed or its synthetic turn is active. An
    // active persisted goal loads waiting/unarmed on construction and needs
    // explicit /goal resume before any autonomous launch.
    bool goal_armed() const;
    // Number of automatic goal turns dispatched in the current activation.
    uint32_t goal_continuation_count() const;
    // Queues a steering instruction while a turn is running. External backends
    // take images as a follow-up turn instead of dropping them at a text-only
    // mid-turn API.
    void steer(std::string text, std::vector<ImageAttachment> images = {});
    // False while an external agent that takes no input mid-turn is running; steering then queues.
    bool can_steer() const;
    // Native turns accept image messages between provider rounds. External
    // backends currently expose text-only steer, so images use the durable queue.
    bool can_steer_images() const;
    // Steering instructions not yet consumed by a running turn (test/inspection hook).
    std::vector<std::string> pending_steers() const;
    std::vector<QueuedTurn> pending_steer_entries() const;
    // Requests immediate cooperative cancellation of the active turn.
    void cancel();
    // Returns the latched cancellation state for the current turn boundary and
    // consumes a pending cross-process request. Observation/lock failures are
    // fail-closed: they latch cancellation, emit an Error, and block queue/goal
    // pops until an explicit user send starts a fresh generation. Done text is
    // intentionally not a substitute for this query after a committed turn.
    bool cancel_observed();
    // Waits until any active turn worker thread has finished.
    void wait_idle();

    // Checkpoint / rewind exploration to message index `at`.
    Result<void> rewind_to(size_t message_index);

    // Slash commands interpreted by the core itself (every frontend shares them):
    // the text is not sent to the model and no user message is persisted.
    static std::vector<SlashCommandInfo> slash_commands();
    static bool is_slash_command(const std::string& text);

    EventQueue& events() noexcept { return events_; }

private:
    mutable std::mutex state_mu_;
    Config cfg_;
    // mutable: the const queue accessors apply pending cross-process queue
    // commands to meta_.queue under state_mu_ before serving (see
    // apply_pending_queue_commands). Always guarded by state_mu_.
    mutable SessionMeta meta_;
    std::shared_ptr<SessionStore> store_;
    std::shared_ptr<PermissionEngine> perms_;
    std::unique_ptr<ToolRegistry> tools_;
    mutable EventQueue events_;

    std::atomic<bool> running_{false};
    std::atomic<bool> ephemeral_{false};
    std::atomic<bool> temporary_{false};
    std::vector<Message> temp_messages_;  // in-memory transcript for temporary chats (guarded by state_mu_)
    std::atomic<bool> handoff_active_{false};
    std::atomic<bool> cancel_flag_{false};
    // Set at the normal turn's persistence commit so a later Esc cannot
    // relabel its already-committed Done as cancelled.
    std::atomic<bool> turn_committed_{false};
    mutable std::mutex steer_mu_;
    std::vector<QueuedTurn> steer_queue_;
    // Steers that arrived via the cross-process command file (<id>.queue).
    // Kept separate from steer_queue_ so in-process steer semantics (late
    // steers ride the next turn) are untouched; the turn-end sweep converts
    // only these orphans into durable queued follow-ups. Guarded by steer_mu_.
    mutable std::vector<QueuedTurn> external_steer_queue_;
    // Meta-file mtime as of the last queue re-sync; gates the cross-process
    // re-sync in apply_pending_queue_commands so render-driven queued_turns()
    // calls only stat the file instead of re-reading it. Guarded by state_mu_.
    mutable std::optional<std::filesystem::file_time_type> queue_sync_stamp_;
    // Serializes worker_ startup/join independently of state_mu_, so joining a
    // finishing worker never waits on a finalizer that itself needs state_mu_.
    std::mutex worker_mu_;
    std::thread worker_;
    std::unique_ptr<HelperBridge> helper_bridge_;  // worker thread only; outlives backend_
    std::shared_ptr<IBackend> backend_;       // external agent kept across turns; worker thread only
    std::atomic<bool> backend_reset_{false};  // drop backend_ before the next turn
    PermissionMode pre_plan_mode_ = PermissionMode::Ask;  // /plan toggle remembers the prior mode
    // Worker-thread only: error text recorded by emit_turn_error during the active
    // turn; TurnFinalizer persists it as a transcript annotation when the turn fails.
    std::string turn_error_;
    // Worker-thread only: a committed handoff must not be relabelled as cancelled
    // if Esc arrives after the commit but before the trailing Done event.
    bool handoff_committed_ = false;
    // Set by handoff cancellation and handled by its caller after all CAS
    // state/mutation guards have been released.
    bool handoff_goal_cancel_ = false;
    // Worker-thread only: set when this turn's assistant output contains a
    // standalone GOAL_MET marker. Evaluated only for an armed model turn;
    // active-but-waiting goals ignore marker-like ordinary user-turn output.
    bool goal_met_ = false;
    // Goal scheduling is guarded by state_mu_. Pending means this activation is
    // eligible for its next synthetic turn (set/resume or a completed turn from
    // an already-armed activation); count is per activation.
    mutable bool goal_continuation_pending_ = false;
    mutable uint32_t goal_continuation_count_ = 0;
    // True after a synthetic prompt is popped until that turn finalizes.
    mutable bool goal_turn_active_ = false;

    void join_worker();
    Result<void> send_prompt_impl(std::string text, std::vector<ImageAttachment> images,
                                  bool automatic);
    std::optional<QueuedTurn> pop_next_queued_turn_impl(bool observe_cancellation);
    // Requires state_mu_ and the mutation guard for meta_.id to be held.
    // Returns true for a latched/file cancellation or an observation error;
    // errors are returned through `error`. Never calls cancel() or emits events.
    bool cancel_observed_locked(std::string& error);
    bool goal_armed_locked() const noexcept;
    // Requires state_mu_ to be held before entry (state -> mutation lock
    // order). Holds the mutation guard across reload/modify/save and invokes
    // commit only after a successful save, while both locks are still held.
    using MetaUpdate = std::function<Result<void>(SessionMeta&)>;
    using MetaCommit = std::function<void(const SessionMeta&)>;
    Result<SessionMeta> mutate_meta_locked(const MetaUpdate& update, const MetaCommit& commit,
                                           bool allow_create = false) const;
    Result<SessionMeta> save_queue_locked(const std::vector<QueuedTurn>& queue) const;
    // Re-adopts the persisted queue into meta_.queue when another process
    // rewrote the meta file since queue_sync_stamp_ (the MCP queue tools apply
    // directly to the saved meta while no turn is running). Mtime-gated so
    // render-driven queued_turns() calls only stat the file; a failed or
    // partial read never clobbers the in-memory queue. Takes state_mu_ itself.
    void resync_queue_from_disk() const;
    // Applies pending cross-process queue commands (<id>.queue file, written by
    // the MCP queue_* tools or any other process) and re-adopts the persisted
    // queue when another process rewrote the meta file. Called before serving
    // every queue accessor and at turn-round boundaries, so every frontend picks
    // up external queue edits with zero frontend changes. Takes state_mu_ and
    // steer_mu_ itself — call it WITHOUT holding either.
    void apply_pending_queue_commands() const;
    // Emits an Error event and records the text in turn_error_ (worker thread only).
    // Deliberately not named emit_error: a member with that name would hide the
    // free emit_error that slash_commands.cpp calls inside AgentSession members.
    void emit_turn_error(const std::string& text);
    void run_turn_worker(std::string prompt, std::vector<ImageAttachment> images);
    // Caller establishes the explicit fresh-generation/stale-file boundary
    // before entry (public handoff_model or the protected worker send path).
    // The impl checks later requests and never uses marker creation as acknowledgement.
    Result<ModelHandoffReport> handoff_model_impl(const std::string& model, uint64_t token_budget);
    // Intercepts /model with a target before the legacy slash handler. Returns
    // false for a non-model command or a bare /model status query.
    bool try_run_model_handoff(const std::string& text);
    // Runs a core slash command on the worker thread, emitting Notify/Error events.
    // Returns true when the text was a known command (no turn should run).
    bool try_run_slash_command(const std::string& text, SessionMeta& meta,
                               const std::shared_ptr<SessionStore>& store, const Config& cfg,
                               const std::shared_ptr<PermissionEngine>& permissions);
};

// Builds the first-user-message playbook for `greencode-cli triage`: a scratch
// thread that investigates a problem report read-only and requires explicit
// confirmation before fixing anything or posting externally.
std::string triage_playbook(const std::string& symptom);

// Lightweight multi-step YAML/JSON/TOML workflow executor (serial or parallel steps).
struct WorkflowStep {
    std::string id;
    std::string prompt;
    std::string model;
    std::vector<std::string> depends_on;
};

struct WorkflowDef {
    std::string name;
    std::filesystem::path cwd;
    std::vector<WorkflowStep> steps;
};

Result<WorkflowDef> load_workflow_file(const std::filesystem::path& path);
Result<std::map<std::string, std::string>> run_workflow(
    const WorkflowDef& wf,
    const Config& cfg,
    EventQueue* events = nullptr,
    const std::atomic<bool>* cancel_flag = nullptr);

}  // namespace greencode
