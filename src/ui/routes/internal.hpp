#pragma once

// Internal declarations shared between routes/settings_view.cpp and
// routes/secondary_views.cpp. Both together implement greencode::ui::RoutesView.

#include <cstdint>
#include <string>
#include <string_view>

#include "greencode/ui/engine.hpp"

namespace greencode::ui {

class AppState;

// Settings page renderer + event handler (implemented in settings_view.cpp).
void render_settings_page(IRenderer& r, Rect bounds, AppState& state);
bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state);

// One hit region on the Workflows, Pull Requests and Plugins routes.
// Rendering is immediate-mode: render_workflows() registers these every
// frame and RoutesView::handle_event() hit-tests a click against the most
// recent frame's regions, so layout lives in exactly one place (render).
struct BoardHit {
    enum class Kind : uint8_t {
        LaunchPipeline,     // preset: Planner → Worker → Reviewer
        LaunchFanout,       // preset: Multi-Agent Fan-Out
        NewWorktreeThread,  // preset: New Worktree Thread
        PickWorkflowFile,   // preset: Open Workflow File
        RunWorkflowFile,    // per-file Run button (payload = file path)
        OrchCancelRun,      // orchestration card action (payload = run id)
        OrchCleanupRun,          // orchestration card action (payload = run id)
        OrchGoalInput,           // studio inline goal input
        OrchModeSelect,          // payload = "pipeline" | "fanout" | "subagent"
        OrchCycleStageHarness,   // payload = "0" | "1" | "2"
        OrchToggleFanoutHarness, // payload = backend id
        OrchToggleSynthesize,
        OrchToggleWorktrees,
        OrchLaunchStudio,
        OrchRetryRun,            // payload = run id
        OrchRemoveRun,           // payload = run id
        OrchClearFinished,
        OrchSelectStage,         // payload = "<run_id>:<task_id>"
        OrchApplyRecipe,         // payload = recipe id
        OrchOpenStageMenu,       // payload = "0" | "1" | "2"
        OrchPickStageHarness,    // payload = "<stage_idx>:<backend_id>"
        OrchClearGoal,
        OrchFilterRuns,          // payload = "all" | "active" | "completed" | "failed"
        OrchOpenProviderSettings,
        OrchOpenTargetPicker,    // payload = slot key ("stage:0".."stage:2", "fanout:0".., "synth", "lead", "add_fanout")
        OrchPickTarget,          // payload = "<slot_key>\n<model_spec>"
        OrchRemoveFanoutSlot,    // payload = index string ("0", "1", ...)
        OrchSyncFromChat,        // sync studio targets from chat default & subagent role models
        OrchLoadRunIntoStudio,   // payload = run id
        OrchToggleWorkflowFiles, // expand/collapse empty workflow files footer
        OrchOpenStageDiff,       // payload = "<run_id>:<task_id>"
        OpenThread,              // orchestration step chip (payload = session id)
        OpenFile,           // skill / rule row (payload = file path)
        OpenUrl,            // pull request row (payload = url)
        OpenDiff,           // branch card: working-tree diff panel
        CopyText,           // commit row / failed run (payload = text)
    };
    Kind kind = Kind::LaunchPipeline;
    Rect rect{};
    std::string payload;  // file path or run id, depending on kind
};

// Tasks stays inside RouteKind::Tasks; these are view/state values local to
// RoutesView, not new application routes.
enum class TaskViewMode : uint8_t { List, Board };
enum class TaskSection : uint8_t { NeedsYou, Working, ToDo, Done };

// Raw TodoItem.status mapping shared by board columns and the list fallback.
// Aliases make the mapping tolerant of older/external todo writers.
TaskSection task_section_for_status(std::string_view status);
const char* task_section_label(TaskSection section);
const char* task_section_status_value(TaskSection section);

// One immediate-mode hit region on the Tasks route. Rendering registers the
// regions; handle_event hit-tests the latest frame in reverse (topmost first).
struct TaskHit {
    enum class Kind : uint8_t {
        ToggleView,       // value = "list" | "board"
        OpenStatusMenu,   // row/card body; session_id + todo_id identify the todo
        SetStatus,        // status-menu option; value = raw TodoItem.status
        Delegate,         // per-row/card delegation action
        OpenThread,       // value = linked SessionMeta::id
    };
    Kind kind = Kind::OpenStatusMenu;
    Rect rect{};
    std::string session_id;
    std::string todo_id;
    std::string value;
};

}  // namespace greencode::ui
