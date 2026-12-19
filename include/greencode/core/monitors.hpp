#pragma once

// Durable, explicitly-swept local-command monitors (C7).
//
// Definitions and last-run state live at home_dir()/monitors/<id>.json;
// home_dir() honors GREENCODE_HOME.  No daemon or scheduler thread is created:
// a frontend or external scheduler calls run_due_monitors(now), and commands
// run synchronously while that sweep holds an exclusive inter-process lock.
//
// MonitorKind::Interval repeats after interval_ms.  OneShot runs at
// next_due_at once and then stops, regardless of result.  expires_at is epoch
// ms (0 = no expiry).  failure_threshold counts CONSECUTIVE failures (0 =
// disabled), and success resets it.  auto_stop_on_success stops an interval
// monitor after a successful result.  One-shot monitors always stop.
//
// argv is the preferred command representation: a non-empty argv is executed
// directly with execvp, preserving every argument boundary and without a
// shell.  command is the explicit /bin/sh -c escape hatch used only when argv
// is empty.  Thus old command-only JSON records remain usable, while new CLI
// records can persist an argv JSON array.
//
// The default timeout is 300000 ms.  An explicit timeout_ms == 0 opts out of
// the timeout; a missing JSON timeout_ms field means the finite default, not
// an opt-out.  Captured stdout, stderr, and combined output are each bounded
// to kMonitorOutputCaptureLimit bytes, including a truncation marker.  The
// default runner bounds data while draining pipes, and the sweep/save paths
// bound runner-supplied values again before persistence.
//
// The optional EventQueue receives Notify events named "monitor.wake" before
// a due command and "monitor.notification" after a command or expiry stop.
// Event::id is the monitor id and Event::input contains structured details.
// Events are in-memory notifications; monitor JSON is the durable record.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/json.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

inline constexpr const char* kMonitorWakeEvent = "monitor.wake";
inline constexpr const char* kMonitorNotificationEvent = "monitor.notification";
inline constexpr uint64_t kMonitorDefaultTimeoutMs = 300000;  // 5 minutes
inline constexpr std::size_t kMonitorOutputCaptureLimit = 64 * 1024;
inline constexpr const char* kMonitorOutputTruncationMarker = "\n...[truncated]...\n";

enum class MonitorKind : uint8_t {
    Interval,
    OneShot,
    // Returned by monitor_kind_from_str for unknown/empty input.  It is never
    // a valid persisted kind and is rejected by validation.
    Invalid,
};

const char* monitor_kind_to_str(MonitorKind kind) noexcept;
// Case-insensitive aliases: interval, one-shot, one_shot, oneshot, once.
// Unknown and empty values return MonitorKind::Invalid, never Interval.
MonitorKind monitor_kind_from_str(std::string_view value) noexcept;

struct Monitor {
    std::string id;
    std::string name;
    MonitorKind kind = MonitorKind::Interval;
    // Shell escape hatch used only when argv is empty.
    std::string command;
    // Preferred shell-free representation.  Empty argv arguments after the
    // executable are preserved; argv[0] itself must be non-empty.
    std::vector<std::string> argv;
    uint64_t interval_ms = 0;       // required and > 0 for Interval
    uint64_t created_at = 0;        // epoch ms
    uint64_t next_due_at = 0;       // epoch ms; 0 = immediately due when enabled
    uint64_t expires_at = 0;        // epoch ms; 0 means no expiry
    bool enabled = true;
    bool auto_stop_on_success = false;
    uint64_t failure_threshold = 0; // consecutive failures; 0 = disabled
    // Finite by default.  Explicit 0 is the opt-out; missing JSON uses this
    // default rather than converting the field to zero.
    uint64_t timeout_ms = kMonitorDefaultTimeoutMs;

    // Durable last-run state.  last_exit_code == -1 means no exit status was
    // captured (including a monitor that has never run).
    uint64_t last_run_at = 0;
    uint64_t last_finished_at = 0;
    int last_exit_code = -1;
    std::string last_status;        // "running" | "success" | "failed"
    std::string last_stdout;
    std::string last_stderr;
    std::string last_output;
    std::string last_error;
    uint64_t run_count = 0;
    uint64_t consecutive_failures = 0;
    std::string stop_reason;        // one-shot|expired|success|failure-threshold

