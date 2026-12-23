#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "greencode/core/config.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/types.hpp"

namespace greencode {

enum class IsolationMode : uint8_t {
    SharedCwd,
    PerTaskWorktree,
};

enum class TaskStatus : uint8_t {
    Pending,
    Running,
    Completed,
    Failed,
    Cancelled,
    Skipped,
};

const char* task_status_to_str(TaskStatus s);
TaskStatus task_status_from_str(std::string_view s);

struct OrchestrationTaskSpec {
    std::string id;
    std::string title;
    std::string role;    // "planner", "worker", "reviewer", "candidate", "synthesizer"
    std::string prompt;  // supports {{goal}} and {{steps.<id>.output}}
    std::string model;   // optional model override
    std::string backend; // optional harness override (e.g. "claude", "codex", "gemini", "native")
    PermissionMode mode = PermissionMode::Ask;
    std::vector<std::string> depends_on;
    int max_retries = 0;
    int timeout_sec = 0;  // 0 = no timeout
    std::string effort;   // optional reasoning effort override
};

struct OrchestrationPlan {
    std::string id;
    std::string name;
    std::string goal;
    std::filesystem::path repo_cwd;
    IsolationMode isolation = IsolationMode::PerTaskWorktree;
    size_t max_concurrency = 3;
    bool auto_cleanup_worktrees = false;
    std::vector<OrchestrationTaskSpec> tasks;

    // t3code / Synara preset: Planner -> Worker -> Reviewer sequential/DAG pipeline
    static OrchestrationPlan make_pipeline(
        std::filesystem::path repo_cwd,
        std::string goal,
        std::string planner_model = {},
        std::string worker_model = {},
        std::string reviewer_model = {},
        IsolationMode isolation = IsolationMode::PerTaskWorktree);

    static OrchestrationPlan make_pipeline_with_backends(
        std::filesystem::path repo_cwd,
        std::string goal,
        std::pair<std::string, std::string> planner_target,
        std::pair<std::string, std::string> worker_target,
        std::pair<std::string, std::string> reviewer_target,
        IsolationMode isolation = IsolationMode::PerTaskWorktree);

    // Synara multi-harness / multi-model parallel fan-out + optional synthesizer
    static OrchestrationPlan make_fanout(
        std::filesystem::path repo_cwd,
        std::string goal,
        std::vector<std::pair<std::string, std::string>> backend_models,
        IsolationMode isolation = IsolationMode::PerTaskWorktree,
        bool include_synthesizer = true,
        std::pair<std::string, std::string> synth_target = {});
};

struct TaskRunState {
    std::string id;
    std::string title;
    std::string role;
    std::string model;
    std::string backend;
    TaskStatus status = TaskStatus::Pending;
    std::string session_id;
    std::filesystem::path cwd;
    std::string branch;
    std::string output;
    std::string error;
    int attempts = 0;
    uint64_t started_at = 0;
    uint64_t finished_at = 0;

    Json to_json() const;
    static TaskRunState from_json(const Json& j);
};

struct OrchestrationRun {
    std::string run_id;
    std::string name;
    std::string goal;
    std::filesystem::path repo_cwd;
    TaskStatus status = TaskStatus::Pending;
    uint64_t created_at = 0;
    uint64_t finished_at = 0;
    std::vector<TaskRunState> tasks;

    Json to_json() const;
    static OrchestrationRun from_json(const Json& j);
};

// Multi-agent / multi-harness DAG orchestrator with optional git worktree isolation,
// bounded concurrency, template interpolation, retries, cancellation, and persistence.
class Orchestrator {
public:
    using TaskExecutor = std::function<Result<std::string>(
        const OrchestrationTaskSpec& spec,
        const std::filesystem::path& cwd,
        const std::string& resolved_prompt,
        const std::atomic<bool>& cancel_flag)>;

    using ProgressCallback = std::function<void(const OrchestrationRun&)>;

    Orchestrator(Config cfg,
                 std::shared_ptr<SessionStore> store,
                 TaskExecutor custom_executor = nullptr);
    ~Orchestrator();

    Orchestrator(const Orchestrator&) = delete;
    Orchestrator& operator=(const Orchestrator&) = delete;

    void set_progress_callback(ProgressCallback cb);
    void update_config(Config cfg);

    static Result<void> validate_plan(const OrchestrationPlan& plan);
    static std::string interpolate_prompt(
        std::string_view tmpl,
        std::string_view goal,
        const std::map<std::string, std::string>& outputs);

    Result<OrchestrationRun> run_sync(
        const OrchestrationPlan& plan,
        const std::atomic<bool>* external_cancel = nullptr);

    std::string start_async(const OrchestrationPlan& plan);
    std::optional<OrchestrationRun> get_run(std::string_view run_id) const;
    std::vector<OrchestrationRun> list_runs() const;
    void cancel_run(std::string_view run_id);
    bool remove_run(std::string_view run_id);
    size_t clear_finished_runs();
    Result<void> cleanup_run_worktrees(std::string_view run_id, bool force = true);
    void wait_all();

    static std::filesystem::path runs_dir();
    void load_persisted_runs();

private:
    struct ActiveJob {
        std::shared_ptr<std::atomic<bool>> cancel;
        std::thread worker;
    };

    mutable std::mutex mu_;
    Config cfg_;
    std::shared_ptr<SessionStore> store_;
    TaskExecutor executor_;
    ProgressCallback progress_cb_;
    std::unordered_map<std::string, OrchestrationRun> runs_;
    std::unordered_map<std::string, ActiveJob> jobs_;

    Result<std::string> run_default_task(
        const OrchestrationTaskSpec& spec,
        const std::filesystem::path& cwd,
        const std::string& resolved_prompt,
        const std::atomic<bool>& cancel_flag,
        std::string& out_session_id,
        const std::string& run_id,
        const std::function<void(const std::string&)>& on_session_created = {});

    void save_run_locked(const OrchestrationRun& run);
    void notify_progress(const OrchestrationRun& run);
};

}  // namespace greencode
