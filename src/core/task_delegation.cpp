#include "greencode/core/task_delegation.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <utility>

#include "greencode/core/crypto.hpp"

namespace greencode {

namespace {

void append_key_part(std::string& out, std::string_view value) {
    out += std::to_string(value.size());
    out.push_back(':');
    out.append(value);
}

std::string make_delegation_run_id() {
    // Nanosecond prefix makes run_id a deterministic tie-breaker for attempts
    // created in the same orchestrator ms; random suffix prevents collisions.
    const auto ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream out;
    out << "task-" << std::dec << std::setw(19) << std::setfill('0') << ticks
        << "-" << crypto::random_hex(6);
    return out.str();
}

std::string delegation_title(std::string_view content) {
    constexpr size_t kMaxBytes = 96;
    if (content.size() <= kMaxBytes) return std::string(content);
    size_t cut = kMaxBytes;
    while (cut > 0 && (static_cast<unsigned char>(content[cut]) & 0xc0) == 0x80) --cut;
    std::string title(content.substr(0, cut));
    title += "…";
    return title;
}

struct AttemptGate {
    std::weak_ptr<Orchestrator> orchestrator;
    std::string run_id;
};

// Process-wide guard covering the interval before start_async's worker inserts
// the run into Orchestrator::runs_. A per-book set alone has a replacement-book
// TOCTOU in that interval. Weak references avoid keeping orchestrators alive.
std::mutex g_attempt_gate_mu;
std::map<std::string, AttemptGate> g_attempt_gates;

std::string attempt_gate_key(const TaskDelegationRef& ref) {
    return home_dir().lexically_normal().string() + "\n" + task_delegation_marker(ref);
}

// Caller holds g_attempt_gate_mu. Lock order everywhere is book -> gate ->
// orchestrator. Missing runs stay guarded while their orchestrator is alive:
// that is precisely the start_async registration window. Expired orchestrators
// have already joined their workers in ~Orchestrator and are safe to forget.
void sweep_attempt_gates_locked() {
    for (auto it = g_attempt_gates.begin(); it != g_attempt_gates.end();) {
        auto orchestrator = it->second.orchestrator.lock();
        if (!orchestrator) {
            it = g_attempt_gates.erase(it);
            continue;
        }
        auto run = orchestrator->get_run(it->second.run_id);
        if (run && !task_delegation_run_in_flight(*run)) {
            it = g_attempt_gates.erase(it);
        } else {
            ++it;
        }
    }
}

void erase_attempt_gate_locked(const std::string& key, const std::string& run_id) {
    auto it = g_attempt_gates.find(key);
    if (it != g_attempt_gates.end() && it->second.run_id == run_id) {
        g_attempt_gates.erase(it);
    }
}

}  // namespace

std::string task_delegation_key(const TaskDelegationRef& ref) {
    std::string key;
    append_key_part(key, ref.session_id);
    append_key_part(key, ref.todo_id);
    return key;
}

std::string task_delegation_marker(const TaskDelegationRef& ref) {
    // 96 bits is ample for a stable local marker. SHA-256 is stable across
    // processes, unlike std::hash; attempt run ids themselves are unique.
    return "delegate-" + crypto::sha256_hex(task_delegation_key(ref)).substr(0, 24);
}

OrchestrationPlan make_task_delegation_plan(const TaskDelegationRequest& request) {
    OrchestrationPlan plan;
    plan.id = make_delegation_run_id();
    plan.name = "Task: " + delegation_title(request.todo.content);
    plan.goal = request.todo.content;
    plan.repo_cwd = request.cwd;
    plan.isolation = request.isolation;
    plan.max_concurrency = 1;
    plan.auto_cleanup_worktrees = false;

    OrchestrationTaskSpec task;
    task.id = task_delegation_marker(request.ref);
    task.title = delegation_title(request.todo.content);
    task.role = "worker";
    task.model = request.model;
    task.backend = request.backend.empty() ? "native" : request.backend;
    task.mode = request.mode;
    task.prompt =
        "Complete the delegated task in the provided workspace. Make only the changes "
        "needed, run relevant verification, and report the result.\n\n{{goal}}";
    plan.tasks.push_back(std::move(task));
    return plan;
}

bool task_delegation_run_in_flight(const OrchestrationRun& run) {
    return run.status == TaskStatus::Pending || run.status == TaskStatus::Running;
}

std::optional<OrchestrationRun> find_task_delegation_run(
    const Orchestrator& orchestrator, const TaskDelegationRef& ref) {
    const std::string marker = task_delegation_marker(ref);
    std::optional<OrchestrationRun> latest;
    for (const auto& run : orchestrator.list_runs()) {
        const bool matches = std::any_of(run.tasks.begin(), run.tasks.end(),
            [&](const TaskRunState& task) { return task.id == marker; });
        if (!matches) continue;
        if (!latest || run.created_at > latest->created_at ||
            (run.created_at == latest->created_at && run.run_id > latest->run_id)) {
            latest = run;
        }
    }
    return latest;
}

std::optional<std::string> find_task_delegation_thread(
    const OrchestrationRun& run, const std::vector<SessionMeta>& metas) {
    // SessionMeta is persisted at turn start, before TaskRunState.session_id is
    // copied into the run at task completion, so prefer this live source.
    const SessionMeta* latest = nullptr;
    for (const auto& meta : metas) {
        if (!meta.orchestration_run_id || *meta.orchestration_run_id != run.run_id ||
            meta.id.empty()) {
            continue;
        }
        if (!latest || meta.updated > latest->updated) latest = &meta;
    }
    if (latest) return latest->id;

    // Custom executors may not write SessionMeta with orchestration_run_id.
    // Fall back to the settled task record; when metas were supplied, require
    // the thread to exist rather than linking to a deleted chat.
    for (const auto& task : run.tasks) {
        if (task.session_id.empty()) continue;
        if (metas.empty()) return task.session_id;
        for (const auto& meta : metas) {
            if (meta.id == task.session_id) return task.session_id;
        }
    }
    return std::nullopt;
}

std::optional<std::string> find_task_delegation_thread(
    const SessionStore& store, const Orchestrator& orchestrator,
    const TaskDelegationRef& ref) {
    auto run = find_task_delegation_run(orchestrator, ref);
    if (!run) return std::nullopt;
    auto metas = store.list_metas(true);
    if (!metas) {
        return find_task_delegation_thread(*run, std::vector<SessionMeta>{});
    }
    return find_task_delegation_thread(*run, metas.value());
}

Result<std::optional<std::string>> reconcile_task_delegation_link(
    WorkspaceDb& db, const SessionStore& store, const Orchestrator& orchestrator,
    const TaskDelegationRef& ref) {
    using LinkResult = Result<std::optional<std::string>>;
    auto thread_id = find_task_delegation_thread(store, orchestrator, ref);
    if (!thread_id) return LinkResult::success(std::nullopt);

    auto todos = db.load_todos(ref.session_id);
    if (!todos) return LinkResult::failure(todos.err);
    auto it = std::find_if(todos.value().begin(), todos.value().end(), [&](const TodoItem& item) {
        return item.id == ref.todo_id;
    });
    if (it == todos.value().end()) return LinkResult::success(std::nullopt);
    if (it->thread_id == *thread_id) {
        return LinkResult::success(std::optional<std::string>(*thread_id));
    }

    const std::string expected = it->thread_id;
    auto updated = db.update_todo_thread_id(
        ref.session_id, ref.todo_id, *thread_id, std::string_view(expected));
    if (!updated) return LinkResult::failure(updated.err);
    if (!updated.value()) {
        // Another writer changed or deleted the row after load_todos. Never
        // overwrite its newer link; the next refresh will read that state.
        return LinkResult::success(std::nullopt);
    }
    return LinkResult::success(std::optional<std::string>(*thread_id));
}

Result<std::string> TaskDelegationBook::start(
    const TaskDelegationRequest& request,
    const std::shared_ptr<Orchestrator>& orchestrator) {
    if (!orchestrator) return Result<std::string>::failure("orchestrator is unavailable");
    if (request.ref.session_id.empty() || request.ref.todo_id.empty()) {
        return Result<std::string>::failure("task delegation needs a session and todo id");
    }
    if (request.todo.id != request.ref.todo_id) {
        return Result<std::string>::failure("task delegation todo identity does not match");
    }
    if (request.todo.content.empty()) {
        return Result<std::string>::failure("cannot delegate an empty task");
    }

    const std::string key = task_delegation_key(request.ref);
    const std::string gate_key = attempt_gate_key(request.ref);
    auto plan = make_task_delegation_plan(request);
    const std::string run_id = plan.id;
    std::lock_guard<std::mutex> lock(mu_);
    if (active_.find(key) != active_.end()) {
        return Result<std::string>::failure("task delegation is already in flight");
    }

    std::lock_guard<std::mutex> gate_lock(g_attempt_gate_mu);
    sweep_attempt_gates_locked();
    if (g_attempt_gates.find(gate_key) != g_attempt_gates.end()) {
        // Includes a live orchestrator whose worker has not registered yet.
        return Result<std::string>::failure("task delegation is already in flight");
    }

    // Backstop for attempts created before this gate existed or by other code.
    const std::string marker = task_delegation_marker(request.ref);
    for (const auto& run : orchestrator->list_runs()) {
        const bool matches = std::any_of(run.tasks.begin(), run.tasks.end(),
            [&](const TaskRunState& task) { return task.id == marker; });
        if (matches && task_delegation_run_in_flight(run)) {
            return Result<std::string>::failure("task delegation is already in flight");
        }
    }
    if (orchestrator->get_run(run_id)) {
        return Result<std::string>::failure("generated run id collides with an existing run");
    }

    try {
        // Insert before start_async: this is the registration-TOCTOU closure.
        auto inserted = g_attempt_gates.emplace(
            gate_key, AttemptGate{orchestrator, run_id});
        if (!inserted.second) {
            return Result<std::string>::failure("task delegation is already in flight");
        }
        active_.emplace(key, Active{request.ref, run_id, gate_key});
        const std::string started = orchestrator->start_async(plan);
        if (started != run_id) {
            active_.erase(key);
            erase_attempt_gate_locked(gate_key, run_id);
            return Result<std::string>::failure("orchestrator returned an unexpected run id");
        }
    } catch (const std::exception& exception) {
        active_.erase(key);
        erase_attempt_gate_locked(gate_key, run_id);
        return Result<std::string>::failure(
            std::string("unable to start task delegation: ") + exception.what());
    } catch (...) {
        active_.erase(key);
        erase_attempt_gate_locked(gate_key, run_id);
        return Result<std::string>::failure("unable to start task delegation");
    }
    return Result<std::string>::success(run_id);
}

bool TaskDelegationBook::in_flight(const TaskDelegationRef& ref) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (active_.find(task_delegation_key(ref)) != active_.end()) return true;

