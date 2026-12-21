// Left icon navigation rail, More menu, and Synara provider usage rings + popover.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "greencode/core/auth.hpp"
#include "greencode/core/crypto.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/provider.hpp"

namespace greencode::ui {
namespace {

constexpr const char* kAnthropicClientId = "9d1c250a-e61b-44d9-88ed-5944d1962f5e";
constexpr const char* kAnthropicBetas = "claude-code-20250219,oauth-2025-04-20";
constexpr const char* kAnthropicUserAgent = "claude-cli/2.1.322 (external, cli)";

struct RailRouteDef {
    IconId icon;
    RouteKind route;
};

// Synara rail order: Home, Inbox, Projects, Tasks, CodeReview (PRs),
// Clock (workflows), Grid (plugins). Palette and MoreDots are separate buttons.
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

// Most urgent thread that is waiting to be seen; Done when there is none.
ThreadState most_urgent(const AppState& st) {
    ThreadState top = ThreadState::Done;
    for (const auto& m : st.sessions) {
        if (is_run_task(m)) continue;
        const ThreadState state = thread_state(st, m);
        if (state == ThreadState::NeedsYou || m.unread) top = std::min(top, state);
    }
    return top;
}

void draw_rail_button(IRenderer& r, const Theme& tk, const shell::ChromeTokens& chrome, Rect rc,
                      IconId icon, bool active, bool hovered) {
    const uint64_t anim_key = 0x8A110000ull ^
                              (static_cast<uint64_t>(std::lround(rc.y)) << 12) ^
                              static_cast<uint64_t>(icon);
    const float ht = r.animate_value(anim_key, hovered ? 1.f : 0.f, 18.f);
    Color fg = Color::mix(tk.text_tertiary, tk.foreground, ht);
    if (active) {
        r.push_quad(rc, chrome.tab_active_bg, shell::kRailButtonRadius, 0.5f,
                    tk.rail_inset_border);
        fg = tk.foreground;
    } else if (ht > 0.01f) {
        r.push_quad(rc, tk.list_hover.mul_alpha(ht), shell::kRailButtonRadius);
    }
    r.draw_icon(icon, shell::centered_rect(rc, shell::kRailIconSize, shell::kRailIconSize), fg);
}

// ---------------------------------------------------------------------------
// Provider normalization, display names, pricing, and Synara formatters
// ---------------------------------------------------------------------------

std::string normalize_provider(std::string_view raw) {
    const std::string lower = shell::to_lower(raw);
    if (lower == "claude" || lower == "claude-code" || lower == "claudeagent" ||
        lower == "anthropic") {
        return "anthropic";
    }
    if (lower == "gemini" || lower == "antigravity" || lower == "google") {
        return "google";
    }
    if (lower == "codex" || lower == "openai" || lower == "gpt") {
        return "openai";
    }
    if (lower == "vibe" || lower == "mistral") {
        return "mistral";
    }
    if (lower == "greencode" || lower == "native" || lower.empty()) {
        return "native";
    }
    return lower;
}

const char* provider_display_name(std::string_view id) {
    if (id == "anthropic") return "Claude";
    if (id == "mistral") return "Mistral";
    if (id == "google") return "Antigravity";
    if (id == "openai") return "OpenAI";
    if (id == "openrouter") return "OpenRouter";
    if (id == "ollama") return "Ollama";
    if (id == "bedrock") return "Bedrock";
    if (id == "native") return "GreenCode";
    return "Provider";
}

// Approximate USD per million tokens (input, output, cache_read, cache_write).
// Specific names precede general families; first match wins.
double estimate_cost_usd(std::string_view model, const Usage& u) {
    struct RateRow {
        const char* needle;
        double in_rate;
        double out_rate;
        double cr_rate;
        double cw_rate;
    };
    static constexpr RateRow kRates[] = {
        {"opus", 5.0, 25.0, 0.5, 6.25},
        {"sonnet", 3.0, 15.0, 0.3, 3.75},
        {"haiku", 1.0, 5.0, 0.1, 1.25},
        {"gpt-5-mini", 0.25, 2.0, 0.025, 0.25},
        {"gpt-5-nano", 0.05, 0.4, 0.005, 0.05},
        {"gpt-5", 1.25, 10.0, 0.125, 1.25},
        {"gpt-6", 1.25, 10.0, 0.125, 1.25},
        {"gpt-4.1-mini", 0.4, 1.6, 0.1, 0.4},
        {"gpt-4.1", 2.0, 8.0, 0.5, 2.0},
        {"gpt-4o-mini", 0.15, 0.6, 0.075, 0.15},
        {"gpt-4o", 2.5, 10.0, 1.25, 2.5},
        {"o4-mini", 1.1, 4.4, 0.275, 1.1},
        {"o3", 2.0, 8.0, 0.5, 2.0},
        {"gemini-2.5-pro", 1.25, 10.0, 0.31, 1.25},
        {"gemini-4-carbon", 1.25, 10.0, 0.31, 1.25},
        {"gemini", 0.3, 2.5, 0.075, 0.3},
        {"mistral-large", 2.0, 6.0, 0.2, 2.0},
        {"mistral", 0.1, 0.3, 0.01, 0.1},
    };

    const std::string lower = shell::to_lower(model);
    for (const auto& r : kRates) {
        if (lower.find(r.needle) != std::string::npos) {
            return (static_cast<double>(u.input) * r.in_rate +
                    static_cast<double>(u.output) * r.out_rate +
                    static_cast<double>(u.cache_read) * r.cr_rate +
                    static_cast<double>(u.cache_write) * r.cw_rate) /
                   1000000.0;
        }
    }
    return 0.0;
}

std::string format_int_commas(uint64_t n) {
    std::string raw = std::to_string(n);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    size_t count = 0;
    for (auto it = raw.rbegin(); it != raw.rend(); ++it) {
        if (count > 0 && (count % 3) == 0) out.push_back(',');
        out.push_back(*it);
        ++count;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string format_usd(double v) {
    if (!std::isfinite(v) || v <= 0.0) return "$0.00";
    if (v < 0.01) return "<$0.01";
    if (v >= 1000.0) {
        return "$" + format_int_commas(static_cast<uint64_t>(std::llround(v)));
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "$%.2f", v);
    return buf;
}

std::string format_tokens(uint64_t n) {
    char buf[32];
    if (n >= 1000000000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fB", static_cast<double>(n) / 1e9);
        return buf;
    }
    if (n >= 1000000ULL) {
        std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(n) / 1e6);
        return buf;
    }
    if (n >= 10000ULL) {
        std::snprintf(buf, sizeof(buf), "%.0fK", static_cast<double>(n) / 1e3);
        return buf;
    }
    if (n >= 1000ULL) {
        std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(n) / 1e3);
        return buf;
    }
    return std::to_string(n);
}

uint64_t total_tokens(const Usage& u) noexcept {
    return u.input + u.output + u.cache_read + u.cache_write;
}

std::string capitalize_first(std::string_view s) {
    if (s.empty()) return {};
    std::string out(s);
    if (out[0] >= 'a' && out[0] <= 'z') {
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    }
    return out;
}

// Proleptic Gregorian civil date to days since 1970-01-01.
int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

bool parse_uint_digits(std::string_view s, size_t pos, size_t len, int64_t& out) {
    if (pos + len > s.size()) return false;
    int64_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[pos + i]);
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

uint64_t parse_iso8601_unix_s(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    int64_t year = 0, mon = 0, day = 0;
    if (!parse_uint_digits(s, 0, 4, year) || s.size() < 10 || s[4] != '-' || s[7] != '-' ||
        !parse_uint_digits(s, 5, 2, mon) || !parse_uint_digits(s, 8, 2, day)) {
        return 0;
    }
    if (mon < 1 || mon > 12 || day < 1 || day > 31) return 0;
    int64_t secs = days_from_civil(year, mon, day) * 86400;
    if (s.size() > 10) {
        if (s[10] != 'T' && s[10] != ' ') return 0;
        int64_t hh = 0, mm = 0, ss = 0;
        if (!parse_uint_digits(s, 11, 2, hh) || s.size() < 16 || s[13] != ':' ||
            !parse_uint_digits(s, 14, 2, mm)) {
            return 0;
        }
        size_t pos = 16;
        if (pos + 3 <= s.size() && s[pos] == ':') {
            if (!parse_uint_digits(s, pos + 1, 2, ss)) return 0;
            pos += 3;
        }
        secs += hh * 3600 + mm * 60 + ss;
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
            const char sign = s[pos++];
            int64_t off_h = 0, off_m = 0;
            if (!parse_uint_digits(s, pos, 2, off_h)) return 0;
            pos += 2;
            if (pos < s.size() && s[pos] == ':') ++pos;
            if (pos + 2 <= s.size()) (void)parse_uint_digits(s, pos, 2, off_m);
            const int64_t off = off_h * 3600 + off_m * 60;
            secs -= (sign == '+') ? off : -off;
        }
    }
    return secs > 0 ? static_cast<uint64_t>(secs) : 0ULL;
}

std::string format_duration_short(uint64_t secs) {
    if (secs < 60) return "<1m";
    const uint64_t total_mins = secs / 60;
    const uint64_t days = total_mins / 1440;
    const uint64_t hours = (total_mins % 1440) / 60;
    const uint64_t mins = total_mins % 60;
    if (days > 0) return std::to_string(days) + "d " + std::to_string(hours) + "h";
    if (hours > 0) return std::to_string(hours) + "h " + std::to_string(mins) + "m";
    return std::to_string(mins) + "m";
}

std::string format_reset_countdown(uint64_t resets_at_s, uint64_t now_s) {
    if (resets_at_s == 0) return {};
    if (resets_at_s <= now_s) return "Resets soon";
    return "Resets in " + format_duration_short(resets_at_s - now_s);
}

Color quota_bar_color(float remaining_pct) noexcept {
    if (remaining_pct <= 15.f) return Color::hex(0xe5484d);
    if (remaining_pct <= 40.f) return Color::hex(0xe89b1c);
    return Color::hex(0x34c77b);
}

std::vector<shell::UsageLimitRow> select_display_rings(
    const std::vector<shell::UsageLimitRow>& limits) {
    std::vector<shell::UsageLimitRow> selected;
    for (const auto& l : limits) {
        if (l.label == "Weekly") {
            selected.push_back(l);
            break;
        }
    }
    for (const auto& l : limits) {
        if (l.label == "5h") {
            selected.push_back(l);
            break;
        }
    }
    if (selected.empty()) {
        for (size_t i = 0; i < limits.size() && i < 2; ++i) {
            selected.push_back(limits[i]);
        }
    }
    return selected;
}

uint64_t infer_window_secs(std::string_view label) {
    const std::string lower = shell::to_lower(label);
    if (lower.find("5h") != std::string::npos || lower.find("five") != std::string::npos ||
        lower.find("session") != std::string::npos) {
        return 18000ULL;
    }
    if (lower.find("weekly") != std::string::npos || lower.find("7d") != std::string::npos ||
        lower.find("seven") != std::string::npos) {
        return 604800ULL;
    }
    if (lower.find("daily") != std::string::npos || lower.find("1d") != std::string::npos) {
        return 86400ULL;
    }
    return 0ULL;
}

// ---------------------------------------------------------------------------
// Local OAuth token helpers & persistent quota cache (no tokens stored in cache)
// ---------------------------------------------------------------------------

bool is_isolated_test_home() {
    std::error_code ec;
    const std::filesystem::path h = home_dir().lexically_normal();
    const std::filesystem::path d = (user_home_dir() / ".greencode").lexically_normal();
    return h != d;
}

std::optional<Json> read_json_file(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return std::nullopt;
    std::ifstream in(p);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    return Json::parse(ss.str());
}

void write_private_json_file(const std::filesystem::path& p, const Json& j) {
    std::error_code ec;
    if (!p.parent_path().empty()) std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.parent_path() / (p.filename().string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out << j.dump(2);
    }
    ::chmod(tmp.c_str(), S_IRUSR | S_IWUSR);
    std::filesystem::rename(tmp, p, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

struct AnthropicCreds {
    std::string access_token;
    std::string refresh_token;
    uint64_t expires_at_s = 0;
    std::string plan_name;
};

std::optional<AnthropicCreds> load_anthropic_creds_local() {
    if (auto j = read_json_file(home_dir() / "anthropic-oauth.json")) {
        if (j->is_object()) {
            AnthropicCreds c;
            c.access_token = j->get_str("access_token");
            if (c.access_token.empty()) c.access_token = j->get_str("accessToken");
            c.refresh_token = j->get_str("refresh_token");
            if (c.refresh_token.empty()) c.refresh_token = j->get_str("refreshToken");
            c.expires_at_s = (*j)["expires_at"].as_uint();
            if (!c.access_token.empty()) return c;
        }
    }
    return std::nullopt;
}

// stdout of a fixed shell command (never built from user input).
std::string capture_stdout(const std::string& cmd) {
    std::string out;
    FILE* f = ::popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    ::pclose(f);
    return out;
}

std::optional<AnthropicCreds> parse_claude_cli_creds(const std::optional<Json>& j) {
    if (!j || !j->is_object()) return std::nullopt;
    const Json& oauth = (*j)["claudeAiOauth"];
    if (!oauth.is_object()) return std::nullopt;
    AnthropicCreds c;
    c.access_token = oauth.get_str("accessToken");
    c.expires_at_s = oauth["expiresAt"].as_uint() / 1000ULL;
    const std::string sub = oauth.get_str("subscriptionType");
    if (!sub.empty()) c.plan_name = capitalize_first(sub);
    if (c.access_token.empty()) return std::nullopt;
    return c;
}

// Claude Code keeps its live login in the macOS Keychain; ~/.claude/.credentials.json
// is often a stale copy. Use whichever expires last.
std::optional<AnthropicCreds> read_claude_cli_creds_readonly() {
    if (is_isolated_test_home()) return std::nullopt;
    auto file = parse_claude_cli_creds(read_json_file(user_home_dir() / ".claude" / ".credentials.json"));
#ifdef __APPLE__
    auto kc = parse_claude_cli_creds(Json::parse(capture_stdout(
        "/usr/bin/security find-generic-password -s 'Claude Code-credentials' -w 2>/dev/null")));
    if (kc && (!file || kc->expires_at_s >= file->expires_at_s)) return kc;
#endif
    return file;
}

// Antigravity's own `/usage` report (same source Synara uses); empty when unavailable.
std::vector<shell::UsageLimitRow> fetch_antigravity_limits(bool* needs_login) {
    std::vector<shell::UsageLimitRow> out;
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / "greencode-agy-usage";
    std::filesystem::create_directories(dir, ec);
    const std::string q = "'" + dir.string() + "'";
    const std::string text = capture_stdout(
        "cd " + q + " && AGY_CLI_DISABLE_AUTO_UPDATE=true agy --print /usage --output-format json"
        " --print-timeout 10s --settings '{\"disableSlashCommands\":false}'"
        " --disable-slash-commands=false --log-file " + q + "/agy.log </dev/null 2>" + q + "/err.txt");
    std::filesystem::remove_all(dir, ec);  // drop the log: it can hold account details
    auto report = Json::parse(text);
    if (!report || !report->is_object()) {
        if (needs_login) *needs_login = text.find("Authentication required") != std::string::npos;
        return out;
    }
    const Json& cmd = (*report)["command"];
    // Only the CLI's command result counts; a model reply is never a quota report.
    if (report->get_str("status") != "SUCCESS" || cmd.get_str("name") != "usage") return out;
    const Json& groups = cmd["data"]["groups"];
    if (!groups.is_array()) return out;
    for (const auto& g : groups.as_array()) {
        const std::string group = g.get_str("name");
        if (!g["buckets"].is_array()) continue;
        for (const auto& b : g["buckets"].as_array()) {
            if (b["disabled"].is_bool() && b["disabled"].as_bool()) continue;
            if (!b["remaining_fraction"].is_number()) continue;
            const std::string win = b.get_str("window");
            const std::string id = b.get_str("id");
            const bool primary = id == "gemini-5h" || id == "gemini-weekly";
            std::string label = win == "5h" ? "5h" : win == "weekly" ? "Weekly" : b.get_str("name");
            if (!primary && (win == "5h" || win == "weekly")) label = group + " " + label;
            if (label.empty()) continue;
            const double frac = std::clamp(b["remaining_fraction"].as_double(), 0.0, 1.0);
            const uint64_t resets =
                b["reset_time"].is_string() ? parse_iso8601_unix_s(b["reset_time"].as_string()) : 0;
            const uint64_t secs = win == "5h" ? 18000ULL : win == "weekly" ? 604800ULL : 0;
            out.push_back({std::move(label), static_cast<float>(frac * 100.0), resets, secs});
        }
    }
    // Primary Gemini windows first, like Synara.
    std::stable_partition(out.begin(), out.end(), [](const shell::UsageLimitRow& r) {
        return r.label == "5h" || r.label == "Weekly";
    });
    return out;
}

// exp claim of a JWT (0 when unreadable).
uint64_t jwt_exp(const std::string& tok) {
    const auto a = tok.find('.'), b = tok.find('.', a + 1);
    if (a == std::string::npos || b == std::string::npos) return 0;
    std::string seg = tok.substr(a + 1, b - a - 1);
    for (char& c : seg) c = c == '-' ? '+' : c == '_' ? '/' : c;
    while (seg.size() % 4) seg += '=';
    auto bytes = crypto::base64_decode(seg);
    if (!bytes) return 0;
    auto j = Json::parse(std::string(bytes->begin(), bytes->end()));
    return j && j->is_object() ? (*j)["exp"].as_uint() : 0;
}

// GreenCode's own ChatGPT login or the Codex CLI's, whichever is still valid
// (the Codex CLI refreshes its token; our copy can go stale).
std::optional<std::pair<std::string, std::string>> read_openai_oauth_token_readonly() {
    std::vector<std::pair<std::string, std::string>> found;
    if (auto j = read_json_file(home_dir() / "chatgpt-oauth.json")) {
        if (j->is_object()) {
            std::string tok = j->get_str("access");
            if (tok.empty()) tok = (*j)["tokens"].get_str("access_token");
            std::string acc = j->get_str("account_id");
            if (acc.empty()) acc = (*j)["tokens"].get_str("account_id");
            if (!tok.empty()) found.emplace_back(std::move(tok), std::move(acc));
        }
    }
    if (!is_isolated_test_home()) {
        if (auto j = read_json_file(user_home_dir() / ".codex" / "auth.json")) {
            if (j->is_object()) {
                const Json& tokens = (*j)["tokens"];
                if (tokens.is_object()) {
                    std::string tok = tokens.get_str("access_token");
                    std::string acc = tokens.get_str("account_id");
                    if (!tok.empty()) found.emplace_back(std::move(tok), std::move(acc));
                }
            }
        }
    }
    if (found.empty()) return std::nullopt;
    auto best = std::max_element(found.begin(), found.end(), [](const auto& x, const auto& y) {
        return jwt_exp(x.first) < jwt_exp(y.first);
    });
    return *best;
}

std::optional<AnthropicCreds> refresh_anthropic_oauth(const AnthropicCreds& cur) {
    if (cur.refresh_token.empty()) return std::nullopt;
    Json body = Json::object();
    body["grant_type"] = "refresh_token";
    body["client_id"] = kAnthropicClientId;
    body["refresh_token"] = cur.refresh_token;

    const std::map<std::string, std::string> headers = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"User-Agent", "axios/1.7.9"},
    };
    const HttpResponse resp = HttpClient::post_json(
        "https://platform.claude.com/v1/oauth/token", headers, body.dump(), 10000);
    if (resp.status < 200 || resp.status >= 300 || !resp.error.empty()) return std::nullopt;
    auto parsed = Json::parse(resp.body);
    if (!parsed || !parsed->is_object()) return std::nullopt;
    const std::string next_acc = parsed->get_str("access_token");
    const std::string next_ref = parsed->get_str("refresh_token");
    const uint64_t exp_in = (*parsed)["expires_in"].as_uint();
    if (next_acc.empty() || next_ref.empty() || exp_in == 0) return std::nullopt;

    AnthropicCreds out;
    out.access_token = next_acc;
    out.refresh_token = next_ref;
    out.expires_at_s = unix_time_s() + exp_in;
    out.plan_name = cur.plan_name;

    Json persist = Json::object();
    persist["access_token"] = out.access_token;
    persist["refresh_token"] = out.refresh_token;
    persist["expires_at"] = out.expires_at_s;
    write_private_json_file(home_dir() / "anthropic-oauth.json", persist);
    return out;
}

std::string resolve_plan_badge(const std::string& provider_id, const Config& cfg) {
    if (provider_id == "ollama" || provider_id == "native") return "Local";
    if (provider_id == "anthropic") {
        if (auto cli = read_claude_cli_creds_readonly(); cli && !cli->plan_name.empty()) {
            return cli->plan_name;
        }
        if (load_anthropic_creds_local().has_value()) return "OAuth";
    }
    if (provider_id == "openai" && read_openai_oauth_token_readonly().has_value()) {
        return "OAuth";
    }
    const AuthStatus st = AuthStore::status(provider_id, cfg);
    if (st.signed_in) {
        if (st.source == "claude-cli" || st.source == "codex-cli") return "CLI Auth";
        return "API Key";
    }
    return "Ready";
}

void save_quota_cache_disk(const shell::QuotaCache& cache) {
    Json root = Json::object();
    std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(cache.mu));
    for (const auto& kv : cache.entries) {
        if (kv.second.limits.empty()) continue;
        Json ent = Json::object();
        if (!kv.second.plan_name.empty()) ent["planName"] = kv.second.plan_name;
        if (kv.second.fetched_ms > 0) ent["fetchedMs"] = kv.second.fetched_ms;
        Json arr = Json::array();
        for (const auto& l : kv.second.limits) {
            Json row = Json::object();
            row["label"] = l.label;
            row["remainingPct"] = static_cast<double>(l.remaining_pct);
            row["resetsAtS"] = l.resets_at_s;
            row["windowSecs"] = l.window_secs;
            arr.push_back(std::move(row));
        }
        ent["limits"] = std::move(arr);
        root[kv.first] = std::move(ent);
    }
    write_private_json_file(home_dir() / "quota-cache.json", root);
}

