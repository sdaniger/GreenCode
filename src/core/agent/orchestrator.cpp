#include "greencode/core/orchestrator.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <queue>
#include <set>
#include <sstream>

#include "greencode/core/agent.hpp"
#include "greencode/core/git.hpp"

namespace greencode {

const char* task_status_to_str(TaskStatus s) {
    switch (s) {
        case TaskStatus::Pending: return "pending";
        case TaskStatus::Running: return "running";
        case TaskStatus::Completed: return "completed";
        case TaskStatus::Failed: return "failed";
        case TaskStatus::Cancelled: return "cancelled";
        case TaskStatus::Skipped: return "skipped";
    }
    return "pending";
}

TaskStatus task_status_from_str(std::string_view s) {
    if (s == "running") return TaskStatus::Running;
    if (s == "completed") return TaskStatus::Completed;
    if (s == "failed") return TaskStatus::Failed;
    if (s == "cancelled") return TaskStatus::Cancelled;
    if (s == "skipped") return TaskStatus::Skipped;
    return TaskStatus::Pending;
}

namespace {
constexpr size_t kMaxInterpolatedStepBytes = 24 * 1024;

std::string bound_step_output(std::string_view text, size_t max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    const size_t raw_head = max_bytes * 65 / 100;
    const size_t raw_tail = max_bytes > raw_head ? (max_bytes - raw_head) : 0;
    size_t head_end = raw_head;
    while (head_end > 0 && (static_cast<unsigned char>(text[head_end]) & 0xC0) == 0x80) --head_end;
    size_t tail_start = text.size() > raw_tail ? (text.size() - raw_tail) : text.size();
    while (tail_start < text.size() && (static_cast<unsigned char>(text[tail_start]) & 0xC0) == 0x80) ++tail_start;
    if (tail_start <= head_end) return std::string(text.substr(0, head_end));
    const size_t omitted = tail_start - head_end;
    std::string out;
    out.reserve(head_end + (text.size() - tail_start) + 96);
    out.append(text.substr(0, head_end));
    out += "\n\n... [" + std::to_string(omitted) + " bytes omitted from verbose output] ...\n\n";
    out.append(text.substr(tail_start));
    return out;
}

std::string make_orch_id(const char* prefix) {
    static std::atomic<uint64_t> seq{1};
    uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream oss;
    oss << prefix << "-" << std::hex << (unix_time_ms() & 0xFFFFFFull) << n;
    return oss.str();
}
}  // namespace

OrchestrationPlan OrchestrationPlan::make_pipeline(
    std::filesystem::path repo_cwd,
    std::string goal,
    std::string planner_model,
    std::string worker_model,
    std::string reviewer_model,
    IsolationMode isolation) {
    return make_pipeline_with_backends(
        std::move(repo_cwd),
        std::move(goal),
        {"native", std::move(planner_model)},
        {"native", std::move(worker_model)},
        {"native", std::move(reviewer_model)},
        isolation);
}

OrchestrationPlan OrchestrationPlan::make_pipeline_with_backends(
    std::filesystem::path repo_cwd,
    std::string goal,
    std::pair<std::string, std::string> planner_target,
    std::pair<std::string, std::string> worker_target,
    std::pair<std::string, std::string> reviewer_target,
    IsolationMode isolation) {
    OrchestrationPlan plan;
    plan.id = make_orch_id("orch");
    plan.name = "Planner → Worker → Reviewer";
    plan.goal = std::move(goal);
    plan.repo_cwd = std::move(repo_cwd);
    plan.isolation = isolation;
    plan.max_concurrency = 2;

    OrchestrationTaskSpec planner;
    planner.id = "plan";
    planner.title = "Architecture & Plan";
    planner.role = "planner";
    planner.backend = planner_target.first.empty() ? "native" : std::move(planner_target.first);
    planner.model = std::move(planner_target.second);
    planner.mode = PermissionMode::Plan;
    planner.prompt =
        "Create a concise, concrete implementation plan for the following goal:\n\n{{goal}}\n\n"
        "List exact files to inspect/modify, edge cases, and verification steps.";

    OrchestrationTaskSpec worker;
    worker.id = "implement";
    worker.title = "Implement Changes";
    worker.role = "worker";
    worker.backend = worker_target.first.empty() ? "native" : std::move(worker_target.first);
    worker.model = std::move(worker_target.second);
    worker.mode = PermissionMode::Full;
    worker.depends_on = {"plan"};
    worker.prompt =
        "Implement the goal following this plan:\n\n{{steps.plan.output}}\n\n"
        "Original goal:\n{{goal}}\n\nMake clean edits and run tests to verify.";

    OrchestrationTaskSpec reviewer;
    reviewer.id = "review";
    reviewer.title = "Code Review & Verification";
    reviewer.role = "reviewer";
    reviewer.backend = reviewer_target.first.empty() ? "native" : std::move(reviewer_target.first);
    reviewer.model = std::move(reviewer_target.second);
    reviewer.mode = PermissionMode::ReadOnly;
    reviewer.depends_on = {"implement"};
    reviewer.prompt =
        "Review the implementation for bugs, regressions, edge cases, and missing tests.\n\n"
        "Goal:\n{{goal}}\n\nWorker report:\n{{steps.implement.output}}";

    plan.tasks = {std::move(planner), std::move(worker), std::move(reviewer)};
    return plan;
}

OrchestrationPlan OrchestrationPlan::make_fanout(
    std::filesystem::path repo_cwd,
    std::string goal,
    std::vector<std::pair<std::string, std::string>> backend_models,
    IsolationMode isolation,
    bool include_synthesizer,
    std::pair<std::string, std::string> synth_target) {
    OrchestrationPlan plan;
    plan.id = make_orch_id("fanout");
    plan.name = "Multi-Agent Fan-Out";
    plan.goal = std::move(goal);
    plan.repo_cwd = std::move(repo_cwd);
    plan.isolation = isolation;
    plan.max_concurrency = std::max<size_t>(2, std::min<size_t>(4, backend_models.size()));

    std::vector<std::string> candidate_ids;
    std::ostringstream synth_prompt;
    synth_prompt << "Compare and synthesize the best solution from the parallel candidates below.\n\n"
                 << "Goal:\n{{goal}}\n\n";

    for (size_t i = 0; i < backend_models.size(); ++i) {
        const auto& [backend, model] = backend_models[i];
        OrchestrationTaskSpec t;
        t.id = "agent_" + std::to_string(i + 1);
        t.title = (backend.empty() ? "Agent " : (Config::harness_display_name(backend) + " ")) +
                  std::to_string(i + 1);
        t.role = "candidate";
        t.backend = backend;
        t.model = model;
        t.mode = PermissionMode::Full;
        t.prompt = "Solve the following goal independently in your workspace:\n\n{{goal}}";
        candidate_ids.push_back(t.id);
        synth_prompt << "### Candidate " << (i + 1) << " (" << t.title << ")\n"
                     << "{{steps." << t.id << ".output}}\n\n";
        plan.tasks.push_back(std::move(t));
    }

    if (include_synthesizer && !candidate_ids.empty()) {
        OrchestrationTaskSpec synth;
        synth.id = "synthesize";
        synth.title = "Compare & Synthesize";
        synth.role = "synthesizer";
        synth.backend = synth_target.first;
        synth.model = synth_target.second;
        synth.mode = PermissionMode::ReadOnly;
        synth.depends_on = candidate_ids;
        synth.prompt = synth_prompt.str();
        plan.tasks.push_back(std::move(synth));
    }
    return plan;
}

Json TaskRunState::to_json() const {
    Json j = Json::object();
    j["id"] = id;
    j["title"] = title;
    j["role"] = role;
    j["model"] = model;
    j["backend"] = backend;
    j["status"] = task_status_to_str(status);
    j["session_id"] = session_id;
    j["cwd"] = cwd.string();
    j["branch"] = branch;
    j["output"] = output;
    j["error"] = error;
    j["attempts"] = attempts;
    j["started_at"] = static_cast<int64_t>(started_at);
    j["finished_at"] = static_cast<int64_t>(finished_at);
    return j;
}

TaskRunState TaskRunState::from_json(const Json& j) {
    TaskRunState s;
    s.id = j.get_str("id");
    s.title = j.get_str("title");
    s.role = j.get_str("role");
    s.model = j.get_str("model");
    s.backend = j.get_str("backend");
    s.status = task_status_from_str(j.get_str("status", "pending"));
    s.session_id = j.get_str("session_id");
    s.cwd = j.get_str("cwd");
    s.branch = j.get_str("branch");
    s.output = j.get_str("output");
    s.error = j.get_str("error");
    s.attempts = static_cast<int>(j.get_int("attempts", 0));
    s.started_at = static_cast<uint64_t>(j.get_int("started_at", 0));
    s.finished_at = static_cast<uint64_t>(j.get_int("finished_at", 0));
    return s;
}

Json OrchestrationRun::to_json() const {
    Json j = Json::object();
    j["run_id"] = run_id;
    j["name"] = name;
    j["goal"] = goal;
    j["repo_cwd"] = repo_cwd.string();
    j["status"] = task_status_to_str(status);
    j["created_at"] = static_cast<int64_t>(created_at);
    j["finished_at"] = static_cast<int64_t>(finished_at);
    Json arr = Json::array();
    for (const auto& t : tasks) arr.push_back(t.to_json());
    j["tasks"] = std::move(arr);
    return j;
}

OrchestrationRun OrchestrationRun::from_json(const Json& j) {
    OrchestrationRun r;
    r.run_id = j.get_str("run_id");
    r.name = j.get_str("name");
    r.goal = j.get_str("goal");
    r.repo_cwd = j.get_str("repo_cwd");
    r.status = task_status_from_str(j.get_str("status", "pending"));
    r.created_at = static_cast<uint64_t>(j.get_int("created_at", 0));
    r.finished_at = static_cast<uint64_t>(j.get_int("finished_at", 0));
    if (j.contains("tasks") && j["tasks"].is_array()) {
        for (const auto& item : j["tasks"].as_array()) {
            r.tasks.push_back(TaskRunState::from_json(item));
        }
    }
    return r;
}

Orchestrator::Orchestrator(Config cfg,
                           std::shared_ptr<SessionStore> store,
                           TaskExecutor custom_executor)
    : cfg_(std::move(cfg)),
      store_(std::move(store)),
      executor_(std::move(custom_executor)) {}

Orchestrator::~Orchestrator() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& [id, job] : jobs_) {
            if (job.cancel) job.cancel->store(true, std::memory_order_release);
        }
    }
    wait_all();
}

