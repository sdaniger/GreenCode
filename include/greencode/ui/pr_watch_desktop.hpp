#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/git.hpp"
#include "greencode/core/pr_watch.hpp"
#include "greencode/ui/app.hpp"

namespace greencode::ui {

// Desktop scheduling policy. The worker never captures AppState or
// PlatformWindow; stop_pr_watch_desktop() joins it before AppState teardown.
// An empty runner selects the core's shell-free `gh` runner. Tests must inject
// a fake runner or put a fake `gh` first on PATH and use an isolated home.
struct PrWatchDesktopOptions {
    // Minimum delay after one sweep finishes before the next starts. A busy
    // gh therefore cannot turn the 50 ms UI tick into overlapping sweeps.
    uint64_t sweep_interval_ms = 1000;  // clamped to at least 50 ms
    // Successful/skipped lock contention uses this longer retry delay
    // (clamped to at least 100 ms).
    uint64_t lock_retry_interval_ms = 2500;
    // Repeated operational conditions update status on every sweep but their
    // visible toasts are throttled by signature.
    uint64_t notice_throttle_ms = 10000;
    git::CommandRunner runner{};
    std::function<uint64_t()> now_ms{};
    // Internal delivery injection for deterministic AppState integration tests.
    // Empty in production: maybe_start_wake calls runtime.agent->send_prompt.
    // A test hook can observe the exact runtime/prompt or inject a synchronous
    // failure without changing queue, receipt, or Done handling under test.
    std::function<Result<void>(ThreadRuntime&, const std::string&)> send_wake;
};

// Observational snapshot only. In particular, outcomes[].events are NOT a
// second consumption path: the opt-in core journal recovers into the durable
// frontend outbox, and only the mirrored UI queue consumes that outbox.
struct PrWatchDesktopStatus {
    bool worker_running = false;
    uint64_t sweeps_started = 0;
    uint64_t sweeps_completed = 0;
    uint64_t skipped_sweeps = 0;
    uint64_t events_persisted = 0;
    uint64_t events_recovered = 0;
    uint64_t events_consumed = 0;
    size_t outstanding_events = 0;
    uint64_t last_sweep_at = 0;
    bool last_sweep_skipped = false;
    std::string last_skip_reason;
    std::string last_error;
    // Latest non-empty sweep collections, retained so a fast following empty
    // sweep cannot erase the evidence before the UI/tests inspect it.
    std::vector<PrWatchFileError> file_errors;
    std::vector<PrWatchPollOutcome> outcomes;
    // Bounded to the latest 32 operational messages.
    std::vector<std::string> operational_log;
};

// Explicit integration points used by src/ui/main.cpp and AppState. Starting
// is intentionally explicit so unrelated AppState harnesses never invoke gh.
bool start_pr_watch_desktop(AppState& state, PrWatchDesktopOptions options = {});
// Sets the stop flag and joins the worker. An in-flight gh is allowed to finish
// and its events are persisted for recovery; consequently teardown can wait for
// the core's 30 second command timeout. Delivery-lock waits are nonblocking and
// retry on a later sweep. No detached worker retains AppState.
void stop_pr_watch_desktop(AppState& state) noexcept;
bool pr_watch_desktop_running(const AppState& state);
PrWatchDesktopStatus pr_watch_desktop_status(const AppState& state);

// Called on the UI thread from AppState::poll_agent_events(). Returns true when
// toasts, runtimes, tabs, or queues changed and a redraw is needed.
bool poll_pr_watch_desktop(AppState& state);

// AppState agent-event hooks. They keep PR wakes on their addressed runtime,
// remove a queue marker only after its user message commits, and let a queued
// PR wake drain after Done even when another thread is active.
bool pr_watch_desktop_user_message_committed(AppState& state,
                                             const std::string& thread_id,
                                             const std::string& text);
// Explicit user delete of a queued marker releases its in-flight bookkeeping
// without popping/sending it through the ordinary user-queue path.
void pr_watch_desktop_queue_entry_removed(AppState& state,
                                          const std::string& thread_id,
                                          const std::string& event_id);
// Returns true when the ordinary active-thread follow-up queue path must be
// skipped for this Done event (the front item is a PR wake or its in-flight
// bookkeeping was settled here). If committed-marker cleanup exposes another
// stacked marker, that marker is redispatched through the guarded PR wake path.
bool pr_watch_desktop_done(AppState& state,
                           const std::string& thread_id,
                           const std::shared_ptr<ThreadRuntime>& runtime,
                           std::string_view done_text,
                           uint64_t now_ms);

// Stable identity and reserved prompt format, exposed for integration tests
// and for operators inspecting the durable outbox. The marker is at byte zero;
// marker-like text quoted later in an ordinary user prompt is not a wake.
std::string pr_watch_desktop_event_id(const Event& mirrored);
std::string pr_watch_desktop_wake_prompt(const Event& mirrored);
std::optional<std::string> pr_watch_desktop_wake_event_id(std::string_view prompt);

// Internal bridge to AppState's file-local optimistic-turn/turn-timing books.
// These are implemented in app_state.cpp, not public core APIs.
namespace pr_watch_detail {
void note_optimistic_turn(AppState& state, const std::string& thread_id, bool added);
void set_turn_start(AppState& state, const std::string& thread_id, uint64_t now_ms);
void clear_turn_start(AppState& state, const std::string& thread_id);
}  // namespace pr_watch_detail

}  // namespace greencode::ui
