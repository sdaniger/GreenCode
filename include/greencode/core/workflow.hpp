#pragma once

// Durable workflow run records and run schedules (t3code parity gap: schedules).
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
    uint64_t finished_at = 0;    // 0 while running
    std::string error;           // failure reason when Failed/Cancelled
    std::map<std::string, std::string> step_outputs;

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
// running -> completed | failed | cancelled. ok()==false means the record
// itself could not be persisted; a failed workflow returns ok with
// status == Failed and error set.
Result<WorkflowRunRecord> execute_workflow_persisted(const WorkflowDef& wf,
                                                     const std::string& workflow_file,
                                                     const Config& cfg,
                                                     EventQueue* events,
                                                     const std::atomic<bool>* cancel_flag,
                                                     const std::string& trigger,
                                                     const std::string& schedule_id);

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
