#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "greencode/core/config.hpp"
#include "greencode/core/session.hpp"
#include "greencode/ui/app.hpp"
#include "greencode/ui/engine.hpp"

namespace {

using namespace greencode;
using namespace greencode::ui;

// Parse CLI args: --cwd <dir> or greencode:// links.
std::filesystem::path parse_cwd_arg(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--cwd" && i + 1 < argc) {
            return std::filesystem::path(argv[i + 1]);
        }
        if (arg.rfind("--cwd=", 0) == 0) {
            return std::filesystem::path(std::string(arg.substr(6)));
        }
        if (arg.rfind("greencode://", 0) == 0) {
            std::string url(arg);
            size_t path_pos = url.find("path=");
            if (path_pos != std::string::npos) {
                return std::filesystem::path(url.substr(path_pos + 5));
            }
            std::string rest = url.substr(12);  // skip "greencode://"
            if (!rest.empty() && rest[0] == '/') {
                return std::filesystem::path(rest);
            }
        }
    }
    return std::filesystem::current_path();
}

// Cached layout from the last render pass, used for event hit-testing.
struct LayoutCache {
    Size viewport;
    Rect main_rect;
    Rect inspector_rect;
};

}  // namespace

int main(int argc, char* argv[]) {
    using namespace greencode;
    using namespace greencode::ui;

    // Finder launches get PATH=/usr/bin:/bin; add the dirs harness CLIs install into
    // so spawned backends resolve like they do in a shell.
    if (const char* home = std::getenv("HOME")) {
        const char* old_path = std::getenv("PATH");
        std::string h(home);
        std::string path = h + "/.local/bin:/opt/homebrew/bin:/usr/local/bin:" + h +
                           "/.opencode/bin:" + h + "/.bun/bin:" + (old_path ? old_path : "/usr/bin:/bin");
        setenv("PATH", path.c_str(), 1);
    }

    // --- Load configuration (safe fallback on error) ---
    Config cfg = Config::defaults();
    auto cfg_result = Config::load();
    if (cfg_result.ok) {
        cfg = std::move(cfg_result.value());
    } else {
        std::cerr << "warning: failed to load config: " << cfg_result.err
                  << " (using defaults)\n";
    }
    cfg.detect_installed_backends();

    // --- Resolve working directory ---
    bool explicit_cwd = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--cwd" || arg.rfind("--cwd=", 0) == 0 ||
            arg.rfind("greencode://", 0) == 0) {
            explicit_cwd = true;
            break;
        }
    }
    std::filesystem::path cwd = parse_cwd_arg(argc, argv);
    std::error_code ec;
    if (!std::filesystem::is_directory(cwd, ec)) {
        cwd = user_home_dir();
    }
    auto canonical = std::filesystem::canonical(cwd, ec);
    if (!ec && !canonical.empty()) {
        cwd = canonical;
    }

    // --- Session store (LRU-bounded to 6 transcripts) ---
    auto store = std::make_shared<SessionStore>(6);

    // --- Platform window ---
    WindowConfig win_cfg;
    win_cfg.title = "GreenCode";
    win_cfg.width = 1440.f;
    win_cfg.height = 900.f;
    // Narrow windows (~700px) are supported: the shell switches the right
    // dock to an overlay and compacts the top strip instead of clipping.
    win_cfg.min_width = 680.f;
    win_cfg.min_height = 560.f;
    win_cfg.dark = (cfg.theme != "light");

    auto window = PlatformWindow::create(win_cfg);
    if (!window) {
        std::cerr << "error: failed to create platform window\n";
        return 1;
    }

    // --- Application state ---
    AppState state(std::move(cfg), store, window.get());
    state.reload_sessions();
    // Finder / LaunchServices launches macOS .app bundles with cwd == "/".
    // Fall back to the first known project, latest session cwd, or user home.
    if (!explicit_cwd && cwd == "/") {
        std::filesystem::path chosen;
        for (const auto& p : state.cfg.projects) {
            if (p != "/" && std::filesystem::is_directory(p, ec)) {
                chosen = p;
                break;
            }
        }
        if (chosen.empty()) {
            for (const auto& m : state.sessions) {
                if (!m.cwd.empty() && m.cwd != "/" && std::filesystem::is_directory(m.cwd, ec)) {
                    chosen = m.cwd;
                    break;
                }
            }
        }
        cwd = chosen.empty() ? user_home_dir() : chosen;
    }
    state.active_cwd = cwd;
    state.reload_sessions();  // rebuild projects so the Finder-launch cwd "/" doesn't linger
    state.add_project(cwd);

    // Apply theme from config.
    if (state.cfg.theme == "light") {
        state.theme_variant = ThemeVariant::Light;
    } else if (state.cfg.theme == "dark") {
        state.theme_variant = ThemeVariant::Dark;
    } else {
        state.theme_variant = window->system_is_dark()
            ? ThemeVariant::Dark
            : ThemeVariant::Light;
    }

    // --- Views ---
    ShellView shell(state);
    ChatView chat(state);
    InspectorDock inspector(state);
    RoutesView routes(state);

    inspector.set_cwd(cwd);

    // If a session exists for this cwd, open it; otherwise show home.
    auto latest = store->latest_for_cwd(cwd);
    if (latest.ok && latest.value().has_value()) {
        state.open_thread(latest.value()->id);
    } else {
        state.navigate(RouteKind::Home);
    }
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.rfind("greencode://", 0) == 0) {
            state.open_link(arg);
        }
    }
    std::filesystem::path synced_cwd = state.active_cwd;
    inspector.set_cwd(synced_cwd);

    // --- Layout cache shared between render and event callbacks ---
    auto layout = std::make_shared<LayoutCache>();

    // --- Wire up callbacks ---

    window->run(
        // on_render
        [&, layout](IRenderer& r, Size viewport) {
            r.set_theme(state.theme_variant);

            layout->viewport = viewport;

            shell.render_frame(r, viewport, layout->main_rect,
                               layout->inspector_rect);

            // Main content area.
            if (!layout->main_rect.empty()) {
                if (state.route == RouteKind::Home ||
                    state.route == RouteKind::Thread) {
                    chat.render(r, layout->main_rect);
                } else {
                    routes.render(r, layout->main_rect);
                }
            }

            // Right inspector dock.
            if (state.right_dock_open && !layout->inspector_rect.empty()) {
                // Narrow overlay mode (compute_layout): the dock floats OVER
                // the main column — the inspector rect overlaps the main rect.
                // Paint an opaque surface + left hairline under the dock so
                // the content below doesn't show through. In split mode the
                // rects only touch at the seam and this is skipped, leaving
                // wide-width rendering untouched.
                if (layout->inspector_rect.x < layout->main_rect.right() - 0.5f) {
                    // Opaque (alpha forced to 1): the card surface is 0.95
                    // translucent for the vibrancy effect, but an overlay
                    // panel must not let the content beneath show through.
                    r.push_quad_radii(layout->inspector_rect,
                                      r.theme().chat_surface_bg.with_alpha(1.f),
                                      Radii{0.f, metrics::INSET_RADIUS, metrics::INSET_RADIUS,
                                            0.f});
                    r.push_quad({layout->inspector_rect.x, layout->inspector_rect.y, 1.f,
                                 layout->inspector_rect.h},
                                r.theme().surface_divider);
                }
                inspector.render(r, layout->inspector_rect);
            }

            // Chat overlays (model picker, access picker, @file/slash popups).
            if ((state.route == RouteKind::Home ||
                 state.route == RouteKind::Thread) &&
                !layout->main_rect.empty()) {
                chat.render_overlays(r, layout->main_rect);
            }

            // Shell overlays (command palette, shortcuts modal, toasts) on top.
            shell.render_overlays(r, viewport);

            // Native media view sits above Metal, so hide it under modal overlays.
            auto media = state.right_dock_open ? inspector.media_view()
                                               : InspectorDock::MediaView{};
            if (state.command_palette_open || state.shortcuts_modal_open ||
                state.model_picker_open || state.access_picker_open) {
                media = {};
            }
            window->show_media(media.path, media.rect, media.video);
        },

        // on_event
        [&, layout](const InputEvent& ev) -> bool {
            bool handled = false;

            // 1. Shell overlays first (command palette, shortcuts modal, toasts)
            //    — they capture all input when open.
            if (state.command_palette_open || state.shortcuts_modal_open) {
                handled = shell.handle_event(ev, layout->viewport);
                if (handled) {
                    window->request_redraw();
                    return true;
                }
            }

            // 2. Chat overlays (model picker, access picker).
            if (!handled &&
                (state.route == RouteKind::Home ||
                 state.route == RouteKind::Thread) &&
                (state.model_picker_open || state.access_picker_open)) {
                handled = chat.handle_event(ev, layout->main_rect);
                if (handled) {
                    window->request_redraw();
                    return true;
                }
            }

            // 3. Shell chrome (TopStrip, Rail, Sidebar).
            if (!handled) {
                handled = shell.handle_event(ev, layout->viewport);
            }

            // 4. Inspector dock.
            if (!handled && state.right_dock_open &&
                !layout->inspector_rect.empty()) {
                handled = inspector.handle_event(ev, layout->inspector_rect);
            }

            // 5. Main content (Chat or Routes). At narrow widths the inspector
            //    dock floats OVER the main column (overlay mode), so pointer
            //    events inside the dock's rect must not leak through to the
            //    content below. In split mode the rects do not overlap and
            //    this guard is a no-op.
            const bool over_inspector =
                state.right_dock_open && !layout->inspector_rect.empty() &&
                (ev.type == InputEvent::Type::MouseDown ||
                 ev.type == InputEvent::Type::MouseUp ||
                 ev.type == InputEvent::Type::MouseMove ||
                 ev.type == InputEvent::Type::Scroll) &&
                layout->inspector_rect.contains(ev.pos);
            if (!handled && !over_inspector && !layout->main_rect.empty()) {
                if (state.route == RouteKind::Home ||
                    state.route == RouteKind::Thread) {
                    handled = chat.handle_event(ev, layout->main_rect);
                } else {
                    handled = routes.handle_event(ev, layout->main_rect);
                }
            }

            if (handled) {
                window->request_redraw();
            }
            return handled;
        },

        // on_tick
        [&]() {
            bool changed = false;

            if (state.active_cwd != synced_cwd) {
                synced_cwd = state.active_cwd;
                inspector.set_cwd(synced_cwd);
                changed = true;
            }

            // Poll agent events from active sessions.
            if (state.poll_agent_events()) {
                changed = true;
            }

            // Poll terminal PTY.
            if (inspector.poll_terminal()) {
                changed = true;
            }

            if (changed) {
                window->request_redraw();
            }
        });

    return 0;
}