void Orchestrator::set_progress_callback(ProgressCallback cb) {
    std::lock_guard<std::mutex> lock(mu_);
    progress_cb_ = std::move(cb);
}

void Orchestrator::update_config(Config cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = std::move(cfg);
}

std::filesystem::path Orchestrator::runs_dir() {
    return home_dir() / "orchestrations";
}

void Orchestrator::save_run_locked(const OrchestrationRun& run) {
    if (run.run_id.empty()) return;
    std::error_code ec;
    auto dir = runs_dir();
    std::filesystem::create_directories(dir, ec);
    auto target = dir / (run.run_id + ".json");
    auto tmp = dir / (run.run_id + ".json.tmp");
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    out << run.to_json().dump(2);
    out.flush();
    if (!out.good()) {
        std::filesystem::remove(tmp, ec);
        return;
    }
    out.close();
    std::filesystem::rename(tmp, target, ec);
}

void Orchestrator::load_persisted_runs() {
    std::error_code ec;
    auto dir = runs_dir();
    if (!std::filesystem::exists(dir, ec)) return;
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() != ".json") continue;
        std::ifstream in(entry.path());
        if (!in) continue;
        std::ostringstream ss;
        ss << in.rdbuf();
        auto parsed = Json::parse(ss.str());
        if (!parsed.has_value()) continue;
        OrchestrationRun r = OrchestrationRun::from_json(*parsed);
        if (!r.run_id.empty()) {
            // Any run left "running" from a prior process crash becomes "cancelled"
            if (r.status == TaskStatus::Running) r.status = TaskStatus::Cancelled;
            for (auto& t : r.tasks) {
                if (t.status == TaskStatus::Running) t.status = TaskStatus::Cancelled;
            }
            runs_[r.run_id] = std::move(r);
        }
    }
}

