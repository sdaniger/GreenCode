#include <algorithm>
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
#include "greencode/ui/pr_watch_desktop.hpp"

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

    // Conservative AX-only state. The private shell/chat implementations are
    // intentionally not duplicated here; once geometry cannot be proven, the
    // corresponding landmark is suppressed or made read-only.
    bool sidebar_scroll_unknown = false;
    bool composer_geometry_uncertain = false;
    bool accessibility_pointer_down = false;
    bool accessibility_route_initialized = false;
    RouteKind accessibility_route = RouteKind::Home;
    std::string accessibility_session_id;
};

Rect accessibility_sidebar_frame(const AppState& state, Size viewport) {
    const float width = state.sidebar_open
        ? std::clamp(state.sidebar_width,
                     metrics::SIDEBAR_MIN_WIDTH,
                     metrics::SIDEBAR_MAX_WIDTH)
        : 0.f;
    // Match shell::compute_layout exactly. In particular, the real sidebar is
    // not shrunk to fit a narrow viewport; capping it here would report different
    // panel geometry and could move New thread onto a different visible target.
    return Rect{metrics::RAIL_WIDTH, metrics::TOP_BAR_HEIGHT, width,
                std::max(0.f, viewport.h - metrics::TOP_BAR_HEIGHT - metrics::INSET_GAP)};
}

bool accessibility_frame_within(Rect outer, Rect inner) {
    return !inner.empty() && inner.x >= outer.x && inner.y >= outer.y &&
           inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
}

void update_accessibility_route_state(const AppState& state, LayoutCache& layout) {
    if (!layout.accessibility_route_initialized) {
        layout.accessibility_route_initialized = true;
        layout.accessibility_route = state.route;
        layout.accessibility_session_id = state.active_session_id;
        return;
    }
    if (layout.accessibility_route == state.route &&
        layout.accessibility_session_id == state.active_session_id) {
        return;
    }
    // Session switches can restore a different draft, attachment set, and
    // scroll geometry even when the initiating click was outside main_rect.
    layout.composer_geometry_uncertain = true;
    layout.accessibility_route = state.route;
    layout.accessibility_session_id = state.active_session_id;
}

AccessibilityNode make_accessibility_node(
    AccessibilityRole role,
    std::string identifier,
    std::string label,
    Rect frame) {
    AccessibilityNode node;
    node.role = role;
    node.identifier = std::move(identifier);
    node.label = std::move(label);
    node.frame = frame;
    return node;
}

void add_accessibility_button(
    AccessibilityNode& parent,
    std::string identifier,
    std::string label,
    Rect frame,
    bool activatable = false) {
    if (!accessibility_frame_within(parent.frame, frame)) return;
    AccessibilityNode node = make_accessibility_node(
        AccessibilityRole::Button, std::move(identifier), std::move(label), frame);
    node.activatable = activatable;
    parent.children.push_back(std::move(node));
}