void load_quota_cache_disk(shell::QuotaCache& cache) {
    auto root = read_json_file(home_dir() / "quota-cache.json");
    if (!root || !root->is_object()) return;
    std::lock_guard<std::mutex> lk(cache.mu);
    for (const auto& kv : root->as_object()) {
        if (!kv.second.is_object()) continue;
        const Json& lims = kv.second["limits"];
        if (!lims.is_array()) continue;
        shell::QuotaEntry entry;
        entry.plan_name = kv.second.get_str("planName");
        entry.fetched_ms = kv.second["fetchedMs"].as_uint();
        for (const auto& item : lims.as_array()) {
            if (!item.is_object()) continue;
            const std::string lbl = item.get_str("label");
            if (lbl.empty()) continue;
            shell::UsageLimitRow r;
            r.label = lbl;
            r.remaining_pct = static_cast<float>(
                std::clamp(item["remainingPct"].as_double(0.0), 0.0, 100.0));
            r.resets_at_s = item["resetsAtS"].as_uint();
            r.window_secs = item["windowSecs"].as_uint();
            if (r.window_secs == 0) r.window_secs = infer_window_secs(r.label);
            entry.limits.push_back(std::move(r));
        }
        if (!entry.limits.empty()) {
            cache.entries[kv.first] = std::move(entry);
        }
    }
}

