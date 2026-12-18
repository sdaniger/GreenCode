#include "internal.hpp"

#include "greencode/ui/app.hpp"

namespace greencode::ui {

namespace {

constexpr float kTabStripHeight = 36.f;
constexpr float kTabWidth = 80.f;
constexpr float kCloseButtonSize = 24.f;

const char* tab_label(RightTab tab) {
    switch (tab) {
        case RightTab::Explorer: return "Explorer";
        case RightTab::Diff: return "Diff";
        case RightTab::Terminal: return "Terminal";
        case RightTab::Preview: return "Preview";
    }
    return "";
}

IconId tab_icon(RightTab tab) {
    switch (tab) {
        case RightTab::Explorer: return IconId::Folder;
        case RightTab::Diff: return IconId::Diff;
        case RightTab::Terminal: return IconId::Terminal;
        case RightTab::Preview: return IconId::Eye;
    }
    return IconId::File;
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

    impl_->sync_preview_from_state();

    // Panel background with inset radius and border.
    r.push_quad(bounds, th.content_bg, metrics::INSET_RADIUS, 1.f,
                th.rail_inset_border);

    Rect inner = bounds.inset(1.f);
    r.push_clip(inner);

    // --- Tab strip ---
    Rect tab_strip = {inner.x, inner.y, inner.w, kTabStripHeight};
    r.push_quad(tab_strip, th.card_bg);

    static constexpr RightTab kTabs[] = {
        RightTab::Explorer, RightTab::Diff, RightTab::Terminal, RightTab::Preview,
    };

    float tx = tab_strip.x + 4.f;
    for (RightTab tab : kTabs) {
        Rect tab_rect = {tx, tab_strip.y + 4.f, kTabWidth, kTabStripHeight - 8.f};
        bool active = (state.right_tab == tab);

        if (active) {
            r.push_quad(tab_rect, th.content_bg, metrics::RADIUS_SM);
        }

        Color icon_color = active ? th.accent : th.text_tertiary;
        Color text_color = active ? th.foreground : th.text_secondary;

        r.draw_icon(tab_icon(tab),
                    {tab_rect.x + 6.f, tab_rect.y + 5.f, 14.f, 14.f},
                    icon_color);
        r.push_clipped_text(tab_label(tab),
                            {tab_rect.x + 24.f, tab_rect.y, tab_rect.w - 26.f, tab_rect.h},
                            metrics::TEXT_UI_XS, text_color,
                            active ? FontStyle::UiMedium : FontStyle::Ui, true);

        tx = tab_rect.right() + 2.f;
    }

    // Close button (right-aligned).
    Rect close_btn = {tab_strip.right() - kCloseButtonSize - 4.f,
                      tab_strip.y + (kTabStripHeight - kCloseButtonSize) * 0.5f,
                      kCloseButtonSize, kCloseButtonSize};
    r.draw_icon(IconId::Close, close_btn.inset(5.f), th.text_tertiary);

    // Separator under tab strip.
    Rect sep = {inner.x, tab_strip.bottom(), inner.w, 1.f};
    r.push_quad(sep, th.border);

    // --- Active view ---
    Rect view_area = {inner.x, sep.bottom(), inner.w, inner.bottom() - sep.bottom()};
    if (!view_area.empty()) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                impl_->explorer.render(r, view_area);
                break;
            case RightTab::Diff:
                impl_->diff_viewer.render(r, view_area);
                break;
            case RightTab::Terminal:
                impl_->terminal.render(r, view_area);
                break;
            case RightTab::Preview:
                impl_->file_preview.render(r, view_area);
                break;
        }
    }

    r.pop_clip();
}

bool InspectorDock::handle_event(const InputEvent& ev, Rect bounds) {
    if (bounds.empty()) return false;
    auto& state = impl_->state;

    Rect inner = bounds.inset(1.f);
    Rect tab_strip = {inner.x, inner.y, inner.w, kTabStripHeight};
    Rect sep = {inner.x, tab_strip.bottom(), inner.w, 1.f};
    Rect view_area = {inner.x, sep.bottom(), inner.w, inner.bottom() - sep.bottom()};

    // Tab strip interactions.
    if (tab_strip.contains(ev.pos) &&
        ev.type == InputEvent::Type::MouseDown) {
        static constexpr RightTab kTabs[] = {
            RightTab::Explorer, RightTab::Diff, RightTab::Terminal, RightTab::Preview,
        };
        float tx = tab_strip.x + 4.f;
        for (RightTab tab : kTabs) {
            Rect tab_rect = {tx, tab_strip.y + 4.f, kTabWidth, kTabStripHeight - 8.f};
            if (tab_rect.contains(ev.pos)) {
                state.right_tab = tab;
                if (tab == RightTab::Terminal) {
                    impl_->terminal.set_focused(true);
                } else {
                    impl_->terminal.set_focused(false);
                }
                return true;
            }
            tx = tab_rect.right() + 2.f;
        }

        // Close button.
        Rect close_btn = {tab_strip.right() - kCloseButtonSize - 4.f,
                          tab_strip.y + (kTabStripHeight - kCloseButtonSize) * 0.5f,
                          kCloseButtonSize, kCloseButtonSize};
        if (close_btn.contains(ev.pos)) {
            state.right_dock_open = false;
            impl_->terminal.set_focused(false);
            return true;
        }
        return true;  // consumed tab strip click.
    }

    // Dispatch to active view.
    if (!view_area.empty() && view_area.contains(ev.pos)) {
        switch (state.right_tab) {
            case RightTab::Explorer:
                return impl_->explorer.handle_event(ev, view_area);
            case RightTab::Diff:
                return impl_->diff_viewer.handle_event(ev, view_area);
            case RightTab::Terminal:
                return impl_->terminal.handle_event(ev, view_area);
            case RightTab::Preview:
                return impl_->file_preview.handle_event(ev, view_area);
        }
    }

    // Terminal needs keyboard events even when mouse is elsewhere (if focused).
    if (state.right_tab == RightTab::Terminal && impl_->terminal.focused()) {
        if (ev.type == InputEvent::Type::KeyDown ||
            ev.type == InputEvent::Type::TextInput) {
            return impl_->terminal.handle_event(ev, view_area);
        }
    }

    return false;
}

}  // namespace greencode::ui