void Orchestrator::notify_progress(const OrchestrationRun& run) {
    ProgressCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cb = progress_cb_;
    }
    if (cb) cb(run);
}

Result<void> Orchestrator::validate_plan(const OrchestrationPlan& plan) {
    if (plan.tasks.empty()) {
        return Result<void>::failure("Orchestration plan has no tasks");
    }
    std::unordered_map<std::string, size_t> id_to_idx;
    for (size_t i = 0; i < plan.tasks.size(); ++i) {
        if (plan.tasks[i].id.empty()) {
            return Result<void>::failure("Orchestration task at index " + std::to_string(i) + " has empty id");
        }
        if (!id_to_idx.emplace(plan.tasks[i].id, i).second) {
            return Result<void>::failure("Duplicate orchestration task id: " + plan.tasks[i].id);
        }
    }
    // Kahn's topological cycle detection
    std::vector<size_t> indeg(plan.tasks.size(), 0);
    std::vector<std::vector<size_t>> adj(plan.tasks.size());
    for (size_t i = 0; i < plan.tasks.size(); ++i) {
        for (const auto& dep : plan.tasks[i].depends_on) {
            auto it = id_to_idx.find(dep);
            if (it == id_to_idx.end()) {
                return Result<void>::failure("Task '" + plan.tasks[i].id + "' depends on unknown task '" + dep + "'");
            }
            if (it->second == i) {
                return Result<void>::failure("Task '" + plan.tasks[i].id + "' depends on itself");
            }
            adj[it->second].push_back(i);
            indeg[i]++;
        }
    }
    std::queue<size_t> q;
    for (size_t i = 0; i < indeg.size(); ++i) {
        if (indeg[i] == 0) q.push(i);
    }
    size_t visited = 0;
    while (!q.empty()) {
        size_t u = q.front();
        q.pop();
        ++visited;
        for (size_t v : adj[u]) {
            if (--indeg[v] == 0) q.push(v);
        }
    }
    if (visited != plan.tasks.size()) {
        return Result<void>::failure("Orchestration plan contains a dependency cycle");
    }
    return Result<void>::success();
}

