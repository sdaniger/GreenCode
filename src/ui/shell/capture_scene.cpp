// Fixed content for scripts/ui_capture.sh. Nothing here runs in normal use:
// main() calls it only while GREENCODE_DUMP_FRAME is set, and it refuses to
// touch anything unless GREENCODE_HOME points at a throwaway directory.
#include <cstdlib>
#include <fstream>
#include <stdexcept>

#include "greencode/core/orchestrator.hpp"
#include "internal.hpp"

namespace greencode::ui {
namespace {

SessionMeta scene_thread(AppState& st, const char* id, const char* title, const char* backend,
                         const char* model, uint64_t minutes_ago, bool unread = false) {
    SessionMeta m = SessionMeta::create_new(st.active_cwd, model, backend);
    m.id = id;
    m.title = title;
    m.updated = unix_time_ms() - minutes_ago * 60000ull;
    m.created = m.updated;
    m.unread = unread;
    if (auto saved = st.store->save_meta(m); !saved.ok) throw std::runtime_error(saved.err);
    return m;
}

WorkLogEntry scene_agent(const char* id, const char* role, const char* backend, const char* status,
                         uint64_t seconds, bool running) {
    WorkLogEntry e;
    e.id = id;
    e.tool_name = "subagent";
    e.is_subagent = true;
    e.subagent_role = role;
    e.subagent_backend = backend;
    e.subagent_status_line = running ? status : "";
    e.summary = status;
    e.running = running;
    e.finished_ms = unix_time_ms();
    e.started_ms = e.finished_ms - seconds * 1000ull;
    return e;
}

}  // namespace

void load_capture_scene(AppState& st, std::string_view scene) {
    const char* home = std::getenv("GREENCODE_HOME");
    if (!home || !*home) throw std::runtime_error("capture scenes need an isolated GREENCODE_HOME");

    scene_thread(st, "scene-main", "Make session restore reliable", "claude", "claude-opus-5-6", 1);
    scene_thread(st, "scene-run", "Speed up search", "codex", "gpt-6.1", 12);
    scene_thread(st, "scene-review", "Tidy the settings screen", "opencode", "", 25, true);
    scene_thread(st, "scene-csv", "CSV export", "claude", "claude-opus-5-6", 95, true);
    scene_thread(st, "scene-deps", "Update dependencies", "codex", "gpt-6.1", 1500);
    scene_thread(st, "scene-linux", "Fix the Linux build", "claude", "claude-opus-5-6", 2900);
    st.reload_sessions();
    if (scene == "orchestration") {
        auto add_backend = [&](const char* name, ExternalProtocol proto,
                               std::initializer_list<const char*> models) {
            BackendCfg b;
            b.name = name;
            b.available = true;
            b.enabled = true;
            b.protocol = proto;
            st.cfg.backends.push_back(b);
            auto& dm = st.cfg.discovered_backend_models[name];
            for (const char* m : models) dm.emplace_back(m);
        };
        st.cfg.backends.clear();
        add_backend("claude", ExternalProtocol::CliStream,
                    {"claude-opus-5-6", "claude-sonnet-5-5", "claude-haiku-5-5"});
        add_backend("codex", ExternalProtocol::CliStream, {"gpt-5.4", "gpt-5.4-mini"});
        add_backend("antigravity", ExternalProtocol::Acp, {"gemini-4-neon"});
        add_backend("vibe", ExternalProtocol::Acp, {"devstral-2"});
        st.cfg.new_thread_model = "claude/claude-opus-5-6";
        st.cfg.subagent_models["task"] = "claude/claude-haiku-5-5";
        st.cfg.subagent_models["reviewer"] = "codex/gpt-5.4";

        const uint64_t now = unix_time_ms();
        auto write_demo_run = [&](const OrchestrationRun& run) {
            std::error_code ec;
            auto dir = Orchestrator::runs_dir();
            std::filesystem::create_directories(dir, ec);
            std::ofstream out(dir / (run.run_id + ".json"), std::ios::trunc);
            out << run.to_json().dump(2);
        };
        {
            OrchestrationRun r1;
            r1.run_id = "orch-demo1";
            r1.name = "Planner → Worker → Reviewer";
            r1.goal = "Fix session restore atomic rename and add regression tests";
            r1.repo_cwd = st.active_cwd;
            r1.status = TaskStatus::Completed;
            r1.created_at = now - 8 * 60000ull;
            r1.finished_at = now - 6 * 60000ull;
            TaskRunState t1;
            t1.id = "plan"; t1.title = "Architecture & Plan"; t1.role = "planner";
            t1.backend = "claude"; t1.model = "claude-opus-5-6";
            t1.status = TaskStatus::Completed; t1.cwd = st.active_cwd;
            t1.started_at = r1.created_at; t1.finished_at = t1.started_at + 18000ull;
            t1.output = "1. Write session JSON to .tmp\n2. Flush and rename atomically";
            TaskRunState t2;
            t2.id = "implement"; t2.title = "Implement Changes"; t2.role = "worker";
            t2.backend = "claude"; t2.model = "claude-haiku-5-5";
            t2.status = TaskStatus::Completed; t2.cwd = st.active_cwd / ".worktrees/orch-demo1";
            t2.branch = "gc/orch-demo1/implement";
            t2.started_at = t1.finished_at; t2.finished_at = t2.started_at + 42000ull;
            t2.output = "Updated save() to use temp file + rename and added 3 regression tests.";
            TaskRunState t3;
            t3.id = "review"; t3.title = "Code Review & Verification"; t3.role = "reviewer";
            t3.backend = "codex"; t3.model = "gpt-5.4";
            t3.status = TaskStatus::Completed; t3.cwd = t2.cwd; t3.branch = t2.branch;
            t3.started_at = t2.finished_at; t3.finished_at = t3.started_at + 15000ull;
            t3.output = "Reviewed diff inside worker worktree. All tests pass; no regressions found.";
            r1.tasks = {t1, t2, t3};
            write_demo_run(r1);
        }
        {
            OrchestrationRun r2;
            r2.run_id = "orch-demo2";
            r2.name = "Planner → Worker → Reviewer";
            r2.goal = "Migrate workflow scheduler to SQLite";
            r2.repo_cwd = st.active_cwd;
            r2.status = TaskStatus::Failed;
            r2.created_at = now - 3 * 3600000ull;
            r2.finished_at = r2.created_at + 4000ull;
            TaskRunState t1;
            t1.id = "plan"; t1.title = "Architecture & Plan"; t1.role = "planner";
            t1.backend = "native"; t1.model = "mistral/mistral-5-0-flash";
            t1.status = TaskStatus::Failed; t1.cwd = st.active_cwd;
            t1.started_at = r2.created_at; t1.finished_at = r2.finished_at;
            t1.error = "Mistral API key not configured (set MISTRAL_API_KEY or configure auth)";
            TaskRunState t2;
            t2.id = "implement"; t2.title = "Implement Changes"; t2.role = "worker";
            t2.backend = "claude"; t2.model = "claude-haiku-5-5";
            t2.status = TaskStatus::Skipped; t2.cwd = st.active_cwd;
            TaskRunState t3;
            t3.id = "review"; t3.title = "Code Review & Verification"; t3.role = "reviewer";
            t3.backend = "codex"; t3.model = "gpt-5.4";
            t3.status = TaskStatus::Skipped; t3.cwd = st.active_cwd;
            r2.tasks = {t1, t2, t3};
            write_demo_run(r2);
        }
        {
            OrchestrationRun r3;
            r3.run_id = "fanout-demo3";
            r3.name = "Multi-Agent Fan-Out";
            r3.goal = "Compare Metal blur shader approaches";
            r3.repo_cwd = st.active_cwd;
            r3.status = TaskStatus::Completed;
            r3.created_at = now - 26 * 3600000ull;
            r3.finished_at = r3.created_at + 64000ull;
            TaskRunState c1;
            c1.id = "agent_1"; c1.title = "Claude 1"; c1.role = "candidate";
            c1.backend = "claude"; c1.model = "claude-opus-5-6";
            c1.status = TaskStatus::Completed; c1.cwd = st.active_cwd;
            c1.started_at = r3.created_at; c1.finished_at = r3.created_at + 31000ull;
            TaskRunState c2;
            c2.id = "agent_2"; c2.title = "Codex 2"; c2.role = "candidate";
            c2.backend = "codex"; c2.model = "gpt-5.4";
            c2.status = TaskStatus::Completed; c2.cwd = st.active_cwd;
            c2.started_at = r3.created_at; c2.finished_at = r3.created_at + 28000ull;
            TaskRunState c3;
            c3.id = "agent_3"; c3.title = "Antigravity 3"; c3.role = "candidate";
            c3.backend = "antigravity"; c3.model = "gemini-4-neon";
            c3.status = TaskStatus::Completed; c3.cwd = st.active_cwd;
            c3.started_at = r3.created_at; c3.finished_at = r3.created_at + 22000ull;
            TaskRunState syn;
            syn.id = "synthesize"; syn.title = "Compare & Synthesize"; syn.role = "synthesizer";
            syn.backend = "claude"; syn.model = "claude-opus-5-6";
            syn.status = TaskStatus::Completed; syn.cwd = st.active_cwd;
            syn.started_at = r3.created_at + 32000ull; syn.finished_at = r3.finished_at;
            r3.tasks = {c1, c2, c3, syn};
            write_demo_run(r3);
        }
        st.orchestrator.reset();
        (void)st.ensure_orchestrator();
        st.route = RouteKind::Workflows;
        return;
    }
    if (scene == "settings-general" || scene == "settings-providers" ||
        scene == "settings-models" || scene == "settings-permissions" ||
        scene == "settings-appearance") {
        auto add_backend = [&](const char* name, ExternalProtocol proto,
                               std::initializer_list<const char*> models) {
            BackendCfg b;
            b.name = name;
            b.available = true;
            b.enabled = true;
            b.protocol = proto;
            st.cfg.backends.push_back(b);
            auto& dm = st.cfg.discovered_backend_models[name];
            for (const char* m : models) dm.emplace_back(m);
        };
        st.cfg.backends.clear();
        add_backend("claude", ExternalProtocol::CliStream,
                    {"claude-opus-5-6", "claude-sonnet-5-5", "claude-haiku-5-5"});
        add_backend("codex", ExternalProtocol::CliStream, {"gpt-5.4", "gpt-5.4-mini"});
        add_backend("antigravity", ExternalProtocol::Acp, {"claude-sonnet-5-5", "gemini-4-neon"});
        st.cfg.new_thread_model = "claude/claude-opus-5-6";
        st.cfg.orchestration = true;
        st.cfg.subagent_models["task"] = "antigravity/claude-sonnet-5-5";
        st.cfg.favorite_models = {"claude/claude-opus-5-6", "codex/gpt-5.4"};
        st.route = RouteKind::Settings;
        if (scene == "settings-providers") st.settings_tab = SettingsTab::Providers;
        else if (scene == "settings-models") st.settings_tab = SettingsTab::Models;
        else if (scene == "settings-permissions") st.settings_tab = SettingsTab::Permissions;
        else if (scene == "settings-appearance") st.settings_tab = SettingsTab::Appearance;
        else st.settings_tab = SettingsTab::General;
        return;
    }
    if (scene == "new") return;

    for (const char* id : {"scene-run", "scene-review", "scene-main"}) st.open_thread(id);
    auto running = std::make_shared<ThreadRuntime>();
    running->session_id = "scene-run";
    running->running = true;
    st.runtimes["scene-run"] = running;

    auto rt = st.active_runtime();
    if (!rt) throw std::runtime_error("capture thread did not open");
    TranscriptTurn ask;
    ask.text = "Threads sometimes vanish after a restart. Fix the cause and add a test.";
    TranscriptTurn reply;
    reply.kind = TranscriptTurn::Kind::Assistant;
    reply.text =
        "Quitting in the middle of a save left a half-written file behind. The store now writes "
        "to a temporary file and swaps it in with `rename`, so a restart always finds the last "
        "complete version.\n\nThree checks cover it:\n\n- a save interrupted before the swap\n"
        "- a full disk\n- files written by older versions";
    reply.duration_ms = 252000;
    reply.edited_files = {{"src/core/session.cpp", 38, 14, ""},
                          {"src/ui/shell/app_state.cpp", 9, 7, ""},
                          {"tests/session_tests.cpp", 45, 0, ""}};
    if (scene == "review" || scene == "edit") {
        rt->turns = {ask, reply};
        if (scene == "review") st.open_review("src/core/session.cpp");
        else st.open_preview_file(st.active_cwd / "src/core/session.cpp");
        return;
    }
    if (scene == "done" || scene == "failed") {
        rt->turns = {ask, reply};
        // Narrow captures keep the pane closed, as the app itself would.
        const char* width = std::getenv("GREENCODE_CAPTURE_WIDTH");
        if (!width || std::atof(width) >= 1240.0) st.open_right_tab(RightTab::Plan);
        if (scene == "failed") {
            TranscriptTurn broken;
            broken.kind = TranscriptTurn::Kind::Assistant;
            broken.text = "Running the full test suite before the commit.";
            broken.error = "Connection to the model was lost after 3 attempts\nHTTP 529: overloaded";
            rt->turns.push_back(ask);
            rt->turns.push_back(broken);
            for (auto& m : st.sessions) {
                if (m.id == "scene-main") m.failed = true;
                if (m.id == "scene-csv") m.failed = true;  // unread, so listed on top
            }
            st.push_toast(thread_state_label(st, ThreadState::Review), "Tidy the settings screen");
            st.toasts.back().state = ThreadState::Review;
        }
        return;
    }
    if (scene == "prose") {  // every kind of Markdown, and a sent message long enough to fold
        TranscriptTurn longer = ask;
        longer.timestamp_ms = unix_time_ms();
        longer.text = "Compare the two formats for me:\n\n1. what `load()` does with **old files**\n2. what it costs\n\n"
                      "```json\n{\"version\": 3, \"threads\": []}\n```\n";
        for (int i = 1; i <= 12; ++i) longer.text += "\nline " + std::to_string(i) + " of the log I pasted";
        TranscriptTurn answer;
        answer.kind = TranscriptTurn::Kind::Assistant;
        answer.timestamp_ms = unix_time_ms();
        answer.text =
            "# Saving threads\n\nThe store writes to a *temporary* file and swaps it in with `rename()`. See "
            "[the manual](https://example.invalid/rename) for the **guarantees** \xF0\x9F\x8E\x89\n\n"
            "## What changed\n### Reading\n\n- Old files load as before\n- New files carry a version\n  - checked first\n"
            "    - refused when newer\n- [x] Tested on a full disk\n\n1. Write\n2. Sync\n3. Swap\n\n"
            "> A crash at any point leaves the last complete file in place, and the next start finds it there.\n\n"
            "| Format | Size | Load | Notes |\n|---|---:|---:|---|\n| JSON | 48.2 | 12.0 | readable, slow with many threads |\n"
            "| Binary | 9.6 | 1.4 | needs a tool to read |\n\n"
            "```cpp\n// Writes the thread list for the next launch.\nbool SessionStore::save(const Snapshot& snapshot) {\n"
            "    const auto next = path_.string() + \".tmp\";  // stays beside the real file so that the rename never crosses a volume\n"
            "    return write_all(next, snapshot.to_json()) && std::rename(next.c_str(), path_.c_str()) == 0;\n}\n```\n\n---\n\n"
            "#### \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\n\n"
            "\xE4\xBF\x9D\xE5\xAD\x98\xE3\x81\xAF **\xE4\xB8\x80\xE6\x99\x82\xE3\x83\x95\xE3\x82\xA1\xE3\x82\xA4\xE3\x83\xAB** "
            "\xE3\x81\xAB\xE6\x9B\xB8\xE3\x81\x84\xE3\x81\xA6\xE3\x81\x8B\xE3\x82\x89 `rename` \xE3\x81\xA7\xE5\x85\xA5\xE3\x82\x8C\xE6\x9B\xBF\xE3\x81\x88\xE3\x81\xBE\xE3\x81\x99\xE3\x80\x82";
        rt->turns = {ask, reply, longer, answer};
        return;
    }
    if (scene == "tools" || scene == "sent" || scene == "worked") {  // running, just sent, finished and opened
        rt->turns = {ask, reply, ask};
        rt->running = true;
        if (scene == "sent") return;
        auto call = [](const char* id, const char* tool, const char* what, bool run = false, bool bad = false) {
            WorkLogEntry e;
            e.id = id;
            e.tool_name = tool;
            e.summary = what;
            e.running = run;
            e.is_error = bad;
            if (!run) e.output = "ok";
            e.started_ms = unix_time_ms() - 19000;
            return e;
        };
        TranscriptTurn busy;
        busy.kind = TranscriptTurn::Kind::Assistant;
        WorkLogEntry note = call("n1", "", "I found where the file is written. Next I will reproduce the crash.");
        note.note = true;
        WorkLogEntry thought = call("n2", "", "The save is not atomic: a crash between open and close leaves half a file.");
        thought.note = thought.thinking = true;
        WorkLogEntry steps = call("p1", "Plan", "");
        steps.output = "[x] Find the cause\n[~] Fix the save path so that an interrupted write can never replace the last complete file\n[ ] Add a test";
        busy.work_logs = {call("t1", "read", "src/core/session.cpp"), thought, steps, note,
                          call("t2", "grep", "save("), call("t3", "read", "src/core/session.hpp"),
                          call("t4", "bash", "make check", false, true),
                          call("t5", "bash", "ctest --test-dir build", true)};
        if (scene == "worked") {
            busy.work_logs.back().running = false;
            busy.work_logs_expanded = true;
            busy.duration_ms = 171000;
            busy.text = "Saves are atomic now.";
            rt->running = false;
        }
        rt->turns.push_back(busy);
        return;
    }
    if (scene == "antigravity" || scene == "antigravity_done") {
        // Real Antigravity shape: English thinking interleaved with normalized tools,
        // Japanese narration, Plan card from update_steps, and Edited files card when settled.
        SessionMeta agy = SessionMeta::create_new(st.active_cwd, "gemini-4-neon", "antigravity");
        agy.id = "scene-agy";
        agy.title = "Fix atomic session save";
        agy.updated = unix_time_ms() - 60000ull;
        agy.created = agy.updated;
        if (auto saved = st.store->save_meta(agy); !saved.ok) throw std::runtime_error(saved.err);
        st.reload_sessions();
        st.open_thread("scene-agy");
        rt = st.active_runtime();
        if (!rt) throw std::runtime_error("capture antigravity thread did not open");
        st.active_backend = "antigravity";
        TranscriptTurn ja_ask;
        ja_ask.kind = TranscriptTurn::Kind::User;
        ja_ask.text = "保存処理が途中で壊れないように直して";
        rt->turns = {ja_ask};
        auto call = [](const char* id, const char* tool, const char* what, bool run = false, bool bad = false) {
            WorkLogEntry e;
            e.id = id;
            e.tool_name = tool;
            e.summary = what;
            e.running = run;
            e.is_error = bad;
            if (!run) e.output = "ok";
            e.started_ms = unix_time_ms() - 24000;
            return e;
        };
        TranscriptTurn busy;
        busy.kind = TranscriptTurn::Kind::Assistant;
        WorkLogEntry th1 = call("th1", "", "Inspecting session storage implementation before making any edits. Direct writes risk truncation on crash.");
        th1.note = th1.thinking = true;
        WorkLogEntry th2 = call("th2", "", "Applying atomic write via temporary file and rename, then verifying with unit tests.");
        th2.note = th2.thinking = true;
        WorkLogEntry ja_note = call("n1", "", "原因を確認しました。一時ファイル経由の書き込みに直します。");
        ja_note.note = true;
        WorkLogEntry steps = call("p1", "Plan", "");
        steps.output = "[x] 保存処理の調査\n[~] 一時ファイル経由に修正\n[ ] テストを追加して確認";
        busy.work_logs = {
            call("t1", "read", "src/core/session.cpp"),
            th1,
            call("t2", "bash", "git status -s"),
            call("t3", "edit_file", "src/core/session.cpp"),
            call("t4", "web_search", "POSIX atomic rename fsync"),
            call("t5", "mcp__notion__search", "session notes"),
            th2,
            steps,
            ja_note,
            call("t6", "read", "tests/session_tests.cpp"),
            call("t7", "bash", "ctest --test-dir build/debug", true),
        };
        if (scene == "antigravity") {
            rt->running = true;
        } else {
            busy.work_logs.back().running = false;
            busy.work_logs_expanded = true;
            busy.duration_ms = 42000;
            busy.text = "保存処理を安全な書き込み（一時ファイル → `rename`）に修正しました。テストも全件通過しています。";
            TurnFileEdit f1;
            f1.path = "src/core/session.cpp";
            f1.additions = 8;
            f1.deletions = 2;
            TurnFileEdit f2;
            f2.path = "tests/session_tests.cpp";
            f2.additions = 14;
            f2.deletions = 0;
            busy.edited_files = {f1, f2};
            rt->running = false;
        }
        rt->turns.push_back(busy);
        return;
    }
    // "working": an approval is pending while two of three helpers still run.
    TranscriptTurn live;
    live.kind = TranscriptTurn::Kind::Assistant;
    live.text = "The save path can leave a half-written file. I split the fix into three parts.";
    live.work_logs = {
        scene_agent("a1", "Fix the save path", "claude", "Saves now go through a temporary file", 112, false),
        scene_agent("a2", "Add regression tests", "codex", "Checking restore after an interrupted save", 128, true),
        scene_agent("a3", "Check old files", "opencode", "Reading files from older versions", 48, true)};
    WorkLogEntry plan;
    plan.id = "plan";
    plan.tool_name = "Plan";
    plan.running = false;
    plan.output = "[x] Find the cause\n[~] Fix it in parallel\n[ ] Review the changes\n[ ] Commit and open a PR";
    live.work_logs.insert(live.work_logs.begin(), plan);
    rt->turns = {ask, reply, ask, live};
    rt->running = true;
    PendingPermission pending;
    pending.tool = "bash";
    pending.summary = "make reset-test-db";
    pending.reply = std::make_shared<std::promise<Decision>>();
    rt->pending_permission = pending;
}

}  // namespace greencode::ui