    const std::string gate_key = attempt_gate_key(ref);
    std::lock_guard<std::mutex> gate_lock(g_attempt_gate_mu);
    auto it = g_attempt_gates.find(gate_key);
    if (it == g_attempt_gates.end()) return false;
    auto orchestrator = it->second.orchestrator.lock();
    if (!orchestrator) {
        g_attempt_gates.erase(it);
        return false;
    }
    auto run = orchestrator->get_run(it->second.run_id);
    if (run && !task_delegation_run_in_flight(*run)) {
        g_attempt_gates.erase(it);
        return false;
    }
    return true;  // active, or alive but not registered yet
}

std::vector<TaskDelegationOutcome> TaskDelegationBook::poll(
    const std::shared_ptr<Orchestrator>& orchestrator,
    WorkspaceDb* db, const SessionStore* store) {
    std::vector<TaskDelegationOutcome> outcomes;
    if (!orchestrator) return outcomes;
    std::lock_guard<std::mutex> lock(mu_);
    std::lock_guard<std::mutex> gate_lock(g_attempt_gate_mu);
    sweep_attempt_gates_locked();
    for (auto it = active_.begin(); it != active_.end();) {
        auto run = orchestrator->get_run(it->second.run_id);
        if (!run) {
            ++it;  // start_async's worker has not registered the initial run yet
            continue;
        }

        if (db && store) {
            // Best-effort link repair is retried on the next poll until the
            // child SessionMeta appears. Persistence errors stay visible in the
            // next direct reconciliation rather than breaking the run worker.
            (void)reconcile_task_delegation_link(*db, *store, *orchestrator, it->second.ref);
        }

        if (!task_delegation_run_in_flight(*run)) {
            if (db) {
                // Finished, failed, and cancelled delegations all need human
                // review. CAS prevents a terminal worker from overwriting a
                // status the user changed while the run was active.
                (void)db->update_todo_status(
                    it->second.ref.session_id, it->second.ref.todo_id, "needs_you",
                    std::string_view("in_progress"));
            }
            erase_attempt_gate_locked(it->second.gate_key, it->second.run_id);
            outcomes.push_back(TaskDelegationOutcome{it->second.ref, it->second.run_id, *run});
            it = active_.erase(it);
        } else {
            ++it;
        }
    }
    return outcomes;
}

}  // namespace greencode