// ---------------------------------------------------------------------------
// Local usage log aggregation
// ---------------------------------------------------------------------------

struct ModelAccum {
    Usage usage;
    double cost_usd = 0.0;
};

struct ProviderAccum {
    Usage today;
    double cost_today = 0.0;
    Usage d30;
    double cost_30d = 0.0;
    Usage all;
    double cost_all = 0.0;
    std::map<std::string, ModelAccum> by_model_30d;
    std::map<std::string, ModelAccum> by_model_all;
};

void accumulate_record(std::map<std::string, ProviderAccum>& acc,
                       const std::string& provider_id,
                       const std::string& model,
                       const Usage& u,
                       uint64_t ts_s,
                       uint64_t now_s) {
    if (total_tokens(u) == 0) return;
    ProviderAccum& p = acc[provider_id];
    const double cost = estimate_cost_usd(model, u);

    p.all.add(u);
    p.cost_all += cost;
    if (!model.empty()) {
        ModelAccum& ma = p.by_model_all[model];
        ma.usage.add(u);
        ma.cost_usd += cost;
    }

    const uint64_t day_cutoff = now_s > 86400 ? now_s - 86400 : 0;
    const uint64_t d30_cutoff = now_s > 30ULL * 86400ULL ? now_s - 30ULL * 86400ULL : 0;
    if (ts_s >= day_cutoff) {
        p.today.add(u);
        p.cost_today += cost;
    }
    if (ts_s >= d30_cutoff) {
        p.d30.add(u);
        p.cost_30d += cost;
        if (!model.empty()) {
            ModelAccum& m30 = p.by_model_30d[model];
            m30.usage.add(u);
            m30.cost_usd += cost;
        }
    }
}

void scan_usage_log_dir(std::map<std::string, ProviderAccum>& acc, uint64_t now_s) {
    const std::filesystem::path dir = home_dir() / "usage-log";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() == ".jsonl") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    std::string line;
    for (const auto& f : files) {
        std::ifstream in(f);
        if (!in) continue;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            auto j = Json::parse(line);
            if (!j || !j->is_object()) continue;
            const std::string model = j->get_str("model");
            std::string prov = j->get_str("provider");
            if (prov.empty() && !model.empty()) {
                prov = shell::provider_of_model(model);
            }
            prov = normalize_provider(prov);
            Usage u;
            u.input = (*j)["input"].as_uint();
            u.output = (*j)["output"].as_uint();
            u.cache_read = (*j)["cache_read"].as_uint();
            u.cache_write = (*j)["cache_write"].as_uint();
            const uint64_t at_s = (*j)["at"].as_uint();
            accumulate_record(acc, prov, model, u, at_s, now_s);
        }
    }
}

