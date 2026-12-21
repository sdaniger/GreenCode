// Collapsible sidebar: workspace navigation (header, new thread, quick filter,
// project groups with thread rows, Chats section) and the Settings navigation
// list. Rendered as a flush inset Synara panel with rounded left corners only.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace greencode::ui {
namespace {

struct ProjectGroup {
    std::filesystem::path path;
    std::string key;
    std::vector<const SessionMeta*> threads;
};

// Assign each active session to the first project whose path contains its
// cwd; everything else lands in the unassigned ("Chats") bucket. Snoozed
// threads are partitioned out beforehand (partition_snoozed_sessions).
void group_sessions(const AppState& st, const std::vector<const SessionMeta*>& active,
                    std::vector<ProjectGroup>& groups,
                    std::vector<const SessionMeta*>& unassigned) {
    groups.clear();
    unassigned.clear();
    for (const auto& p : st.projects) {
        groups.push_back(ProjectGroup{p, shell::path_key(p), {}});
    }
    for (const SessionMeta* meta : active) {
        bool placed = false;
        for (auto& g : groups) {
            if (shell::path_within(meta->cwd, g.path)) {
                g.threads.push_back(meta);
                placed = true;
                break;
            }
        }
        if (!placed) unassigned.push_back(meta);
    }
    // Pinned threads float to the top of their group (Synara).
    auto pinned_first = [](std::vector<const SessionMeta*>& v) {
        std::stable_partition(v.begin(), v.end(), [](const SessionMeta* m) { return m->pinned; });
    };
    for (auto& g : groups) pinned_first(g.threads);
    pinned_first(unassigned);
    // Pinned projects float to the top of the Projects list.
    std::stable_partition(groups.begin(), groups.end(),
                          [&st](const ProjectGroup& g) { return st.is_project_pinned(g.path); });
}

SessionMeta* find_meta(AppState& st, const std::string& id) {
    for (auto& m : st.sessions)
        if (m.id == id) return &m;
    return nullptr;
}

bool thread_running(const AppState& st, const std::string& id) {
    auto it = st.runtimes.find(id);
    return it != st.runtimes.end() && it->second && it->second->running;
}

struct MenuItem {
    const char* id;
    IconId icon;
};

constexpr const char* kChatsKey = "__chats__";
constexpr const char* kSnoozedKey = "__snoozed__";
constexpr const char* kNeedsYouKey = "__needs_you__";
constexpr const char* kHubsKey = "__hubs__";

}  // namespace

// Split the session list into active vs snoozed for the sidebar (snoozed
// sorted by soonest wake first, mirroring Synara's snoozed shelf). Exposed
// outside the anonymous namespace so the headless harness can exercise the
// exact filtering the sidebar renders.
void partition_snoozed_sessions(const AppState& st, uint64_t now_ms,
                                std::vector<const SessionMeta*>& active,
                                std::vector<const SessionMeta*>& snoozed) {
    active.clear();
    snoozed.clear();
    for (const auto& meta : st.sessions) {
        if (thread_is_snoozed(meta, now_ms)) {
            snoozed.push_back(&meta);
        } else {
            active.push_back(&meta);
        }
    }
    std::sort(snoozed.begin(), snoozed.end(),
              [](const SessionMeta* a, const SessionMeta* b) {
                  return a->snoozed_until < b->snoozed_until;
              });
}

