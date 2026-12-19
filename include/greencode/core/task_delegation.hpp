#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/core/orchestrator.hpp"
#include "greencode/core/workspace_meta.hpp"

namespace greencode {

// Identity of a todo in its owning/source thread. SQLite uniqueness is
// (session_id, item_id), so both parts are required for delegation and hits.
struct TaskDelegationRef {
    std::string session_id;
    std::string todo_id;

    bool operator==(const TaskDelegationRef&) const = default;
};

// Stable, collision-resistant keys derived with length-prefixing (todo ids may
// contain punctuation). The marker is stored in each persisted task so a fresh
// RoutesView can find the latest attempt and repair its child-thread link.
std::string task_delegation_key(const TaskDelegationRef& ref);
std::string task_delegation_marker(const TaskDelegationRef& ref);

struct TaskDelegationRequest {
    TaskDelegationRef ref;
    TodoItem todo;
    std::filesystem::path cwd;
    std::string model;
    std::string backend = "native";
    PermissionMode mode = PermissionMode::Full;
    IsolationMode isolation = IsolationMode::SharedCwd;
};

// Builds exactly one worker task with a unique run id and stable todo marker.
// The orchestrator remains responsible for the worker, persistence under
// home_dir()/orchestrations, and the child SessionMeta.
OrchestrationPlan make_task_delegation_plan(const TaskDelegationRequest& request);

bool task_delegation_run_in_flight(const OrchestrationRun& run);
// Latest attempt for this todo, determined by created_at (then run_id).
std::optional<OrchestrationRun> find_task_delegation_run(
    const Orchestrator& orchestrator, const TaskDelegationRef& ref);

// The default orchestrator records orchestration_run_id on the child SessionMeta
// at turn start. TaskRunState.session_id is a second source once a run settles.
std::optional<std::string> find_task_delegation_thread(
    const OrchestrationRun& run, const std::vector<SessionMeta>& metas);
std::optional<std::string> find_task_delegation_thread(
    const SessionStore& store, const Orchestrator& orchestrator,
    const TaskDelegationRef& ref);

// Finds the persisted run + child thread and compare-and-swap links the todo.
// Returns the linked thread id when one is available (including an already
// correct link), or nullopt when the run/child is not ready. A stale expected
// link is never overwritten.
Result<std::optional<std::string>> reconcile_task_delegation_link(
    WorkspaceDb& db, const SessionStore& store, const Orchestrator& orchestrator,
    const TaskDelegationRef& ref);

struct TaskDelegationOutcome {
    TaskDelegationRef ref;
    std::string run_id;
    OrchestrationRun run;
};

// UI-independent in-flight registry around Orchestrator::start_async. A
// process-wide gate keyed by home + todo marker closes the replacement-book
// registration window; weak orchestrator references avoid ownership cycles.
// The orchestrator owns the detached worker, so book destruction is UI-safe.
class TaskDelegationBook {
public:
    // Refuses double dispatch, including replacement books during the interval
    // before start_async registers its run. A terminal attempt may be followed
    // by a new attempt; unique run ids never overwrite earlier run files.
    Result<std::string> start(
        const TaskDelegationRequest& request,
        const std::shared_ptr<Orchestrator>& orchestrator);

    bool in_flight(const TaskDelegationRef& ref) const;

    // Reconciles active links and drains terminal runs. When db is supplied,
    // an untouched in_progress todo moves to needs_you for review; completed or
    // manually changed todos are never overwritten (compare-and-swap).
    std::vector<TaskDelegationOutcome> poll(
        const std::shared_ptr<Orchestrator>& orchestrator,
        WorkspaceDb* db = nullptr, const SessionStore* store = nullptr);

private:
    struct Active {
        TaskDelegationRef ref;
        std::string run_id;
        std::string gate_key;
    };

    mutable std::mutex mu_;
    std::map<std::string, Active> active_;
};

}  // namespace greencode