std::string Orchestrator::interpolate_prompt(
    std::string_view tmpl,
    std::string_view goal,
    const std::map<std::string, std::string>& outputs) {
    std::string out(tmpl);
    auto replace_all = [&](std::string_view needle, std::string_view repl) {
        size_t pos = 0;
        while ((pos = out.find(needle, pos)) != std::string::npos) {
            out.replace(pos, needle.size(), repl);
            pos += repl.size();
        }
    };
    replace_all("{{goal}}", goal);
    for (const auto& [step_id, val] : outputs) {
        replace_all("{{steps." + step_id + ".output}}", val);
    }
    return out;
}

Result<std::string> Orchestrator::run_default_task(
    const OrchestrationTaskSpec& spec,
    const std::filesystem::path& cwd,
    const std::string& resolved_prompt,
    const std::atomic<bool>& cancel_flag,
    std::string& out_session_id,
    const std::string& run_id,
    const std::function<void(const std::string&)>& on_session_created) {
    Config task_cfg;
    std::shared_ptr<SessionStore> store;
    {
        std::lock_guard<std::mutex> lock(mu_);
        task_cfg = cfg_;
        store = store_;
    }
    if (!store) store = std::make_shared<SessionStore>();
    std::string backend = spec.backend.empty() ? "native" : spec.backend;
    // An agent without a model runs its own default; task_cfg.model names a native one.
    std::string model = spec.model.empty() && backend == "native" ? task_cfg.model : spec.model;
    if (backend == "native" && !model.empty()) {
        if (auto bs = task_cfg.backend_spec(model)) {
            backend = bs->first;
            model = bs->second;
        }
    }
    if (backend == "native") task_cfg.model = model;
    if (!spec.effort.empty()) task_cfg.effort = spec.effort;
    task_cfg.mode = spec.mode;

    SessionMeta meta = SessionMeta::create_new(cwd, model, backend);
    meta.title = spec.title.empty() ? spec.id : spec.title;
    meta.mode = spec.mode;
    meta.orchestration_run_id = run_id;
    out_session_id = meta.id;
    if (on_session_created) on_session_created(out_session_id);

    AgentSession session(task_cfg, meta, store);
    auto started = session.send_prompt(resolved_prompt);
    if (!started) return Result<std::string>::failure(started.err);

    std::string final_text;
    std::string last_err;
    auto deadline = (spec.timeout_sec > 0)
        ? std::optional<std::chrono::steady_clock::time_point>(
              std::chrono::steady_clock::now() + std::chrono::seconds(spec.timeout_sec))
        : std::nullopt;

    while (session.is_running()) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            session.cancel();
            session.wait_idle();
            return Result<std::string>::failure("Cancelled");
        }
        if (deadline && std::chrono::steady_clock::now() >= *deadline) {
            session.cancel();
            session.wait_idle();
            return Result<std::string>::failure("Task timed out after " + std::to_string(spec.timeout_sec) + "s");
        }
        for (auto& ev : session.events().drain()) {
            if (ev.kind == Event::Kind::TextDelta) final_text += ev.text;
            else if (ev.kind == Event::Kind::Error) last_err = ev.text;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    session.wait_idle();
    for (auto& ev : session.events().drain()) {
        if (ev.kind == Event::Kind::TextDelta) final_text += ev.text;
        else if (ev.kind == Event::Kind::Error) last_err = ev.text;
    }
    if (!last_err.empty() && final_text.empty()) {
        return Result<std::string>::failure(last_err);
    }
    return Result<std::string>::success(std::move(final_text));
}