// L14: the exact empty-draft predicate the sidebar render applies (see
// internal.hpp). Only AppState-owned ephemeral IDs are eligible; disk
// emptiness is deliberately NOT a draft signal.
bool session_is_empty_draft(const AppState& st, const SessionMeta& meta) {
    // Old already-persisted empty threads fail visible. They are never deleted
    // or hidden merely because they have no title/messages, and this predicate
    // performs no store/filesystem reads that could create a mutation lock.
    if (!st.is_ephemeral_draft(meta.id)) return false;
    // A user-assigned title makes the in-memory draft visibly meaningful, but
    // does not promote it; the first real prompt still owns persistence.
    if (!meta.title.empty()) return false;
    // The active draft stays visible where the first message will be sent.
    if (st.route == RouteKind::Thread && st.active_session_id == meta.id) return false;

    // Local command output is real in-memory content even though it is not a
    // persisted user message. Such a draft remains visible without disk I/O.
    const auto rit = st.runtimes.find(meta.id);
    if (rit != st.runtimes.end() && rit->second && !rit->second->turns.empty()) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Sidebar frame
// ---------------------------------------------------------------------------

void ShellView::Impl::render_sidebar(IRenderer& r) {
    AppState& st = state;
    shell::ShellHits& H = hits;
    const Rect panel = layout.sidebar;
    if (panel.empty()) return;

    // The panel backdrop is drawn by render_frame (flush inset card with
    // rounded TL+BL corners). Here we only clip and render the content.
    r.push_clip(panel);
    const float x = panel.x + shell::kSidebarPadX;
    const float w = panel.w - 2.f * shell::kSidebarPadX;
    if (st.route == RouteKind::Settings) {
        float settings_y = panel.y + 8.f;
        render_sidebar_settings(r, x, settings_y, w);
        r.pop_clip();
        return;
    }
    float y = panel.y + 8.f;
    render_sidebar_workspace(r, x, y, w);
    H.sidebar_content_height = std::max(0.f, y + sidebar_scroll - panel.y);
    r.pop_clip();

    const float max_scroll = std::max(0.f, H.sidebar_content_height - panel.h);
    if (sidebar_scroll > max_scroll) sidebar_scroll = max_scroll;
}

// ---------------------------------------------------------------------------
// Workspace navigation
// ---------------------------------------------------------------------------

static std::string format_relative_time_compact(const AppState& st, uint64_t updated_ms, uint64_t now_ms) {
    if (updated_ms < 1000000000000ULL || now_ms < updated_ms) return {};
    const uint64_t diff_s = (now_ms - updated_ms) / 1000;
    const bool ja = is_ja(st);
    if (diff_s < 60) return ja ? "今" : "now";
    const uint64_t diff_m = diff_s / 60;
    if (diff_m < 60) return std::to_string(diff_m) + (ja ? "分" : "m");
    const uint64_t diff_h = diff_m / 60;
    if (diff_h < 24) return std::to_string(diff_h) + (ja ? "時間" : "h");
    const uint64_t diff_d = diff_h / 24;
    if (diff_d < 7) return std::to_string(diff_d) + (ja ? "日" : "d");
    const uint64_t diff_w = diff_d / 7;
    if (diff_d < 30) return std::to_string(diff_w) + (ja ? "週" : "w");
    const uint64_t diff_mo = std::max<uint64_t>(1, diff_d / 30);
    return std::to_string(diff_mo) + (ja ? "ヶ月" : "mo");
}

void ShellView::Impl::render_sidebar_workspace(IRenderer& r, float x, float& y, float w) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Point mp = mouse;

    // ── Header row (h=40): bold 16px "GreenCode" + ChevronDown, Search + NewThread ──
    {
        const Rect header{x, y, w, shell::kSidebarHeaderHeight};

        // Title + chevron on the left.
        const float title_w = r.measure_text("GreenCode", 16.f, FontStyle::UiBold).w;
        r.push_clipped_text("GreenCode", {x + 4.f, header.y, title_w + 4.f, header.h}, 16.f,
                            tk.foreground, FontStyle::UiBold, true);
        const Rect chevron{x + 4.f + title_w + 4.f, header.y + (header.h - 14.f) * 0.5f, 14.f,
                           14.f};
        const bool chevron_hovered =
            Rect{x, header.y, chevron.right() + 4.f - x, header.h}.contains(mp);
        r.draw_icon(IconId::ChevronDown, chevron,
                    chevron_hovered ? tk.foreground : tk.text_tertiary);
        H.sidebar_header_chevron = {x, header.y, chevron.right() + 4.f - x, header.h};

        // Search + Add Folder buttons on the right.
        const Rect add_btn{header.right() - 28.f, header.y + (header.h - 28.f) * 0.5f, 28.f,
                           28.f};
        const Rect search_btn{add_btn.x - 30.f, add_btn.y, 28.f, 28.f};
        auto draw_small = [&](Rect rc, IconId icon, Rect& hit) {
            const bool hovered = rc.contains(mp);
            if (hovered) r.push_quad(rc, tk.list_hover, metrics::RADIUS_SM);
            r.draw_icon(icon, shell::centered_rect(rc, 15.f, 15.f),
                        hovered ? tk.foreground : tk.text_tertiary);
            hit = rc;
        };
        draw_small(search_btn, IconId::Search, H.sidebar_search);
        draw_small(add_btn, IconId::Plus, H.sidebar_add_folder);
        y += header.h + 2.f;
    }

    // ── "New thread" button row (h=32) ─────────────────────────────────────
    {
        const Rect row{x, y, w, 32.f};
        const bool hovered = row.contains(mp);
        if (hovered) r.push_quad(row, tk.list_hover, metrics::RADIUS_MD);
        r.draw_icon(IconId::NewThread, {row.x + 8.f, row.y + 8.f, 16.f, 16.f},
                    hovered ? tk.foreground : tk.text_secondary);
        r.push_clipped_text(tr(st, "New thread", "新しいスレッド"), {row.x + 32.f, row.y, w - 38.f, row.h},
                            metrics::TEXT_UI, tk.foreground, FontStyle::UiMedium, true);
        H.sidebar_new_thread = row;
        y += row.h + 6.f;
    }

    // ── Quick filter input, visible while searching ────────────────────────
    if (st.search_focused || !st.sidebar_filter.empty()) {
        const Rect filter{x, y, w, 28.f};
        r.push_quad(filter, tk.editor_bg, metrics::RADIUS_SM, 1.f,
                    st.search_focused ? tk.border_focus : tk.border);
        r.draw_icon(IconId::Search, {filter.x + 8.f, filter.y + 7.f, 14.f, 14.f},
                    tk.text_tertiary);
        const std::string filter_disp = st.sidebar_filter + sidebar_ime_marked;
        const bool empty = filter_disp.empty();
        const std::string shown = empty ? std::string(tr(st, "Filter threads...", "スレッドを絞り込む..."))
                                        : filter_disp;
        const Color fg = empty ? tk.text_tertiary : tk.foreground;
        r.push_clipped_text(shown, {filter.x + 28.f, filter.y, filter.w - 34.f, filter.h},
                            metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
        if (st.search_focused) {
            const float caret_a =
                sidebar_ime_marked.empty() ? caret_blink(r, r.animation_time()) : 1.f;
            const float tw =
                r.measure_text(filter_disp, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            const float caret_x = std::min(filter.x + 28.f + tw, filter.right() - 6.f);
            r.push_quad({caret_x, filter.y + 6.f, 1.5f, filter.h - 12.f},
                        tk.accent.mul_alpha(caret_a));
        }
        H.sidebar_filter = filter;
        if (st.window) st.window->set_ime_rect(filter);
        y += filter.h + 8.f;
    }

    auto thread_visible = [&](const SessionMeta& meta) {
        if (st.sidebar_filter.empty()) return true;
        return shell::contains_case_insensitive(meta.title, st.sidebar_filter) ||
               shell::contains_case_insensitive(shell::path_basename(meta.cwd),
                                                st.sidebar_filter);
    };

    // One clock read per frame drives every snooze decision below.
    const uint64_t now_ms = unix_time_ms();

    auto render_section_header = [&](const char* label) {
        r.push_clipped_text(label, {x + 4.f, y, w - 8.f, 18.f}, metrics::TEXT_UI_SM,
                            tk.text_tertiary, FontStyle::UiSemiBold, true);
        y += 22.f;
    };

    auto render_thread_row = [&](float row_x, float row_w, const SessionMeta& meta) {
        const Rect row{row_x, y, row_w, shell::kSidebarThreadRowHeight};
        const bool active =
            st.route == RouteKind::Thread && st.active_session_id == meta.id;
        const bool hovered = row.contains(mp);
        uint64_t row_hash = 1469598103934665603ull;
        for (unsigned char ch : meta.id) { row_hash ^= ch; row_hash *= 1099511628211ull; }
        const float rht = r.animate_value(row_hash ^ 0x51DEBA01ull, hovered ? 1.f : 0.f, 18.f);
        if (active) {
            r.push_quad(row, tk.list_active, metrics::RADIUS_MD);
        } else if (rht > 0.01f) {
            r.push_quad(row, tk.list_hover.mul_alpha(rht), metrics::RADIUS_MD);
        }

        // Leading 14x14 provider badge (or animated spinner while running).
        const std::string provider = shell::provider_of_thread(meta);
        const Color accent = shell::provider_accent_color(provider, tk);
        const Rect badge_rc{row.x + 6.f, row.y + (row.h - 14.f) * 0.5f, 14.f, 14.f};

        bool running = false;
        const auto rit = st.runtimes.find(meta.id);
        if (rit != st.runtimes.end() && rit->second) running = rit->second->running;
        const bool snoozed = thread_is_snoozed(meta, now_ms);
        const bool needs_user = rit != st.runtimes.end() && rit->second &&
                                (rit->second->pending_permission || rit->second->pending_question);
        if (needs_user) {
            r.draw_icon(IconId::AlertCircle, badge_rc, tk.warning);
        } else if (running) {
            r.draw_icon(IconId::Spinner, badge_rc, tk.text_secondary, r.animation_time() * 1.6f);
        } else {
            r.draw_provider_badge(provider, badge_rc, accent);
        }

        const float text_x = badge_rc.right() + 6.f;

        // Inline rename field replaces the title while editing.
        if (renaming_id == meta.id) {
            const Rect field{text_x - 2.f, row.y + 3.f, row.right() - text_x - 2.f, row.h - 6.f};
            r.push_quad(field, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border_focus);
            const Rect text_rc{field.x + 5.f, field.y, field.w - 10.f, field.h};
            const std::string rename_disp = rename_buf + sidebar_ime_marked;
            r.push_clipped_text(rename_disp, text_rc, metrics::TEXT_UI, tk.foreground, FontStyle::Ui,
                                true);
            {
                const float caret_a =
                    sidebar_ime_marked.empty() ? caret_blink(r, r.animation_time()) : 1.f;
                const float tw = r.measure_text(rename_disp, metrics::TEXT_UI, FontStyle::Ui).w;
                r.push_quad({std::min(text_rc.x + tw, field.right() - 4.f), field.y + 4.f, 1.5f,
                             field.h - 8.f},
                            tk.accent.mul_alpha(caret_a));
            }
            if (st.window) st.window->set_ime_rect(field);
            H.sidebar_rename_field = field;
            H.sidebar_threads.push_back({row, meta.id});
            y += row.h;
            return;
        }

        // Hover actions (Pin / Archive), otherwise pin marker and unread dot.
        // Snoozed rows swap the hover actions for a one-click wake (Sun).
        float trailing = row.right() - 6.f;
        if (hovered && !running && snoozed) {
            const Rect wake{trailing - 22.f, row.y + (row.h - 22.f) * 0.5f, 22.f, 22.f};
            const bool over = wake.contains(mp);
            if (over) r.push_quad(wake, tk.list_active, metrics::RADIUS_SM);
            r.draw_icon(IconId::Sun, shell::centered_rect(wake, 13.f, 13.f),
                        over ? tk.foreground : tk.text_tertiary);
            H.sidebar_thread_unsnooze.push_back({wake, meta.id});
            trailing = wake.x - 2.f;
        } else if (hovered && !running) {
            const Rect arch{trailing - 22.f, row.y + (row.h - 22.f) * 0.5f, 22.f, 22.f};
            const Rect pin{arch.x - 24.f, arch.y, 22.f, 22.f};
            for (auto [rc, icon, list] :
                 {std::tuple{arch, IconId::Archive, &H.sidebar_thread_archive},
                  std::tuple{pin, IconId::Pin, &H.sidebar_thread_pin}}) {
                const bool over = rc.contains(mp);
                if (over) r.push_quad(rc, tk.list_active, metrics::RADIUS_SM);
                const bool lit = over || (icon == IconId::Pin && meta.pinned);
                r.draw_icon(icon, shell::centered_rect(rc, 13.f, 13.f),
                            lit ? tk.foreground : tk.text_tertiary);
                list->push_back({rc, meta.id});
            }
            trailing = pin.x - 2.f;
        } else if (meta.pinned) {
            r.draw_icon(IconId::Pin, {trailing - 13.f, row.y + (row.h - 13.f) * 0.5f, 13.f, 13.f},
                        tk.text_tertiary);
            trailing -= 17.f;
        }
        if (snoozed && !hovered) {
            // Wake-time label ("in 2h"), right-aligned ahead of the unread dot.
            const std::string when = format_snooze_until(meta.snoozed_until, now_ms);
            if (!when.empty()) {
                const float ww = r.measure_text(when, metrics::TEXT_UI_SM, FontStyle::Ui).w;
                r.push_clipped_text(when, {trailing - ww - 2.f, row.y, ww + 2.f, row.h},
                                    metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);
                trailing -= ww + 8.f;
            }
        }
        if (!running && meta.unread && !hovered) {
            r.push_quad({trailing - 8.f, row.y + row.h * 0.5f - 3.f, 6.f, 6.f}, tk.accent, 3.f);
            trailing -= 10.f;
        }
        if (!running && !hovered && !snoozed) {
            const std::string rel = format_relative_time_compact(st, meta.updated, now_ms);
            if (!rel.empty()) {
                const float rw = r.measure_text(rel, metrics::TEXT_UI_XS, FontStyle::Ui).w;
                if (trailing - rw - 8.f > text_x + 48.f) {
                    r.push_clipped_text(rel, {trailing - rw - 2.f, row.y, rw + 2.f, row.h},
                                        metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);
                    trailing -= rw + 6.f;
                }
            }
        }

        // 13px ellipsized title.
        const std::string title = meta.title.empty() ? "New thread" : meta.title;
        const float text_w = std::max(0.f, trailing - 4.f - text_x);
        if (text_w > 4.f) {
            const std::string shown =
                shell::ellipsize(r, title, text_w, metrics::TEXT_UI, FontStyle::Ui);
            r.push_clipped_text(shown, {text_x, row.y, text_w, row.h}, metrics::TEXT_UI,
                                active ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
        }
        H.sidebar_threads.push_back({row, meta.id});
        y += row.h;
    };

    // One "Needs you" row: workflow name + clipped pending question, a
    // waiting-time (or timeout) label, and actions. Binary gates keep the
    // hover ✓/✗/■ cluster; object-form gates render one pill PER DECLARED
    // CHOICE in a strip below the text (a requireReason pill carries a " *"
    // marker + amber outline and opens an inline reason input instead of
    // dispatching). While an answer is in flight the row shows a spinner and
    // every action is greyed out and inert (no hit regions registered).
    auto render_approval_row = [&](float row_x, float row_w, const PendingApprovalRow& row,
                                   uint64_t now_ms) {
        constexpr float kTextH = 44.f;   // name + question block (binary row height)
        constexpr float kStripH = 24.f;  // choice-pill / reason-input band
        constexpr float kPillH = 20.f;
        const bool has_choices = !row.choices.empty();
        const bool in_flight = approval_answer_in_flight(st, row.run_id);
        const bool reason_open = has_choices && !in_flight && !approval_reason_run_id.empty() &&
                                 approval_reason_run_id == row.run_id;
        const Rect rc{row_x, y, row_w, kTextH + (has_choices ? kStripH : 0.f)};
        const bool hovered = rc.contains(mp);
        if (hovered) r.push_quad(rc, tk.list_hover, metrics::RADIUS_MD);

        // Leading glyph: animated spinner while the answer is in flight.
        const Rect badge{rc.x + 6.f, rc.y + (kTextH - 14.f) * 0.5f, 14.f, 14.f};
        if (in_flight) {
            r.draw_icon(IconId::Spinner, badge, tk.accent, r.animation_time() * 1.6f);
        } else {
            r.draw_icon(IconId::Workflows, badge, tk.warning);
        }
        const float text_x = badge.right() + 6.f;

        // ── Choice strip geometry (computed before the text lines: line 2
        //    shows the hovered pill's description as its tooltip line) ──
        struct PillGeom {
            Rect rc;
            const WorkflowApprovalChoice* choice;
        };
        std::vector<PillGeom> pills;
        Rect strip_cancel{};
        Rect reason_field{};
        const float strip_y = rc.y + kTextH + 2.f;
        if (has_choices && reason_open) {
            reason_field = {text_x, strip_y, rc.right() - 6.f - text_x, kPillH};
        } else if (has_choices) {
            // Compact cancel (withdraw) button at the strip's right end.
            strip_cancel = {rc.right() - 6.f - kPillH, strip_y, kPillH, kPillH};
            float px = text_x;
            const float max_right = strip_cancel.x - 6.f;
            for (const auto& c : row.choices) {
                const std::string label = c.value + (c.require_reason ? " *" : "");
                const float tw = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::Ui).w;
                const float pw = std::min(tw + 12.f, max_right - px);
                if (pw < 16.f) break;  // no room for another pill
                pills.push_back({{px, strip_y, pw, kPillH}, &c});
                px += pw + 4.f;
            }
        }
        const WorkflowApprovalChoice* hovered_pill = nullptr;
        if (!in_flight && !reason_open) {
            for (const auto& p : pills) {
                if (p.rc.contains(mp)) {
                    hovered_pill = p.choice;
                    break;
                }
            }
        }

        // Trailing action cluster: binary gates keep the hover ✓/✗/■ actions
        // (spanning BOTH text lines, y+11..y+33); every row shows its
        // waiting/timeout label on the NAME line otherwise. The cluster width
        // is RESERVED for binary rows whether hovered or not, so both text
        // lines keep the exact same width while the user moves onto the
        // buttons — hovering never re-clips the text mid-decision, and the
        // buttons never overlay it.
        constexpr float kBtnSize = 22.f;
        constexpr float kBtnStep = 24.f;  // button pitch (22px button + 2px gap)
        constexpr float kClusterW = 3.f * kBtnSize + 2.f * (kBtnStep - kBtnSize);  // 70
        float label_x = 0.f;  // left edge of the waiting/timeout label (0 = none drawn)
        if (hovered && !has_choices) {
            const Rect cancel_rc{rc.right() - 6.f - kBtnSize,
                                 rc.y + (kTextH - kBtnSize) * 0.5f, kBtnSize, kBtnSize};
            const Rect reject_rc{cancel_rc.x - kBtnStep, cancel_rc.y, kBtnSize, kBtnSize};
            const Rect approve_rc{reject_rc.x - kBtnStep, reject_rc.y, kBtnSize, kBtnSize};
            auto draw_btn = [&](Rect brc, IconId icon, Color lit,
                                std::vector<shell::ShellHits::KeyedHit>& out) {
                const bool over = !in_flight && brc.contains(mp);
                if (over) r.push_quad(brc, tk.list_active, metrics::RADIUS_SM);
                const Color c = in_flight ? tk.text_tertiary : (over ? lit : tk.text_tertiary);
                r.draw_icon(icon, shell::centered_rect(brc, 13.f, 13.f), c);
                if (!in_flight) out.push_back({brc, row.run_id});
            };
            draw_btn(approve_rc, IconId::Check, tk.success, H.sidebar_approval_approve);
            draw_btn(reject_rc, IconId::Close, tk.destructive, H.sidebar_approval_reject);
            draw_btn(cancel_rc, IconId::StopSquare, tk.foreground, H.sidebar_approval_cancel);
        } else {
            std::string label;
            Color label_color = tk.text_tertiary;
            if (in_flight) {
                label = "answering...";
            } else if (row.approval_timeout_ms > 0) {
                label = format_approval_timeout_left(row.approval_requested_at,
                                                     row.approval_timeout_ms, now_ms);
                label_color = tk.warning;
            } else {
                label = format_waiting_since(row.approval_requested_at, now_ms);
            }
            if (!label.empty()) {
                const float lw = r.measure_text(label, metrics::TEXT_UI_SM, FontStyle::Ui).w;
                label_x = rc.right() - 6.f - lw - 2.f;
                r.push_clipped_text(label, {label_x, rc.y + 3.f, lw + 2.f, 16.f},
                                    metrics::TEXT_UI_SM, label_color, FontStyle::Ui, true);
            }
        }

        // Text-line widths. The two lines have different right boundaries:
        //  - the hover ✓/✗/■ cluster (binary rows) spans y+11..y+33 and so
        //    overlaps BOTH the name line (y+3..y+21) and the question line
        //    (y+23..y+39): both lines keep the cluster reserve, hovered or
        //    not, so hovering never re-clips the question mid-decision;
        //  - the waiting/timeout label sits on the NAME line only
        //    (y+3..y+19): its reserve applies to the name line only. Choice
        //    rows keep the question line at its full previous width (the
        //    label never conflicted with it).
        const float full_w = std::max(0.f, rc.right() - 6.f - 4.f - text_x);
        float name_w = full_w;
        float question_w = full_w;
        if (!has_choices) {
            const float cluster_w =
                std::max(0.f, rc.right() - 6.f - kClusterW - 6.f - 4.f - text_x);
            name_w = std::min(name_w, cluster_w);
            question_w = std::min(question_w, cluster_w);
        }
        if (label_x > 0.f) {
            name_w = std::min(name_w, std::max(0.f, label_x - 8.f - text_x));
        }

        // Two text lines: workflow name, then the pending question — or the
        // hovered choice's description (pill tooltip line), or the reason
        // hint while the inline reason input is open.
        std::string shown_name;
        std::string shown_question;
        std::string full_question;
        if (name_w > 4.f) {
            const std::string name = row.workflow_name.empty() ? row.run_id : row.workflow_name;
            shown_name =
                shell::ellipsize(r, name, name_w, metrics::TEXT_UI, FontStyle::UiMedium);
            r.push_clipped_text(shown_name, {text_x, rc.y + 3.f, name_w, 18.f}, metrics::TEXT_UI,
                                in_flight ? tk.text_tertiary : tk.text_secondary,
                                FontStyle::UiMedium, true);
        }
        if (question_w > 4.f) {
            std::string question = row.question.empty() ? row.step : row.question;
            question = shell::one_line(std::move(question));
            full_question = question;
            Color q_color = tk.text_tertiary;
            if (reason_open) {
                question = "Reason required for '" + approval_reason_choice + "'";
                q_color = tk.warning;
            } else if (hovered_pill && !hovered_pill->description.empty()) {
                question = shell::one_line(hovered_pill->description);
                q_color = tk.text_secondary;
            }
            if (!question.empty()) {
                shown_question =
                    shell::ellipsize(r, question, question_w, metrics::TEXT_UI_SM, FontStyle::Ui);
                r.push_clipped_text(shown_question, {text_x, rc.y + 23.f, question_w, 16.f},
                                    metrics::TEXT_UI_SM, q_color, FontStyle::Ui, true);
            }
        }
        // Hover tooltip supplement: the full question (or workflow name)
        // whenever the ellipsized lines truncate it. The primary fix above is
        // the stable reserved text region; this guarantees the full text
        // stays readable while the user decides.
        if (hovered && !in_flight) {
            const std::string name = row.workflow_name.empty() ? row.run_id : row.workflow_name;
            if (!reason_open && !hovered_pill && !full_question.empty() &&
                shown_question != full_question) {
                tooltip_text = full_question;
                tooltip_anchor = rc;
            } else if (shown_name != name) {
                tooltip_text = name;
                tooltip_anchor = rc;
            }
        }

        // ── Choice strip: one pill per declared choice (+ cancel), or the
        //    inline reason input while a requireReason answer is edited ──
        if (has_choices) {
            if (reason_open) {
                // Inline reason input (same pattern as the snooze custom
                // duration field): Enter submits, Esc cancels.
                r.push_quad(reason_field, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border_focus);
                const std::string reason_disp = approval_reason_buf + sidebar_ime_marked;
                const bool empty = reason_disp.empty();
                const std::string shown = empty ? "Reason text (Enter sends)"
                                                : reason_disp;
                const Color fg = empty ? tk.text_tertiary : tk.foreground;
                r.push_clipped_text(shown,
                                    {reason_field.x + 6.f, reason_field.y, reason_field.w - 12.f,
                                     reason_field.h},
                                    metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
                {
                    const float caret_a =
                        sidebar_ime_marked.empty() ? caret_blink(r, r.animation_time()) : 1.f;
                    const float tw = r.measure_text(reason_disp, metrics::TEXT_UI_SM,
                                                    FontStyle::Ui)
                                         .w;
                    r.push_quad({std::min(reason_field.x + 6.f + tw, reason_field.right() - 4.f),
                                 reason_field.y + 4.f, 1.5f, reason_field.h - 8.f},
                                tk.accent.mul_alpha(caret_a));
                }
                if (st.window) st.window->set_ime_rect(reason_field);
                H.sidebar_approval_reason_field = reason_field;
            } else {
                for (const auto& p : pills) {
                    const bool over = !in_flight && p.rc.contains(mp);
                    const bool req = p.choice->require_reason;
                    r.push_quad(p.rc, over ? tk.list_active : tk.list_hover, metrics::RADIUS_SM,
                                1.f, req ? tk.warning : tk.border);
                    std::string label = p.choice->value + (req ? " *" : "");
                    label = shell::ellipsize(r, label, p.rc.w - 10.f, metrics::TEXT_UI_SM,
                                             FontStyle::Ui);
                    const Color fg = in_flight ? tk.text_tertiary
                                    : over    ? tk.foreground
                                              : tk.text_secondary;
                    r.push_clipped_text(label, {p.rc.x + 5.f, p.rc.y, p.rc.w - 10.f, p.rc.h},
                                        metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
                    if (!in_flight) {
                        H.sidebar_approval_choices.push_back(
                            {p.rc, row.run_id, p.choice->value, req});
                    }
                }
                // Compact cancel (withdraw) at the strip's right end.
                const bool over_cancel = !in_flight && strip_cancel.contains(mp);
                if (over_cancel) r.push_quad(strip_cancel, tk.list_active, metrics::RADIUS_SM);
                r.draw_icon(IconId::StopSquare, shell::centered_rect(strip_cancel, 11.f, 11.f),
                            in_flight ? tk.text_tertiary
                                      : (over_cancel ? tk.foreground : tk.text_tertiary));
                if (!in_flight) H.sidebar_approval_cancel.push_back({strip_cancel, row.run_id});
            }
        }
        y += rc.h;
    };

    auto render_show_more = [&](float row_x, float row_w, const std::string& key, bool expanded) {
        const Rect more{row_x, y, row_w, 24.f};
        const bool hovered = more.contains(mp);
        if (hovered) r.push_quad(more, tk.list_hover, metrics::RADIUS_SM);
        r.push_clipped_text(expanded ? tr(st, "Show less", "折りたたむ")
                                     : tr(st, "Show more", "もっと見る"),
                            {more.x + 24.f, more.y, more.w - 28.f, more.h},
                            metrics::TEXT_UI_SM,
                            hovered ? tk.text_secondary : tk.text_tertiary, FontStyle::Ui, true);
        H.sidebar_show_more.push_back({more, key});
        y += more.h;
    };

    // ── Group sessions under projects (snoozed threads parked separately) ──
    std::vector<ProjectGroup> groups;
    std::vector<const SessionMeta*> unassigned;
    std::vector<const SessionMeta*> active_ptrs;
    std::vector<const SessionMeta*> snoozed_ptrs;
    partition_snoozed_sessions(st, now_ms, active_ptrs, snoozed_ptrs);
    // L14: inactive, explicitly tracked empty drafts stay out of sidebar lists
    // but remain reachable via their tabs and the command palette (whose model
    // is the merged AppState::sessions view). They have no disk record. Legacy
    // persisted empty threads do not match the predicate and stay visible.
    auto hide_empty_drafts = [&](std::vector<const SessionMeta*>& v) {
        v.erase(std::remove_if(v.begin(), v.end(),
                               [&](const SessionMeta* m) {
                                   return m->temporary || session_is_empty_draft(st, *m);
                               }),
                v.end());
    };
    hide_empty_drafts(active_ptrs);
    hide_empty_drafts(snoozed_ptrs);
    group_sessions(st, active_ptrs, groups, unassigned);

    // Threads that want attention are lifted out of their project or Chats and
    // listed first, each once.
    enum { kNeeds, kRunning, kReview, kStateCount };
    std::vector<const SessionMeta*> by_state[kStateCount];
    auto lift_by_state = [&](std::vector<const SessionMeta*>& threads) {
        std::erase_if(threads, [&](const SessionMeta* m) {
            const auto it = st.runtimes.find(m->id);
            const ThreadRuntime* rt = it != st.runtimes.end() ? it->second.get() : nullptr;
            int state = m->unread ? kReview : kStateCount;
            if (rt && (rt->pending_permission || rt->pending_question)) state = kNeeds;
            else if (rt && rt->running) state = kRunning;
            if (state == kStateCount || !thread_visible(*m)) return false;
            by_state[state].push_back(m);
            return true;
        });
    };
    for (auto& g : groups) lift_by_state(g.threads);
    lift_by_state(unassigned);

    // Chats footer, pinned to the sidebar bottom like Synara. Measured first so
    // the scrolling sections above are clipped to end where it starts.
    std::vector<const SessionMeta*> visible_chats;
    for (const SessionMeta* meta : unassigned) {
        if (thread_visible(*meta)) visible_chats.push_back(meta);
    }
    const Rect panel = layout.sidebar;
    const bool show_chats = !visible_chats.empty() || st.sidebar_filter.empty();
    const bool chats_open = !st.collapsed_projects[kChatsKey];  // open by default
    const bool chats_all = st.expanded_projects[kChatsKey];
    const size_t chat_rows =
        !chats_open ? 0
        : chats_all ? visible_chats.size()
                    : std::min(shell::kSidebarThreadPreview, visible_chats.size());
    float footer_h = 0.f;
    if (show_chats) {
        footer_h = 6.f + shell::kSidebarRowHeight + 8.f +
                   static_cast<float>(chat_rows) * shell::kSidebarThreadRowHeight +
                   (chats_open && visible_chats.size() > shell::kSidebarThreadPreview ? 24.f : 0.f);
        // A long Chats list scrolls inside the footer, capped at 45% of the panel.
        footer_h = std::min(footer_h, panel.h * 0.45f);
    }
    const Rect footer{panel.x, panel.bottom() - footer_h, panel.w, footer_h};
    const float scroll_top = y;
    const Rect body_clip{panel.x, scroll_top, panel.w, std::max(0.f, footer.y - scroll_top)};
    const size_t b_projects = H.sidebar_projects.size();
    const size_t b_project_new = H.sidebar_project_new.size();
    const size_t b_project_term = H.sidebar_project_terminal.size();
    const size_t b_project_rev = H.sidebar_project_review.size();
    const size_t b_project_pin = H.sidebar_project_pin.size();
    const size_t b_threads = H.sidebar_threads.size();
    const size_t b_pin = H.sidebar_thread_pin.size();
    const size_t b_archive = H.sidebar_thread_archive.size();
    const size_t b_unsnooze = H.sidebar_thread_unsnooze.size();
    const size_t b_more = H.sidebar_show_more.size();
    const size_t b_hubs = H.sidebar_hubs.size();
    const size_t b_hub_rm = H.sidebar_hub_remove.size();
    const size_t b_monitors = H.sidebar_monitors.size();
    const size_t b_sc_rows = H.sidebar_side_chat_rows.size();
    const size_t b_sc_bb = H.sidebar_side_chat_bring_back.size();
    const size_t b_app_ok = H.sidebar_approval_approve.size();
    const size_t b_app_no = H.sidebar_approval_reject.size();
    const size_t b_app_can = H.sidebar_approval_cancel.size();
    const size_t b_app_ch = H.sidebar_approval_choices.size();
    r.push_clip(body_clip);
    y = scroll_top - sidebar_scroll;

    const char* state_titles[kStateCount] = {tr(st, "Needs you", "要確認"),
                                             tr(st, "Running", "実行中"),
                                             tr(st, "Ready to review", "レビュー待ち")};
    for (int state = 0; state < kStateCount; ++state) {
        if (by_state[state].empty()) continue;
        render_section_header(state_titles[state]);
        for (const SessionMeta* m : by_state[state]) render_thread_row(x, w, *m);
        y += 8.f;
    }

    // Projects section.
    render_section_header(tr(st, "Projects", "プロジェクト"));
    for (auto& g : groups) {
        std::vector<const SessionMeta*> visible_threads;
        for (const SessionMeta* meta : g.threads) {
            if (thread_visible(*meta)) visible_threads.push_back(meta);
        }
        const bool name_matches =
            st.sidebar_filter.empty() ||
            shell::contains_case_insensitive(shell::path_basename(g.path), st.sidebar_filter);
        if (!name_matches && visible_threads.empty()) continue;

        // Clean project folder row (h=28, no arrow clutter).
        const bool collapsed = st.collapsed_projects[g.key];
        {
            const Rect row{x, y, w, shell::kSidebarRowHeight};
            const bool hovered = row.contains(mp);
            if (hovered) r.push_quad(row, tk.list_hover, metrics::RADIUS_SM);
            r.draw_icon(collapsed ? IconId::Folder : IconId::FolderOpen,
                        {row.x + 4.f, row.y + (row.h - 15.f) * 0.5f, 15.f, 15.f},
                        hovered ? tk.text_secondary : tk.text_tertiary);
            const std::string name = shell::path_basename(g.path);
            const bool pinned = st.is_project_pinned(g.path);
            // Hover reveals 4 right-to-left icons: Pin, Code review, Terminal, New thread.
            const float reserve = hovered ? (4.f * 22.f + 12.f) : (pinned ? 22.f : 8.f);
            const float name_w = std::max(0.f, w - 24.f - reserve);
            r.push_clipped_text(
                shell::ellipsize(r, name, name_w, metrics::TEXT_UI, FontStyle::UiMedium),
                {row.x + 24.f, row.y, name_w + 4.f, row.h}, metrics::TEXT_UI, tk.text_secondary,
                FontStyle::UiMedium, true);
            if (hovered) {
                const float by = row.y + (row.h - 22.f) * 0.5f;
                const Rect btn_new{row.right() - 24.f, by, 22.f, 22.f};
                const Rect btn_term{btn_new.x - 22.f, by, 22.f, 22.f};
                const Rect btn_rev{btn_term.x - 22.f, by, 22.f, 22.f};
                const Rect btn_pin{btn_rev.x - 22.f, by, 22.f, 22.f};
                auto draw_proj_btn = [&](Rect rc, IconId ic, bool lit,
                                         std::vector<shell::ShellHits::KeyedHit>& out) {
                    const bool over = rc.contains(mp);
                    if (over) r.push_quad(rc, tk.list_active, metrics::RADIUS_SM);
                    r.draw_icon(ic, rc.inset(4.f),
                                (over || lit) ? (lit ? tk.accent : tk.foreground) : tk.text_tertiary);
                    out.push_back({rc, g.path.string()});
                };
                draw_proj_btn(btn_new, IconId::NewThread, false, H.sidebar_project_new);
                draw_proj_btn(btn_term, IconId::Terminal, false, H.sidebar_project_terminal);
                draw_proj_btn(btn_rev, IconId::CodeReview, false, H.sidebar_project_review);
                draw_proj_btn(btn_pin, IconId::Pin, pinned, H.sidebar_project_pin);
            } else if (pinned) {
                r.draw_icon(IconId::Pin, {row.right() - 18.f, row.y + (row.h - 12.f) * 0.5f, 12.f, 12.f},
                            tk.accent.with_alpha(0.8f));
            }
            H.sidebar_projects.push_back({row, g.key});
            y += row.h;
        }
        if (collapsed) {
            y += 2.f;
            continue;
        }

        // Thread rows under expanded projects (indented 14px, up to 5 shown).
        const bool expanded = st.expanded_projects[g.key];
        const size_t limit =
            expanded ? visible_threads.size()
                     : std::min(shell::kSidebarThreadPreview, visible_threads.size());
        for (size_t i = 0; i < limit; ++i) {
            render_thread_row(x + shell::kSidebarThreadIndent, w - shell::kSidebarThreadIndent,
                              *visible_threads[i]);
        }
        if (visible_threads.size() > shell::kSidebarThreadPreview) {
            render_show_more(x + shell::kSidebarThreadIndent, w - shell::kSidebarThreadIndent,
                             g.key, expanded);
        }
        y += 4.f;
    }

    // ── Hubs section: Synara-style project hubs + coordinator identity ────
    // Rows come from the core-backed cache (hub_rows -> list_hubs()). A list
    // failure keeps the last good rows and shows the error inline instead of
    // bricking them; stale/quarantined records render with a warning marker
    // and stay removable. Clicking a row switches to the coordinator thread;
    // the hover remove button opens the confirmation overlay.
    const std::vector<HubSummary> hub_list = hub_rows(st);
    const std::string hub_error = hub_last_error(st);
    const size_t hub_quarantined = hub_quarantined_count(st);
    if (!hub_list.empty() || !hub_error.empty() || hub_quarantined > 0) {
        // Default-expanded (like Needs you): the hubs show without an extra
        // click; the header click toggles like every other section.
        const auto hub_exp_it = st.expanded_projects.find(kHubsKey);
        const bool hubs_expanded = hub_exp_it == st.expanded_projects.end() ? true : hub_exp_it->second;
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        const bool header_hovered = header.contains(mp);
        if (header_hovered) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Workflows,
                    {header.x + 4.f, header.y + (header.h - 13.f) * 0.5f, 13.f, 13.f},
                    header_hovered ? tk.text_secondary : tk.text_tertiary);
        r.push_clipped_text(tr(st, "Hubs", "ハブ"), {header.x + 22.f, header.y, w - 64.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        const std::string hub_count = std::to_string(hub_list.size());
        const float hcw = r.measure_text(hub_count, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w;
        r.push_clipped_text(hub_count, {header.right() - 36.f - hcw, header.y, hcw + 2.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        r.draw_icon(hubs_expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    {header.right() - 20.f, header.y + (header.h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        H.sidebar_hubs_header = header;
        y += header.h;
        if (hubs_expanded) {
            if (!hub_error.empty()) {
                // Inline error row: the last good rows (if any) still render
                // below it; the error never replaces them.
                const std::string shown = shell::ellipsize(r, "Hubs unavailable: " + hub_error,
                                                           w - 12.f, metrics::TEXT_UI_SM,
                                                           FontStyle::Ui);
                r.push_clipped_text(shown, {x + 4.f, y, w - 8.f, shell::kSidebarThreadRowHeight},
                                    metrics::TEXT_UI_SM, tk.destructive, FontStyle::Ui, true);
                y += shell::kSidebarThreadRowHeight;
            }
            if (hub_quarantined > 0) {
                // Visible quarantine notice (known core low: the list API
                // reports quarantines silently). The core preserved the rows
                // under hubs/quarantine; nothing was silently dropped. Kept
                // short enough to survive sidebar-width ellipsization.
                const std::string notice = std::to_string(hub_quarantined) +
                                           " quarantined · hubs/quarantine";
                const std::string shown = shell::ellipsize(r, notice, w - 12.f,
                                                           metrics::TEXT_UI_SM, FontStyle::Ui);
                r.push_clipped_text(shown, {x + 4.f, y, w - 8.f, shell::kSidebarThreadRowHeight},
                                    metrics::TEXT_UI_SM, tk.warning, FontStyle::Ui, true);
                y += shell::kSidebarThreadRowHeight;
            }
            for (const auto& summary : hub_list) {
                const std::string project_name = shell::path_basename(summary.hub.project_path);
                if (!st.sidebar_filter.empty() &&
                    !shell::contains_case_insensitive(summary.hub.coordinator_name,
                                                      st.sidebar_filter) &&
                    !shell::contains_case_insensitive(project_name, st.sidebar_filter)) {
                    continue;
                }
                const Rect row{x + 4.f, y, w - 4.f, shell::kSidebarThreadRowHeight};
                const bool row_hovered = row.contains(mp);
                const bool active = st.route == RouteKind::Thread &&
                                    summary.coordinator.has_value() &&
                                    st.active_session_id == summary.hub.coordinator_thread_id;
                if (active) {
                    r.push_quad(row, tk.list_active, metrics::RADIUS_MD);
                } else if (row_hovered) {
                    r.push_quad(row, tk.list_hover, metrics::RADIUS_MD);
                }

                // Coordinator identity: icon key mapped to a glyph, tinted
                // with the coordinator color ("default"/unknown -> tertiary).
                const std::optional<uint32_t> rgb =
                    hub_color_for_key(summary.hub.coordinator_color);
                const Color icon_color =
                    rgb.has_value() ? Color::hex(*rgb) : tk.text_tertiary;
                const Rect icon_rc{row.x + 6.f, row.y + (row.h - 14.f) * 0.5f, 14.f, 14.f};
                r.draw_icon(hub_icon_for_key(summary.hub.coordinator_icon), icon_rc, icon_color);
                const float text_x = icon_rc.right() + 6.f;

                // Trailing cluster, placed right to left: hover remove button,
                // pending-approval badge, stale marker, project hint.
                float trailing = row.right() - 6.f;
                if (row_hovered) {
                    const Rect remove_btn{trailing - 22.f, row.y + (row.h - 22.f) * 0.5f, 22.f,
                                          22.f};
                    const bool over = remove_btn.contains(mp);
                    if (over) r.push_quad(remove_btn, tk.list_active, metrics::RADIUS_SM);
                    r.draw_icon(IconId::Close, shell::centered_rect(remove_btn, 13.f, 13.f),
                                over ? tk.destructive : tk.text_tertiary);
                    H.sidebar_hub_remove.push_back({remove_btn, summary.hub.id});
                    trailing = remove_btn.x - 2.f;
                }
                if (summary.pending_approval_count > 0) {
                    const std::string badge =
                        std::to_string(summary.pending_approval_count);
                    const float bw =
                        r.measure_text(badge, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w +
                        10.f;
                    const Rect pill{trailing - bw, row.y + (row.h - 16.f) * 0.5f, bw, 16.f};
                    r.push_quad(pill, tk.warning.with_alpha(0.18f), metrics::RADIUS_SM);
                    r.push_clipped_text(badge, {pill.x + 5.f, pill.y, pill.w - 10.f, pill.h},
                                        metrics::TEXT_UI_SM, tk.warning, FontStyle::UiSemiBold,
                                        true);
                    trailing = pill.x - 4.f;
                }
                std::string stale_label;
                if (!summary.project_exists) {
                    stale_label = "project missing";
                } else if (!summary.coordinator_error.empty()) {
                    stale_label = "thread missing";
                }
                if (!stale_label.empty()) {
                    const float sw =
                        r.measure_text(stale_label, metrics::TEXT_UI_SM, FontStyle::Ui).w;
                    r.push_clipped_text(stale_label,
                                        {trailing - sw - 2.f, row.y, sw + 2.f, row.h},
                                        metrics::TEXT_UI_SM, tk.warning, FontStyle::Ui, true);
                    trailing -= sw + 8.f;
                }
                // Project basename hint, right-aligned ahead of the cluster
                // when it fits; the coordinator name keeps the rest.
                if (!project_name.empty()) {
                    const float full_hint_w =
                        r.measure_text(project_name, metrics::TEXT_UI_SM, FontStyle::Ui).w + 8.f;
                    if (text_x + 60.f + full_hint_w < trailing) {
                        r.push_clipped_text(
                            shell::ellipsize(r, project_name, full_hint_w - 8.f,
                                             metrics::TEXT_UI_SM, FontStyle::Ui),
                            {trailing - full_hint_w, row.y, full_hint_w - 2.f, row.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);
                        trailing -= full_hint_w;
                    }
                }
                const float name_w = std::max(0.f, trailing - 4.f - text_x);
                if (name_w > 4.f) {
                    const std::string& name = summary.hub.coordinator_name.empty()
                                                  ? summary.hub.id
                                                  : summary.hub.coordinator_name;
                    r.push_clipped_text(
                        shell::ellipsize(r, name, name_w, metrics::TEXT_UI, FontStyle::Ui),
                        {text_x, row.y, name_w, row.h}, metrics::TEXT_UI,
                        active ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
                }
                if (row_hovered && !summary.coordinator_error.empty()) {
                    tooltip_text = summary.coordinator_error;
                    tooltip_anchor = row;
                }
                H.sidebar_hubs.push_back({row, summary.hub.id});
                y += row.h;
            }
        }
        y += 4.f;
    }

    // ── Durable monitors: real core-backed Working/status rows ────────────
    // Commands never run in this render pass. The cached rows come from the
    // real run_due_monitors worker/events; clicking a row is solely an explicit
    // Mark read + detail action, never an implicit thread/session mutation.
    const std::vector<MonitorStatusRow> monitor_rows = monitor_status_rows(st);
    if (!monitor_rows.empty()) {
        const bool any_working =
            monitor_sweep_in_flight(st) ||
            std::any_of(monitor_rows.begin(), monitor_rows.end(),
                        [](const MonitorStatusRow& row) { return row.running; });
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        if (header.contains(mp)) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(any_working ? IconId::Spinner : IconId::Clock,
                    {header.x + 4.f, header.y + (header.h - 13.f) * 0.5f, 13.f, 13.f},
                    any_working ? tk.accent : tk.text_tertiary,
                    any_working ? r.animation_time() * 1.6f : 0.f);
        r.push_clipped_text(any_working ? tr(st, "Working", "実行中")
                                        : tr(st, "Monitors", "モニター"),
                            {header.x + 22.f, header.y, w - 64.f, header.h},
                            metrics::TEXT_UI_SM,
                            any_working ? tk.accent : tk.text_tertiary,
                            FontStyle::UiSemiBold, true);
        const std::string count = std::to_string(monitor_rows.size());
        const float count_w = r.measure_text(count, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w;
        r.push_clipped_text(count, {header.right() - 28.f - count_w, header.y, count_w + 2.f,
                                    header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        H.sidebar_monitors_header = header;
        y += header.h;

        size_t shown = 0;
        for (const auto& monitor : monitor_rows) {
            if (shown >= shell::kMonitorSidebarPreview) break;
            if (!st.sidebar_filter.empty() &&
                !shell::contains_case_insensitive(monitor.name, st.sidebar_filter) &&
                !shell::contains_case_insensitive(monitor.id, st.sidebar_filter)) {
                continue;
            }
            ++shown;
            const Rect row_rc{x + 4.f, y, w - 4.f, shell::kSidebarThreadRowHeight};
            const bool hovered = row_rc.contains(mp);
            if (hovered) r.push_quad(row_rc, tk.list_hover, metrics::RADIUS_MD);

            const Rect icon_rc{row_rc.x + 6.f, row_rc.y + (row_rc.h - 14.f) * 0.5f,
                               14.f, 14.f};
            const bool failed = monitor.status == "failed" || monitor.status == "file error";
            if (monitor.running) {
                r.draw_icon(IconId::Spinner, icon_rc, tk.accent, r.animation_time() * 1.6f);
            } else if (failed) {
                r.draw_icon(IconId::Close, icon_rc, tk.destructive);
            } else if (monitor.status == "success") {
                r.draw_icon(IconId::Check, icon_rc, tk.success);
            } else {
                r.draw_icon(IconId::Clock, icon_rc, tk.text_tertiary);
            }

            std::string status = monitor.running ? "Working…" : monitor.status;
            if (!monitor.running && !monitor.stop_reason.empty()) {
                status += " · " + monitor.stop_reason;
            }
            if (monitor.unread) status += " · Mark read";
            const float status_w = std::min(
                row_rc.w * 0.52f,
                r.measure_text(status, metrics::TEXT_UI_SM, FontStyle::Ui).w + 4.f);
            const float unread_reserve = monitor.unread ? 12.f : 0.f;
            const float text_x = icon_rc.right() + 6.f;
            const float text_w = std::max(
                0.f, row_rc.right() - status_w - unread_reserve - 10.f - text_x);
            r.push_clipped_text(shell::ellipsize(r, monitor.name, text_w, metrics::TEXT_UI,
                                                 FontStyle::Ui),
                                {text_x, row_rc.y, text_w, row_rc.h}, metrics::TEXT_UI,
                                failed ? tk.destructive : tk.text_secondary,
                                FontStyle::Ui, true);
            r.push_clipped_text(shell::ellipsize(r, status, status_w, metrics::TEXT_UI_SM,
                                                 FontStyle::Ui),
                                {row_rc.right() - status_w - unread_reserve - 4.f, row_rc.y,
                                 status_w, row_rc.h},
                                metrics::TEXT_UI_SM,
                                monitor.running ? tk.accent
                                                : failed ? tk.destructive : tk.text_tertiary,
                                FontStyle::Ui, true);
            if (monitor.unread) {
                r.push_quad({row_rc.right() - 10.f, row_rc.y + row_rc.h * 0.5f - 3.f, 6.f, 6.f},
                            tk.accent, 3.f);
            }
            if (hovered) {
                tooltip_text = monitor.unread ? "Mark read" : monitor.name;
                if (!monitor.detail.empty()) {
                    tooltip_text += "\n" + monitor.detail;
                }
                tooltip_anchor = row_rc;
            }
            // Renderer hits are clipped, so register only a complete current
            // panel rectangle. Partial/scrolled rows have no mouse or AX target.
            const Rect panel = layout.sidebar;
            if (!row_rc.empty() && row_rc.x >= panel.x && row_rc.y >= panel.y &&
                row_rc.right() <= panel.right() && row_rc.bottom() <= panel.bottom()) {
                H.sidebar_monitors.push_back({row_rc, monitor.id});
            }
            y += row_rc.h;
        }
        y += 4.f;
    }

    // ── Forked side chat: one current/last operation + explicit Bring back ──
    // The fork itself reloads into the ordinary thread rows above. This compact
    // status row only exposes progress/errors and the core-validated action.
    const std::optional<SideChatStatusRow> side_chat = side_chat_status(st);
    if (side_chat) {
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        if (header.contains(mp)) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(side_chat->worker_in_flight ? IconId::Spinner : IconId::Workflows,
                    {header.x + 4.f, header.y + (header.h - 13.f) * 0.5f, 13.f, 13.f},
                    side_chat->worker_in_flight ? tk.accent : tk.text_tertiary,
                    side_chat->worker_in_flight ? r.animation_time() * 1.6f : 0.f);
        r.push_clipped_text(side_chat->worker_in_flight ? "Working" : "Side chat",
                            {header.x + 22.f, header.y, w - 92.f, header.h},
                            metrics::TEXT_UI_SM,
                            side_chat->worker_in_flight ? tk.accent : tk.text_tertiary,
                            FontStyle::UiSemiBold, true);
        r.push_clipped_text("tools off", {header.right() - 58.f, header.y, 52.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);
        H.sidebar_side_chat_header = header;
        y += header.h;

        const Rect row_rc{x + 4.f, y, w - 4.f, shell::kSidebarThreadRowHeight};
        const bool hovered = row_rc.contains(mp);
        if (hovered) r.push_quad(row_rc, tk.list_hover, metrics::RADIUS_MD);
        const bool failed = side_chat->status == "failed" || side_chat->status == "cancelled" ||
                            side_chat->status == "timeout" || !side_chat->error.empty();
        const Rect icon_rc{row_rc.x + 6.f, row_rc.y + (row_rc.h - 14.f) * 0.5f, 14.f, 14.f};
        if (side_chat->worker_in_flight) {
            r.draw_icon(IconId::Spinner, icon_rc, tk.accent, r.animation_time() * 1.6f);
        } else if (failed) {
            r.draw_icon(IconId::Close, icon_rc, tk.destructive);
        } else if (side_chat->answer_complete) {
            r.draw_icon(IconId::Check, icon_rc, tk.success);
        } else {
            r.draw_icon(IconId::Clock, icon_rc, tk.text_tertiary);
        }

        const bool bring_back_eligible =
            side_chat->status == "completed" && side_chat->answer_complete &&
            !side_chat->side_chat_id.empty() && !side_chat->worker_in_flight &&
            !side_chat->composer_pending && !side_chat->delivered;
        float trailing = row_rc.right() - 6.f;
        std::optional<Rect> bring_back_rect;
        if (bring_back_eligible) {
            const std::string label = "Bring back";
            const float button_w = r.measure_text(label, metrics::TEXT_UI_SM,
                                                  FontStyle::UiSemiBold).w + 12.f;
            const Rect button{trailing - button_w, row_rc.y + 4.f, button_w,
                              row_rc.h - 8.f};
            bring_back_rect = button;
            const bool over = button.contains(mp);
            r.push_quad(button, over ? tk.list_active : tk.editor_bg, metrics::RADIUS_SM,
                        1.f, over ? tk.accent : tk.border);
            r.push_clipped_text(label, {button.x + 6.f, button.y, button.w - 12.f, button.h},
                                metrics::TEXT_UI_SM, over ? tk.accent : tk.text_secondary,
                                FontStyle::UiSemiBold, true);
            trailing = button.x - 6.f;
        }

        const std::string status_text = side_chat->worker_in_flight ? "Working"
            : side_chat->delivered ? "Delivered"
            : side_chat->composer_pending ? "Ready" : side_chat->status;
        const float status_w = std::min(72.f, r.measure_text(status_text, metrics::TEXT_UI_SM,
                                                             FontStyle::Ui).w + 4.f);
        r.push_clipped_text(shell::ellipsize(r, status_text, status_w, metrics::TEXT_UI_SM,
                                             FontStyle::Ui),
                            {trailing - status_w, row_rc.y, status_w, row_rc.h},
                            metrics::TEXT_UI_SM,
                            side_chat->worker_in_flight ? tk.accent
                                : failed ? tk.destructive : tk.text_tertiary,
                            FontStyle::Ui, true);
        trailing -= status_w + 6.f;
        const float text_x = icon_rc.right() + 6.f;
        const float text_w = std::max(0.f, trailing - text_x);
        const std::string title = side_chat->prompt.empty() ? side_chat->side_chat_id
                                                            : side_chat->prompt;
        r.push_clipped_text(shell::ellipsize(r, title, text_w, metrics::TEXT_UI, FontStyle::Ui),
                            {text_x, row_rc.y, text_w, row_rc.h}, metrics::TEXT_UI,
                            failed ? tk.destructive : tk.text_secondary, FontStyle::Ui, true);

        if (hovered) {
            tooltip_text = side_chat->delivered && side_chat->error.empty()
                ? "Delivered to the parent composer · one-shot"
                : side_chat->error.empty()
                    ? shell::one_line(side_chat->quote, 240)
                    : shell::one_line(side_chat->error, 240);
            tooltip_anchor = row_rc;
        }
        const Rect panel = layout.sidebar;
        const auto complete = [&](Rect rect) {
            return !rect.empty() && rect.x >= panel.x && rect.y >= panel.y &&
                   rect.right() <= panel.right() && rect.bottom() <= panel.bottom();
        };
        if (complete(row_rc)) {
            H.sidebar_side_chat_rows.push_back({row_rc, side_chat->operation_id});
        }
        if (bring_back_rect && complete(*bring_back_rect) && complete(row_rc)) {
            H.sidebar_side_chat_bring_back.push_back(
                {*bring_back_rect, side_chat->operation_id});
        }
        y += row_rc.h + 4.f;
    }

    // ── Needs you section: workflow runs waiting on human approval ────────
    // (t3code "Needs you"; listed above Snoozed because an approval question
    // is actionable while a snoozed thread is deliberately parked.)
    const std::vector<PendingApprovalRow> approval_rows = pending_approval_rows(st);
    if (!approval_rows.empty()) {
        // Default-expanded (unlike Snoozed): the questions show without an
        // extra click; the header click toggles like every other section.
        const auto exp_it = st.expanded_projects.find(kNeedsYouKey);
        const bool expanded = exp_it == st.expanded_projects.end() ? true : exp_it->second;
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        const bool hovered = header.contains(mp);
        if (hovered) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Workflows,
                    {header.x + 4.f, header.y + (header.h - 13.f) * 0.5f, 13.f, 13.f},
                    hovered ? tk.text_secondary : tk.text_tertiary);
        r.push_clipped_text("Needs you", {header.x + 22.f, header.y, w - 64.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        const std::string count = std::to_string(approval_rows.size());
        const float cw = r.measure_text(count, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w;
        r.push_clipped_text(count, {header.right() - 36.f - cw, header.y, cw + 2.f, header.h},
                            metrics::TEXT_UI_SM, tk.warning, FontStyle::UiSemiBold, true);
        r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    {header.right() - 20.f, header.y + (header.h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        H.sidebar_needs_you_header = header;
        y += header.h;
        // A reason input whose run left the waiting list (answered from
        // another process, timed out) closes instead of dangling.
        if (!approval_reason_run_id.empty() &&
            std::none_of(approval_rows.begin(), approval_rows.end(),
                         [&](const PendingApprovalRow& r) {
                             return r.run_id == approval_reason_run_id;
                         })) {
            close_approval_reason();
        }
        if (expanded) {
            for (const auto& row : approval_rows) {
                render_approval_row(x + 4.f, w - 4.f, row, now_ms);
            }
        }
        y += 4.f;
    }

    // ── Snoozed section: parked threads, collapsed with a count badge ──────
    std::vector<const SessionMeta*> visible_snoozed;
    for (const SessionMeta* meta : snoozed_ptrs) {
        if (thread_visible(*meta)) visible_snoozed.push_back(meta);
    }
    if (!visible_snoozed.empty()) {
        const bool expanded = st.expanded_projects[kSnoozedKey];
        const Rect header{x, y, w, shell::kSidebarRowHeight};
        const bool hovered = header.contains(mp);
        if (hovered) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Clock,
                    {header.x + 4.f, header.y + (header.h - 13.f) * 0.5f, 13.f, 13.f},
                    hovered ? tk.text_secondary : tk.text_tertiary);
        r.push_clipped_text("Snoozed", {header.x + 22.f, header.y, w - 64.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        const std::string count = std::to_string(visible_snoozed.size());
        const float cw = r.measure_text(count, metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w;
        r.push_clipped_text(count, {header.right() - 36.f - cw, header.y, cw + 2.f, header.h},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        r.draw_icon(expanded ? IconId::ChevronDown : IconId::ChevronRightSm,
                    {header.right() - 20.f, header.y + (header.h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        H.sidebar_snoozed_header = header;
        y += header.h;
        if (expanded) {
            for (const SessionMeta* meta : visible_snoozed) {
                render_thread_row(x + 4.f, w - 4.f, *meta);
            }
        }
        y += 4.f;
    }

    const float content_end = y;
    r.pop_clip();  // end clip above the pinned Chats footer
    auto trim_body = [&](std::vector<shell::ShellHits::KeyedHit>& v, size_t from) {
        for (size_t i = from; i < v.size(); ++i) {
            Rect& rc = v[i].rect;
            const float top = std::max(rc.y, body_clip.y);
            const float bottom = std::min(rc.bottom(), body_clip.bottom());
            rc.y = top;
            rc.h = bottom - top;
        }
        v.erase(std::remove_if(v.begin() + static_cast<std::ptrdiff_t>(from), v.end(),
                               [](const auto& h) { return h.rect.h <= 0.f; }),
                v.end());
    };
    trim_body(H.sidebar_projects, b_projects);
    trim_body(H.sidebar_project_new, b_project_new);
    trim_body(H.sidebar_project_terminal, b_project_term);
    trim_body(H.sidebar_project_review, b_project_rev);
    trim_body(H.sidebar_project_pin, b_project_pin);
    trim_body(H.sidebar_threads, b_threads);
    trim_body(H.sidebar_thread_pin, b_pin);
    trim_body(H.sidebar_thread_archive, b_archive);
    trim_body(H.sidebar_thread_unsnooze, b_unsnooze);
    trim_body(H.sidebar_show_more, b_more);
    trim_body(H.sidebar_hubs, b_hubs);
    trim_body(H.sidebar_hub_remove, b_hub_rm);
    trim_body(H.sidebar_monitors, b_monitors);
    trim_body(H.sidebar_side_chat_rows, b_sc_rows);
    trim_body(H.sidebar_side_chat_bring_back, b_sc_bb);
    trim_body(H.sidebar_approval_approve, b_app_ok);
    trim_body(H.sidebar_approval_reject, b_app_no);
    trim_body(H.sidebar_approval_cancel, b_app_can);
    for (size_t i = b_app_ch; i < H.sidebar_approval_choices.size(); ++i) {
        Rect& rc = H.sidebar_approval_choices[i].rect;
        const float top = std::max(rc.y, body_clip.y);
        const float bottom = std::min(rc.bottom(), body_clip.bottom());
        rc.y = top;
        rc.h = bottom - top;
    }
    H.sidebar_approval_choices.erase(
        std::remove_if(H.sidebar_approval_choices.begin() + static_cast<std::ptrdiff_t>(b_app_ch),
                       H.sidebar_approval_choices.end(),
                       [](const auto& h) { return h.rect.h <= 0.f; }),
        H.sidebar_approval_choices.end());
    auto trim_single = [&](Rect& rc) {
        if (rc.empty()) return;
        const float top = std::max(rc.y, body_clip.y);
        const float bottom = std::min(rc.bottom(), body_clip.bottom());
        if (bottom <= top) rc = Rect{};
        else { rc.y = top; rc.h = bottom - top; }
    };
    trim_single(H.sidebar_snoozed_header);
    trim_single(H.sidebar_needs_you_header);
    trim_single(H.sidebar_hubs_header);
    trim_single(H.sidebar_monitors_header);
    trim_single(H.sidebar_side_chat_header);
    trim_single(H.sidebar_approval_reason_field);
    if (!show_chats) {
        H.sidebar_chats_header = Rect{};
        H.sidebar_chats_list = Rect{};
        return;
    }

    // ── Pinned Chats footer: threads outside every listed project ──────────
    r.push_clip(footer);
    y = footer.y + 6.f;
    {
        const float label_w = r.measure_text("Chats", metrics::TEXT_UI, FontStyle::Ui).w;
        const Rect header{x, y, std::min(w, label_w + 34.f), shell::kSidebarRowHeight};
        const bool hovered = header.contains(mp);
        if (hovered) r.push_quad(header, tk.list_hover, metrics::RADIUS_SM);
        const Color fg = hovered ? tk.text_secondary : tk.text_tertiary;
        r.push_clipped_text("Chats", {header.x + 4.f, header.y, label_w + 2.f, header.h},
                            metrics::TEXT_UI, fg, FontStyle::Ui, true);
        r.draw_icon(chats_open ? IconId::ChevronDown : IconId::ChevronRightSm,
                    {header.x + 4.f + label_w + 6.f, header.y + (header.h - 12.f) * 0.5f, 12.f,
                     12.f},
                    fg);
        H.sidebar_chats_header = header;
        y += header.h;
    }
    const Rect list{footer.x, y, footer.w, std::max(0.f, footer.bottom() - y)};
    const float list_h = static_cast<float>(chat_rows) * shell::kSidebarThreadRowHeight +
                         (chats_open && visible_chats.size() > shell::kSidebarThreadPreview ? 24.f
                                                                                            : 0.f);
    chats_scroll = std::clamp(chats_scroll, 0.f, std::max(0.f, list_h + 8.f - list.h));
    H.sidebar_chats_list = list;
    r.push_clip(list);
    const size_t first_hit = H.sidebar_threads.size();
    const size_t first_more = H.sidebar_show_more.size();
    const size_t first_pin = H.sidebar_thread_pin.size();
    const size_t first_archive = H.sidebar_thread_archive.size();
    y -= chats_scroll;
    for (size_t i = 0; i < chat_rows; ++i) {
        render_thread_row(x + 4.f, w - 4.f, *visible_chats[i]);
    }
    if (chats_open && visible_chats.size() > shell::kSidebarThreadPreview) {
        render_show_more(x + 4.f, w - 4.f, kChatsKey, chats_all);
    }
    r.pop_clip();
    // Trim row hits to the visible list so rows under the Chats header can't take its clicks.
    auto trim = [&](std::vector<shell::ShellHits::KeyedHit>& v, size_t from) {
        for (size_t i = from; i < v.size(); ++i) {
            Rect& rc = v[i].rect;
            const float top = std::max(rc.y, list.y);
            const float bottom = std::min(rc.bottom(), list.bottom());
            rc.y = top;
            rc.h = bottom - top;
        }
        v.erase(std::remove_if(v.begin() + static_cast<std::ptrdiff_t>(from), v.end(),
                               [](const auto& h) { return h.rect.h <= 0.f; }),
                v.end());
    };
    trim(H.sidebar_threads, first_hit);
    trim(H.sidebar_show_more, first_more);
    trim(H.sidebar_thread_pin, first_pin);
    trim(H.sidebar_thread_archive, first_archive);
    r.pop_clip();
    y = content_end + footer_h;  // scroll range keeps the pinned footer out of the list
}

// ---------------------------------------------------------------------------
// Settings navigation
// ---------------------------------------------------------------------------

void ShellView::Impl::render_sidebar_settings(IRenderer& r, float x, float& y, float w) {
    AppState& st = state;
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    const Point mp = mouse;
    const Rect panel = layout.sidebar;

    r.push_clipped_text(tr(st, "Settings", "設定"), {x + 4.f, y, w - 8.f, shell::kSidebarHeaderHeight},
                        16.f, tk.foreground, FontStyle::UiBold, true);
    y += shell::kSidebarHeaderHeight + 6.f;

    struct SettingsNavDef {
        SettingsTab tab;
        const char* en;
        const char* ja;
        IconId icon;
    };
    static constexpr SettingsNavDef kNav[] = {
        {SettingsTab::General, "General", "一般", IconId::Settings},
        {SettingsTab::Providers, "Providers", "プロバイダ", IconId::Plugins},
        {SettingsTab::Models, "Models", "モデル", IconId::Sparkles},
        {SettingsTab::Permissions, "Permissions", "権限", IconId::Shield},
        {SettingsTab::Appearance, "Appearance", "外観", IconId::Sun},
    };
    for (const auto& def : kNav) {
        const Rect row{x, y, w, 30.f};
        const bool active = st.settings_tab == def.tab;
        const bool hovered = row.contains(mp);
        if (active) {
            r.push_quad(row, tk.list_active, metrics::RADIUS_SM, 0.5f, tk.rail_inset_border);
        } else if (hovered) {
            r.push_quad(row, tk.list_hover, metrics::RADIUS_SM);
        }
        const Color fg =
            active ? tk.foreground : (hovered ? tk.foreground : tk.text_secondary);
        r.draw_icon(def.icon, {row.x + 7.f, row.y + 7.f, 16.f, 16.f}, fg);
        r.push_clipped_text(tr(st, def.en, def.ja), {row.x + 30.f, row.y, w - 36.f, row.h}, metrics::TEXT_UI,
                            fg, active ? FontStyle::UiSemiBold : FontStyle::Ui, true);
        H.settings_rows.push_back({row, def.tab});
        y += row.h + 2.f;
    }

    // Back to workspace, anchored to the panel bottom.
    const Rect back{x, panel.bottom() - 44.f, w, 30.f};
    const bool hovered = back.contains(mp);
    if (hovered) r.push_quad(back, tk.list_hover, metrics::RADIUS_MD);
    r.draw_icon(IconId::ChevronLeft, {back.x + 7.f, back.y + 7.f, 16.f, 16.f},
                hovered ? tk.foreground : tk.text_secondary);
    r.push_clipped_text(tr(st, "Back to workspace", "ワークスペースに戻る"), {back.x + 30.f, back.y, w - 36.f, back.h},
                        metrics::TEXT_UI, hovered ? tk.foreground : tk.text_secondary,
                        FontStyle::UiMedium, true);
    H.settings_back = back;
}

// ---------------------------------------------------------------------------
// Sidebar events
// ---------------------------------------------------------------------------

bool ShellView::Impl::event_sidebar(const InputEvent& ev) {
    AppState& st = state;
    shell::ShellHits& H = hits;

    switch (ev.type) {
        case InputEvent::Type::MouseDown: {
            const Point p = ev.pos;
            if (!renaming_id.empty() && !H.sidebar_rename_field.contains(p)) commit_rename();
            if (ev.button == 1) {
                for (const auto& h : H.sidebar_threads) {
                    if (h.rect.contains(p)) {
                        close_thread_menu();
                        menu_thread_id = h.key;
                        menu_pos = p;
                        return true;
                    }
                }
                return false;
            }
            if (ev.button != 0) return false;
            if (H.sidebar_rename_field.contains(p)) return true;
            for (const auto& h : H.sidebar_thread_unsnooze) {
                if (h.rect.contains(p)) {
                    thread_action(h.key, "unsnooze");
                    return true;
                }
            }
            for (const auto& h : H.sidebar_thread_pin) {
                if (h.rect.contains(p)) {
                    thread_action(h.key, "pin");
                    return true;
                }
            }
            for (const auto& h : H.sidebar_thread_archive) {
                if (h.rect.contains(p)) {
                    thread_action(h.key, "archive");
                    return true;
                }
            }
            if (H.sidebar_seam.contains(p)) {
                if (ev.click_count >= 2) {
                    st.sidebar_width = metrics::SIDEBAR_DEFAULT_WIDTH;
                } else {
                    dragging_sidebar = true;
                }
                return true;
            }
            if (H.sidebar_search.contains(p)) {
                st.command_palette_open = true;
                return true;
            }
            if (H.sidebar_add_folder.contains(p)) {
                if (st.window) {
                    auto dir = st.window->open_folder_dialog();
                    if (dir && !dir->empty()) st.add_project(std::filesystem::path(*dir));
                }
                return true;
            }
            if (H.sidebar_header_chevron.contains(p)) {
                st.command_palette_open = true;
                return true;
            }
            if (H.sidebar_new_thread.contains(p)) {
                (void)st.create_new_thread(st.active_cwd);
                return true;
            }
            if (H.sidebar_filter.contains(p)) {
                st.search_focused = true;
                return true;
            }
            for (const auto& h : H.sidebar_project_pin) {
                if (h.rect.contains(p)) {
                    st.toggle_pin_project(h.key);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_project_terminal) {
                if (h.rect.contains(p)) {
                    const std::filesystem::path dir(h.key);
                    std::error_code ec;
                    if (std::filesystem::is_directory(dir, ec)) st.active_cwd = dir;
                    (void)st.create_new_thread(dir);
                    st.right_tab = RightTab::Terminal;
                    st.right_dock_open = true;
                    return true;
                }
            }
            for (const auto& h : H.sidebar_project_review) {
                if (h.rect.contains(p)) {
                    const std::filesystem::path dir(h.key);
                    std::error_code ec;
                    if (std::filesystem::is_directory(dir, ec)) st.active_cwd = dir;
                    (void)st.create_new_thread(dir);
                    st.right_tab = RightTab::Diff;
                    st.right_dock_open = true;
                    return true;
                }
            }
            for (const auto& h : H.sidebar_project_new) {
                if (h.rect.contains(p)) {
                    const std::filesystem::path dir(h.key);
                    std::error_code ec;
                    if (std::filesystem::is_directory(dir, ec)) {
                        st.active_cwd = dir;
                    }
                    (void)st.create_new_thread(dir);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_projects) {
                if (h.rect.contains(p)) {
                    st.collapsed_projects[h.key] = !st.collapsed_projects[h.key];
                    return true;
                }
            }
            for (const auto& h : H.sidebar_threads) {
                if (h.rect.contains(p)) {
                    st.open_thread(h.key);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_show_more) {
                if (h.rect.contains(p)) {
                    st.expanded_projects[h.key] = !st.expanded_projects[h.key];
                    return true;
                }
            }
            for (const auto& h : H.sidebar_hub_remove) {
                if (h.rect.contains(p)) {
                    // Clear confirmation: open the modal overlay; removal only
                    // happens on explicit confirm (Enter/click Remove).
                    open_hub_confirm(h.key);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_hubs) {
                if (h.rect.contains(p)) {
                    (void)hub_open_coordinator(st, h.key);
                    return true;
                }
            }
            if (H.sidebar_hubs_header.contains(p)) {
                // Default-expanded section: an absent key means expanded.
                const auto it = st.expanded_projects.find(kHubsKey);
                const bool cur = it == st.expanded_projects.end() ? true : it->second;
                st.expanded_projects[kHubsKey] = !cur;
                return true;
            }
            if (H.sidebar_chats_header.contains(p)) {
                st.collapsed_projects[kChatsKey] = !st.collapsed_projects[kChatsKey];
                return true;
            }
            if (H.sidebar_snoozed_header.contains(p)) {
                st.expanded_projects[kSnoozedKey] = !st.expanded_projects[kSnoozedKey];
                return true;
            }
            for (const auto& h : H.sidebar_approval_approve) {
                if (h.rect.contains(p)) {
                    close_approval_reason();
                    (void)answer_approval_async(st, h.key, true);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_approval_reject) {
                if (h.rect.contains(p)) {
                    close_approval_reason();
                    (void)answer_approval_async(st, h.key, false);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_approval_cancel) {
                if (h.rect.contains(p)) {
                    close_approval_reason();
                    (void)cancel_approval_async(st, h.key);
                    return true;
                }
            }
            for (const auto& h : H.sidebar_approval_choices) {
                if (h.rect.contains(p)) {
                    close_approval_reason();
                    if (h.require_reason) {
                        // requireReason: open the inline reason input instead
                        // of dispatching; Enter submits, Esc cancels.
                        approval_reason_run_id = h.run_id;
                        approval_reason_choice = h.choice_value;
                        approval_reason_buf.clear();
                    } else {
                        (void)answer_approval_choice_async(st, h.run_id, h.choice_value, "");
                    }
                    return true;
                }
            }
            if (!approval_reason_run_id.empty() &&
                H.sidebar_approval_reason_field.contains(p)) {
                return true;  // click inside the open reason field keeps focus
            }
            if (H.sidebar_needs_you_header.contains(p)) {
                // Default-expanded section: an absent key means expanded.
                const auto it = st.expanded_projects.find(kNeedsYouKey);
                const bool cur = it == st.expanded_projects.end() ? true : it->second;
                st.expanded_projects[kNeedsYouKey] = !cur;
                return true;
            }
            if (H.settings_back.contains(p)) {
                st.navigate(RouteKind::Home);
                return true;
            }
            for (const auto& h : H.settings_rows) {
                if (h.rect.contains(p)) {
                    st.settings_tab = h.tab;
                    return true;
                }
            }
            // Existing actions above retain priority on any stale overlap.
            // A monitor row never opens a thread: its ordinary hit region is
            // the explicit Mark read + bounded-detail action.
            for (const auto& h : H.sidebar_monitors) {
                if (h.rect.contains(p)) {
                    (void)mark_monitor_read(st, h.key);
                    return true;
                }
            }
            // Bring back is last so every pre-existing action keeps priority
            // on a stale overlap. The action revalidates the current operation.
            for (const auto& h : H.sidebar_side_chat_bring_back) {
                if (h.rect.contains(p)) {
                    (void)side_chat_bring_back(st, h.key);
                    return true;
                }
            }
            if (H.sidebar_panel.contains(p)) {
                if (st.search_focused) st.search_focused = false;
                return true;
            }
            return false;
        }
        case InputEvent::Type::MouseUp:
            if (dragging_sidebar) {
                dragging_sidebar = false;
                return true;
            }
            return false;
        case InputEvent::Type::MouseMove:
            if (dragging_sidebar) {
                const float max_w = std::max(
                    metrics::SIDEBAR_MIN_WIDTH,
                    std::min(metrics::SIDEBAR_MAX_WIDTH,
                             layout.viewport.w - metrics::RAIL_WIDTH -
                                 metrics::MAIN_CONTENT_MIN_WIDTH));
                st.sidebar_width = std::clamp(ev.pos.x - metrics::RAIL_WIDTH,
                                              metrics::SIDEBAR_MIN_WIDTH, max_w);
                return true;
            }
            return false;
        case InputEvent::Type::Scroll:
            if (H.sidebar_chats_list.contains(ev.pos)) {
                chats_scroll = std::max(0.f, chats_scroll - ev.delta.y);  // clamped at render
                return true;
            }
            if (H.sidebar_panel.contains(ev.pos)) {
                const float max_scroll =
                    std::max(0.f, H.sidebar_content_height - H.sidebar_panel.h);
                sidebar_scroll = std::clamp(sidebar_scroll - ev.delta.y, 0.f, max_scroll);
                return true;
            }
            return false;
        case InputEvent::Type::KeyDown:
            if (!approval_reason_run_id.empty()) {
                if (!sidebar_ime_marked.empty()) {
                    if (ev.key == KeyCode::Escape) sidebar_ime_marked.clear();
                    return true;
                }
                // Inline approval-reason input captures all typing while open.
                if (ev.key == KeyCode::Escape) {
                    close_approval_reason();
                } else if (ev.key == KeyCode::Enter) {
                    std::string reason = approval_reason_buf;
                    const size_t first = reason.find_first_not_of(" \t\r\n");
                    const size_t last = reason.find_last_not_of(" \t\r\n");
                    reason = first == std::string::npos
                                 ? ""
                                 : reason.substr(first, last - first + 1);
                    if (reason.empty()) {
                        // Never dispatch an empty reason on a requireReason
                        // choice (the core would refuse too — don't rely on
                        // it): hint and keep the field open.
                        st.push_toast("Reason required",
                                      "Choice '" + approval_reason_choice +
                                          "' needs a reason before it can be sent",
                                      true);
                    } else {
                        const std::string run_id = approval_reason_run_id;
                        const std::string choice = approval_reason_choice;
                        close_approval_reason();
                        (void)answer_approval_choice_async(st, run_id, choice, reason);
                    }
                } else if (ev.key == KeyCode::Backspace) {
                    shell::utf8_pop_back(approval_reason_buf);
                } else if (shell::is_cmd_key(ev, 'v') && st.window) {
                    std::string clip = st.window->clipboard_get();
                    std::replace(clip.begin(), clip.end(), '\n', ' ');
                    approval_reason_buf += clip;
                }
                return true;  // consume other keys while the field is focused
            }
            if (!renaming_id.empty()) {
                if (!sidebar_ime_marked.empty()) {
                    if (ev.key == KeyCode::Escape) sidebar_ime_marked.clear();
                    return true;
                }
                if (ev.key == KeyCode::Escape) {
                    renaming_id.clear();
                    sidebar_ime_marked.clear();
                } else if (ev.key == KeyCode::Enter) {
                    commit_rename();
                } else if (ev.key == KeyCode::Backspace) {
                    shell::utf8_pop_back(rename_buf);
                } else if (shell::is_cmd_key(ev, 'v') && st.window) {
                    std::string clip = st.window->clipboard_get();
                    std::replace(clip.begin(), clip.end(), '\n', ' ');
                    rename_buf += clip;
                }
                return true;
            }
            if (st.search_focused) {
                if (!sidebar_ime_marked.empty()) {
                    if (ev.key == KeyCode::Escape) sidebar_ime_marked.clear();
                    return true;
                }
                if (ev.key == KeyCode::Escape) {
                    st.search_focused = false;
                    st.sidebar_filter.clear();
                    sidebar_ime_marked.clear();
                    return true;
                }
                if (ev.key == KeyCode::Backspace) {
                    shell::utf8_pop_back(st.sidebar_filter);
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    st.search_focused = false;
                    sidebar_ime_marked.clear();
                    return true;
                }
            }
            return false;
        case InputEvent::Type::TextInput:
            if (!approval_reason_run_id.empty()) {
                sidebar_ime_marked.clear();
                approval_reason_buf += ev.text;
                return true;
            }
            if (!renaming_id.empty()) {
                sidebar_ime_marked.clear();
                rename_buf += ev.text;
                return true;
            }
            if (st.search_focused) {
                sidebar_ime_marked.clear();
                st.sidebar_filter += ev.text;
                return true;
            }
            return false;
        case InputEvent::Type::ImeMarkedText:
            if (!approval_reason_run_id.empty() || !renaming_id.empty() || st.search_focused) {
                sidebar_ime_marked = ev.text;
                return true;
            }
            return false;
        case InputEvent::Type::ImeUnmark:
            if (!approval_reason_run_id.empty()) {
                approval_reason_buf += sidebar_ime_marked;
                sidebar_ime_marked.clear();
                return true;
            }
            if (!renaming_id.empty()) {
                rename_buf += sidebar_ime_marked;
                sidebar_ime_marked.clear();
                return true;
            }
            if (st.search_focused) {
                st.sidebar_filter += sidebar_ime_marked;
                sidebar_ime_marked.clear();
                return true;
            }
            return false;
        default:
            return false;
    }
}

}  // namespace greencode::ui

namespace greencode::ui {

namespace {
constexpr float kMenuW = 208.f;
constexpr float kMenuRowH = 28.f;
const char* menu_label(const AppState& st, const std::string& id, const SessionMeta& m, bool confirm_delete) {
    if (id == "open") return tr(st, "Open", "開く");
    if (id == "pin") return m.pinned ? tr(st, "Unpin", "ピン留め解除") : tr(st, "Pin", "ピン留め");
    if (id == "rename") return tr(st, "Rename thread", "名前を変更");
    if (id == "unread") return m.unread ? tr(st, "Mark read", "既読にする") : tr(st, "Mark unread", "未読にする");
    if (id == "snooze") return tr(st, "Snooze", "スヌーズ");
    if (id == "unsnooze") return tr(st, "Unsnooze", "スヌーズ解除");
    if (id == "handoff") return tr(st, "Handoff", "引き継ぐ");
    if (id == "fork") return tr(st, "Fork", "フォーク");
    if (id == "fork:plain") return tr(st, "Fork thread", "スレッドをフォーク");
    if (id == "fork:worktree") return tr(st, "Fork in worktree", "Worktree でフォーク");
    if (id == "copy") return tr(st, "Copy", "コピー");
    if (id == "copy_id") return tr(st, "Copy thread ID", "スレッド ID をコピー");
    if (id == "copy_md") return tr(st, "Copy as Markdown", "Markdown でコピー");
    if (id == "copy_path") return tr(st, "Copy project path", "パスをコピー");
    if (id == "copy_link") return tr(st, "Copy greencode:// link", "リンクをコピー");
    if (id == "open_terminal") return tr(st, "Open Path in Terminal", "ターミナルで開く");
    if (id == "hub") return tr(st, "Continue as a hub", "ハブとして続ける");
    if (id == "back" || id == "snooze:back") return tr(st, "Back", "戻る");
    if (id == "snooze:1h") return tr(st, "In 1 hour", "1時間後");
    if (id == "snooze:3h") return tr(st, "In 3 hours", "3時間後");
    if (id == "snooze:tonight") return tr(st, "Tonight", "今夜");
    if (id == "snooze:tomorrow") return tr(st, "Tomorrow morning", "明朝");
    if (id == "snooze:week") return tr(st, "Next week", "来週");
    if (id == "snooze:custom") return tr(st, "Custom…", "カスタム…");
    if (id == "archive") return tr(st, "Archive", "アーカイブ");
    if (id == "delete") return confirm_delete ? tr(st, "Click again to delete", "もう一度クリックで削除")
                                              : tr(st, "Delete", "削除");
    if (id.rfind("handoff:", 0) == 0) return id.c_str() + 8;
    return "";
}

// Separator hairline above these rows (visual grouping inside the menu).
bool menu_separator_before(const std::string& id) {
    return id == "snooze" || id == "handoff" || id == "copy_id" || id == "hub" ||
           id == "archive" || id == "snooze:1h";
}
}  // namespace

void ShellView::Impl::close_thread_menu() {
    menu_thread_id.clear();
    menu_confirm_delete = false;
    menu_snooze_mode = false;
    menu_snooze_custom = false;
    menu_handoff_mode = false;
    menu_fork_mode = false;
    menu_copy_mode = false;
    snooze_buf.clear();
}

void ShellView::Impl::close_approval_reason() {
    approval_reason_run_id.clear();
    approval_reason_choice.clear();
    approval_reason_buf.clear();
    sidebar_ime_marked.clear();
}

void ShellView::Impl::render_thread_menu(IRenderer& r) {
    const Theme& tk = r.theme();
    shell::ShellHits& H = hits;
    H.thread_menu_items.clear();
    H.thread_menu_custom_field = Rect{};
    const SessionMeta* meta = find_meta(state, menu_thread_id);
    if (!meta) {
        close_thread_menu();
        return;
    }
    const float appear = appear_progress(r, thread_menu_appear, 0x0A11CE12ull, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    const bool snoozed = thread_is_snoozed(*meta, unix_time_ms());

    // Row list for the current menu level: main actions, the snooze preset
    // drill-in, or (menu_snooze_custom) an inline duration input instead.
    std::vector<MenuItem> items;
    std::vector<std::string> handoff_ids;
    if (menu_snooze_mode) {
        items = {
            {"snooze:back", IconId::ChevronLeft}, {"snooze:1h", IconId::Clock},
            {"snooze:3h", IconId::Clock},         {"snooze:tonight", IconId::Moon},
            {"snooze:tomorrow", IconId::Sun},     {"snooze:week", IconId::Clock},
            {"snooze:custom", IconId::MoreDots},
        };
    } else if (menu_handoff_mode) {
        items.push_back({"back", IconId::ChevronLeft});
        for (const std::string& m : state.cfg.all_picker_models()) {
            handoff_ids.push_back("handoff:" + m);
            items.push_back({handoff_ids.back().c_str(), IconId::Zap});
            if (handoff_ids.size() >= 10) break;
        }
    } else if (menu_fork_mode) {
        items = {
            {"back", IconId::ChevronLeft},
            {"fork:plain", IconId::Fork},
            {"fork:worktree", IconId::GitBranch},
        };
    } else if (menu_copy_mode) {
        items = {
            {"back", IconId::ChevronLeft},
            {"copy_id", IconId::Copy},
            {"copy_md", IconId::File},
            {"copy_path", IconId::Folder},
            {"copy_link", IconId::ExternalOpen},
        };
    } else {
        items = {
            {"rename", IconId::NewThread},
            {"pin", IconId::Pin},
            {"unread", IconId::Eye},
            {"snooze", IconId::Clock},
        };
        if (snoozed) items.push_back({"unsnooze", IconId::Sun});
        items.push_back({"handoff", IconId::Zap});
        items.push_back({"fork", IconId::Fork});
        items.push_back({"copy_id", IconId::Copy});
        items.push_back({"copy", IconId::Copy});
        items.push_back({"open_terminal", IconId::Terminal});
        items.push_back({"hub", IconId::Workflows});
        items.push_back({"archive", IconId::Archive});
        items.push_back({"delete", IconId::Close});
    }

    float h = 8.f;  // 4px top + 4px bottom padding
    if (menu_snooze_custom) {
        h += 18.f + 26.f + 4.f + 16.f;  // label + input + gap + hint
    } else {
        for (const auto& item : items) {
            if (menu_separator_before(item.id)) h += 9.f;
            h += kMenuRowH;
        }
    }
    Rect card{menu_pos.x, menu_pos.y, kMenuW, h};
    const Size vp = layout.viewport;
    if (card.right() > vp.w - 8.f) card.x = vp.w - 8.f - card.w;
    if (card.bottom() > vp.h - 8.f) card.y = std::max(8.f, vp.h - 8.f - card.h);
    r.push_quad(card, tk.popover_bg, metrics::RADIUS_LG, 1.f, tk.popover_border, 12.f);
    H.thread_menu_card = card;

    float y = card.y + 4.f;
    if (menu_snooze_custom) {
        // Custom duration input (same inline-edit pattern as thread rename).
        r.push_clipped_text("Snooze duration", {card.x + 12.f, y, card.w - 24.f, 16.f},
                            metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::UiSemiBold, true);
        y += 18.f;
        const Rect field{card.x + 8.f, y, card.w - 16.f, 26.f};
        r.push_quad(field, tk.editor_bg, metrics::RADIUS_SM, 1.f, tk.border_focus);
        const bool empty = snooze_buf.empty();
        const std::string shown = empty ? "e.g. 90m, 3h, 1h30m, 2d" : snooze_buf;
        const Color fg = empty ? tk.text_tertiary : tk.foreground;
        r.push_clipped_text(shown, {field.x + 6.f, field.y, field.w - 12.f, field.h},
                            metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
        {
            const float caret_a = caret_blink(r, r.animation_time());
            const float tw = r.measure_text(snooze_buf, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            r.push_quad({std::min(field.x + 6.f + tw, field.right() - 4.f), field.y + 4.f, 1.5f,
                         field.h - 8.f},
                        tk.accent.mul_alpha(caret_a));
        }
        if (state.window) state.window->set_ime_rect(field);
        H.thread_menu_custom_field = field;
        y += field.h + 4.f;
        r.push_clipped_text("Enter to snooze · Esc to cancel",
                            {card.x + 12.f, y, card.w - 24.f, 16.f}, metrics::TEXT_UI_SM,
                            tk.text_tertiary, FontStyle::Ui, true);
        return;
    }

    for (const auto& item : items) {
        const std::string id = item.id;
        if (menu_separator_before(id)) {
            r.push_quad({card.x + 8.f, y + 4.f, card.w - 16.f, 1.f}, tk.border);
            y += 9.f;
        }
        const Rect row{card.x + 4.f, y, card.w - 8.f, kMenuRowH};
        const bool danger = id == "delete";
        if (row.contains(mouse)) r.push_quad(row, tk.list_hover, metrics::RADIUS_SM);
        const Color fg = danger ? tk.destructive : tk.foreground;
        r.draw_icon(item.icon, {row.x + 8.f, row.y + 7.f, 14.f, 14.f}, danger ? tk.destructive : tk.text_secondary);
        const bool is_sub = (id == "snooze" || id == "handoff" || id == "fork" || id == "copy");
        r.push_clipped_text(menu_label(state, id, *meta, menu_confirm_delete),
                            {row.x + 30.f, row.y, row.w - (is_sub ? 48.f : 34.f), row.h},
                            metrics::TEXT_UI_SM, fg, FontStyle::Ui, true);
        if (is_sub) {
            r.draw_icon(IconId::ChevronRightSm, {row.right() - 18.f, row.y + 9.f, 10.f, 10.f}, tk.text_tertiary);
        }
        H.thread_menu_items.push_back({row, id});
        y += kMenuRowH;
    }
}

bool ShellView::Impl::event_thread_menu(const InputEvent& ev) {
    shell::ShellHits& H = hits;

    // Custom snooze duration input captures all typing while open.
    if (menu_snooze_custom) {
        switch (ev.type) {
            case InputEvent::Type::TextInput:
                snooze_buf += ev.text;
                return true;
            case InputEvent::Type::KeyDown:
                if (ev.key == KeyCode::Escape) {
                    menu_snooze_custom = false;
                    snooze_buf.clear();
                    return true;
                }
                if (ev.key == KeyCode::Enter) {
                    uint64_t until = 0;
                    if (parse_snooze_duration(snooze_buf, unix_time_ms(), until)) {
                        const std::string id = menu_thread_id;
                        close_thread_menu();
                        snooze_thread(state, id, until);
                    } else {
                        state.push_toast("Couldn't parse snooze duration",
                                         "Try 90m, 3h, 1h30m or 2d", true);
                    }
                    return true;
                }
                if (ev.key == KeyCode::Backspace) {
                    shell::utf8_pop_back(snooze_buf);
                    return true;
                }
                return true;  // consume other keys while the field is focused
            case InputEvent::Type::MouseDown:
                if (ev.button == 0 && !H.thread_menu_card.contains(ev.pos)) {
                    close_thread_menu();
                }
                return true;
            default:
                return false;
        }
    }

    if (ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Escape) {
        if (ev.key == KeyCode::Escape) {
            if (menu_snooze_mode || menu_handoff_mode || menu_fork_mode || menu_copy_mode) {
                menu_snooze_mode = menu_handoff_mode = menu_fork_mode = menu_copy_mode = false;
            } else {
                close_thread_menu();
            }
            return true;
        }
    }
    if (ev.type != InputEvent::Type::MouseDown) return false;
    for (const auto& h : H.thread_menu_items) {
        if (!h.rect.contains(ev.pos)) continue;
        // Drill-in navigation keeps the menu open on the same thread.
        if (h.key == "snooze") {
            menu_snooze_mode = true;
            return true;
        }
        if (h.key == "handoff") {
            menu_handoff_mode = true;
            return true;
        }
        if (h.key == "fork") {
            menu_fork_mode = true;
            return true;
        }
        if (h.key == "copy") {
            menu_copy_mode = true;
            return true;
        }
        if (h.key == "snooze:back" || h.key == "back") {
            menu_snooze_mode = menu_handoff_mode = menu_fork_mode = menu_copy_mode = false;
            return true;
        }
        if (h.key == "snooze:custom") {
            menu_snooze_custom = true;
            snooze_buf.clear();
            return true;
        }
        if (h.key == "delete" && !menu_confirm_delete) {
            menu_confirm_delete = true;  // destructive: require a second click
            return true;
        }
        const std::string id = menu_thread_id;
        close_thread_menu();
        thread_action(id, h.key);
        return true;
    }
    close_thread_menu();  // click outside closes the menu and is consumed
    return true;
}

void ShellView::Impl::thread_action(const std::string& id, const std::string& action) {
    AppState& st = state;
    SessionMeta* m = find_meta(st, id);
    if (!m) return;
    auto save = [&] {
        (void)st.save_session_meta(*m);
    };
    if (action == "open") {
        st.open_thread(id);
    } else if (action == "pin") {
        m->pinned = !m->pinned;
        save();
    } else if (action == "rename") {
        renaming_id = id;
        rename_buf = m->title;
    } else if (action == "unread") {
        m->unread = !m->unread;
        save();
    } else if (action == "copy_id") {
        if (st.window) st.window->clipboard_set(id);
        st.push_toast(tr(st, "Copied thread ID", "スレッド ID をコピーしました"));
    } else if (action == "copy_path") {
        if (st.window) st.window->clipboard_set(m->cwd.string());
        st.push_toast(tr(st, "Copied project path", "パスをコピーしました"));
    } else if (action == "copy_link") {
        if (st.window) st.window->clipboard_set("greencode://thread/" + id);
        st.push_toast(tr(st, "Copied link", "リンクをコピーしました"));
    } else if (action == "copy_md") {
        std::string md = "# " + (m->title.empty() ? std::string("Thread") : m->title) + "\n\n";
        if (auto rit = st.runtimes.find(id); rit != st.runtimes.end() && rit->second) {
            for (const auto& t : rit->second->turns) {
                md += t.kind == TranscriptTurn::Kind::User ? "## User\n" : "## Assistant\n";
                md += t.text + "\n\n";
            }
        }
        if (st.window) st.window->clipboard_set(md);
        st.push_toast(tr(st, "Copied as Markdown", "Markdown でコピーしました"));
    } else if (action == "open_terminal") {
        st.open_thread(id);
        st.right_tab = RightTab::Terminal;
        st.right_dock_open = true;
    } else if (action == "fork:plain") {
        st.open_thread(id);
        (void)st.fork_active_thread();
    } else if (action == "fork:worktree") {
        (void)st.create_worktree_thread(m->cwd);
    } else if (action == "hub") {
        (void)hub_bind_thread(st, m->cwd, id, HubAppearance{});
    } else if (action.rfind("handoff:", 0) == 0) {
        const std::string model = action.substr(8);
        st.open_thread(id);
        st.set_active_model(model);
        st.push_toast(tr(st, "Handed off", "モデルを引き継ぎました"), model);
    } else if (action == "unsnooze" || action.rfind("snooze:", 0) == 0) {
        // Snooze presets / wake: mutate + persist via the shared helpers.
        snooze_action_apply(st, id, action);
    } else if (action == "archive" || action == "delete") {
        if (thread_running(st, id)) {
            st.push_toast("Stop the thread first", "", true);
            return;
        }
        const bool ephemeral = st.is_ephemeral_draft(id);
        const std::string title = m->title;
        st.close_tab(id);  // discards an ephemeral draft and invalidates m
        if (ephemeral) {
            // Close semantics for an unsaved draft are memory-only for both
            // menu actions. Never call delete_session for an ID with no record.
            st.push_toast("Discarded draft", title);
            st.reload_sessions();
            return;
        }
        if (action == "archive") {
            if (SessionMeta* current = find_meta(st, id)) {
                current->archived = true;
                (void)st.save_session_meta(*current);
            }
            st.push_toast("Archived thread", title);
        } else {
            if (st.store) (void)st.store->delete_session(id);
            st.push_toast("Deleted thread", title);
        }
        st.reload_sessions();
    }
}

void ShellView::Impl::commit_rename() {
    const std::string id = std::exchange(renaming_id, std::string{});
    sidebar_ime_marked.clear();
    std::string title = rename_buf;
    const auto b = title.find_first_not_of(" \t");
    const auto e = title.find_last_not_of(" \t");
    title = b == std::string::npos ? "" : title.substr(b, e - b + 1);
    if (title.empty()) return;
    if (SessionMeta* m = find_meta(state, id)) {
        m->title = title;
        (void)state.save_session_meta(*m);
        for (auto& tab : state.tabs)
            if (tab.session_id == id) tab.title = title;
    }
}

// ---------------------------------------------------------------------------
// Hub removal confirmation overlay
//
// Clear, explicit confirmation before any hub removal: the dialog names the
// hub and its project and states that the coordinator thread and transcript
// are kept. Keyboard equivalent: Enter confirms, Esc cancels. The actual
// removal always goes through hub_remove_by_id (the real core API,
// non-destructive to the coordinator session); this overlay only gates it.
// ---------------------------------------------------------------------------

void ShellView::Impl::open_hub_confirm(const std::string& hub_id) {
    hub_confirm_remove_id = hub_id;
    hub_confirm_remove_name = hub_id;
    hub_confirm_remove_project.clear();
    // Display cache from the core-backed row cache (no disk I/O per frame).
    for (const auto& summary : hub_rows(state)) {
        if (summary.hub.id == hub_id) {
            hub_confirm_remove_name = summary.hub.coordinator_name.empty()
                                          ? summary.hub.id
                                          : summary.hub.coordinator_name;
            hub_confirm_remove_project = shell::path_basename(summary.hub.project_path);
            return;
        }
    }
    // Not in the cache (e.g. a stale palette entry): resolve once through the
    // core so the dialog still names the right hub.
    auto found = find_hub_by_id(hub_id);
    if (found.ok && found.value().has_value()) {
        const HubSummary& summary = found.value().value();
        hub_confirm_remove_name = summary.hub.coordinator_name.empty()
                                      ? summary.hub.id
                                      : summary.hub.coordinator_name;
        hub_confirm_remove_project = shell::path_basename(summary.hub.project_path);
    }
}

void ShellView::Impl::close_hub_confirm() {
    hub_confirm_remove_id.clear();
    hub_confirm_remove_name.clear();
    hub_confirm_remove_project.clear();
}

void ShellView::Impl::render_hub_confirm(IRenderer& r) {
    shell::ShellHits& H = hits;
    H.hub_confirm_card = Rect{};
    H.hub_confirm_remove = Rect{};
    H.hub_confirm_cancel = Rect{};
    if (hub_confirm_remove_id.empty()) return;

    const float appear = appear_progress(r, hub_confirm_appear, 0x0A11CE13ull, 32.f);
    const Theme& tk = r.theme();
    const Size vp = layout.viewport;
    const Point mp = mouse;

    // Dim backdrop (fades in place; the card itself settles down from 4px).
    r.push_alpha(appear);
    r.push_quad({0.f, 0.f, vp.w, vp.h}, Color::hex(0x000000, 0.45f));
    r.pop_alpha();
    const FadeSlide layer(r, appear, 0.f, 4.f);
    const float card_w = std::min(420.f, vp.w - 40.f);
    const float card_h = 176.f;
    const Rect card{(vp.w - card_w) * 0.5f, std::max(96.f, vp.h * 0.5f - card_h * 0.5f), card_w,
                    card_h};
    r.push_quad(card, tk.popover_bg, metrics::RADIUS_XL, 1.f, tk.popover_border, 16.f);
    H.hub_confirm_card = card;

    r.push_clipped_text("Remove hub?", {card.x + 20.f, card.y + 16.f, card.w - 40.f, 20.f},
                        metrics::TEXT_UI, tk.foreground, FontStyle::UiBold, true);
    const std::string line1 =
        "Hub \"" + hub_confirm_remove_name + "\"" +
        (hub_confirm_remove_project.empty() ? "" : " (" + hub_confirm_remove_project + ")") +
        " will be removed.";
    r.push_clipped_text(
        shell::ellipsize(r, line1, card.w - 40.f, metrics::TEXT_UI_SM, FontStyle::Ui),
        {card.x + 20.f, card.y + 44.f, card.w - 40.f, 16.f}, metrics::TEXT_UI_SM,
        tk.text_secondary, FontStyle::Ui, true);
    r.push_clipped_text("The coordinator thread and its transcript are kept.",
                        {card.x + 20.f, card.y + 62.f, card.w - 40.f, 16.f},
                        metrics::TEXT_UI_SM, tk.text_tertiary, FontStyle::Ui, true);
    r.push_clipped_text("Enter removes · Esc cancels",
                        {card.x + 20.f, card.y + 84.f, card.w - 40.f, 16.f},
                        metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);

    // Buttons: [Cancel] [Remove hub] anchored bottom-right.
    const float btn_h = 28.f;
    const float btn_y = card.bottom() - btn_h - 16.f;
    const float remove_w =
        r.measure_text("Remove hub", metrics::TEXT_UI_SM, FontStyle::UiSemiBold).w + 24.f;
    const Rect remove_btn{card.right() - 20.f - remove_w, btn_y, remove_w, btn_h};
    const float cancel_w =
        r.measure_text("Cancel", metrics::TEXT_UI_SM, FontStyle::UiMedium).w + 24.f;
    const Rect cancel_btn{remove_btn.x - 8.f - cancel_w, btn_y, cancel_w, btn_h};
    const bool remove_hovered = remove_btn.contains(mp);
    const bool cancel_hovered = cancel_btn.contains(mp);
    r.push_quad(remove_btn,
                remove_hovered ? tk.destructive : tk.destructive.with_alpha(0.85f),
                metrics::RADIUS_SM);
    r.push_clipped_text("Remove hub",
                        {remove_btn.x + 12.f, remove_btn.y, remove_btn.w - 24.f, remove_btn.h},
                        metrics::TEXT_UI_SM, Color::hex(0xffffff), FontStyle::UiSemiBold, true);
    if (cancel_hovered) r.push_quad(cancel_btn, tk.list_hover, metrics::RADIUS_SM);
    r.push_clipped_text("Cancel",
                        {cancel_btn.x + 12.f, cancel_btn.y, cancel_btn.w - 24.f, cancel_btn.h},
                        metrics::TEXT_UI_SM,
                        cancel_hovered ? tk.foreground : tk.text_secondary, FontStyle::UiMedium,
                        true);
    H.hub_confirm_remove = remove_btn;
    H.hub_confirm_cancel = cancel_btn;
}

bool ShellView::Impl::event_hub_confirm(const InputEvent& ev) {
    AppState& st = state;
    shell::ShellHits& H = hits;
    switch (ev.type) {
        case InputEvent::Type::KeyDown:
            if (ev.key == KeyCode::Escape) {
                close_hub_confirm();
                return true;
            }
            if (ev.key == KeyCode::Enter) {
                const std::string id = hub_confirm_remove_id;
                close_hub_confirm();
                (void)hub_remove_by_id(st, id);
                return true;
            }
            return true;  // modal: swallow everything else
        case InputEvent::Type::MouseDown: {
            if (ev.button != 0) return true;
            if (H.hub_confirm_remove.contains(ev.pos)) {
                const std::string id = hub_confirm_remove_id;
                close_hub_confirm();
                (void)hub_remove_by_id(st, id);
                return true;
            }
            if (H.hub_confirm_cancel.contains(ev.pos)) {
                close_hub_confirm();
                return true;
            }
            if (!H.hub_confirm_card.contains(ev.pos)) {
                close_hub_confirm();  // outside click aborts
                return true;
            }
            return true;
        }
        default:
            return true;  // modal swallows everything else
    }
}

}  // namespace greencode::ui
