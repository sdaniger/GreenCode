// Left icon rail: route navigation, unread badge, Synara signature provider
// usage rings, help (shortcuts modal), account (settings), and command palette.

#include "internal.hpp"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

namespace greencode::ui {
namespace {

struct RailRouteDef {
    IconId icon;
    RouteKind route;
};

// Synara rail order: Home, Inbox, Projects, Tasks, GitBranch (PRs),
// Clock (workflows), Grid (plugins). Palette and MoreDots are separate buttons.
// Note: IconId::CodeReview/HelpCircle/UserCircle are declared but not yet
// implemented in icons.cpp, so we use GitBranch/Help/Account instead.
constexpr RailRouteDef kRailRoutes[] = {
    {IconId::Home, RouteKind::Home},
    {IconId::Inbox, RouteKind::Inbox},
    {IconId::Projects, RouteKind::Projects},
    {IconId::Tasks, RouteKind::Tasks},
    {IconId::CodeReview, RouteKind::PullRequests},
    {IconId::Clock, RouteKind::Workflows},
    {IconId::Grid, RouteKind::Plugins},
};

bool route_active(const AppState& st, RouteKind route) {
    if (st.route == route) return true;
    // The chat workspace icon stays highlighted on thread routes.
    return route == RouteKind::Home && st.route == RouteKind::Thread;
}

bool any_unread(const AppState& st) {
    for (const auto& t : st.tabs) {
        if (t.unread) return true;
    }
    for (const auto& m : st.sessions) {
        if (m.unread) return true;
    }
    return false;
}

void draw_rail_button(IRenderer& r, const Theme& tk, const shell::ChromeTokens& chrome, Rect rc,
                      IconId icon, bool active, bool hovered) {
    Color fg = tk.text_tertiary;
    if (active) {
        r.push_quad(rc, chrome.tab_active_bg, shell::kRailButtonRadius, 0.5f,
                    tk.rail_inset_border);
        fg = tk.foreground;
    } else if (hovered) {
        r.push_quad(rc, tk.list_hover, shell::kRailButtonRadius);
        fg = tk.foreground;
    }
    r.draw_icon(icon, shell::centered_rect(rc, shell::kRailIconSize, shell::kRailIconSize), fg);
}

}  // namespace

// ---------------------------------------------------------------------------
// Provider usage rings (refreshed at most every few seconds)
// ---------------------------------------------------------------------------

void ShellView::Impl::refresh_usage_rings(const Theme& tk) {
    const uint64_t now = unix_time_ms();
    if (!usage_rings.empty() && now - usage_refreshed_ms < shell::kUsageRefreshMs) return;
    usage_refreshed_ms = now;
    usage_rings.clear();

    // Aggregate recorded usage per provider.
    std::map<std::string, uint64_t> by_provider;
    if (state.db) {
        auto summary = state.db->summarize_usage(0);
        if (summary) {
            for (const auto& entry : summary.value().by_model) {
                by_provider[shell::provider_of_model(entry.first)] +=
                    entry.second.input + entry.second.output;
            }
        }
    }
    if (by_provider.empty()) {
        // No history yet: show configured providers as idle rings.
        for (const auto& entry : state.cfg.providers) {
            if (entry.second.enabled) by_provider[entry.first] = 0;
        }
        if (by_provider.empty()) by_provider["native"] = 0;
    }

    std::vector<std::pair<std::string, uint64_t>> sorted(by_provider.begin(), by_provider.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    uint64_t max_tokens = 0;
    for (const auto& entry : sorted) max_tokens = std::max(max_tokens, entry.second);

    int count = 0;
    for (const auto& entry : sorted) {
        if (count >= shell::kUsageRingMax) break;
        shell::UsageRingInfo info;
        info.provider_id = entry.first;
        info.accent = shell::provider_accent_color(entry.first, tk);
        info.tokens = entry.second;
        // Activity share of the busiest provider; a small floor keeps idle
        // rings visible instead of rendering as empty tracks.
        info.progress = max_tokens > 0
                            ? static_cast<float>(entry.second) / static_cast<float>(max_tokens)
                            : 0.12f;
        info.progress = std::clamp(info.progress, 0.08f, 1.f);
        usage_rings.push_back(std::move(info));
        ++count;
    }
}

// ---------------------------------------------------------------------------
// Rail rendering
// ---------------------------------------------------------------------------

void ShellView::Impl::render_rail(IRenderer& r) {
    AppState& st = state;
    const Theme& tk = r.theme();
    const shell::ChromeTokens chrome = shell::ChromeTokens::from(tk);
    shell::ShellHits& H = hits;
    const Rect rail = layout.rail;
    if (rail.empty()) return;
    const Point mp = mouse;

    const float bx = rail.x + (rail.w - shell::kRailButtonSize) * 0.5f;
    float y = rail.y + shell::kRailPadTop;

    // ── Top stack: route navigation ────────────────────────────────────────
    for (const auto& def : kRailRoutes) {
        const Rect rc{bx, y, shell::kRailButtonSize, shell::kRailButtonSize};
        draw_rail_button(r, tk, chrome, rc, def.icon, route_active(st, def.route),
                         rc.contains(mp));
        // Unread badge on the Inbox route.
        if (def.route == RouteKind::Inbox && any_unread(st)) {
            r.push_quad({rc.right() - 10.f, rc.y + 4.f, 6.f, 6.f}, tk.accent, 3.f);
        }
        H.rail_routes.push_back({rc, def.route});
        y += shell::kRailButtonSize + shell::kRailStackGap;
    }

    // Palette button (appearance/settings shortcut).
    {
        const Rect rc{bx, y, shell::kRailButtonSize, shell::kRailButtonSize};
        const bool active = st.route == RouteKind::Settings &&
                            st.settings_tab == SettingsTab::Appearance;
        draw_rail_button(r, tk, chrome, rc, IconId::Palette, active, rc.contains(mp));
        H.rail_routes.push_back({rc, RouteKind::Settings});
        y += shell::kRailButtonSize + shell::kRailStackGap;
    }

    // MoreDots → command palette.
    {
        const Rect rc{bx, y, shell::kRailButtonSize, shell::kRailButtonSize};
        draw_rail_button(r, tk, chrome, rc, IconId::MoreDots, st.command_palette_open,
                         rc.contains(mp));
        H.rail_palette = rc;
        y += shell::kRailButtonSize + shell::kRailStackGap;
    }

    // ── Bottom stack: usage rings, help, account ───────────────────────────
    float by = rail.bottom() - shell::kRailPadBottom;

    // UserCircle → Settings → General.
    const Rect account_rc{bx, by - shell::kRailButtonSize, shell::kRailButtonSize,
                          shell::kRailButtonSize};
    draw_rail_button(r, tk, chrome, account_rc, IconId::UserCircle,
                     st.route == RouteKind::Settings &&
                         st.settings_tab == SettingsTab::General,
                     account_rc.contains(mp));
    H.rail_account = account_rc;
    by = account_rc.y - shell::kRailStackGap;

    // HelpCircle → shortcuts modal.
    const Rect help_rc{bx, by - shell::kRailButtonSize, shell::kRailButtonSize,
                       shell::kRailButtonSize};
    draw_rail_button(r, tk, chrome, help_rc, IconId::HelpCircle, st.shortcuts_modal_open,
                     help_rc.contains(mp));
    H.rail_help = help_rc;
    by = help_rc.y - shell::kRailStackGap;

    // Synara signature provider usage rings (30x30, 2.6px stroke) with the
    // provider badge (16x16) inside each ring.
    refresh_usage_rings(tk);
    const float ring_x = rail.x + (rail.w - shell::kUsageRingSize) * 0.5f;
    float ry = by;
    for (const auto& ring : usage_rings) {
        ry -= shell::kUsageRingSize;
        const Rect rc{ring_x, ry, shell::kUsageRingSize, shell::kUsageRingSize};
        const bool hovered = rc.contains(mp);
        if (hovered) {
            r.push_quad(rc, tk.list_hover, shell::kRailButtonRadius);
        }
        // Track ring + progress arc.
        r.push_ring(rc, shell::kUsageRingStroke, ring.accent.with_alpha(0.16f), ring.accent,
                    ring.progress);
        // Provider badge centered inside the ring (16x16).
        const float badge_size = 16.f;
        r.draw_provider_badge(ring.provider_id,
                              shell::centered_rect(rc, badge_size, badge_size), ring.accent);
        H.usage_rings.push_back(rc);
        ry -= shell::kUsageRingGap;
    }
}

bool ShellView::Impl::event_rail(const InputEvent& ev) {
    if (ev.type != InputEvent::Type::MouseDown || ev.button != 0) return false;
    AppState& st = state;
    const Point p = ev.pos;

    for (const auto& h : hits.rail_routes) {
        if (h.rect.contains(p)) {
            if (h.route == RouteKind::Settings) {
                st.settings_tab = SettingsTab::Appearance;
            }
            st.navigate(h.route);
            return true;
        }
    }
    if (hits.rail_palette.contains(p)) {
        st.command_palette_open = true;
        return true;
    }
    if (hits.rail_help.contains(p)) {
        st.shortcuts_modal_open = true;
        return true;
    }
    if (hits.rail_account.contains(p)) {
        st.settings_tab = SettingsTab::General;
        st.navigate(RouteKind::Settings);
        return true;
    }
    for (const auto& rc : hits.usage_rings) {
        if (rc.contains(p)) {
            // Jump to provider settings for usage detail.
            st.settings_tab = SettingsTab::Providers;
            st.navigate(RouteKind::Settings);
            return true;
        }
    }
    return false;
}

}  // namespace greencode::ui
