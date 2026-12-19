#pragma once

// Internal declarations shared between routes/settings_view.cpp and
// routes/secondary_views.cpp. Both together implement greencode::ui::RoutesView.

#include <cstdint>
#include <string>

#include "greencode/ui/engine.hpp"

namespace greencode::ui {

class AppState;

// Settings page renderer + event handler (implemented in settings_view.cpp).
void render_settings_page(IRenderer& r, Rect bounds, AppState& state);
bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state);

// One hit region on the orchestration board (RouteKind::Workflows).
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
        OrchCleanupRun,     // orchestration card action (payload = run id)
    };
    Kind kind = Kind::LaunchPipeline;
    Rect rect{};
    std::string payload;  // file path or run id, depending on kind
};

}  // namespace greencode::ui