Result<OrchestrationRun> Orchestrator::run_sync(
    const OrchestrationPlan& plan,
    const std::atomic<bool>* external_cancel) {
    auto valid = validate_plan(plan);
    if (!valid) return Result<OrchestrationRun>::failure(valid.err);

    OrchestrationRun run;
    run.run_id = plan.id.empty() ? make_orch_id("orch") : plan.id;
    run.name = plan.name.empty() ? "Orchestration" : plan.name;
    run.goal = plan.goal;
    run.repo_cwd = plan.repo_cwd;
    run.status = TaskStatus::Running;
    run.created_at = unix_time_ms();

    std::unordered_map<std::string, size_t> id_to_idx;
    for (size_t i = 0; i < plan.tasks.size(); ++i) {
        const auto& spec = plan.tasks[i];
        TaskRunState st;
        st.id = spec.id;
        st.title = spec.title.empty() ? spec.id : spec.title;
        st.role = spec.role;
        st.model = spec.model;
        st.backend = spec.backend.empty() ? "native" : spec.backend;
        st.cwd = plan.repo_cwd;
        st.status = TaskStatus::Pending;
        id_to_idx[spec.id] = i;
        run.tasks.push_back(std::move(st));
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        runs_[run.run_id] = run;
        save_run_locked(run);
    }
    notify_progress(run);

    const bool use_worktrees = (plan.isolation == IsolationMode::PerTaskWorktree) &&
                               !plan.repo_cwd.empty() && git::is_repo(plan.repo_cwd);
    const size_t max_conc = std::max<size_t>(1, plan.max_concurrency);

    std::mutex sched_mu;
    std::condition_variable sched_cv;
    std::map<std::string, std::string> outputs;
    size_t active_workers = 0;
    std::vector<std::thread> worker_threads;
    std::vector<std::filesystem::path> created_worktrees;

    auto is_cancelled = [&]() -> bool {
        return external_cancel && external_cancel->load(std::memory_order_acquire);
    };

    auto update_shared_run = [&]() {
        OrchestrationRun snap;
        {
            std::lock_guard<std::mutex> sl(sched_mu);
            snap = run;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            runs_[snap.run_id] = snap;
            save_run_locked(snap);
        }
        notify_progress(snap);
    };

    for (;;) {
        std::vector<size_t> to_launch;
        bool all_done = true;

        {
            std::unique_lock<std::mutex> sl(sched_mu);
            for (size_t i = 0; i < plan.tasks.size(); ++i) {
                auto& ts = run.tasks[i];
                if (ts.status == TaskStatus::Running) {
                    all_done = false;
                    continue;
                }
                if (ts.status != TaskStatus::Pending) continue;

                if (is_cancelled()) {
                    ts.status = TaskStatus::Cancelled;
                    ts.finished_at = unix_time_ms();
                    continue;
                }

                // Check dependencies
                bool dep_failed = false;
                bool deps_ready = true;
                for (const auto& dep_id : plan.tasks[i].depends_on) {
                    const auto& dep_st = run.tasks[id_to_idx[dep_id]];
                    if (dep_st.status == TaskStatus::Failed ||
                        dep_st.status == TaskStatus::Cancelled ||
                        dep_st.status == TaskStatus::Skipped) {
                        dep_failed = true;
                        break;
                    }
                    if (dep_st.status != TaskStatus::Completed) {
                        deps_ready = false;
                    }
                }

                if (dep_failed) {
                    ts.status = TaskStatus::Skipped;
                    ts.error = "Skipped because an upstream dependency failed";
                    ts.finished_at = unix_time_ms();
                    continue;
                }

                all_done = false;
                if (deps_ready && active_workers + to_launch.size() < max_conc) {
                    ts.status = TaskStatus::Running;
                    ts.started_at = unix_time_ms();
                    to_launch.push_back(i);
                }
            }

            if (to_launch.empty()) {
                if (all_done && active_workers == 0) break;
                sched_cv.wait_for(sl, std::chrono::milliseconds(50));
                continue;
            }
            active_workers += to_launch.size();
        }

        update_shared_run();

        for (size_t idx : to_launch) {
            worker_threads.emplace_back([&, idx]() {
                const auto& spec = plan.tasks[idx];
                std::filesystem::path task_cwd = plan.repo_cwd;

                // Create isolated git worktree for mutating tasks; share a single upstream
                // worktree with downstream read-only/plan tasks so reviewers inspect real edits.
                const bool can_isolate_write =
                    (spec.mode != PermissionMode::ReadOnly && spec.mode != PermissionMode::Plan);
                if (use_worktrees && can_isolate_write) {
                    git::WorktreeCreateOptions wopts;
                    wopts.branch = "gc/" + run.run_id + "/" + spec.id;
                    wopts.base_ref = "HEAD";
                    auto wt = git::create_worktree_ex(plan.repo_cwd, wopts);
                    if (wt) {
                        task_cwd = wt.value().path;
                        std::lock_guard<std::mutex> sl(sched_mu);
                        run.tasks[idx].cwd = task_cwd;
                        run.tasks[idx].branch = wt.value().branch;
                        created_worktrees.push_back(task_cwd);
                    }
                } else if (use_worktrees && !can_isolate_write && !spec.depends_on.empty()) {
                    std::set<std::pair<std::filesystem::path, std::string>> upstream_wts;
                    {
                        std::lock_guard<std::mutex> sl(sched_mu);
                        for (const auto& dep_id : spec.depends_on) {
                            const auto dit = id_to_idx.find(dep_id);
                            if (dit == id_to_idx.end()) continue;
                            const auto& dep = run.tasks[dit->second];
                            if (!dep.branch.empty() && !dep.cwd.empty() && dep.cwd != plan.repo_cwd) {
                                upstream_wts.emplace(dep.cwd, dep.branch);
                            }
                        }
                        if (upstream_wts.size() == 1) {
                            const auto& [wt_cwd, wt_branch] = *upstream_wts.begin();
                            task_cwd = wt_cwd;
                            run.tasks[idx].cwd = wt_cwd;
                            run.tasks[idx].branch = wt_branch;
                        }
                    }
                }

                std::map<std::string, std::string> outs_copy;
                std::string candidate_ws_note;
                {
                    std::lock_guard<std::mutex> sl(sched_mu);
                    for (const auto& [step_id, val] : outputs) {
                        outs_copy.emplace(step_id, bound_step_output(val, kMaxInterpolatedStepBytes));
                    }
                    if (spec.role == "synthesizer" && !spec.depends_on.empty()) {
                        std::ostringstream ws;
                        for (const auto& dep_id : spec.depends_on) {
                            const auto dit = id_to_idx.find(dep_id);
                            if (dit == id_to_idx.end()) continue;
                            const auto& dep = run.tasks[dit->second];
                            if (!dep.branch.empty() && !dep.cwd.empty() && dep.cwd != plan.repo_cwd) {
                                ws << "- " << dep.title << ": branch `" << dep.branch
                                   << "` at `" << dep.cwd.string() << "`\n";
                            }
                        }
                        const std::string built = ws.str();
                        if (!built.empty()) {
                            candidate_ws_note = "\n\nCandidate workspaces:\n" + built;
                        }
                    }
                }
                std::string resolved_prompt = interpolate_prompt(spec.prompt, plan.goal, outs_copy);
                if (!candidate_ws_note.empty()) resolved_prompt += candidate_ws_note;

                std::atomic<bool> local_cancel{false};
                const std::atomic<bool>& cflag = external_cancel ? *external_cancel : local_cancel;

                Result<std::string> res = Result<std::string>::failure("not executed");
                std::string sess_id;
                int attempts = 0;
                const int max_attempts = 1 + std::max(0, spec.max_retries);
                for (; attempts < max_attempts; ++attempts) {
                    if (cflag.load(std::memory_order_acquire)) {
                        res = Result<std::string>::failure("Cancelled");
                        break;
                    }
                    if (executor_) {
                        res = executor_(spec, task_cwd, resolved_prompt, cflag);
                    } else {
                        res = run_default_task(
                            spec, task_cwd, resolved_prompt, cflag, sess_id, run.run_id,
                            [&](const std::string& sid) {
                                {
                                    std::lock_guard<std::mutex> sl(sched_mu);
                                    run.tasks[idx].session_id = sid;
                                }
                                update_shared_run();
                            });
                    }
                    if (res.ok) break;
                }

                {
                    std::lock_guard<std::mutex> sl(sched_mu);
                    auto& ts = run.tasks[idx];
                    ts.attempts = attempts + (res.ok ? 1 : 0);
                    ts.session_id = sess_id;
                    ts.finished_at = unix_time_ms();
                    if (cflag.load(std::memory_order_acquire)) {
                        ts.status = TaskStatus::Cancelled;
                        ts.error = "Cancelled";
                    } else if (res.ok) {
                        ts.status = TaskStatus::Completed;
                        ts.output = res.value();
                        outputs[spec.id] = ts.output;
                    } else {
                        ts.status = TaskStatus::Failed;
                        ts.error = res.err;
                    }
                    --active_workers;
                }
                update_shared_run();
                sched_cv.notify_all();
            });
        }
    }

    for (auto& th : worker_threads) {
        if (th.joinable()) th.join();
    }

    if (plan.auto_cleanup_worktrees && !created_worktrees.empty()) {
        std::set<std::filesystem::path> unique_wts(created_worktrees.begin(), created_worktrees.end());
        for (const auto& wt_path : unique_wts) {
            std::error_code ec;
            if (std::filesystem::exists(wt_path, ec)) {
                (void)git::remove_worktree(plan.repo_cwd, wt_path, true);
            }
        }
        (void)git::prune_worktrees(plan.repo_cwd);
    }

    // Finalize overall run status
    bool any_failed = false;
    bool any_cancelled = false;
    for (const auto& t : run.tasks) {
        if (t.status == TaskStatus::Failed) any_failed = true;
        else if (t.status == TaskStatus::Cancelled) any_cancelled = true;
    }
    if (any_cancelled) run.status = TaskStatus::Cancelled;
    else if (any_failed) run.status = TaskStatus::Failed;
    else run.status = TaskStatus::Completed;
    run.finished_at = unix_time_ms();

    {
        std::lock_guard<std::mutex> lock(mu_);
        runs_[run.run_id] = run;
        save_run_locked(run);
    }
    notify_progress(run);

    return Result<OrchestrationRun>::success(std::move(run));
}

