#pragma once

// Durable workflow run records, run schedules, and human-approval steps
// (t3code parity gaps: schedules + ask/signal/questions/withdraw).
//
// Complements the in-memory workflow executor declared in agent.hpp
// (WorkflowDef / load_workflow_file / run_workflow), which stays untouched.
// Everything here persists under home_dir(), so state survives process
// restarts and respects GREENCODE_HOME isolation:
//
//   home_dir()/workflow-runs/<run_id>.json         one record per executed run
//   home_dir()/workflow-schedules/<schedule_id>.json
//
// No system scheduler is installed or invoked: schedules only fire when a
// process explicitly sweeps them via run_due_workflow_schedules() (CLI:
// `greencode-cli workflow run --due`), which a parent process or a user cron
// entry may call.
//
// Human approval (bounded design, mirrors t3code's ask/signal/withdraw):
// a workflow step may declare "approval" in the workflow JSON/TOML in three
// forms:
//   "approval": true                      binary gate; question = "question"/"title" or the prompt
//   "approval": "<question>"              binary gate with an explicit question string
//   "approval": { "question": "...",      object form (t3code ask() parity):
//                 "choices": [ {"value": "yes", "description": "...",
//                               "requireReason": true}, ... ],
//                 "timeout": "30m" }
// The run pauses BEFORE executing that step once its dependencies are done;
// the record persists as "waiting_for_approval" with the completed step
// outputs and the pending question (plus the gate's choices and timeout for
// object-form gates). `workflow approve <run-id> --yes` resumes by re-running
// the engine with the completed steps skipped (resume-by-replay); `--no`
// rejects and cancels the run; `--choice <value>` answers an object-form gate
// with a specific choice (a requireReason choice refuses an empty --reason).
// `workflow cancel <run-id>` withdraws a waiting run; `workflow questions`
// lists waiting runs and their choices (t3code's "Needs you"). Resume re-reads
// the workflow file and fails closed if it changed incompatibly.
//
// Decisions persist per step in `approvals` (step id -> decision value:
// "yes" | "no" | a choice value | "<timeout>") and `approval_reasons`, so
// chained gates are not re-asked on resume. workflow_approval_value_proceeds()
// maps a decision value to proceed-vs-cancel and is used both when answering
// and when rebuilding the approved-set on resume.
//
// Approval timeouts: an object-form gate may declare "timeout" (parsed with
// parse_interval_ms; a step-level "approval_timeout" alias covers the
// true/string forms). The `workflow run --due` sweep (run_due_workflow_schedules)
// also sweeps waiting runs via sweep_timed_out_approvals(): a waiting run whose
// approval_requested_at + timeout <= now is auto-answered with the decision
// "<timeout>" and CANCELLED with a 'timed out waiting for approval' error.
// DEVIATION from t3code: t3code's ask() returns None on timeout and lets the
// workflow body decide; GreenCode workflows are a static step graph with no
// body code to branch, so the binary flow cancels the run instead. Runs
// without a timeout are never auto-answered.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "greencode/core/agent.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

enum class WorkflowRunStatus : uint8_t {
    Running,
    Completed,
    Failed,
    Cancelled,
    // Durable pause before an approval-gated step; NOT converted to
    // "cancelled" by list_workflow_runs (no live process owns it). Answered
    // via answer_workflow_approval() / cancel_workflow_run().
    WaitingForApproval,
};

const char* workflow_run_status_to_str(WorkflowRunStatus s);
WorkflowRunStatus workflow_run_status_from_str(std::string_view s);

// One selectable answer on an object-form approval gate (t3code's
// { value, description, requireReason } choice object). require_reason means
// the gate refuses an empty --reason when this choice is picked.
struct WorkflowApprovalChoice {
    std::string value;
    std::string description;
    bool require_reason = false;
};

// One executed workflow run (manual `workflow run <file>` or schedule-triggered).
struct WorkflowRunRecord {
    std::string run_id;
    std::string workflow_name;
    std::string workflow_file;   // absolute path when known
    std::string schedule_id;     // empty for manual runs
    std::string trigger;         // "manual" | "schedule"
    WorkflowRunStatus status = WorkflowRunStatus::Running;
    uint64_t created_at = 0;
    uint64_t started_at = 0;
    uint64_t finished_at = 0;    // 0 while running or waiting_for_approval
    std::string error;           // failure reason when Failed/Cancelled
    std::map<std::string, std::string> step_outputs;