std::vector<shell::UsageLimitRow> parse_claude_limits(const Json& v) {
    std::vector<shell::UsageLimitRow> out;
    struct Bucket {
        const char* key;
        const char* label;
        uint64_t window_secs;
    };
    static constexpr Bucket kBuckets[] = {
        {"five_hour", "5h", 18000ULL},
        {"seven_day", "Weekly", 604800ULL},
        {"seven_day_opus", "7d Opus", 604800ULL},
        {"seven_day_sonnet", "7d Sonnet", 604800ULL},
    };
    for (const auto& b : kBuckets) {
        const Json& obj = v[b.key];
        if (!obj.is_object() || !obj["utilization"].is_number()) continue;
        const double used = obj["utilization"].as_double();
        const float remaining = static_cast<float>(std::clamp(100.0 - used, 0.0, 100.0));
        uint64_t resets_s = 0;
        if (obj["resets_at"].is_string()) {
            resets_s = parse_iso8601_unix_s(obj["resets_at"].as_string());
        }
        out.push_back({b.label, remaining, resets_s, b.window_secs});
    }
    const Json& limits = v["limits"];
    if (limits.is_array()) {
        for (const auto& item : limits.as_array()) {
            std::string label = item.get_str("label");
            if (label.empty()) label = item.get_str("name");
            if (label.empty()) continue;
            double used = -1.0;
            if (item["percent"].is_number()) used = item["percent"].as_double();
            else if (item["utilization"].is_number()) {
                double u = item["utilization"].as_double();
                used = (u <= 1.0 && u > 0.0) ? u * 100.0 : u;
            }
            if (used < 0.0) continue;
            const float remaining = static_cast<float>(std::clamp(100.0 - used, 0.0, 100.0));
            uint64_t resets_s = 0;
            if (item["resets_at"].is_string()) {
                resets_s = parse_iso8601_unix_s(item["resets_at"].as_string());
            }
            uint64_t wsecs = item["limit_window_seconds"].as_uint();
            if (wsecs == 0 && item["windowDurationMins"].as_uint() > 0) {
                wsecs = item["windowDurationMins"].as_uint() * 60ULL;
            }
            if (wsecs == 0) wsecs = infer_window_secs(label);
            out.push_back({std::move(label), remaining, resets_s, wsecs});
        }
    }
    return out;
}

std::vector<shell::UsageLimitRow> parse_codex_limits(const Json& v) {
    std::vector<shell::UsageLimitRow> out;
    const Json& rl = v["rate_limit"];
    if (!rl.is_object()) return out;
    struct Slot {
        const char* key;
        const char* def_label;
        uint64_t def_secs;
    };
    static constexpr Slot kSlots[] = {
        {"primary_window", "5h", 18000ULL},
        {"secondary_window", "Weekly", 604800ULL},
    };
    for (const auto& s : kSlots) {
        const Json& w = rl[s.key];
        if (!w.is_object() || !w["used_percent"].is_number()) continue;
        const double used = w["used_percent"].as_double();
        const float remaining = static_cast<float>(std::clamp(100.0 - used, 0.0, 100.0));
        uint64_t wsecs = w["limit_window_seconds"].as_uint();
        if (wsecs == 0) wsecs = s.def_secs;
        const std::string label = (wsecs > 86400ULL) ? "Weekly" : s.def_label;
        uint64_t resets_s = w["reset_at"].as_uint();
        if (resets_s == 0) resets_s = w["resets_at"].as_uint();
        if (resets_s == 0 && w["reset_at"].is_string()) {
            resets_s = parse_iso8601_unix_s(w["reset_at"].as_string());
        }
        out.push_back({label, remaining, resets_s, wsecs});
    }
    return out;
}

// Shared layout metrics so card height matches rendered rows to the pixel.
struct PopoverMetrics {
    float card_w = 324.f;
    float pad_x = 14.f;
    float pad_top = 14.f;
    float pad_bottom = 10.f;
    float header_h = 24.f;
    float legend_h = 18.f;
    float note_h = 26.f;
    float loading_h = 18.f;
    float summary_row_h = 20.f;
    float model_row_h = 19.f;
    float footer_h = 26.f;

    bool has_legend = false;
    bool has_note = false;
    bool show_loading = false;
    bool show_detailed_tokens = false;
    size_t summary_rows = 0;
    size_t model_rows = 0;
    float card_h = 0.f;
    std::vector<shell::UsagePace> paces;
};

PopoverMetrics measure_popover(const shell::UsageRingInfo& info,
                               const std::vector<shell::UsageLimitRow>& display_rings,
                               uint64_t now_s) {
    PopoverMetrics m;
    m.has_legend = display_rings.size() >= 2;
    m.has_note = !info.status_note.empty();
    m.show_loading = info.loading_quota && info.limits.empty();
    const bool has_io = (info.usage_30d.input + info.usage_30d.output) > 0;
    const bool has_cache = (info.usage_30d.cache_read + info.usage_30d.cache_write) > 0;
    m.show_detailed_tokens = info.limits.empty();
    m.summary_rows = 2 + (m.show_detailed_tokens && has_io ? 1 : 0) +
                     (m.show_detailed_tokens && has_cache ? 1 : 0);
    m.model_rows = m.show_detailed_tokens ? info.models_30d.size() : 0;

    float h = m.pad_top + m.header_h + 8.f;
    if (m.has_legend) h += m.legend_h + 10.f;
    if (m.has_note) h += m.note_h + 8.f;
    if (m.show_loading) {
        h += m.loading_h + 8.f;
    } else if (!info.limits.empty()) {
        m.paces.reserve(info.limits.size());
        for (size_t i = 0; i < info.limits.size(); ++i) {
            const shell::UsagePace p = shell::compute_usage_pace(info.limits[i], now_s);
            m.paces.push_back(p);
            h += p.has_pace ? 49.f : 31.f;
            if (i + 1 < info.limits.size()) h += 12.f;
        }
        h += 8.f;
    }
    // Summary section hairline + top padding + rows
    h += 1.f + 8.f + static_cast<float>(m.summary_rows) * m.summary_row_h;
    if (m.model_rows > 0) {
        h += 6.f + 1.f + 7.f + 18.f + static_cast<float>(m.model_rows) * m.model_row_h;
    }
    // Footer hairline + top padding + footer + bottom padding
    h += 8.f + 1.f + 7.f + m.footer_h + m.pad_bottom;
    m.card_h = h;
    return m;
}

}  // namespace

namespace shell {

UsagePace compute_usage_pace(const UsageLimitRow& row, uint64_t now_s) {
    UsagePace p;
    if (row.window_secs == 0 || row.resets_at_s <= now_s) return p;

    const uint64_t rem_s = std::min(row.resets_at_s - now_s, row.window_secs);
    const double time_rem_frac =
        std::clamp(static_cast<double>(rem_s) / static_cast<double>(row.window_secs), 0.0, 1.0);
    const double time_rem_pct = time_rem_frac * 100.0;
    const double rem_pct = std::clamp(static_cast<double>(row.remaining_pct), 0.0, 100.0);
    const double used_pct = 100.0 - rem_pct;
    const double elapsed_s = static_cast<double>(row.window_secs - rem_s);

    p.has_pace = true;
    p.time_remaining_frac = static_cast<float>(time_rem_frac);

    if (rem_pct <= 0.5) {
        p.in_deficit = true;
        p.left_label = "Limit reached";
    } else if (time_rem_pct > rem_pct + 0.5) {
        p.in_deficit = true;
        p.left_label =
            std::to_string(static_cast<int>(std::lround(time_rem_pct - rem_pct))) + "% in deficit";
    } else {
        p.in_deficit = false;
        p.left_label =
            std::to_string(static_cast<int>(std::lround(rem_pct - time_rem_pct))) + "% in reserve";
    }

    if (rem_pct > 0.5 && used_pct > 0.5 && elapsed_s >= 60.0) {
        const double burn_per_s = used_pct / elapsed_s;
        const double runout_s = rem_pct / burn_per_s;
        if (runout_s < static_cast<double>(rem_s)) {
            p.right_label =
                "Runs out in " + format_duration_short(static_cast<uint64_t>(std::llround(runout_s)));
        } else {
            p.right_label = "Lasts until reset";
        }
    }
    return p;
}

}  // namespace shell

// ---------------------------------------------------------------------------
// Provider usage rings (refreshed periodically or on quota completion)
// ---------------------------------------------------------------------------

