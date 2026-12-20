#include "internal.hpp"

#include "../shell/internal.hpp"  // shell::ellipsize

#include "greencode/ui/app.hpp"

namespace greencode::ui {

namespace {

constexpr float kSubHeaderHeight = 40.f;
constexpr float kIconButtonSize = 28.f;
constexpr float kIconSize = 14.f;
constexpr float kOpenPillWidth = 86.f;
constexpr float kOpenPillHeight = 28.f;
constexpr float kOpenPillRadius = 7.f;
constexpr float kRightMargin = 10.f;
constexpr float kButtonGap = 6.f;

// Build breadcrumb segments for the active tab context.
// Returns a vector of (text, is_final) pairs.
std::vector<std::pair<std::string, bool>> build_breadcrumb(const AppState& state,
                                                            const std::filesystem::path& cwd) {
    std::vector<std::pair<std::string, bool>> segments;

    std::string repo_name = cwd.filename().string();
    if (repo_name.empty()) repo_name = cwd.string();
    std::string parent_name = cwd.parent_path().filename().string();

    switch (state.right_tab) {
        case RightTab::Preview:
            if (state.preview_file) {
                // repo > dir > ... > file, like Synara's file breadcrumb.
                std::error_code ec;
                auto rel = std::filesystem::relative(*state.preview_file, cwd, ec);
                if (ec || rel.empty() || *rel.begin() == "..") {
                    rel = state.preview_file->filename();
                } else {
                    segments.emplace_back(repo_name, false);
                }
                for (const auto& part : rel) segments.emplace_back(part.string(), false);
                if (!segments.empty()) segments.back().second = true;
            } else {
                if (!parent_name.empty()) {
                    segments.emplace_back(parent_name, false);
                }
                segments.emplace_back(repo_name, true);
            }
            break;
        case RightTab::Diff:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, false);
            segments.emplace_back("Git Changes", true);
            break;
        case RightTab::Terminal:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, false);
            segments.emplace_back("Terminal", true);
            break;
        case RightTab::Explorer:
            if (!parent_name.empty()) {
                segments.emplace_back(parent_name, false);
            }
            segments.emplace_back(repo_name, true);
            break;
        case RightTab::Plan:
            segments.emplace_back("Plan", true);
            break;
    }
    return segments;
}