    // Human-approval gate state. pending_* is set only while status is
    // WaitingForApproval; approvals/approval_reasons persist every decision
    // across resumes so chained gates are not asked twice.
    std::string pending_approval_step;      // gated step id (the "question name")
    std::string pending_approval_question;  // display text for `workflow questions`
    uint64_t approval_requested_at = 0;     // when the run paused on this gate
    // Object-form gate extras, captured at pause time so `workflow questions`
    // and the timeout sweep never need to re-read the workflow file.
    std::vector<WorkflowApprovalChoice> pending_approval_choices;  // empty = binary yes/no gate
    uint64_t pending_approval_timeout_ms = 0;  // gate timeout; 0 = never auto-answered
    std::map<std::string, std::string> approvals;        // step id -> decision value
                                                        // ("yes"|"no"|choice value|"<timeout>")
    std::map<std::string, std::string> approval_reasons;  // step id -> --reason text

    Json to_json() const;
    static WorkflowRunRecord from_json(const Json& j);
};

// A parsed standard 5-field cron expression (minute hour day-of-month month
// day-of-week), matched against LOCAL time (same convention as the "daily"
// kind). Each field is a bitmap of allowed values. Supported syntax per
// field: "*", "*/n" steps, comma lists, "a-b" ranges, "a-b/n" stepped ranges,
// "a/n" (a-max/n), and 3-letter month/day names (jan..dec, sun..sat,
// case-insensitive). Day-of-week accepts 0-7 with 0 and 7 both meaning
// Sunday. Modifiers outside standard 5-field cron (L, W, #, ?, @macros) are
// rejected by parse_cron_expression with explicit errors.
//
// Day matching follows the standard cron rule: when BOTH day-of-month and
// day-of-week are restricted (neither field text begins with '*'), a day
// matches when EITHER field matches; when one field is "*", both must match.
struct CronExpression {
    uint64_t minutes = 0;        // bit m set: minute m allowed (0-59)
    uint64_t hours = 0;          // bit h set: hour h allowed (0-23)
    uint64_t days_of_month = 0;  // bit d set: day-of-month d allowed (1-31)
    uint64_t months = 0;         // bit m set: month m allowed (1-12)
    uint64_t days_of_week = 0;   // bit d set: day-of-week d allowed (0-6; 0 = Sunday)
    bool dom_star = false;       // day-of-month field text begins with '*'
    bool dow_star = false;       // day-of-week field text begins with '*'
    std::string source;          // normalized expression text (fields joined by single spaces)
};

// A persisted schedule that triggers `workflow run <file>` when due.
// kind is "interval" (fires every interval_ms), "daily" (fires every day at
// daily_hhmm local time, mirroring t3code's every()/daily() triggers), or
// "cron" (fires at every local time matching the 5-field cron_expr).
struct WorkflowSchedule {
    std::string id;
    std::string name;
    std::string workflow_file;   // absolute path
    std::string kind;            // "interval" | "daily" | "cron"
    uint64_t interval_ms = 0;    // kind == "interval"
    std::string daily_hhmm;      // kind == "daily", normalized "HH:MM" 24h local
    std::string cron_expr;       // kind == "cron", normalized 5-field expression
    uint64_t created_at = 0;
    uint64_t next_due_at = 0;
    uint64_t last_run_at = 0;
    std::string last_run_id;
    std::string last_status;     // workflow_run_status_to_str of the last fired run
    std::string last_error;
    uint64_t run_count = 0;

    Json to_json() const;
    static WorkflowSchedule from_json(const Json& j);
};

// One human-approval gate parsed from a workflow file: the run pauses before
// executing step_id until `workflow approve <run-id>` answers it. Binary gates
// (true/string forms) carry no choices; object-form gates may declare choices
// and a timeout.
struct WorkflowApprovalGate {
    std::string step_id;
    std::string question;  // display text (step "question"/"title", else the step prompt)
    std::vector<WorkflowApprovalChoice> choices;  // empty = binary yes/no gate
    uint64_t timeout_ms = 0;                       // 0 = no timeout (never auto-answered)
};

// WorkflowDef plus the approval gates parsed from the same file. agent.hpp's
// WorkflowStep cannot carry the gate flag, so gates travel alongside it.
// load_workflow_file() (agent.hpp) drops the gates; use this when they matter.
struct WorkflowFileEx {
    WorkflowDef def;
    std::vector<WorkflowApprovalGate> gates;
};

