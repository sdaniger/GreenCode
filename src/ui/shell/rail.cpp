// Left icon rail: route navigation, unread badge, Synara signature provider
// usage rings, help (shortcuts modal), and settings.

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

constexpr RailRouteDef kRailRoutes[] = {
    {IconId::Home, RouteKind::Home},
    {IconId::Inbox, RouteKind::Inbox},
    {IconId::Projects, RouteKind::Projects},
    {IconId::Tasks, RouteKind::Tasks},
    {IconId::Workflows, RouteKind::Workflows},
    {IconId::GitBranch, RouteKind::PullRequests},
    {IconId::Plugins, RouteKind::Plugins},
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

void draw_rail_button(IRenderer& r, const Theme& tk, Rect rc, IconId icon, bool active,
                      bool hovered) {
    Color fg = tk.text_tertiary;
    if (active) {
        r.push_quad(rc, tk.list_active, shell::kRailButtonRadius, 1.f, tk.rail_inset_border);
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
    shell::ShellHits& H = hits;
    const Rect rail = layout.rail;
    if (rail.empty()) return;
    const Point mp = mouse;

    // Hairline seam on the rail's right edge.
    r.push_quad({rail.right() - 1.f, rail.y, 1.f, rail.h}, tk.rail_seam.with_alpha(0.5f));

    const float bx = rail.x + (rail.w - shell::kRailButtonSize) * 0.5f;
    float y = rail.y + shell::kRailPadTop;

    for (const auto& def : kRailRoutes) {
        const Rect rc{bx, y, shell::kRailButtonSize, shell::kRailButtonSize};
        draw_rail_button(r, tk, rc, def.icon, route_active(st, def.route), rc.contains(mp));
        // Unread badge on the Inbox route.
        if (def.route == RouteKind::Inbox && any_unread(st)) {
            r.push_quad({rc.right() - 10.f, rc.y + 4.f, 6.f, 6.f}, tk.accent, 3.f);
        }
        H.rail_routes.push_back({rc, def.route});
        y += shell::kRailButtonSize + shell::kRailStackGap;
    }

    // Bottom cluster, anchored to the rail bottom: settings, help, usage rings.
    float by = rail.bottom() - shell::kRailPadBottom;

    const Rect settings_rc{bx, by - shell::kRailButtonSize, shell::kRailButtonSize,
                           shell::kRailButtonSize};
    draw_rail_button(r, tk, settings_rc, IconId::Settings, st.route == RouteKind::Settings,
                     settings_rc.contains(mp));
    H.rail_settings = settings_rc;
    by = settings_rc.y - shell::kRailStackGap;

    const Rect help_rc{bx, by - shell::kRailButtonSize, shell::kRailButtonSize,
                       shell::kRailButtonSize};
    draw_rail_button(r, tk, help_rc, IconId::Help, false, help_rc.contains(mp));
    H.rail_help = help_rc;
    by = help_rc.y - shell::kRailStackGap;

    // Synara signature provider usage rings with the provider badge inside.
    refresh_usage_rings(tk);
    const float ring_x = rail.x + (rail.w - shell::kUsageRingSize) * 0.5f;
    float ry = by;
    for (const auto& ring : usage_rings) {
        ry -= shell::kUsageRingSize;
        const Rect rc{ring_x, ry, shell::kUsageRingSize, shell::kUsageRingSize};
        r.push_ring(rc, 3.f, ring.accent.with_alpha(0.16f), ring.accent, ring.progress);
        r.draw_provider_badge(ring.provider_id, rc.inset(7.f), ring.accent);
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
            st.navigate(h.route);
            return true;
        }
    }
    if (hits.rail_help.contains(p)) {
        st.shortcuts_modal_open = true;
        return true;
    }
    if (hits.rail_settings.contains(p)) {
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
