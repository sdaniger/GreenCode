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
// a workflow step may declare "approval": true (or a question string) in the
// workflow JSON/TOML. The run pauses BEFORE executing that step once its
// dependencies are done; the record persists as "waiting_for_approval" with
// the completed step outputs and the pending question. `workflow approve
// <run-id> --yes` resumes by re-running the engine with the completed steps
// skipped (resume-by-replay); `--no` rejects and cancels the run;
// `workflow cancel <run-id>` withdraws a waiting run; `workflow questions`
// lists waiting runs (t3code's "Needs you"). Resume re-reads the workflow
// file and fails closed if it changed incompatibly.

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
    std::map<std::string, std::string> approvals;        // step id -> "yes" | "no"
    std::map<std::string, std::string> approval_reasons;  // step id -> --reason text

    Json to_json() const;
    static WorkflowRunRecord from_json(const Json& j);
};

// A persisted schedule that triggers `workflow run <file>` when due.
// kind is "interval" (fires every interval_ms) or "daily" (fires every day at
// daily_hhmm local time, mirroring t3code's every()/daily() triggers).
struct WorkflowSchedule {
    std::string id;
    std::string name;
    std::string workflow_file;   // absolute path
    std::string kind;            // "interval" | "daily"
    uint64_t interval_ms = 0;    // kind == "interval"
    std::string daily_hhmm;      // kind == "daily", normalized "HH:MM" 24h local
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
// executing step_id until `workflow approve <run-id> --yes|--no` answers.
struct WorkflowApprovalGate {
    std::string step_id;
    std::string question;  // display text (step "question"/"title", else the step prompt)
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
// text defaults to the step prompt, overridable via "question"/"title") or
// "approval": "<question text>". Any other approval type is a parse error.
Result<WorkflowFileEx> load_workflow_file_ex(const std::filesystem::path& path);

std::filesystem::path workflow_runs_dir();
std::filesystem::path workflow_schedules_dir();

// Parses "500ms" | "30s" | "5m" | "2h" | "1d" | "1 day" | "<seconds>" into ms.
Result<uint64_t> parse_interval_ms(const std::string& text);
// Parses "HH:MM" (24h) into {hour, minute}.
Result<std::pair<int, int>> parse_daily_hhmm(const std::string& text);
// Next occurrence of hh:mm local time strictly after now_ms.
uint64_t next_daily_occurrence_ms(int hour, int minute, uint64_t now_ms);
// Next due time after a run fired at now_ms. Interval schedules keep their
// phase and skip occurrences missed while no sweep ran (never a catch-up
// burst); daily schedules advance to the next local occurrence.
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
// workflow file. kind is "interval" (interval_ms > 0) or "daily" (daily_hhmm).
Result<WorkflowSchedule> add_workflow_schedule(const std::string& workflow_file_abs,
                                               const std::string& name,
                                               const std::string& kind,
                                               uint64_t interval_ms,
                                               const std::string& daily_hhmm);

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

// Cancels a run that is waiting for approval (mirrors t3code
// `workflow withdraw` + `workflow cancel`). Refuses runs in any other status:
// a genuinely running run belongs to its live process.
Result<WorkflowRunRecord> cancel_workflow_run(const std::string& run_id_or_prefix,
                                              const std::string& reason);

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
Result<std::vector<ScheduleSweepOutcome>> run_due_workflow_schedules(const Config& cfg,
                                                                     EventQueue* events,
                                                                     uint64_t now_ms);

}  // namespace greencode
