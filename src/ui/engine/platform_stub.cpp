#include "internal.hpp"

#ifndef __APPLE__

namespace greencode::ui {

bool decode_base64_image(std::string_view, uint32_t, DecodedImage&) {
    return false;
}

std::unique_ptr<PlatformWindow> PlatformWindow::create(const WindowConfig& cfg) {
    // ArenaRenderer, text measurement/wrapping, themes, and command generation
    // remain available to headless tests on non-Apple targets.
    return nullptr;
}

}  // namespace greencode::ui

#endif