    Json to_json() const;
    // Strict, non-throwing parser used by persistence.  Wrong types,
    // negative/overflowing unsigned values, invalid definitions, and unknown
    // kinds return failure.  Missing optional fields retain documented
    // defaults, including the finite timeout default.
    static Result<Monitor> from_json_strict(const Json& value);
    // Compatibility convenience for valid records.  Invalid input throws
    // std::invalid_argument rather than silently coercing it; new code should
    // prefer from_json_strict for error handling without exceptions.
    static Monitor from_json(const Json& value);
    bool is_due(uint64_t now_ms) const noexcept {
        return enabled && next_due_at <= now_ms;
    }
};

using MonitorDefinition = Monitor;
using MonitorDef = Monitor;

struct MonitorCommandResult {
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
    // Runners may fill only output, or only stdout_text/stderr_text.  The
    // sweep normalizes and bounds all three before persistence.
    std::string output;
    std::string error;
    bool timed_out = false;
    bool stdout_truncated = false;
    bool stderr_truncated = false;
    bool output_truncated = false;

    bool success() const noexcept {
        return error.empty() && !timed_out && exit_code == 0;
    }
    Json to_json() const;
};

using MonitorRunResult = MonitorCommandResult;
using MonitorRunner = std::function<MonitorCommandResult(const Monitor&)>;
using MonitorCommandRunner = MonitorRunner;

struct MonitorFileIssue {
    std::string path;
    std::string error;
    Json to_json() const;
};

struct MonitorListResult {
    std::vector<Monitor> monitors;       // valid records only
    std::vector<MonitorFileIssue> issues; // skipped malformed/invalid files
};

struct MonitorRunOutcome {
    std::string monitor_id;
    std::string monitor_name;
    bool fired = false;
    bool stopped = false;
    bool expired = false;
    Monitor monitor;
    MonitorCommandResult result;
    std::string error;              // persistence/sweep/file error
    bool file_issue = false;        // true for a skipped bad JSON record

    Json to_json() const;
};
using MonitorSweepOutcome = MonitorRunOutcome;

std::filesystem::path monitors_dir();
Result<uint64_t> parse_monitor_duration_ms(const std::string& text);

Result<void> save_monitor(const Monitor& monitor);

// Strictly scans all records.  Per-file failures are returned in issues and
// do not discard valid monitors.  Directory-level I/O failures still fail the
// Result.  list_monitors() is the compatibility wrapper: it returns valid
// monitors with ok==true and places a formatted issue summary in err.
Result<MonitorListResult> list_monitors_with_issues();
Result<std::vector<Monitor>> list_monitors();
Result<Monitor> load_monitor(const std::string& id_or_prefix);
Result<Monitor> add_monitor(Monitor monitor);
Result<Monitor> add_monitor(Monitor monitor, uint64_t now_ms);
// Empty prefixes are rejected.  Exact id or unambiguous prefix otherwise;
// success(false) means no match.
Result<bool> remove_monitor(const std::string& id_or_prefix);

MonitorCommandResult run_local_monitor_command(const Monitor& monitor);

// Sweeps every valid persisted monitor once while holding an exclusive flock
// on monitors/.sweep.lock for the entire load/execute/persist operation.
// Bad files are represented by file_issue outcomes and do not prevent valid
// monitors from running.  Interval phase and stop-policy behavior are
// unchanged.  run_count increments only in the final post-run save, never in
// the pre-run running save.  The lock is local-filesystem flock and is not
// reentrant; do not recursively sweep from a runner or event callback.
Result<std::vector<MonitorRunOutcome>> run_due_monitors(
    uint64_t now_ms, MonitorRunner runner = {}, EventQueue* events = nullptr);

inline Result<std::vector<MonitorRunOutcome>> run_due_monitors(
    uint64_t now_ms, EventQueue* events) {
    return run_due_monitors(now_ms, MonitorRunner{}, events);
}

}  // namespace greencode