void ShellView::Impl::refresh_usage_rings(const Theme& tk, bool force) {
    const uint64_t now_ms = unix_time_ms();
    if (!force && !usage_rings.empty() && now_ms - usage_refreshed_ms < shell::kUsageRefreshMs) {
        return;
    }
    if (quota_cache) {
        bool need_disk_load = false;
        {
            std::lock_guard<std::mutex> lk(quota_cache->mu);
            need_disk_load = quota_cache->entries.empty();
        }
        if (need_disk_load) load_quota_cache_disk(*quota_cache);
    }

    usage_refreshed_ms = now_ms;
    usage_rings.clear();

    const uint64_t now_s = now_ms / 1000;
    std::map<std::string, ProviderAccum> acc;

    // 1. Scan ~/.greencode/usage-log/*.jsonl
    scan_usage_log_dir(acc, now_s);

    // 2. Merge SQLite usage_history
    if (state.db) {
        auto add_db_summary = [&](uint64_t since_s, bool is_today, bool is_30d) {
            auto s = state.db->summarize_usage(since_s);
            if (!s) return;
            for (const auto& entry : s.value().by_model) {
                if (total_tokens(entry.second) == 0) continue;
                const std::string prov = normalize_provider(shell::provider_of_model(entry.first));
                const double cost = estimate_cost_usd(entry.first, entry.second);
                ProviderAccum& p = acc[prov];
                if (is_today) {
                    p.today.add(entry.second);
                    p.cost_today += cost;
                } else if (is_30d) {
                    p.d30.add(entry.second);
                    p.cost_30d += cost;
                    ModelAccum& m = p.by_model_30d[entry.first];
                    m.usage.add(entry.second);
                    m.cost_usd += cost;
                } else {
                    p.all.add(entry.second);
                    p.cost_all += cost;
                    ModelAccum& m = p.by_model_all[entry.first];
                    m.usage.add(entry.second);
                    m.cost_usd += cost;
                }
            }
        };
        const uint64_t day_cutoff = now_s > 86400 ? now_s - 86400 : 0;
        const uint64_t d30_cutoff = now_s > 30ULL * 86400ULL ? now_s - 30ULL * 86400ULL : 0;
        add_db_summary(day_cutoff, true, false);
        add_db_summary(d30_cutoff, false, true);
        add_db_summary(0, false, false);
    }

    // 3. Ensure live in-memory session usage appears immediately.
    if (acc.empty()) {
        for (const auto& kv : state.runtimes) {
            if (!kv.second) continue;
            const auto& rt = *kv.second;
            if (total_tokens(rt.usage) == 0) continue;
            const std::string model = rt.agent ? rt.agent->meta().model : state.cfg.model;
            const std::string prov = normalize_provider(shell::provider_of_model(model));
            accumulate_record(acc, prov, model, rt.usage, now_s, now_s);
        }
    }

    // Snapshot cached live quota rows.
    std::map<std::string, shell::QuotaEntry> quota_snap;
    if (quota_cache) {
        std::lock_guard<std::mutex> lk(quota_cache->mu);
        quota_snap = quota_cache->entries;
    }

    // Build candidate provider list: providers with recorded usage or live quota
    // first, followed by configured enabled providers up to kUsageRingMax.
    std::vector<std::pair<std::string, uint64_t>> recorded;
    for (const auto& kv : acc) {
        recorded.emplace_back(kv.first, total_tokens(kv.second.all));
    }
    std::sort(recorded.begin(), recorded.end(),
              [](const auto& a, const auto& b) {
                  if (a.second != b.second) return a.second > b.second;
                  return a.first < b.first;
              });

    std::vector<std::string> selected;
    auto push_unique = [&](const std::string& pid) {
        if (static_cast<int>(selected.size()) >= shell::kUsageRingMax) return;
        for (const auto& existing : selected) {
            if (existing == pid) return;
        }
        selected.push_back(pid);
    };

    // Cached once: credential probes spawn `security`/stat files.
    static const bool has_claude = read_claude_cli_creds_readonly() || load_anthropic_creds_local();
    static const bool has_codex = read_openai_oauth_token_readonly().has_value();
    const bool has_agy = !is_isolated_test_home() && Config::find_executable("agy").has_value();
    if (has_claude) push_unique("anthropic");
    if (has_codex) push_unique("openai");
    if (has_agy) push_unique("google");
    for (const auto& kv : quota_snap) {
        if (!kv.second.limits.empty()) push_unique(normalize_provider(kv.first));
    }
    for (const auto& item : recorded) {
        if (item.second > 0) push_unique(item.first);
    }
    static constexpr const char* kPreferred[] = {
        "anthropic", "google", "mistral", "openai", "openrouter", "ollama",
    };
    for (const char* p : kPreferred) {
        auto it = state.cfg.providers.find(p);
        if (it != state.cfg.providers.end() && it->second.enabled) {
            push_unique(normalize_provider(p));
        }
    }
    for (const auto& kv : state.cfg.providers) {
        if (kv.second.enabled) push_unique(normalize_provider(kv.first));
    }
    if (selected.empty()) selected.push_back("native");

    // Max activity tokens across selected providers for relative ring progress when no quota.
    uint64_t max_tokens = 0;
    for (const std::string& pid : selected) {
        auto it = acc.find(pid);
        if (it == acc.end()) continue;
        const uint64_t tok = total_tokens(it->second.d30) > 0 ? total_tokens(it->second.d30)
                                                               : total_tokens(it->second.all);
        max_tokens = std::max(max_tokens, tok);
    }

    for (const std::string& pid : selected) {
        shell::UsageRingInfo info;
        info.provider_id = pid;
        info.display_name = provider_display_name(pid);
        info.plan_badge = resolve_plan_badge(pid, state.cfg);
        info.accent = shell::provider_accent_color(pid, tk);

        auto ait = acc.find(pid);
        if (ait != acc.end()) {
            const ProviderAccum& pa = ait->second;
            info.usage_today = pa.today;
            info.cost_today_usd = pa.cost_today;
            const bool has_30d = total_tokens(pa.d30) > 0;
            info.using_all_time_fallback = !has_30d && total_tokens(pa.all) > 0;
            info.usage_30d = has_30d ? pa.d30 : pa.all;
            info.cost_30d_usd = has_30d ? pa.cost_30d : pa.cost_all;
            info.tokens = total_tokens(info.usage_30d);

            const auto& model_map = has_30d ? pa.by_model_30d : pa.by_model_all;
            for (const auto& mkv : model_map) {
                info.models_30d.push_back({mkv.first, mkv.second.usage, mkv.second.cost_usd});
            }
            std::sort(info.models_30d.begin(), info.models_30d.end(),
                      [](const shell::UsageModelRow& a, const shell::UsageModelRow& b) {
                          if (a.cost_usd != b.cost_usd) return a.cost_usd > b.cost_usd;
                          return total_tokens(a.usage) > total_tokens(b.usage);
                      });
            if (info.models_30d.size() > 3) info.models_30d.resize(3);
        }

        auto qit = quota_snap.find(pid);
        if (qit != quota_snap.end()) {
            info.limits = qit->second.limits;
            if (!qit->second.plan_name.empty()) info.plan_badge = qit->second.plan_name;
            info.status_note = qit->second.status_note;
            info.loading_quota = qit->second.loading;
        }

        if (!info.limits.empty()) {
            info.has_live_quota = true;
            float rem = info.limits.front().remaining_pct;
            for (const auto& l : info.limits) {
                if (l.label == "5h") {
                    rem = l.remaining_pct;
                    break;
                }
                rem = std::min(rem, l.remaining_pct);
            }
            info.live_remaining_pct = rem;
            info.progress = std::clamp(rem / 100.f, 0.04f, 1.f);
        } else {
            info.progress =
                max_tokens > 0
                    ? static_cast<float>(info.tokens) / static_cast<float>(max_tokens)
                    : 0.14f;
            info.progress = std::clamp(info.progress, 0.12f, 1.f);
        }
        trigger_quota_fetch(pid, false);  // keep ring limits live without opening the popover
        usage_rings.push_back(std::move(info));
    }
}