// L11's vertical slice exposes conservative workspace landmarks rather than
// duplicating private ChatView/ShellView layout. Activation is opt-in per node;
// uncertain scroll/composer geometry is suppressed or kept read-only.
std::vector<AccessibilityNode> make_basic_accessibility_nodes(
    AppState& state,
    const LayoutCache& layout,
    IRenderer& renderer) {
    std::vector<AccessibilityNode> roots;
    const Size viewport = layout.viewport;
    if (viewport.w <= 0.f || viewport.h <= 0.f) return roots;

    AccessibilityNode workspace = make_accessibility_node(
        AccessibilityRole::Group, "workspace", "GreenCode",
        Rect{0.f, 0.f, viewport.w, viewport.h});
    // Underlying landmarks remain readable, but modal/popover hit-testing may
    // deliberately consume a click instead of activating the labeled control.
    const bool activation_allowed = !state.command_palette_open &&
                                    !state.shortcuts_modal_open &&
                                    !state.model_picker_open &&
                                    !state.access_picker_open &&
                                    !project_picker_is_open(state);

    const float top_h = metrics::TOP_BAR_HEIGHT;
    const Rect sidebar = accessibility_sidebar_frame(state, viewport);
    // Settings reuses the sidebar for settings navigation, not the workspace
    // thread list. Once any sidebar scroll is observed, its private offset is
    // unknown here, so suppress both scroll-sensitive landmarks rather than
    // risking a click on a different row.
    const bool publish_workspace_sidebar =
        state.route != RouteKind::Settings && !layout.sidebar_scroll_unknown;
    if (publish_workspace_sidebar &&
        accessibility_frame_within(workspace.frame, sidebar)) {
        AccessibilityNode threads = make_accessibility_node(
            AccessibilityRole::List, "thread-sidebar", "Threads", sidebar);
        // The visible count depends on private draft/filter/grouping state.
        // Omit it rather than exposing a misleading total.
        workspace.children.push_back(std::move(threads));

        // Sidebar header: 8px top inset + 40px header + 2px gap. This frame is
        // activatable only while the offset is known to be the initial zero and
        // the complete real row is inside the clipped sidebar panel.
        const Rect new_thread_frame{
            sidebar.x + 10.f, sidebar.y + 50.f,
            std::max(0.f, sidebar.w - 20.f), 32.f};
        if (accessibility_frame_within(sidebar, new_thread_frame)) {
            add_accessibility_button(
                workspace, "new-thread", "New thread", new_thread_frame,
                activation_allowed);
        }
    }

    // Top-strip buttons use the same stable geometry as the shell's leading
    // cluster and right-aligned theme/split controls.
    constexpr float kTopButton = 28.f;
    constexpr float kTopGap = 2.f;
    const float top_y = (top_h - kTopButton) * 0.5f;
    add_accessibility_button(
        workspace, "toggle-sidebar",
        state.sidebar_open ? "Hide sidebar" : "Show sidebar",
        Rect{metrics::TRAFFIC_LIGHT_GUTTER, top_y, kTopButton, kTopButton},
        activation_allowed);

    const float zone_c_x = state.right_dock_open && !layout.inspector_rect.empty()
        ? layout.inspector_rect.x
        : viewport.w;
    const Rect theme_button{zone_c_x - 8.f - kTopButton, top_y, kTopButton, kTopButton};
    add_accessibility_button(
        workspace, "toggle-theme", "Toggle theme", theme_button, activation_allowed);
    add_accessibility_button(
        workspace, "toggle-inspector", "Toggle inspector",
        Rect{theme_button.x - kTopGap - kTopButton, top_y, kTopButton, kTopButton},
        activation_allowed);

    // The narrow dock floats over main and receives hits first (see the event
    // guard below), so no composer landmark is safe in that geometry.
    const bool inspector_overlays_main = state.right_dock_open &&
        !layout.inspector_rect.empty() &&
        layout.inspector_rect.x < layout.main_rect.right() - 0.5f;
    if ((state.route == RouteKind::Home || state.route == RouteKind::Thread) &&
        !layout.main_rect.empty() && !inspector_overlays_main) {
        const Rect& main = layout.main_rect;
        // These are the composer metrics that determine its bottom-anchored
        // geometry. The full draft layout remains owned by ChatView.
        constexpr float kMaxTrayW = 760.f;
        constexpr float kSideMargin = 24.f;
        constexpr float kBottomMargin = 14.f;
        constexpr float kTrayPad = 5.f;
        constexpr float kControlH = 34.f;
        constexpr float kInnerPadX = 12.f;
        constexpr float kInnerPadY = 10.f;
        constexpr float kBottomRowH = 30.f;
        constexpr float kBottomRowGap = 8.f;

        float tray_w = std::min(kMaxTrayW, main.w - 2.f * kSideMargin);
        if (tray_w < 240.f) tray_w = std::max(140.f, main.w - 16.f);
        if (tray_w > 0.f) {
            const float tray_x = main.x + (main.w - tray_w) * 0.5f;
            const float tray_right = tray_x + tray_w;
            const float line_h = std::max(
                1.f, renderer.line_height(metrics::TEXT_CHAT, FontStyle::Ui) + 4.f);

            // text_bottom = main.bottom - bottom margin - tray/control/
            // inner-padding/bottom-row heights. Attachment chips add a private
            // chips_block above this row. Since that state is not exposed to
            // main.cpp, publish this landmark only while geometry is known;
            // it is always read-only, never an attachment-deleting click target.
            if (!layout.composer_geometry_uncertain) {
                const float text_bottom = main.bottom() - kBottomMargin - kTrayPad -
                                          kControlH - kInnerPadY - kBottomRowH -
                                          kBottomRowGap;
                const Rect composer_frame{
                    tray_x + kTrayPad + kInnerPadX - 2.f,
                    text_bottom - line_h,
                    std::max(0.f, tray_w - 2.f * kTrayPad - 2.f * kInnerPadX + 4.f),
                    line_h};
                if (accessibility_frame_within(main, composer_frame)) {
                    AccessibilityNode composer = make_accessibility_node(
                        AccessibilityRole::TextArea, "composer-text", "Composer",
                        composer_frame);
                    composer.placeholder = "Ask anything, @ to mention files, / for commands";
                    composer.activatable = false;
                    workspace.children.push_back(std::move(composer));
                }
            }

            // The bottom row is independent of draft height: tray growth moves
            // its top upward while the row stays at this offset from the bottom.
            const float row_y = main.bottom() - kBottomMargin - kTrayPad -
                                kControlH - kInnerPadY - kBottomRowH;
            const Rect attach_frame{
                tray_x + kTrayPad + kInnerPadX - 4.f, row_y,
                kBottomRowH, kBottomRowH};
            if (accessibility_frame_within(main, attach_frame)) {
                add_accessibility_button(
                    workspace, "attach-file", "Attach file", attach_frame,
                    activation_allowed && !layout.composer_geometry_uncertain);
            }

            bool running = false;
            const auto runtime = state.runtimes.find(state.active_session_id);
            if (runtime != state.runtimes.end() && runtime->second) {
                running = runtime->second->running;
            }
            const Rect send_frame{
                tray_right - kTrayPad - kInnerPadX - kBottomRowH, row_y,
                kBottomRowH, kBottomRowH};
            if (accessibility_frame_within(main, send_frame)) {
                add_accessibility_button(
                    workspace, running ? "stop-generating" : "send-message",
                    running ? "Stop generating" : "Send message", send_frame,
                    activation_allowed && !layout.composer_geometry_uncertain);
            }
        }
    }

    // Project chip/popover geometry is owned by the shell, not duplicated here.
    // The chip remains activatable to toggle the popover; underlying workspace
    // controls use activation_allowed=false while it is open.
    for (auto& node : project_picker_accessibility(state)) {
        workspace.children.push_back(std::move(node));
    }

    roots.push_back(std::move(workspace));
    return roots;
}

