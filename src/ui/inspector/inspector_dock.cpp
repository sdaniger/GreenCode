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
        case RightTab::SideChat:
            segments.emplace_back("Side chats", true);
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
            r.draw_icon(IconId::Spinner, icon, th.text_secondary, r.animation_time() * 1.6f);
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

    // Side chats pane cache (1s TTL, scoped to active_session_id).
    std::vector<SideChatRecord> side_chat_cache;
    std::string side_chat_cache_parent;
    uint64_t side_chat_cache_ms = 0;
    std::vector<std::pair<Rect, std::string>> side_chat_bring_hits;
    std::vector<std::pair<Rect, std::string>> side_chat_copy_hits;

    void refresh_side_chats(bool force = false) {
        const uint64_t now = unix_time_ms();
        const std::string& parent = state.active_session_id;
        if (!force && parent == side_chat_cache_parent && side_chat_cache_ms != 0 &&
            now - side_chat_cache_ms < 1000) {
            return;
        }
        side_chat_cache_parent = parent;
        side_chat_cache_ms = now;
        side_chat_cache.clear();
        if (parent.empty()) return;
        auto listed = list_side_chats();
        if (!listed.ok) return;
        for (auto& rec : listed.value()) {
            if (rec.parent_id == parent) side_chat_cache.push_back(std::move(rec));
        }
        std::sort(side_chat_cache.begin(), side_chat_cache.end(),
                  [](const SideChatRecord& a, const SideChatRecord& b) {
                      const uint64_t ta = a.updated_at ? a.updated_at : a.created_at;
                      const uint64_t tb = b.updated_at ? b.updated_at : b.created_at;
                      return ta > tb;
                  });
    }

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
            case RightTab::SideChat:
                refresh_side_chats(true);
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

    // Plan and Side chats panes have no file actions; the dock's tab-strip × closes them.
    if (state.right_tab == RightTab::Plan || state.right_tab == RightTab::SideChat) {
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
            case RightTab::SideChat: {
                impl.refresh_side_chats(false);
                impl.side_chat_bring_hits.clear();
                impl.side_chat_copy_hits.clear();
                constexpr float kSideChatPanePad = 14.f;
                constexpr float kSideChatCardPad = 10.f;
                constexpr float kSideChatCardGap = 10.f;
                constexpr float kSideChatBtnH = 24.f;

                const float x = view_area.x + kSideChatPanePad;
                const float w = std::max(60.f, view_area.w - 2.f * kSideChatPanePad);
                float y = view_area.y + kSideChatPanePad;

                const std::optional<SideChatStatusRow> active_sc = side_chat_status(state);
                const bool has_active_for_parent =
                    active_sc.has_value() && active_sc->parent_id == state.active_session_id;
                if (!has_active_for_parent && impl.side_chat_cache.empty()) {
                    const std::string empty_msg =
                        "No side chats for this thread \xE2\x80\x94 type /side <question> "
                        "in the composer to ask without polluting context.";
                    const auto lines = r.wrap_text(empty_msg, w, metrics::TEXT_UI_SM, FontStyle::Ui);
                    const float lh = r.line_height(metrics::TEXT_UI_SM, FontStyle::Ui) + 3.f;
                    for (const auto& sp : lines) {
                        r.push_text(std::string_view(empty_msg.data() + sp.start, sp.end - sp.start),
                                    {x, y}, metrics::TEXT_UI_SM, th.text_tertiary, FontStyle::Ui);
                        y += lh;
                    }
                    break;
                }

                auto draw_side_card = [&](const std::string& prompt,
                                          const std::string& status,
                                          const std::string& body,
                                          bool is_error,
                                          bool can_bring_back,
                                          const std::string& op_id,
                                          const std::string& quote_to_copy) {
                    if (y > view_area.bottom() - 8.f) return;
                    const float inner_w = std::max(40.f, w - 2.f * kSideChatCardPad);
                    const float lh_sm = r.line_height(metrics::TEXT_UI_SM, FontStyle::Ui) + 2.f;
                    const float lh_xs = r.line_height(metrics::TEXT_UI_XS, FontStyle::Ui);
                    const std::string p_shown =
                        shell::ellipsize(r, prompt, std::max(24.f, inner_w - 72.f),
                                         metrics::TEXT_UI_SM, FontStyle::UiMedium);
                    std::vector<ByteSpan> body_lines;
                    if (!body.empty()) {
                        body_lines = r.wrap_text(body, inner_w, metrics::TEXT_UI_XS, FontStyle::Ui);
                        if (body_lines.size() > 6) body_lines.resize(6);
                    }
                    const bool has_btn = can_bring_back || !quote_to_copy.empty();
                    const float card_h = kSideChatCardPad + lh_sm +
                                         (body_lines.empty() ? 0.f : 6.f + static_cast<float>(body_lines.size()) * (lh_xs + 2.f)) +
                                         (has_btn ? 8.f + kSideChatBtnH : 0.f) + kSideChatCardPad;
                    const Rect card{x, y, w, card_h};
                    r.push_quad(card, th.card_bg, metrics::RADIUS_MD, 1.f, th.border);
                    float cy = y + kSideChatCardPad;
                    r.push_text(p_shown, {x + kSideChatCardPad, cy}, metrics::TEXT_UI_SM,
                                th.foreground, FontStyle::UiMedium);
                    const Color st_col = is_error ? th.destructive
                                                  : (status == "completed" ? th.success : th.warning);
                    const float sw = r.measure_text(status, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                    r.push_text(status, {card.right() - kSideChatCardPad - sw, cy + 1.f},
                                metrics::TEXT_UI_XS, st_col, FontStyle::UiMedium);
                    cy += lh_sm;
                    if (!body_lines.empty()) {
                        cy += 6.f;
                        for (const auto& sp : body_lines) {
                            r.push_text(std::string_view(body.data() + sp.start, sp.end - sp.start),
                                        {x + kSideChatCardPad, cy}, metrics::TEXT_UI_XS,
                                        is_error ? th.destructive : th.text_secondary, FontStyle::Ui);
                            cy += lh_xs + 2.f;
                        }
                    }
                    if (has_btn) {
                        cy += 8.f;
                        const char* lbl = can_bring_back ? "Bring back" : "Copy quote";
                        const float bw = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w + 18.f;
                        const Rect btn{card.right() - kSideChatCardPad - bw, cy, bw, kSideChatBtnH};
                        r.push_quad(btn, can_bring_back ? th.btn_primary_bg : th.btn_secondary_bg,
                                    kSideChatBtnH * 0.5f);
                        const float tw = r.measure_text(lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
                        r.push_text(lbl, {btn.x + (btn.w - tw) * 0.5f,
                                          btn.y + (btn.h - r.line_height(metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f},
                                    metrics::TEXT_UI_XS,
                                    can_bring_back ? th.btn_primary_fg : th.foreground,
                                    FontStyle::UiMedium);
                        if (can_bring_back) {
                            impl.side_chat_bring_hits.emplace_back(btn, op_id);
                        } else {
                            impl.side_chat_copy_hits.emplace_back(btn, quote_to_copy);
                        }
                    }
                    y += card_h + kSideChatCardGap;
                };

                std::string seen_id;
                if (has_active_for_parent) {
                    seen_id = active_sc->side_chat_id;
                    const bool is_err = active_sc->status == "failed" || active_sc->status == "timeout";
                    const bool can_bb = active_sc->answer_complete && !active_sc->delivered &&
                                        !active_sc->bring_back_in_flight;
                    const std::string body = is_err ? active_sc->error : active_sc->answer;
                    const std::string quote = !active_sc->quote.empty()
                                                  ? active_sc->quote
                                                  : (active_sc->answer.empty() ? std::string() : side_chat_quote(active_sc->answer));
                    draw_side_card(active_sc->prompt, active_sc->status, body, is_err,
                                   can_bb, active_sc->operation_id, can_bb ? std::string() : quote);
                }
                for (const auto& rec : impl.side_chat_cache) {
                    if (!seen_id.empty() && rec.id == seen_id) continue;
                    const bool is_err = rec.status == "failed" || rec.status == "timeout";
                    const std::string body = is_err ? rec.error : rec.answer;
                    const std::string quote = !rec.quote.empty()
                                                  ? rec.quote
                                                  : (rec.answer.empty() ? std::string() : side_chat_quote(rec.answer));
                    draw_side_card(rec.prompt, rec.status, body, is_err, false, "", quote);
                }
                break;
            }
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
                return impl.terminal.handle_event(ev, view_area, state.window);
            case RightTab::Preview:
                return impl.file_preview.handle_event(ev, view_area);
            case RightTab::Plan:
                return true;
            case RightTab::SideChat:
                if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
                    for (const auto& [rc, op_id] : impl.side_chat_bring_hits) {
                        if (rc.contains(ev.pos)) {
                            (void)side_chat_bring_back(state, op_id);
                            return true;
                        }
                    }
                    for (const auto& [rc, quote] : impl.side_chat_copy_hits) {
                        if (rc.contains(ev.pos)) {
                            if (state.window) state.window->clipboard_set(quote);
                            state.push_toast("Quote copied");
                            return true;
                        }
                    }
                }
                return true;
        }
    }

    // Terminal needs keyboard events even when mouse is elsewhere (if focused).
    if (state.right_tab == RightTab::Terminal && impl.terminal.focused()) {
        if (ev.type == InputEvent::Type::KeyDown ||
            ev.type == InputEvent::Type::TextInput ||
            ev.type == InputEvent::Type::MouseUp) {
            return impl.terminal.handle_event(ev, view_area, state.window);
        }
    }

    return false;
}

}  // namespace greencode::ui