void ShellView::Impl::trigger_quota_fetch(const std::string& provider_id, bool force) {
    if ((provider_id != "anthropic" && provider_id != "openai" && provider_id != "google") ||
        !quota_cache)
        return;

    if (provider_id == "google") {
        if (is_isolated_test_home() || !Config::find_executable("agy")) return;
        const uint64_t now_ms = unix_time_ms();
        {
            std::lock_guard<std::mutex> lk(quota_cache->mu);
            shell::QuotaEntry& e = quota_cache->entries[provider_id];
            if (e.loading) return;  // agy is slow; never run two at once
            if (!force && e.fetched_ms > 0 && now_ms - e.fetched_ms < 60000ULL) return;
            e.loading = true;
            if (force) e.status_note.clear();
        }
        quota_cache->dirty.store(true, std::memory_order_release);
        std::shared_ptr<shell::QuotaCache> cache = quota_cache;
        PlatformWindow* win = state.window;
        std::thread([cache, win, provider_id]() {
            bool needs_login = false;
            auto rows = fetch_antigravity_limits(&needs_login);
            if (cache->destroyed.load(std::memory_order_acquire)) return;
            const bool updated = !rows.empty();
            {
                std::lock_guard<std::mutex> lk(cache->mu);
                shell::QuotaEntry& e = cache->entries[provider_id];
                e.loading = false;
                e.fetched_ms = unix_time_ms();
                if (updated) {
                    e.limits = std::move(rows);
                    e.status_note.clear();
                } else if (needs_login) {
                    e.status_note = "Sign in to Antigravity (Settings > Providers)";
                } else if (e.limits.empty()) {
                    e.status_note = "Could not read limits from Antigravity";
                }
            }
            if (updated) save_quota_cache_disk(*cache);
            cache->dirty.store(true, std::memory_order_release);
            if (!cache->destroyed.load(std::memory_order_acquire) && win) win->request_redraw();
        }).detach();
        return;
    }

    if (provider_id == "anthropic") {
        auto local = load_anthropic_creds_local();
        auto cli = read_claude_cli_creds_readonly();
        if (!local && !cli) {
            std::lock_guard<std::mutex> lk(quota_cache->mu);
            shell::QuotaEntry& e = quota_cache->entries[provider_id];
            e.loading = false;
            e.status_note.clear();
            return;
        }

        const uint64_t now_ms = unix_time_ms();
        {
            std::lock_guard<std::mutex> lk(quota_cache->mu);
            shell::QuotaEntry& e = quota_cache->entries[provider_id];
            if (cli && !cli->plan_name.empty()) e.plan_name = cli->plan_name;
            if (!force && e.loading) return;
            if (!force && e.fetched_ms > 0 && now_ms - e.fetched_ms < 60000ULL) return;
            e.loading = true;
            if (force) e.status_note.clear();
        }
        quota_cache->dirty.store(true, std::memory_order_release);

        std::shared_ptr<shell::QuotaCache> cache = quota_cache;
        PlatformWindow* win = state.window;

        std::thread([cache, win, provider_id, local, cli]() {
            const uint64_t now_s = unix_time_s();
            std::string bearer;
            if (cli && cli->expires_at_s > now_s + 60) bearer = cli->access_token;
            if (bearer.empty() && local) {
                if (local->expires_at_s > now_s + 60 || local->expires_at_s == 0) {
                    bearer = local->access_token;
                } else if (!local->refresh_token.empty()) {
                    if (auto refreshed = refresh_anthropic_oauth(*local)) {
                        bearer = refreshed->access_token;
                    }
                }
            }
            if (bearer.empty() && cli && (cli->expires_at_s > now_s + 60 || cli->expires_at_s == 0)) {
                bearer = cli->access_token;
            }
            if (bearer.empty() && local) {
                // Fall back to existing token so 401 surfaces clear re-login note if refresh failed.
                bearer = local->access_token;
            }

            const std::map<std::string, std::string> headers = {
                {"Authorization", "Bearer " + bearer},
                {"anthropic-beta", kAnthropicBetas},
                {"Accept", "application/json"},
                {"User-Agent", kAnthropicUserAgent},
            };
            const HttpResponse resp =
                HttpClient::get("https://api.anthropic.com/api/oauth/usage", headers, 8000);

            if (cache->destroyed.load(std::memory_order_acquire)) return;

            bool updated = false;
            {
                std::lock_guard<std::mutex> lk(cache->mu);
                shell::QuotaEntry& e = cache->entries[provider_id];
                e.loading = false;
                e.fetched_ms = unix_time_ms();

                if (resp.status == 401 || resp.status == 403) {
                    e.status_note = "OAuth token expired — re-login to refresh limits";
                } else if (resp.status < 200 || resp.status >= 300 || !resp.error.empty()) {
                    if (e.limits.empty()) e.status_note = "Could not fetch live limits";
                } else {
                    auto parsed = Json::parse(resp.body);
                    if (parsed && parsed->is_object()) {
                        std::vector<shell::UsageLimitRow> rows = parse_claude_limits(*parsed);
                        if (!rows.empty()) {
                            e.limits = std::move(rows);
                            updated = true;
                        }
                        e.status_note.clear();
                    } else if (e.limits.empty()) {
                        e.status_note = "Invalid quota response";
                    }
                }
            }
            if (updated) save_quota_cache_disk(*cache);
            cache->dirty.store(true, std::memory_order_release);
            if (!cache->destroyed.load(std::memory_order_acquire) && win) {
                win->request_redraw();
            }
        }).detach();
        return;
    }

    if (provider_id == "openai") {
        auto creds = read_openai_oauth_token_readonly();
        if (!creds || creds->first.empty()) return;

        const uint64_t now_ms = unix_time_ms();
        {
            std::lock_guard<std::mutex> lk(quota_cache->mu);
            shell::QuotaEntry& e = quota_cache->entries[provider_id];
            if (!force && e.loading) return;
            if (!force && e.fetched_ms > 0 && now_ms - e.fetched_ms < 60000ULL) return;
            e.loading = true;
            if (force) e.status_note.clear();
        }
        quota_cache->dirty.store(true, std::memory_order_release);

        std::shared_ptr<shell::QuotaCache> cache = quota_cache;
        PlatformWindow* win = state.window;
        std::string access = std::move(creds->first);
        std::string account_id = std::move(creds->second);

        std::thread([cache, win, provider_id, access = std::move(access),
                     account_id = std::move(account_id)]() {
            std::map<std::string, std::string> headers = {
                {"Authorization", "Bearer " + access},
                {"Accept", "application/json"},
            };
            if (!account_id.empty()) headers["chatgpt-account-id"] = account_id;
            const HttpResponse resp =
                HttpClient::get("https://chatgpt.com/backend-api/wham/usage", headers, 8000);

            if (cache->destroyed.load(std::memory_order_acquire)) return;

            bool updated = false;
            {
                std::lock_guard<std::mutex> lk(cache->mu);
                shell::QuotaEntry& e = cache->entries[provider_id];
                e.loading = false;
                e.fetched_ms = unix_time_ms();
                if (resp.status == 401 || resp.status == 403) {
                    e.status_note = "OAuth token expired — re-login to refresh limits";
                } else if (resp.status >= 200 && resp.status < 300 && resp.error.empty()) {
                    if (auto parsed = Json::parse(resp.body); parsed && parsed->is_object()) {
                        auto rows = parse_codex_limits(*parsed);
                        if (!rows.empty()) {
                            e.limits = std::move(rows);
                            updated = true;
                        }
                        e.status_note.clear();
                    }
                } else if (e.limits.empty()) {
                    e.status_note = "Could not fetch live limits";
                }
            }
            if (updated) save_quota_cache_disk(*cache);
            cache->dirty.store(true, std::memory_order_release);
            if (!cache->destroyed.load(std::memory_order_acquire) && win) {
                win->request_redraw();
            }
        }).detach();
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

    if (quota_cache && quota_cache->dirty.exchange(false, std::memory_order_acq_rel)) {
        refresh_usage_rings(tk, true);
    }

    const float bx = rail.x + (rail.w - shell::kRailButtonSize) * 0.5f;
    float y = rail.y + shell::kRailPadTop;

    // ── Top stack: route navigation ────────────────────────────────────────
    for (const auto& def : kRailRoutes) {
        const Rect rc{bx, y, shell::kRailButtonSize, shell::kRailButtonSize};
        draw_rail_button(r, tk, chrome, rc, def.icon, route_active(st, def.route),
                         rc.contains(mp));
        // Unread badge on the Inbox route.
        if (def.route == RouteKind::Inbox) {
            const ThreadState top = most_urgent(st);
            const Color dot = top == ThreadState::NeedsYou ? tk.warning
                              : top == ThreadState::Failed ? tk.destructive
                                                           : tk.foreground;
            if (top != ThreadState::Done)
                r.push_quad({rc.right() - 10.f, rc.y + 4.f, 6.f, 6.f}, dot, 3.f);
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

    // Synara signature provider usage rings (single 30px ring or dual concentric 32/24px rings).
    refresh_usage_rings(tk);
    float ry = by;
    for (const auto& ring : usage_rings) {
        ry -= shell::kRailButtonSize;
        const Rect cell_rc{bx, ry, shell::kRailButtonSize, shell::kRailButtonSize};
        const bool is_open = (open_usage_provider == ring.provider_id);
        const bool hovered = cell_rc.contains(mp);
        if (is_open) {
            r.push_quad(cell_rc, chrome.tab_active_bg, shell::kRailButtonRadius, 0.5f,
                        tk.rail_inset_border);
            open_usage_anchor = cell_rc;
        } else if (hovered) {
            r.push_quad(cell_rc, tk.list_hover, shell::kRailButtonRadius);
        }

        const auto display_rings = select_display_rings(ring.limits);
        const Color track_col = tk.foreground.with_alpha(0.14f);
        if (display_rings.size() >= 2) {
            const Color outer_col = quota_bar_color(display_rings[0].remaining_pct);
            const Color inner_col = quota_bar_color(display_rings[1].remaining_pct);
            const Rect outer_rc = shell::centered_rect(cell_rc, 32.f, 32.f);
            const Rect inner_rc = shell::centered_rect(cell_rc, 24.f, 24.f);
            r.push_ring(outer_rc, 2.1f, track_col, outer_col,
                        std::clamp(display_rings[0].remaining_pct / 100.f, 0.04f, 1.f));
            r.push_ring(inner_rc, 2.1f, track_col, inner_col,
                        std::clamp(display_rings[1].remaining_pct / 100.f, 0.04f, 1.f));
            r.draw_provider_badge(ring.provider_id,
                                  shell::centered_rect(cell_rc, 13.f, 13.f), outer_col);
        } else {
            const Rect ring_rc =
                shell::centered_rect(cell_rc, shell::kUsageRingSize, shell::kUsageRingSize);
            const Color arc_col =
                ring.has_live_quota ? quota_bar_color(ring.live_remaining_pct) : ring.accent;
            r.push_ring(ring_rc, shell::kUsageRingStroke, arc_col.with_alpha(0.16f), arc_col,
                        ring.progress);
            r.draw_provider_badge(ring.provider_id,
                                  shell::centered_rect(ring_rc, 16.f, 16.f), arc_col);
        }

        H.usage_rings.push_back({cell_rc, ring.provider_id});
        ry -= shell::kRailStackGap;
    }
}

// ---------------------------------------------------------------------------
// Synara Usage Popover rendering (matching Synara screenshot design)
// ---------------------------------------------------------------------------

void ShellView::Impl::render_usage_popover(IRenderer& r) {
    if (open_usage_provider.empty()) return;
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, usage_appear, 0x0A11CE14ull, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    if (quota_cache && quota_cache->dirty.exchange(false, std::memory_order_acq_rel)) {
        refresh_usage_rings(tk, true);
    } else {
        refresh_usage_rings(tk);
    }

    const shell::UsageRingInfo* info = nullptr;
    for (const auto& ring : usage_rings) {
        if (ring.provider_id == open_usage_provider) {
            info = &ring;
            break;
        }
    }
    if (!info) {
        open_usage_provider.clear();
        return;
    }

    const uint64_t now_s = unix_time_ms() / 1000;
    const auto display_rings = select_display_rings(info->limits);
    const PopoverMetrics pm = measure_popover(*info, display_rings, now_s);

    const float anchor_bottom =
        open_usage_anchor.empty() ? std::max(120.f, layout.viewport.h - 108.f)
                                  : open_usage_anchor.bottom();
    const float min_y = metrics::TOP_BAR_HEIGHT + 8.f;
    const float max_y = std::max(min_y, layout.viewport.h - pm.card_h - 8.f);
    const float card_y = std::clamp(anchor_bottom - pm.card_h, min_y, max_y);
    const float card_x = metrics::RAIL_WIDTH + 6.f;
    const Rect card{card_x, card_y, pm.card_w, pm.card_h};
    const Point mp = mouse;

    hits.usage_popover_card = card;
    hits.usage_popover_settings = Rect{};
    hits.usage_popover_refresh = Rect{};

    // Opaque: the renderer has no backdrop blur, so a translucent card lets the transcript bleed through.
    const bool dark = tk.variant == ThemeVariant::Dark;
    r.push_surface(card, tk.popover_bg, tk.popover_bg, Radii::all(12.f), 1.f,
                   tk.popover_border, dark ? 0.06f : 0.f, 14.f);

    const float cx = card.x + pm.pad_x;
    const float cw = card.w - 2.f * pm.pad_x;
    float y = card.y + pm.pad_top;

    // 1. Header: crisp prominent title + plan badge + compact Refresh icon.
    {
        const Rect refresh_rc{card.right() - pm.pad_x - 22.f, y + 1.f, 22.f, 22.f};
        const bool refresh_hover = refresh_rc.contains(mp);
        if (refresh_hover) r.push_quad(refresh_rc, tk.list_hover, metrics::RADIUS_SM);
        r.draw_icon(IconId::Refresh, shell::centered_rect(refresh_rc, 12.5f, 12.5f),
                    refresh_hover ? tk.foreground : tk.text_tertiary);
        hits.usage_popover_refresh = refresh_rc;

        float right_limit = refresh_rc.x - 6.f;
        if (!info->plan_badge.empty()) {
            const float tw =
                r.measure_text(info->plan_badge, metrics::TEXT_UI_2XS, FontStyle::UiMedium).w;
            const float pill_w = tw + 12.f;
            const Rect pill{right_limit - pill_w, y + 3.f, pill_w, 18.f};
            r.push_quad(pill, tk.foreground.with_alpha(0.07f), 5.f);
            r.push_clipped_text(info->plan_badge, pill, metrics::TEXT_UI_2XS, tk.text_secondary,
                                FontStyle::UiMedium, true);
            right_limit = pill.x - 8.f;
        }

        const float name_w = std::max(0.f, right_limit - cx);
        if (name_w > 4.f) {
            r.push_clipped_text(info->display_name, {cx, y, name_w, pm.header_h}, 15.5f,
                                tk.foreground, FontStyle::UiSemiBold, true);
        }
        y += pm.header_h + 8.f;
    }

    // 2. Dual concentric ring legend (e.g. "● Weekly · outer   ● 5h · inner").
    if (pm.has_legend) {
        float lx = cx;
        for (size_t i = 0; i < 2; ++i) {
            const Color dot_col = quota_bar_color(display_rings[i].remaining_pct);
            r.push_quad({lx, y + (pm.legend_h - 7.f) * 0.5f, 7.f, 7.f}, dot_col, 3.5f);
            lx += 13.f;
            const std::string lbl =
                display_rings[i].label + (i == 0 ? " · outer" : " · inner");
            const float lw = r.measure_text(lbl, metrics::TEXT_UI_SM, FontStyle::Ui).w;
            r.push_clipped_text(lbl, {lx, y, lw + 2.f, pm.legend_h}, metrics::TEXT_UI_SM,
                                tk.text_secondary, FontStyle::Ui, true);
            lx += lw + 14.f;
        }
        y += pm.legend_h + 10.f;
    }

    // 3. Optional warning / error note.
    if (pm.has_note) {
        const Rect note{cx, y, cw, pm.note_h};
        r.push_quad(note, tk.warning.with_alpha(0.12f), metrics::RADIUS_SM);
        r.push_clipped_text(
            shell::ellipsize(r, info->status_note, cw - 14.f, metrics::TEXT_UI_XS, FontStyle::Ui),
            note.inset(7.f, 0.f), metrics::TEXT_UI_XS, tk.warning, FontStyle::Ui, true);
        y += pm.note_h + 8.f;
    }

    // 4. Synara per-window quota bars + pace tick + deficit / run-out line.
    if (pm.show_loading) {
        r.draw_icon(IconId::Spinner, {cx, y + 3.f, 12.f, 12.f}, tk.accent,
                    r.animation_time() * 1.6f);
        r.push_clipped_text("Fetching live limits...", {cx + 18.f, y, cw - 18.f, pm.loading_h},
                            metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);
        y += pm.loading_h + 8.f;
    } else if (!info->limits.empty()) {
        for (size_t i = 0; i < info->limits.size(); ++i) {
            const auto& row = info->limits[i];
            const shell::UsagePace pace = pm.paces[i];
            const Color bar_color = quota_bar_color(row.remaining_pct);

            // Line 1: Window label + XX% left on left; "Resets in ..." right-aligned.
            const std::string reset_str = format_reset_countdown(row.resets_at_s, now_s);
            const std::string pct_str =
                std::to_string(static_cast<int>(std::lround(row.remaining_pct))) + "% left";
            const float reset_w =
                reset_str.empty() ? 0.f : r.measure_text(reset_str, 11.5f, FontStyle::Ui).w;
            const float pct_w = r.measure_text(pct_str, 11.5f, FontStyle::Ui).w;

            const float right_edge = card.right() - pm.pad_x;
            if (reset_w > 0.f) {
                r.push_clipped_text(reset_str, {right_edge - reset_w, y, reset_w + 1.f, 18.f},
                                    11.5f, tk.text_secondary, FontStyle::Ui, true);
            }

            const float reserved_right = reset_w > 0.f ? (reset_w + 10.f) : 0.f;
            const bool show_pct = (cw - reserved_right) > (pct_w + 48.f);
            const float max_lbl_w =
                std::max(24.f, cw - reserved_right - (show_pct ? (pct_w + 7.f) : 0.f));
            const std::string shown_lbl =
                shell::ellipsize(r, row.label, max_lbl_w, 13.5f, FontStyle::UiMedium);
            const float shown_lbl_w =
                std::min(max_lbl_w, r.measure_text(shown_lbl, 13.5f, FontStyle::UiMedium).w);

            r.push_clipped_text(shown_lbl, {cx, y, max_lbl_w, 18.f}, 13.5f, tk.foreground,
                                FontStyle::UiMedium, true);
            if (show_pct) {
                r.push_clipped_text(pct_str,
                                    {cx + shown_lbl_w + 7.f, y + 0.5f, pct_w + 2.f, 18.f},
                                    11.5f, tk.text_secondary, FontStyle::Ui, true);
            }

            // Line 2: 5.5px rounded track + fill + vertical pace tick.
            const Rect track{cx, y + 23.f, cw, 5.5f};
            r.push_quad(track, tk.foreground.with_alpha(0.08f), 2.75f);
            const float fill_frac = std::clamp(row.remaining_pct / 100.f, 0.f, 1.f);
            if (fill_frac > 0.f) {
                const float fill_w = std::min(cw, std::max(5.5f, cw * fill_frac));
                r.push_quad({track.x, track.y, fill_w, track.h}, bar_color, 2.75f);
            }
            if (pace.has_pace) {
                const float tick_x = std::clamp(track.x + cw * pace.time_remaining_frac - 1.25f,
                                                track.x, track.right() - 2.5f);
                const Color tick_col =
                    pace.in_deficit ? Color::hex(0xf04848) : tk.foreground.with_alpha(0.45f);
                r.push_quad({tick_x, track.y - 1.f, 2.5f, 7.5f}, tick_col, 1.25f);
            }

            // Line 3: "XX% in deficit" / "XX% in reserve" (left) & "Runs out in ..." (right).
            if (pace.has_pace) {
                const float ry3 = y + 33.f;
                const float rw3 =
                    pace.right_label.empty()
                        ? 0.f
                        : r.measure_text(pace.right_label, 11.5f, FontStyle::Ui).w;
                if (rw3 > 0.f) {
                    r.push_clipped_text(pace.right_label,
                                        {right_edge - rw3, ry3, rw3 + 1.f, 16.f}, 11.5f,
                                        tk.text_tertiary, FontStyle::Ui, true);
                }
                const float lw3 = std::max(0.f, cw - (rw3 > 0.f ? rw3 + 8.f : 0.f));
                if (lw3 > 4.f) {
                    const Color left_col =
                        (row.remaining_pct <= 0.5f) ? tk.destructive : tk.text_tertiary;
                    r.push_clipped_text(pace.left_label, {cx, ry3, lw3, 16.f}, 11.5f, left_col,
                                        FontStyle::Ui, true);
                }
                y += 49.f;
            } else {
                y += 31.f;
            }
            if (i + 1 < info->limits.size()) y += 12.f;
        }
        y += 8.f;
    }

    // Helper for key-value metric row without overlap.
    auto draw_kv = [&](std::string_view label, const std::string& value, bool muted_val) {
        const float vw = r.measure_text(value, metrics::TEXT_UI_XS, FontStyle::UiMedium).w;
        const float vx = card.right() - pm.pad_x - vw;
        const float lw = std::max(0.f, vx - 8.f - cx);
        if (lw > 4.f) {
            r.push_clipped_text(label, {cx, y, lw, pm.summary_row_h}, metrics::TEXT_UI_XS,
                                tk.text_tertiary, FontStyle::Ui, true);
        }
        r.push_clipped_text(value, {vx, y, vw + 1.f, pm.summary_row_h}, metrics::TEXT_UI_XS,
                            muted_val ? tk.text_tertiary : tk.foreground, FontStyle::UiMedium,
                            true);
        y += pm.summary_row_h;
    };

    // 5. Compact local Token & Cost Summary rows.
    r.push_quad({cx, y, cw, 1.f}, tk.border);
    y += 1.f + 8.f;

    const uint64_t today_tok = total_tokens(info->usage_today);
    if (today_tok > 0 || info->cost_today_usd > 0.0) {
        const std::string val =
            (info->cost_today_usd > 0.0 ? format_usd(info->cost_today_usd) + " · " : "") +
            format_tokens(today_tok) + " tok";
        draw_kv("Today", val, false);
    } else {
        draw_kv("Today", "No usage", true);
    }

    const char* period_lbl = info->using_all_time_fallback ? "All time" : "Last 30 days";
    if (info->tokens > 0 || info->cost_30d_usd > 0.0) {
        const std::string val =
            (info->cost_30d_usd > 0.0 ? format_usd(info->cost_30d_usd) + " · " : "") +
            format_tokens(info->tokens) + " tok";
        draw_kv(period_lbl, val, false);
    } else {
        draw_kv(period_lbl, "No recorded usage", true);
    }

    if (pm.show_detailed_tokens) {
        if ((info->usage_30d.input + info->usage_30d.output) > 0) {
            draw_kv("Input / Output",
                    format_tokens(info->usage_30d.input) + " / " +
                        format_tokens(info->usage_30d.output),
                    false);
        }
        if ((info->usage_30d.cache_read + info->usage_30d.cache_write) > 0) {
            draw_kv("Cache (R / W)",
                    format_tokens(info->usage_30d.cache_read) + " / " +
                        format_tokens(info->usage_30d.cache_write),
                    false);
        }
    }

    // 6. Optional Top Models breakdown (shown when live quota rows are absent).
    if (pm.model_rows > 0) {
        y += 6.f;
        r.push_quad({cx, y, cw, 1.f}, tk.border);
        y += 1.f + 7.f;
        r.push_clipped_text("Top models", {cx, y, cw, 16.f}, metrics::TEXT_UI_2XS,
                            tk.text_tertiary, FontStyle::UiSemiBold, true);
        y += 18.f;
        for (const auto& mr : info->models_30d) {
            const uint64_t tok = total_tokens(mr.usage);
            const std::string val =
                (mr.cost_usd > 0.0 ? format_usd(mr.cost_usd) + " · " : "") + format_tokens(tok);
            const float vw = r.measure_text(val, metrics::TEXT_UI_XS, FontStyle::Ui).w;
            const float vx = card.right() - pm.pad_x - vw;
            const float lw = std::max(0.f, vx - 8.f - cx);
            if (lw > 4.f) {
                r.push_clipped_text(
                    shell::ellipsize(r, mr.model, lw, metrics::TEXT_UI_XS, FontStyle::Ui),
                    {cx, y, lw, pm.model_row_h}, metrics::TEXT_UI_XS, tk.text_secondary,
                    FontStyle::Ui, true);
            }
            r.push_clipped_text(val, {vx, y, vw + 1.f, pm.model_row_h}, metrics::TEXT_UI_XS,
                                tk.foreground, FontStyle::Ui, true);
            y += pm.model_row_h;
        }
    }

    // 7. Footer: Usage Settings button.
    y += 8.f;
    r.push_quad({cx, y, cw, 1.f}, tk.border);
    y += 1.f + 7.f;

    const Rect settings_rc{cx, y, cw, pm.footer_h};
    const bool settings_hover = settings_rc.contains(mp);
    if (settings_hover) r.push_quad(settings_rc, tk.list_hover, metrics::RADIUS_SM);
    r.push_clipped_text("Usage Settings",
                        {settings_rc.x + 6.f, settings_rc.y,
                         std::max(0.f, settings_rc.w - 24.f), settings_rc.h},
                        metrics::TEXT_UI_XS, settings_hover ? tk.foreground : tk.text_secondary,
                        FontStyle::UiMedium, true);
    r.draw_icon(IconId::ArrowRight,
                {settings_rc.right() - 18.f, settings_rc.y + (settings_rc.h - 12.f) * 0.5f, 12.f,
                 12.f},
                settings_hover ? tk.foreground : tk.text_tertiary);
    hits.usage_popover_settings = settings_rc;
}

// ---------------------------------------------------------------------------
// Rail & Usage Popover event handling
// ---------------------------------------------------------------------------

bool ShellView::Impl::event_rail(const InputEvent& ev) {
    if (ev.type != InputEvent::Type::MouseDown || ev.button != 0) return false;
    AppState& st = state;
    const Point p = ev.pos;

    for (const auto& h : hits.rail_routes) {
        if (h.rect.contains(p)) {
            open_usage_provider.clear();
            if (h.route == RouteKind::Settings) {
                st.settings_tab = SettingsTab::Appearance;
            }
            st.navigate(h.route);
            return true;
        }
    }
    if (hits.rail_palette.contains(p)) {
        open_usage_provider.clear();
        st.command_palette_open = true;
        return true;
    }
    if (hits.rail_help.contains(p)) {
        open_usage_provider.clear();
        st.shortcuts_modal_open = true;
        return true;
    }
    if (hits.rail_account.contains(p)) {
        open_usage_provider.clear();
        st.settings_tab = SettingsTab::General;
        st.navigate(RouteKind::Settings);
        return true;
    }
    for (const auto& h : hits.usage_rings) {
        if (h.rect.contains(p)) {
            st.model_picker_open = false;
            st.access_picker_open = false;
            if (open_usage_provider == h.key) {
                open_usage_provider.clear();
            } else {
                open_usage_provider = h.key;
                open_usage_anchor = h.rect;
                trigger_quota_fetch(h.key, false);
            }
            return true;
        }
    }
    return false;
}

bool ShellView::Impl::event_usage_popover(const InputEvent& ev) {
    if (open_usage_provider.empty()) return false;
    AppState& st = state;
    const Point p = ev.pos;

    if (ev.type == InputEvent::Type::KeyDown && ev.key == KeyCode::Escape) {
        open_usage_provider.clear();
        return true;
    }
    if (ev.type == InputEvent::Type::MouseMove) {
        return hits.usage_popover_card.contains(p);
    }
    if (ev.type == InputEvent::Type::Scroll) {
        return hits.usage_popover_card.contains(p);
    }
    if (ev.type == InputEvent::Type::MouseDown && ev.button == 0) {
        // Clicking another (or same) ring toggles/switches directly.
        for (const auto& h : hits.usage_rings) {
            if (h.rect.contains(p)) {
                st.model_picker_open = false;
                st.access_picker_open = false;
                if (open_usage_provider == h.key) {
                    open_usage_provider.clear();
                } else {
                    open_usage_provider = h.key;
                    open_usage_anchor = h.rect;
                    trigger_quota_fetch(h.key, false);
                }
                return true;
            }
        }
        if (hits.usage_popover_settings.contains(p)) {
            open_usage_provider.clear();
            st.settings_tab = SettingsTab::Providers;
            st.navigate(RouteKind::Settings);
            return true;
        }
        if (hits.usage_popover_refresh.contains(p)) {
            usage_refreshed_ms = 0;
            trigger_quota_fetch(open_usage_provider, true);
            return true;
        }
        if (hits.usage_popover_card.contains(p)) {
            return true;
        }
        // Outside click dismisses the popover cleanly.
        open_usage_provider.clear();
        return true;
    }
    return false;
}

}  // namespace greencode::ui