// Track only conservative AX geometry state; this does not alter event
// dispatch. Returns true when cached AX activation must be rejected before the
// event is delivered, since the event may change layout or hit targets.
bool update_accessibility_geometry_state(
    AppState& state,
    LayoutCache& layout,
    const InputEvent& ev) {
    const bool chat_route = state.route == RouteKind::Home || state.route == RouteKind::Thread;
    bool invalidate = false;
    switch (ev.type) {
        case InputEvent::Type::MouseDown:
            layout.accessibility_pointer_down = true;
            invalidate = true;
            if (chat_route && layout.main_rect.contains(ev.pos)) {
                // This can be an attachment-chip remove, attach, or another
                // transient composer hit region; private geometry is unknown.
                layout.composer_geometry_uncertain = true;
            }
            break;
        case InputEvent::Type::MouseUp:
            layout.accessibility_pointer_down = false;
            invalidate = true;
            if (chat_route && layout.main_rect.contains(ev.pos)) {
                layout.composer_geometry_uncertain = true;
            }
            break;
        case InputEvent::Type::MouseMove:
            // A drag can resize the sidebar without a new MouseDown.
            invalidate = layout.accessibility_pointer_down;
            break;
        case InputEvent::Type::Scroll:
            invalidate = true;
            if (state.sidebar_open &&
                accessibility_sidebar_frame(state, layout.viewport).contains(ev.pos)) {
                layout.sidebar_scroll_unknown = true;
            }
            if (chat_route && layout.main_rect.contains(ev.pos)) {
                layout.composer_geometry_uncertain = true;
            }
            break;
        case InputEvent::Type::KeyDown:
            invalidate = true;
            if (chat_route) {
                // Paste, prompt stash/restore, send, and popovers can all change
                // composer geometry; plain key handling cannot prove otherwise.
                layout.composer_geometry_uncertain = true;
            }
            break;
        case InputEvent::Type::TextInput:
        case InputEvent::Type::ImeMarkedText:
        case InputEvent::Type::ImeUnmark:
            invalidate = true;
            if (chat_route) layout.composer_geometry_uncertain = true;
            break;
        case InputEvent::Type::Resize:
        case InputEvent::Type::AppearanceChanged:
            invalidate = true;
            break;
        case InputEvent::Type::OpenUrl:
            invalidate = true;
            layout.composer_geometry_uncertain = true;
            break;
    }
    return invalidate;
}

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
    state.reload_sessions();  // rebuild derived projects so the Finder-launch cwd "/" doesn't linger
    // Do not call add_project(cwd) here: launching is implicit and must not
    // persist a new config entry. Explicit Open folder registers on intent.

    // Durable PR watches are swept on a worker; AppState::poll_agent_events()
    // consumes mirrored events and routes wakes on the UI thread. Starting is
    // explicit so AppState-only harnesses never invoke gh implicitly.
    if (!start_pr_watch_desktop(state)) {
        state.push_toast("PR watch scheduler disabled", "Could not start the background worker", true);
    }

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
    // An existing session or URL may restore transient composer state that is
    // private to ChatView. Start with the uncertain landmark suppressed.
    if (latest.ok && latest.value().has_value()) {
        layout->composer_geometry_uncertain = true;
    }
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]).rfind("greencode://", 0) == 0) {
            layout->composer_geometry_uncertain = true;
            break;
        }
    }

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
                state.model_picker_open || state.access_picker_open ||
                project_picker_is_open(state)) {
                media = {};
            }
            window->show_media(media.path, media.rect, media.video);
            update_accessibility_route_state(state, *layout);
            window->set_accessibility_nodes(
                make_basic_accessibility_nodes(state, *layout, r));
        },

        // on_event
        [&, layout](const InputEvent& ev) -> bool {
            if (update_accessibility_geometry_state(state, *layout, ev)) {
                // Reject cached AX elements before this event can change the
                // layout or hit targets; the next render publishes fresh ones.
                window->invalidate_accessibility_activation();
            }
            bool handled = false;

            // 1. Shell overlays first (command palette, shortcuts modal, toasts)
            //    — they capture all input when open.
            if (state.command_palette_open || state.shortcuts_modal_open ||
                project_picker_is_open(state)) {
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
                window->invalidate_accessibility_activation();
                window->request_redraw();
            }
        });

    return 0;
}