// Same parsing as load_workflow_file, additionally extracting per-step
// "approval" gates. A step declares a gate with "approval": true (question
// text defaults to the step prompt, overridable via "question"/"title"),
// "approval": "<question text>", or the object form "approval": {"question":
// "...", "choices": [...], "timeout": "30m"}. A step-level "approval_timeout"
// alias adds a timeout to the true/string forms. Any other approval type, an
// unknown object key, or an invalid choice/timeout is a parse error.
Result<WorkflowFileEx> load_workflow_file_ex(const std::filesystem::path& path);

std::filesystem::path workflow_runs_dir();
std::filesystem::path workflow_schedules_dir();

// Parses "500ms" | "30s" | "5m" | "2h" | "1d" | "1 day" | "<seconds>" into ms.
Result<uint64_t> parse_interval_ms(const std::string& text);
// Parses "HH:MM" (24h) into {hour, minute}.
Result<std::pair<int, int>> parse_daily_hhmm(const std::string& text);
// Next occurrence of hh:mm local time strictly after now_ms.
uint64_t next_daily_occurrence_ms(int hour, int minute, uint64_t now_ms);
// Parses and validates a standard 5-field cron expression (minute hour
// day-of-month month day-of-week). Rejects bad field counts, out-of-range
// values, empty list items, reversed ranges, zero/oversized steps, and
// unsupported modifiers (L, W, #, ?, @macros) with explicit error messages.
Result<CronExpression> parse_cron_expression(const std::string& text);
// Next local time strictly after now_ms whose minute/hour/day/month match the
// expression, found by minute-step iteration (non-matching days are skipped
// whole). The search is capped at 4 years (1464 days): that covers the
// longest gap between two real occurrences (Feb 29 -> Feb 29 is at most 1461
// days outside century years). Returns 0 when nothing matches within the cap
// (impossible dates such as Feb 30) — callers treat 0 as "never due".
uint64_t next_cron_occurrence_ms(const CronExpression& cron, uint64_t now_ms);
// Next due time after a run fired at now_ms. Interval schedules keep their
// phase and skip occurrences missed while no sweep ran (never a catch-up
// burst); daily schedules advance to the next local occurrence; cron
// schedules advance to the next local time matching the expression (0 when
// none exists within the search cap, which the sweep reads as "never due").
uint64_t schedule_next_due_after(const WorkflowSchedule& sched, uint64_t now_ms);

// Persists a record (atomic tmp+rename, mirroring Orchestrator::save_run_locked).
Result<void> save_workflow_run(const WorkflowRunRecord& rec);
// Newest first. Records left "running" by a dead process read back as
// "cancelled" (same convention as Orchestrator::load_persisted_runs).
Result<std::vector<WorkflowRunRecord>> list_workflow_runs();
// Exact id or unambiguous prefix.
Result<WorkflowRunRecord> load_workflow_run(const std::string& id_or_prefix);

Result<void> save_workflow_schedule(const WorkflowSchedule& sched);
Result<std::vector<WorkflowSchedule>> list_workflow_schedules();  // by next_due_at
Result<WorkflowSchedule> load_workflow_schedule(const std::string& id_or_prefix);
// success(false) = no match; failure = ambiguous prefix or I/O error.
Result<bool> remove_workflow_schedule(const std::string& id_or_prefix);
// Builds, persists and returns a new schedule for an already-validated
// workflow file. kind is "interval" (interval_ms > 0), "daily" (daily_hhmm),
// or "cron" (cron_expr; validated with parse_cron_expression, and rejected
// when it has no occurrence within the next_cron_occurrence_ms search cap).
// cron_expr defaults to "" so existing interval/daily callers are unchanged.
Result<WorkflowSchedule> add_workflow_schedule(const std::string& workflow_file_abs,
                                               const std::string& name,
                                               const std::string& kind,
                                               uint64_t interval_ms,
                                               const std::string& daily_hhmm,
                                               const std::string& cron_expr = "");

// Runs an already-loaded workflow and persists the run-record transition
// running -> completed | failed | cancelled | waiting_for_approval.
// ok()==false means the record itself could not be persisted; a failed
// workflow returns ok with status == Failed and error set.
//
// Approval gates are loaded from workflow_file (fail closed: if the file
// cannot be re-read the run fails rather than silently skipping its gates).
// Pass an empty workflow_file to run without gates (legacy escape hatch; all
// in-repo callers pass the real path). Partial step outputs are persisted in
// every outcome, so a waiting or failed record shows the steps that completed.
Result<WorkflowRunRecord> execute_workflow_persisted(const WorkflowDef& wf,
                                                     const std::string& workflow_file,
                                                     const Config& cfg,
                                                     EventQueue* events,
                                                     const std::atomic<bool>* cancel_flag,
                                                     const std::string& trigger,
                                                     const std::string& schedule_id);