// Synara Plan panel: a "Steps" heading over the newest plan's numbered steps.
void render_plan(IRenderer& r, AppState& state, Rect area) {
    const Theme& th = r.theme();
    auto rt = state.active_runtime();
    const WorkLogEntry* plan = rt ? latest_plan_entry(*rt) : nullptr;
    const float x = area.x + 20.f;
    float y = area.y + 18.f;
    if (!plan) {
        r.push_text("No plan yet", {x, y}, metrics::TEXT_UI, th.text_tertiary, FontStyle::Ui);
        return;
    }
    r.push_text("Steps", {x, y}, metrics::TEXT_UI, th.text_secondary, FontStyle::Ui);
    y += 34.f;
    const std::vector<PlanStep> steps = plan_steps(*plan);
    const float row_h = 32.f;
    for (size_t i = 0; i < steps.size(); ++i, y += row_h) {
        const PlanStep& s = steps[i];
        const Rect icon{x, y + 1.f, 13.f, 13.f};
        if (s.state == PlanStep::State::Active)
            r.draw_icon(IconId::Spinner, icon, th.text_secondary, r.animation_time() * 7.f);
        else if (s.state == PlanStep::State::Done)
            r.draw_icon(IconId::Check, icon, th.text_tertiary);
        else
            r.draw_icon(IconId::CircleDashed, icon, th.text_tertiary);
        r.push_text(std::to_string(i + 1) + ".", {x + 21.f, y + 1.f}, metrics::TEXT_UI_SM, th.text_tertiary,
                    FontStyle::Ui);
        const float tx = x + 41.f;
        const std::string text = shell::ellipsize(r, s.text, std::max(20.f, area.right() - 16.f - tx),
                                                  metrics::TEXT_UI, FontStyle::Ui);
        r.push_text(text, {tx, y}, metrics::TEXT_UI,
                    s.state == PlanStep::State::Done ? th.text_tertiary : th.foreground, FontStyle::Ui);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// InspectorDock::Impl — ties together all inspector widgets.
// ---------------------------------------------------------------------------

struct InspectorDock::Impl {
    AppState& state;
    std::filesystem::path cwd;

    inspector::TerminalView terminal;
    inspector::FileExplorer explorer;
    inspector::DiffViewer diff_viewer;
    inspector::FilePreview file_preview;

    std::filesystem::path last_preview_path;
    InspectorDock::MediaView media;

    // Sub-header hit regions (recomputed each frame).
    Rect hit_refresh{};
    Rect hit_ellipsis{};
    Rect hit_open_left{};
    Rect hit_open_chevron{};

    explicit Impl(AppState& s)
        : state(s),
          explorer(s),
          diff_viewer(s),
          file_preview(s) {}

    void set_cwd(const std::filesystem::path& dir) {
        cwd = dir;
        terminal.set_cwd(dir);
        explorer.set_cwd(dir);
        diff_viewer.set_cwd(dir);
        file_preview.set_cwd(dir);
    }

    void sync_preview_from_state() {
        if (state.preview_file && *state.preview_file != last_preview_path) {
            last_preview_path = *state.preview_file;
            file_preview.open_file(*state.preview_file);
            state.right_tab = RightTab::Preview;
        }
    }

    void refresh_active_pane() {
        switch (state.right_tab) {
            case RightTab::Explorer:
                explorer.refresh();
                break;
            case RightTab::Diff:
                diff_viewer.refresh();
                break;
            case RightTab::Terminal:
                terminal.restart();
                break;
            case RightTab::Preview:
                if (state.preview_file) file_preview.open_file(*state.preview_file);
                break;
            case RightTab::Plan:
                break;
        }
    }

    void open_in_finder() {
        if (state.window && !cwd.empty()) {
            state.window->open_url_external("file://" + cwd.string());
        }
    }

    void open_active_target() {
        if (!state.window) return;
        if (state.right_tab == RightTab::Preview && state.preview_file) {
            state.window->open_url_external("file://" + state.preview_file->string());
        } else if (!cwd.empty()) {
            state.window->open_url_external("file://" + cwd.string());
        }
    }
};

InspectorDock::InspectorDock(AppState& state)
    : impl_(std::make_unique<Impl>(state)) {
    impl_->set_cwd(state.active_cwd);
}

InspectorDock::~InspectorDock() = default;

void InspectorDock::set_cwd(const std::filesystem::path& cwd) {
    impl_->set_cwd(cwd);
}

void InspectorDock::open_file_preview(const std::filesystem::path& file) {
    impl_->file_preview.open_file(file);
    impl_->last_preview_path = file;
    impl_->state.right_tab = RightTab::Preview;
    impl_->state.right_dock_open = true;
}

void InspectorDock::refresh() {
    impl_->explorer.refresh();
    impl_->diff_viewer.refresh();
}

bool InspectorDock::poll_terminal() {
    if (impl_->state.right_tab != RightTab::Terminal) return false;
    if (!impl_->state.right_dock_open) return false;
    return impl_->terminal.poll();
}

void InspectorDock::render(IRenderer& r, Rect bounds) {
    if (bounds.empty()) return;
    auto& th = r.theme();
    auto& state = impl_->state;
    auto& impl = *impl_;

    impl.sync_preview_from_state();
    impl.media = {};

    // ShellView already draws the unified rounded inset card (content_bg +
    // rail_inset_border) and the vertical hairline seam. We only render the
    // 40px sub-header and the active pane content below it — no duplicate
    // background, no duplicate tab strip.

    r.push_clip(bounds);

    // --- 40px Synara breadcrumb & action sub-header ---
    Rect header = {bounds.x, bounds.y, bounds.w, kSubHeaderHeight};

    // Subtle fill matching the card surface, with a crisp bottom hairline.
    r.push_quad(header, th.chat_surface_bg);
    Rect hairline = {bounds.x, header.bottom() - 1.f, bounds.w, 1.f};
    r.push_quad(hairline, th.surface_divider);

    // Right-side actions: the full set on wide docks; a compact set (refresh
    // + icon-only Open pill) on narrow docks so the breadcrumb title keeps
    // room. The ellipsis button duplicates the Open chevron's action and is
    // the first to go.
    const bool compact_header = bounds.w < 400.f;
    const float open_pill_w = compact_header ? 50.f : kOpenPillWidth;
    const float buttons_w =
        compact_header
            ? (kIconButtonSize + kButtonGap + open_pill_w)
            : (kIconButtonSize * 2.f + kButtonGap * 2.f + kOpenPillWidth + kButtonGap);

    // Left side: breadcrumb segments. The FINAL segment (the title) is
    // guaranteed room — earlier segments yield first and the title is always
    // drawn, ellipsized into whatever remains, so the header never loses its
    // title at narrow widths.
    auto segments = build_breadcrumb(state, impl.cwd);
    float bx = bounds.x + 12.f;
    const float text_y = header.y + (kSubHeaderHeight - metrics::TEXT_UI_SM) * 0.5f - 1.f;
    const float max_breadcrumb_w =
        std::max(0.f, bounds.w - 12.f - kRightMargin - buttons_w - 8.f);

    if (!segments.empty() && max_breadcrumb_w > 8.f) {
        const char* sep = "  >  ";
        const float sep_w = r.measure_text(sep, metrics::TEXT_UI_SM, FontStyle::Ui).w;
        const std::string& title = segments.back().first;
        const float title_full_w =
            r.measure_text(title, metrics::TEXT_UI_SM, FontStyle::UiMedium).w;
        const float title_reserve =
            std::min(title_full_w, std::max(56.f, max_breadcrumb_w * 0.5f));
        const float prefix_budget = std::max(
            0.f, max_breadcrumb_w - title_reserve - (segments.size() > 1 ? sep_w : 0.f));

        float consumed = 0.f;
        for (size_t i = 0; i + 1 < segments.size(); ++i) {
            const std::string& text = segments[i].first;
            const Size seg_size = r.measure_text(text, metrics::TEXT_UI_SM, FontStyle::Ui);
            // Draw a prefix segment only together with its trailing separator,
            // so the title never butts up against a truncated prefix.
            if (consumed + seg_size.w + sep_w > prefix_budget) break;
            r.push_text(text, {bx, text_y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
            bx += seg_size.w;
            consumed += seg_size.w;
            r.push_text(sep, {bx, text_y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
            bx += sep_w;
            consumed += sep_w;
        }

        // Title segment: always drawn, ellipsized into the remaining space.
        const float title_w = std::max(0.f, max_breadcrumb_w - consumed);
        if (title_w > 4.f) {
            const std::string shown =
                shell::ellipsize(r, title, title_w, metrics::TEXT_UI_SM, FontStyle::UiMedium);
            r.push_clipped_text(shown, {bx, header.y, title_w, kSubHeaderHeight},
                                metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, true);
        }
    }

    // The Plan pane has no file actions; the dock's tab-strip × closes it.
    if (state.right_tab == RightTab::Plan) {
        impl.hit_refresh = impl.hit_ellipsis = impl.hit_open_left = impl.hit_open_chevron = Rect{};
    } else {
        // Right side: action buttons (right-aligned with 10px margin).
        float rx = bounds.right() - kRightMargin;

        // Open split pill button [📁 Open | ▾] (icon-only when compact).
        Rect open_pill = {rx - open_pill_w,
                          header.y + (kSubHeaderHeight - kOpenPillHeight) * 0.5f,
                          open_pill_w, kOpenPillHeight};
        r.push_quad(open_pill, th.open_btn_bg, kOpenPillRadius, 1.f, th.open_btn_border);

        // Left portion: folder icon (+ "Open" label when not compact).
        Rect open_left = {open_pill.x, open_pill.y, open_pill.w - 24.f, open_pill.h};
        r.draw_icon(IconId::FolderOpen,
                    {open_left.x + 8.f, open_left.y + (open_left.h - 13.f) * 0.5f, 13.f, 13.f},
                    th.foreground);
        if (!compact_header) {
            r.push_clipped_text("Open",
                                {open_left.x + 25.f, open_left.y, open_left.w - 27.f, open_left.h},
                                metrics::TEXT_UI_SM, th.foreground, FontStyle::UiMedium, true);
            // Faint vertical divider inside the pill.
            Rect pill_divider = {open_pill.right() - 24.f, open_pill.y + 6.f, 1.f,
                                 open_pill.h - 12.f};
            r.push_quad(pill_divider, th.surface_divider);
        }

        // Right chevron.
        Rect chevron_rect = {open_pill.right() - 22.f,
                             open_pill.y + (open_pill.h - 12.f) * 0.5f, 12.f, 12.f};
        r.draw_icon(IconId::ChevronDown, chevron_rect, th.text_secondary);

        impl.hit_open_left = open_left;
        impl.hit_open_chevron = {open_pill.right() - 24.f, open_pill.y, 24.f, open_pill.h};
        rx = open_pill.x - kButtonGap;

        // Ellipsis icon button (open cwd in Finder) — full header only; the Open
        // chevron covers the same action on compact headers.
        if (!compact_header) {
            Rect ellipsis_btn = {rx - kIconButtonSize,
                                 header.y + (kSubHeaderHeight - kIconButtonSize) * 0.5f,
                                 kIconButtonSize, kIconButtonSize};
            r.draw_icon(IconId::Ellipsis,
                        {ellipsis_btn.x + (kIconButtonSize - kIconSize) * 0.5f,
                         ellipsis_btn.y + (kIconButtonSize - kIconSize) * 0.5f,
                         kIconSize, kIconSize},
                        th.text_secondary);
            impl.hit_ellipsis = ellipsis_btn;
            rx = ellipsis_btn.x - kButtonGap;
        } else {
            impl.hit_ellipsis = Rect{};
        }

        // Refresh icon button.
        Rect refresh_btn = {rx - kIconButtonSize,
                            header.y + (kSubHeaderHeight - kIconButtonSize) * 0.5f,
                            kIconButtonSize, kIconButtonSize};
        r.draw_icon(IconId::Refresh,
                    {refresh_btn.x + (kIconButtonSize - kIconSize) * 0.5f,
                     refresh_btn.y + (kIconButtonSize - kIconSize) * 0.5f,
                     kIconSize, kIconSize},
                    th.text_secondary);
        impl.hit_refresh = refresh_btn;
    }

    // --- Active pane content below the sub-header ---
    Rect view_area = {bounds.x, header.bottom(), bounds.w,
                      bounds.bottom() - header.bottom()};
    if (!view_area.empty()) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                impl.explorer.render(r, view_area);
                break;
            case RightTab::Diff:
                impl.diff_viewer.render(r, view_area);
                break;
            case RightTab::Terminal:
                impl.terminal.render(r, view_area);
                break;
            case RightTab::Plan:
                render_plan(r, state, view_area);
                break;
            case RightTab::Preview:
                impl.file_preview.render(r, view_area);
                if (const auto kind = impl.file_preview.media();
                    kind != inspector::MediaKind::None && state.preview_file) {
                    impl.media = {impl.file_preview.file().string(),
                                  {view_area.x, view_area.y + 4.f, view_area.w,
                                   view_area.h - 4.f},
                                  kind == inspector::MediaKind::Video};
                }
                break;
        }
    }

    r.pop_clip();
}

InspectorDock::MediaView InspectorDock::media_view() const {
    return impl_->media;
}

bool InspectorDock::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& state = impl_->state;
    auto& impl = *impl_;

    Rect header = {bounds.x, bounds.y, bounds.w, kSubHeaderHeight};
    Rect view_area = {bounds.x, header.bottom(), bounds.w,
                      bounds.bottom() - header.bottom()};

    // Sub-header button interactions — consume clicks so they don't leak
    // to the active pane below.
    if (header.contains(ev.pos)) {
        if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
            if (impl.hit_refresh.contains(ev.pos)) {
                impl.refresh_active_pane();
                return true;
            }
            if (impl.hit_ellipsis.contains(ev.pos)) {
                impl.open_in_finder();
                return true;
            }
            if (impl.hit_open_left.contains(ev.pos)) {
                impl.open_active_target();
                return true;
            }
            if (impl.hit_open_chevron.contains(ev.pos)) {
                // Chevron: reveal cwd in Finder (same as ellipsis for now).
                impl.open_in_finder();
                return true;
            }
        }
        // Consume all events within the header to prevent leaking.
        return true;
    }

    // Dispatch to active view.
    if (!view_area.empty() && view_area.contains(ev.pos)) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                return impl.explorer.handle_event(ev, view_area);
            case RightTab::Diff:
                return impl.diff_viewer.handle_event(ev, view_area);
            case RightTab::Terminal:
                return impl.terminal.handle_event(ev, view_area);
            case RightTab::Preview:
                return impl.file_preview.handle_event(ev, view_area);
            case RightTab::Plan:
                return true;
        }
    }

    // Terminal needs keyboard events even when mouse is elsewhere (if focused).
    if (state.right_tab == RightTab::Terminal && impl.terminal.focused()) {
        if (ev.type == InputEvent::Type::KeyDown ||
            ev.type == InputEvent::Type::TextInput) {
            return impl.terminal.handle_event(ev, view_area);
        }
    }

    return false;
}

}  // namespace greencode::ui