std::string Orchestrator::start_async(const OrchestrationPlan& plan) {
    OrchestrationPlan copy = plan;
    if (copy.id.empty()) copy.id = make_orch_id("orch");
    std::string run_id = copy.id;

    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lock(mu_);
    ActiveJob job;
    job.cancel = cancel_flag;
    job.worker = std::thread([this, copy = std::move(copy), cancel_flag]() {
        (void)run_sync(copy, cancel_flag.get());
    });
    jobs_[run_id] = std::move(job);
    return run_id;
}

std::optional<OrchestrationRun> Orchestrator::get_run(std::string_view run_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runs_.find(std::string(run_id));
    if (it == runs_.end()) return std::nullopt;
    return it->second;
}

std::vector<OrchestrationRun> Orchestrator::list_runs() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<OrchestrationRun> out;
    out.reserve(runs_.size());
    for (const auto& [id, r] : runs_) out.push_back(r);
    std::sort(out.begin(), out.end(), [](const OrchestrationRun& a, const OrchestrationRun& b) {
        return a.created_at > b.created_at;
    });
    return out;
}

void Orchestrator::cancel_run(std::string_view run_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = jobs_.find(std::string(run_id));
    if (it != jobs_.end() && it->second.cancel) {
        it->second.cancel->store(true, std::memory_order_release);
    }
}

