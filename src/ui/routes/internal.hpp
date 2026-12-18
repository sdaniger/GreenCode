#pragma once

// Internal declarations shared between routes/settings_view.cpp and
// routes/secondary_views.cpp. Both together implement greencode::ui::RoutesView.

#include "greencode/ui/engine.hpp"

namespace greencode::ui {

class AppState;

// Settings page renderer + event handler (implemented in settings_view.cpp).
void render_settings_page(IRenderer& r, Rect bounds, AppState& state);
bool handle_settings_event(const InputEvent& ev, Rect bounds, AppState& state);

}  // namespace greencode::ui
