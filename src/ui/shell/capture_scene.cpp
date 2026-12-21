// Fixed content for scripts/ui_capture.sh. Nothing here runs in normal use:
// main() calls it only while GREENCODE_DUMP_FRAME is set, and it refuses to
// touch anything unless GREENCODE_HOME points at a throwaway directory.
#include <cstdlib>
#include <stdexcept>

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