bool Orchestrator::remove_run(std::string_view run_id) {
    const std::string key(run_id);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = runs_.find(key);
    if (it == runs_.end() || it->second.status == TaskStatus::Running) return false;
    runs_.erase(it);
    std::error_code ec;
    std::filesystem::remove(runs_dir() / (key + ".json"), ec);
    return true;
}

size_t Orchestrator::clear_finished_runs() {
    std::lock_guard<std::mutex> lock(mu_);
    size_t removed = 0;
    std::error_code ec;
    for (auto it = runs_.begin(); it != runs_.end();) {
        if (it->second.status == TaskStatus::Running) {
            ++it;
            continue;
        }
        std::filesystem::remove(runs_dir() / (it->first + ".json"), ec);
        it = runs_.erase(it);
        ++removed;
    }
    return removed;
}

Result<void> Orchestrator::cleanup_run_worktrees(std::string_view run_id, bool force) {
    std::optional<OrchestrationRun> run = get_run(run_id);
    if (!run) return Result<void>::failure("Orchestration run not found");
    std::set<std::filesystem::path> seen;
    std::string last_err;
    for (const auto& t : run->tasks) {
        if (!t.branch.empty() && !t.cwd.empty() && t.cwd != run->repo_cwd) {
            if (!seen.insert(t.cwd).second) continue;
            std::error_code ec;
            if (!std::filesystem::exists(t.cwd, ec)) continue;
            auto r = git::remove_worktree(run->repo_cwd, t.cwd, force);
            if (!r) last_err = r.err;
        }
    }
    (void)git::prune_worktrees(run->repo_cwd);
    if (!last_err.empty()) return Result<void>::failure(last_err);
    return Result<void>::success();
}

void Orchestrator::wait_all() {
    std::unordered_map<std::string, ActiveJob> to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        to_join.swap(jobs_);
    }
    for (auto& [id, job] : to_join) {
        if (job.worker.joinable()) job.worker.join();
    }
}

}  // namespace greencode
