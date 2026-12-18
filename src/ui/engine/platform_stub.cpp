#include "internal.hpp"

#ifndef __APPLE__

namespace greencode::ui {

std::unique_ptr<PlatformWindow> PlatformWindow::create(const WindowConfig& cfg) {
    // ArenaRenderer, text measurement/wrapping, themes, and command generation
    // remain available to headless tests on non-Apple targets.
    return nullptr;
}

}  // namespace greencode::ui

#endif