// Runs waiting on a human answer, longest-waiting first (t3code "Needs you").
Result<std::vector<WorkflowRunRecord>> list_pending_approvals();

// True when a recorded decision value means "proceed" (resume past the gate)
// rather than "reject" (cancel the run). "yes" and any object-form choice
// value proceed; "no" (case-insensitive) and the auto-answered "<timeout>"
// marker do not. Used both when answering a gate and when rebuilding the
// approved-set on resume, so chained gates are never re-asked.
bool workflow_approval_value_proceeds(const std::string& value);

// Answers the pending approval question of a waiting run (mirrors t3code
// `workflow signal` / `workflow withdraw`). approve=true records a "yes"
// decision and resumes the run synchronously from the gated step, skipping
// the steps that already completed (their outputs stay in the record);
// approve=false records a "no" decision and cancels the run as rejected.
// reason is stored when non-empty. Fails closed, leaving the run waiting,
// when the workflow file can no longer be read or changed incompatibly.
// The returned record shows the resulting status (completed | failed |
// cancelled | waiting_for_approval when a later gate pauses the run again).
Result<WorkflowRunRecord> answer_workflow_approval(const std::string& run_id_or_prefix,
                                                   bool approve,
                                                   const std::string& reason,
                                                   const Config& cfg,
                                                   EventQueue* events);

// Answers a waiting run's gate with a specific choice value (mirrors t3code
// `workflow signal '{"choice": ...}'`). The value must be one of the gate's
// declared choices (a binary yes/no gate accepts "yes"/"no"); a declared
// choice with requireReason refuses an empty reason. Records the decision
// (choice value + reason) in approvals/approval_reasons, then resumes the run
// when the choice proceeds (workflow_approval_value_proceeds) or cancels it
// when it is a rejection ("no"). Fails closed, leaving the run waiting, on an
// unknown choice, a missing required reason, or an incompatible file edit.
Result<WorkflowRunRecord> answer_workflow_approval_choice(const std::string& run_id_or_prefix,
                                                          const std::string& choice,
                                                          const std::string& reason,
                                                          const Config& cfg,
                                                          EventQueue* events);

// Cancels a run that is waiting for approval (mirrors t3code
// `workflow withdraw` + `workflow cancel`). Refuses runs in any other status:
// a genuinely running run belongs to its live process.
Result<WorkflowRunRecord> cancel_workflow_run(const std::string& run_id_or_prefix,
                                              const std::string& reason);

// Sweeps waiting runs whose approval timeout has elapsed: each run whose
// approval_requested_at + pending_approval_timeout_ms <= now_ms is
// auto-answered with the decision "<timeout>" and cancelled with a 'timed out
// waiting for approval' error (see the header note for the t3code deviation).
// Runs without a timeout (pending_approval_timeout_ms == 0) are never
// auto-answered. Returns the records it timed out (empty when none);
// idempotent — an already-answered run is no longer waiting. The timeout is
// read from the persisted record (captured at pause time), so the sweep does
// not re-read the workflow file.
Result<std::vector<WorkflowRunRecord>> sweep_timed_out_approvals(uint64_t now_ms);

// Outcome of one schedule during a due sweep.
struct ScheduleSweepOutcome {
    std::string schedule_id;
    std::string schedule_name;
    bool fired = false;
    WorkflowRunRecord record;        // valid when fired
    std::string schedule_error;      // set when the schedule update itself failed
};

// Sweeps every persisted schedule once: each due schedule fires exactly once
// through run_workflow, a run record is persisted, and the schedule state
// (next_due_at, last_run_*, run_count) is updated. Returns one outcome per
// schedule, ordered by next_due_at.
//
// The sweep ALSO auto-answers waiting runs whose approval timeout has elapsed
// (via sweep_timed_out_approvals, called first): those runs are persisted as
// cancelled with a "<timeout>" decision. They do not appear in the returned
// vector (one outcome per schedule); callers that want to report them call
// sweep_timed_out_approvals() directly (it is idempotent).
Result<std::vector<ScheduleSweepOutcome>> run_due_workflow_schedules(const Config& cfg,
                                                                     EventQueue* events,
                                                                     uint64_t now_ms);

}  // namespace greencode
