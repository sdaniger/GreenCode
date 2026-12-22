#include "internal.hpp"

#include <cctype>
#include <thread>

#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#endif

#include "greencode/core/auth.hpp"
#include "greencode/core/provider.hpp"

namespace greencode::ui::chat {
namespace {

// One selectable model inside a tab.
struct PickerItem {
    std::string label;
    std::string model;    // id as the provider/agent knows it
    std::string payload;  // spec for AppState::set_active_model
};

// One icon tab: a native API provider or an external agent backend.
struct PickerTab {
    std::string id;  // provider or backend name; also the badge id
    std::string label;
    std::vector<PickerItem> items;
};

constexpr float kPickerW = 360.f;
constexpr float kPad = 8.f;
constexpr float kTabH = 40.f;
constexpr float kSearchH = 40.f;
constexpr float kRowH = 32.f;
constexpr float kFooterH = 62.f;
constexpr float kAutoCompactH = 34.f;
constexpr float kOrchestrationH = 48.f;
constexpr float kRoleRowH = 26.f;  // orchestration: main model and each kind of subagent
constexpr float kFanoutH = 30.f;  // shift-click fan-out bar below the auto-compact row
constexpr const char* kFavoritesTabId = "__favorites__";

Color mode_color(const Theme& tk, PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return tk.full_access;
        case PermissionMode::AutoApprove: return tk.accent;
        case PermissionMode::Ask: return tk.text_secondary;
        case PermissionMode::Plan: return tk.purple;
        case PermissionMode::ReadOnly: return tk.text_tertiary;
    }
    return tk.text_secondary;
}

const char* mode_label(const AppState& st, PermissionMode m) {
    switch (m) {
        case PermissionMode::Full: return tr(st, "Full access", "フルアクセス");
        case PermissionMode::AutoApprove: return tr(st, "Approve for me", "自動で承認");
        case PermissionMode::Ask: return tr(st, "Ask for approval", "承認を求める");
        case PermissionMode::Plan: return tr(st, "Plan", "プラン");
        case PermissionMode::ReadOnly: return tr(st, "Read-only", "読み取り専用");
    }
    return tr(st, "Ask for approval", "承認を求める");
}

bool is_favorite_model(const Config& cfg, const std::string& payload) {
    return std::find(cfg.favorite_models.begin(), cfg.favorite_models.end(), payload) !=
           cfg.favorite_models.end();
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Badge brand of an agent's "<provider>/.../<model>" row: the model family when its name shows
// one (opencode nests "codex-web-gpt/chatgpt-web/gpt-5.6-sol"), else the provider segment.
std::string row_brand(const std::string& model) {
    const std::string_view name = std::string_view(model).substr(model.rfind('/') + 1);
    static constexpr std::pair<std::string_view, std::string_view> kFamilies[] = {
        {"claude-", "anthropic"}, {"gpt-", "openai"},       {"o3", "openai"},       {"o4", "openai"},
        {"gemini-", "google"},    {"mistral-", "mistral"},  {"devstral-", "mistral"},
        {"codestral-", "mistral"}, {"magistral-", "mistral"}, {"grok-", "xai"},
        {"deepseek-", "deepseek"}, {"kimi-", "moonshot"},   {"glm-", "zai"},
        {"qwen", "dashscope"},    {"qwq", "dashscope"},     {"minimax-", "minimax"},
        {"abab", "minimax"},      {"command-", "cohere"},   {"sonar", "perplexity"},
        {"doubao-", "volcengine"}, {"step-", "stepfun"},    {"baichuan", "baichuan"},
    };
    for (const auto& [prefix, brand] : kFamilies)
        if (name.substr(0, prefix.size()) == prefix) return std::string(brand);
    return model_provider(model);
}

// The API provider whose models a vendor's own CLI runs.
const char* vendor_api(std::string_view backend) {
    if (backend == "claude") return "anthropic";
    if (backend == "codex") return "openai";
    return nullptr;
}

std::vector<PickerTab> build_tabs(const AppState& st, const ModelPickerState& mp,
                                  const std::string& cur_payload) {
    std::vector<PickerTab> tabs;
    auto tab_for = [&tabs](const std::string& id) -> PickerTab& {
        for (PickerTab& t : tabs)
            if (t.id == id) return t;
        std::string label = id;
        if (id == "anthropic" || id == "claude") label = "Claude";
        else if (id == "openai" || id == "codex") label = "OpenAI";
        else if (const ApiProviderDef* p = find_api_provider(id)) label = p->label;
        else if (const HarnessDef* h = find_harness(id)) label = h->label;
        tabs.push_back(PickerTab{id, std::move(label), {}});
        return tabs.back();
    };
    auto add = [](PickerTab& t, const std::string& model, std::string payload) {
        for (const PickerItem& it : t.items)
            if (it.payload == payload) return;
        t.items.push_back(PickerItem{humanize_model(model), model, std::move(payload)});
    };

    // Native providers: the live /models list first, then configured extras.
    for (const auto& [prov, ids] : mp.api_models) {
        PickerTab& t = tab_for(prov);
        for (const std::string& id : ids) add(t, prov + "/" + id, prov + "/" + id);
    }
    for (const std::string& m : st.cfg.all_picker_models()) {
        std::string id = model_provider(m);
        if (id.empty()) id = "models";
        add(tab_for(id), m, m);
    }
    // Providers without credentials cannot run their models; keep only the active one.
    std::erase_if(tabs, [&](const PickerTab& t) {
        if (mp.connected.count(t.id) || mp.api_models.count(t.id)) return false;
        const auto pit = st.cfg.providers.find(t.id);
        const bool is_api_provider = (pit != st.cfg.providers.end()) || (find_api_provider(t.id) != nullptr);
        if (!is_api_provider) return false;
        return std::none_of(t.items.begin(), t.items.end(),
                            [&](const PickerItem& it) { return it.payload == cur_payload; });
    });

    for (const BackendCfg& b : st.cfg.backends) {
        if (!b.available || !b.enabled) continue;
        PickerTab& t = tab_for(b.name);
        // set_active_model routes "<backend>/<model>" to that backend.
        if (auto it = mp.backend_models.find(b.name); it != mp.backend_models.end()) {
            for (const std::string& m : it->second) add(t, m, b.name + "/" + m);
        } else if (const char* api = vendor_api(b.name)) {
            // No cached list: the vendor CLI runs the ids its vendor's API lists.
            for (const PickerTab& v : tabs) {
                if (v.id != api) continue;
                for (const PickerItem& it : v.items) {
                    const std::string m = ProviderRegistry::split_model_spec(it.model).second;
                    add(t, m, b.name + "/" + m);
                }
            }
        }
        if (t.items.empty()) t.items.push_back(PickerItem{"Agent default", {}, b.name});
    }

    // Dated snapshots ("claude-haiku-4-5-20251001") repeat their alias; list the alias only.
    for (PickerTab& t : tabs) {
        std::set<std::string_view> models;
        for (const PickerItem& it : t.items) models.insert(it.model);
        std::vector<bool> dated(t.items.size());
        for (size_t i = 0; i < t.items.size(); ++i) {
            const std::string& m = t.items[i].model;
            dated[i] = t.items[i].payload != cur_payload && m.size() >= 10 && m[m.size() - 9] == '-' &&
                       std::all_of(m.end() - 8, m.end(), [](unsigned char c) { return std::isdigit(c); }) &&
                       models.count(std::string_view(m).substr(0, m.size() - 9));
        }
        std::vector<PickerItem> kept;
        for (size_t i = 0; i < t.items.size(); ++i)
            if (!dated[i]) kept.push_back(std::move(t.items[i]));
        t.items = std::move(kept);
    }

    // One tab per vendor, kept separate only while the current thread runs on the folded side.
    // With an API key Claude Code folds into the Anthropic API. The OpenAI API folds into Codex,
    // since a ChatGPT sign-in only works through Codex; likewise a Claude sign-in only works
    // through Claude Code, so then its tab replaces the API rows even for the current model.
    auto fold = [&](std::string_view from, std::string_view into) {
        const bool has_into =
            std::any_of(tabs.begin(), tabs.end(), [&](const PickerTab& t) { return t.id == into; });
        if (!has_into || cur_payload == from ||
            (cur_payload.size() > from.size() && cur_payload.starts_with(from) && cur_payload[from.size()] == '/'))
            return;
        std::erase_if(tabs, [&](const PickerTab& t) { return t.id == from; });
    };
    const bool has_claude =
        std::any_of(tabs.begin(), tabs.end(), [](const PickerTab& t) { return t.id == "claude"; });
    if (mp.claude_cli_only && has_claude)
        std::erase_if(tabs, [](const PickerTab& t) { return t.id == "anthropic"; });
    else
        fold("claude", "anthropic");
    fold("openai", "codex");

    // Prepend Favorites tab ("__favorites__") populated from cfg.favorite_models.
    PickerTab fav;
    fav.id = kFavoritesTabId;
    fav.label = tr(st, "Favorites", "お気に入り");
    for (const std::string& f : st.cfg.favorite_models) {
        bool found = false;
        for (const PickerTab& t : tabs) {
            for (const PickerItem& it : t.items) {
                if (it.payload == f) {
                    fav.items.push_back(it);
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
        if (!found && !f.empty()) {
            fav.items.push_back(PickerItem{humanize_model(f), f, f});
        }
    }
    tabs.insert(tabs.begin(), std::move(fav));
    return tabs;
}

// First pick when orchestration is turned on: a lighter family than the main model's, same vendor.
std::string lighter_model(const std::vector<PickerTab>& tabs, const std::string& tab_id, const std::string& main) {
    for (const char* family : {"sonnet", "luna", "haiku", "mini", "flash"}) {
        if (main.find(family) != std::string::npos) continue;
        for (const PickerTab& t : tabs) {
            if (t.id != tab_id) continue;
            for (const PickerItem& it : t.items)
                if (it.model.find(family) != std::string::npos) return it.payload;
        }
    }
    return {};
}

void select_tab(ModelPickerState& mp, std::string id) {
    mp.tab = std::move(id);
    mp.query.clear();
    mp.marked.clear();
    mp.active = 0;
    mp.scroll = 0.f;
}

void picker_toggle_fanout(ChatCtx& ctx, const std::string& payload);
void picker_launch_fanout(ChatCtx& ctx);

void pick_row(ChatCtx& ctx, size_t i, bool shift) {
    if (i >= ctx.model_picker.row_payloads.size()) return;
    // Keyboard path: the KeyDown event carries exact mods, so Shift+Enter /
    // Shift+Cmd+N toggle the row without any polling.
    if (shift && ctx.model_picker.picking_role.empty()) {
        picker_toggle_fanout(ctx, ctx.model_picker.row_payloads[i]);
        return;
    }
    model_picker_choose(ctx, ctx.model_picker.row_payloads[i]);
}

// --- t3code "same prompt, multiple models" fan-out ---------------------------
//
// Live Shift state at the instant of a click/keypress. The picker's click
// dispatch (chat_view.cpp, frozen) forwards only the hit payload — not the
// event mods — and macOS delivers no key event for modifier-only presses,
// so event tracking would miss the classic move-then-shift-then-click
// sequence. Polling the window server is exact at dispatch time. Both source
// states are consulted: HIDSystemState covers physical keys, while
// CombinedSessionState also reflects synthetic events (accessibility tools,
// UI automation) that post modifier flags without touching the hardware
// state. CoreGraphics is already linked into the app and UI-engine targets.
bool shift_key_held() {
#ifdef __APPLE__
    const CGEventFlags hid = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState);
    const CGEventFlags combined = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
    return (hid & kCGEventFlagMaskShift) != 0 || (combined & kCGEventFlagMaskShift) != 0;
#else
    return false;
#endif
}

// Footer-bar actions ride through HitKind::ModelSelect: chat_view.cpp's
// dispatcher forwards a ModelSelect hit's payload verbatim to
// model_picker_choose, so a leading \x01 (impossible in a real model spec)
// marks picker-internal commands. New HitKind values are not an option — the
// frozen dispatcher would not consume them.
const std::string kFanoutLaunchPayload = "\x01" "fanout:launch";
const std::string kFanoutClearPayload = "\x01" "fanout:clear";

// Shift-click / Shift+Enter: toggle a model into the fan-out selection.
// Never touches the active model; the picker stays open (t3code behavior).
void picker_toggle_fanout(ChatCtx& ctx, const std::string& payload) {
    if (payload.empty()) return;
    auto& sel = ctx.model_picker.fanout_selected;
    if (sel.count(payload) != 0) {
        sel.erase(payload);
    } else {
        sel.insert(payload);
    }
    if (ctx.state.window) ctx.state.window->request_redraw();
}

// Launches the fan-out run: one candidate task per selected model plus the
// preset's synthesizer. The composer draft is the goal (t3code fans out the
// typed prompt); empty draft falls back to the preset default goal.
void picker_launch_fanout(ChatCtx& ctx) {
    AppState& st = ctx.state;
    ModelPickerState& mp = ctx.model_picker;
    if (mp.fanout_selected.size() < 2) {
        st.push_toast("Fan-out needs two models", "Shift-click at least two models in the picker",
                      true);
        return;
    }
    std::vector<std::pair<std::string, std::string>> pairs;
    pairs.reserve(mp.fanout_selected.size());
    for (const std::string& payload : mp.fanout_selected) {
        // Same routing as AppState::set_active_model: "<backend>[/<model>]"
        // drives that agent backend; anything else is a native provider spec.
        if (auto bs = st.cfg.backend_spec(payload)) {
            pairs.push_back(*bs);
        } else {
            pairs.emplace_back("native", payload);
        }
    }
    const std::string run_id = launch_model_fanout(st, trim_copy(ctx.composer.text), pairs);
    if (run_id.empty()) return;
    mp.fanout_selected.clear();
    st.model_picker_open = false;
}

}  // namespace

void model_picker_choose(ChatCtx& ctx, const std::string& payload) {
    AppState& st = ctx.state;
    // Picker-internal footer-bar commands (fan-out launch / clear) arrive as
    // ModelSelect hit payloads; see kFanoutLaunchPayload above.
    if (payload == kFanoutLaunchPayload) {
        picker_launch_fanout(ctx);
        return;
    }
    if (payload == kFanoutClearPayload) {
        ctx.model_picker.fanout_selected.clear();
        return;
    }
    // t3code: shift-click toggles the model into the multi-model fan-out
    // selection instead of switching the active model. Mouse path only (the
    // keyboard path reads mods straight from the KeyDown event in pick_row):
    //  1. live window-server poll — exact for physical keys;
    //  2. mods of the pointer event that preceded the click — synthetic
    //     input (UI automation) posts modifier flags that never reach the
    //     window-server state, and the frozen click dispatch drops the click
    //     event's own mods. Trusted only within a short TTL so a stale
    //     shift-move cannot hijack a later plain click.
    bool shift = shift_key_held();
    if (!shift) {
        uint64_t mods_ms = 0;
        const Modifiers pointer_mods = last_pointer_mods(&mods_ms);
        if (pointer_mods.shift && mods_ms != 0 && unix_time_ms() - mods_ms <= 750) shift = true;
    }
    if (shift && ctx.model_picker.picking_role.empty()) {
        picker_toggle_fanout(ctx, payload);
        return;
    }
    if (const std::string& role = ctx.model_picker.picking_role; !role.empty()) {
        st.cfg.set_subagent(role, {payload, st.cfg.subagent_choice(role).effort});
        st.save_and_apply_config();
        return;
    }
    if (ctx.model_picker.handoff_on_select) {
        ctx.model_picker.handoff_on_select = false;
        st.model_picker_open = false;
        const bool is_backend = st.cfg.backend_spec(payload).has_value();
        const bool persisted_thread = st.route == RouteKind::Thread &&
                                      !st.active_session_id.empty() &&
                                      !st.is_ephemeral_draft(st.active_session_id);
        auto rt = persisted_thread ? st.active_runtime() : nullptr;
        const bool idle_native = rt && rt->agent && !rt->running &&
                                 (rt->agent->meta().backend.empty() ||
                                  rt->agent->meta().backend == "native");
        if (idle_native && !is_backend) {
            (void)st.send_user_prompt("/model " + payload);
        } else {
            st.set_active_model(payload);
            st.push_toast("Model changed", humanize_model(payload), false);
        }
        return;
    }
    st.set_active_model(payload);
    (void)st.save_config();
    // Outside a thread the next prompt creates one; remember the choice for it.
    // The picker stays open so effort can be set next.
    ctx.model_picker.pending = st.route == RouteKind::Thread ? std::string() : payload;
}

std::string spec_label(const std::string& spec) {
    return find_harness(spec) ? Config::harness_display_name(spec) : humanize_model(spec);
}

void model_picker_set_effort(ChatCtx& ctx, const std::optional<std::string>& effort) {
    AppState& st = ctx.state;
    const std::string& role = ctx.model_picker.picking_role;
    if (role.empty()) return st.set_active_effort(effort);
    SubagentChoice choice = st.cfg.effective_subagent(role);
    if (choice.model.empty()) return;  // follows the main model, effort included
    choice.effort = effort.value_or("");
    st.cfg.set_subagent(role, choice);
}

void model_picker_toggle_orchestration(ChatCtx& ctx) {
    AppState& st = ctx.state;
    ModelPickerState& mp = ctx.model_picker;
    const std::string backend = current_backend(ctx);
    if (!st.cfg.can_orchestrate(backend)) return;
    st.cfg.orchestration = !st.cfg.orchestration;
    mp.picking_role.clear();
    mp.fanout_selected.clear();
    if (st.cfg.orchestration && st.cfg.subagent_choice("task").model.empty()) {
        const std::string main = current_model_spec(ctx);
        const std::string payload = backend == "native" ? main : backend + "/" + main;
        const std::string light = lighter_model(build_tabs(st, mp, payload),
                                                backend == "native" ? model_provider(main) : backend, main);
        st.cfg.set_subagent("task", {light, {}});
    }
    select_tab(mp, "");
    st.save_and_apply_config();
}

void render_model_picker(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    AppState& st = ctx.state;
    ModelPickerState& mp = ctx.model_picker;
    const float appear = appear_progress(r, ctx.model_picker_appear, 0x0A11CE04ull, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);

    if (mp.last_providers_revision != st.providers_revision) {
        mp.last_providers_revision = st.providers_revision;
        mp.api_listed = false;
        mp.sync->dirty = true;
    }

    if (mp.sync->dirty.exchange(false)) {
        mp.backend_models = load_backend_models();
        {
            std::lock_guard<std::mutex> lk(mp.sync->mu);
            mp.api_models = mp.sync->api_models;
        }
        mp.connected.clear();
        mp.claude_cli_only = false;

        // Scan union of configured providers (including custom) and all built-in API providers.
        std::vector<std::string> all_providers;
        std::set<std::string> seen_providers;
        for (const auto& [name, p] : st.cfg.providers) {
            if (!p.enabled) continue;
            if (seen_providers.insert(name).second) all_providers.push_back(name);
        }
        for (const ApiProviderDef& def : api_provider_defs()) {
            if (auto it = st.cfg.providers.find(def.name);
                it != st.cfg.providers.end() && !it->second.enabled) {
                continue;
            }
            if (seen_providers.insert(def.name).second) all_providers.emplace_back(def.name);
        }

        for (const std::string& name : all_providers) {
            const AuthStatus auth = AuthStore::status(name, st.cfg);
            if (auth.signed_in) mp.connected.insert(name);
            if (name == "anthropic") mp.claude_cli_only = auth.source == "claude-cli";
        }
        // Ask each usable provider for its full model list once per run (or revision change).
        if (!mp.api_listed) {
            mp.api_listed = true;
            std::vector<std::string> names;
            for (const std::string& name : all_providers) {
                bool is_local = false;
                if (auto it = st.cfg.providers.find(name); it != st.cfg.providers.end()) {
                    const std::string& u = it->second.base_url;
                    is_local = it->second.api_key_env.empty() &&
                               (u.find("://localhost") != std::string::npos ||
                                u.find("://127.0.0.1") != std::string::npos ||
                                u.find("://[::1]") != std::string::npos);
                } else if (const ApiProviderDef* def = find_api_provider(name)) {
                    is_local = (def->env[0] == '\0');
                }
                if (mp.connected.count(name) || is_local) names.push_back(name);
            }
            std::thread([cfg = st.cfg, names, sync = mp.sync, win = st.window]() {
                for (const std::string& name : names) {
                    auto ids = ProviderRegistry::list_models(cfg, name);
                    if (!ids || ids.value().empty() || sync->destroyed) continue;
                    {
                        std::lock_guard<std::mutex> lk(sync->mu);
                        sync->api_models[name] = std::move(ids.value());
                    }
                    sync->dirty = true;
                    if (win) win->request_redraw();
                }
            }).detach();
        }
        // Agents never run yet have no cached list: ask each ACP agent once in the background.
        for (const BackendCfg& b : st.cfg.backends) {
            if (!b.available || !b.enabled || b.protocol != ExternalProtocol::Acp ||
                mp.backend_models.count(b.name) || !mp.probed.insert(b.name).second)
                continue;
            std::thread([b, cwd = st.active_cwd, sync = mp.sync, win = st.window]() {
                if (probe_acp_models(b, cwd).empty() || sync->destroyed) return;
                sync->dirty = true;
                if (win) win->request_redraw();
            }).detach();
        }
    }

    // --- Model ---------------------------------------------------------------
    const std::string cur_model = current_model_spec(ctx);
    const std::string cur_backend = current_backend(ctx);
    const std::string cur_payload =
        cur_backend == "native" ? cur_model : cur_backend + "/" + cur_model;
    const std::vector<PickerTab> tabs = build_tabs(st, mp, cur_payload);
    // Sized by the largest tab so the rows above the list stay put while switching tabs, roles or typing.
    size_t tab_rows = 1;
    for (const PickerTab& t : tabs) tab_rows = std::max(tab_rows, t.items.size());
    const bool orchestrate = orchestrating(ctx);
    if (!orchestrate) mp.picking_role.clear();
    const SubagentChoice picking = st.cfg.effective_subagent(mp.picking_role);
    auto is_current = [&](const PickerItem& it) {
        if (!mp.picking_role.empty() && !picking.model.empty()) return it.payload == picking.model;
        if (it.payload == cur_payload || it.payload == cur_backend) return true;
        if (cur_backend == "native" && cur_model.find('/') == std::string::npos &&
            !cur_model.empty()) {
            return ProviderRegistry::split_model_spec(it.payload).second == cur_model;
        }
        return false;
    };

    const PickerTab* tab = nullptr;
    for (const PickerTab& t : tabs)
        if (t.id == mp.tab) tab = &t;
    if (!tab) {
        // Open on the tab holding the active model (skipping Favorites so provider tabs focus).
        for (const PickerTab& t : tabs) {
            if (t.id == kFavoritesTabId) continue;
            for (const PickerItem& it : t.items)
                if (!tab && is_current(it)) tab = &t;
        }
        // An agent on its default model, or a native model whose rows were folded away.
        for (const PickerTab& t : tabs) {
            if (t.id == kFavoritesTabId) continue;
            const char* vendor = vendor_api(t.id);
            if (!tab && (t.id == cur_backend ||
                         (cur_backend == "native" && vendor && model_provider(cur_model) == vendor)))
                tab = &t;
        }
        if (!tab && !tabs.empty()) tab = &tabs.front();
        mp.tab = tab ? tab->id : std::string();
    }

    mp.tab_ids.clear();
    for (const PickerTab& t : tabs) mp.tab_ids.push_back(t.id);

    std::vector<const PickerItem*> rows;
    if (tab) {
        const std::string q = ascii_lower(mp.query);
        for (const PickerItem& it : tab->items) {
            if (q.empty() || ascii_lower(it.label).find(q) != std::string::npos ||
                ascii_lower(it.model).find(q) != std::string::npos)
                rows.push_back(&it);
        }
    }
    mp.row_payloads.clear();
    for (const PickerItem* it : rows) mp.row_payloads.push_back(it->payload);
    if (mp.active >= rows.size()) mp.active = rows.empty() ? 0 : rows.size() - 1;

    // --- Geometry ------------------------------------------------------------
    const bool shift_now = shift_key_held() && mp.picking_role.empty();
    const bool show_fanout = shift_now || !mp.fanout_selected.empty();
    const float roles_h = kRoleRowH * static_cast<float>(1 + subagent_roles().size()) + 11.f;
    const float fixed_h = (orchestrate ? roles_h : 0.f) + kTabH + 1.f + kSearchH + 1.f + 1.f + kFooterH + 1.f +
                          kOrchestrationH + 1.f + kAutoCompactH +
                          (show_fanout ? (1.f + kFanoutH) : 0.f);
    const float list_content = static_cast<float>(std::max<size_t>(rows.size(), 1)) * kRowH + 8.f;
    const float max_h = std::min(540.f, bounds.h - 170.f);
    const float list_h = std::max(kRowH + 8.f, std::min(static_cast<float>(tab_rows) * kRowH + 8.f,
                                                        max_h - fixed_h));
    const float pop_h = fixed_h + list_h;

    float x = ctx.model_button_rect.x;
    if (x + kPickerW > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - kPickerW;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    // Position above the entire tray (not just the control bar).
    const float bottom = ctx.tray_rect.y - 8.f;
    Rect pop{x, bottom - pop_h, kPickerW, pop_h};
    ctx.model_picker_rect = pop;

    r.push_popover(pop, 14.f, 16.f);
    float y = pop.y;

    // --- Main model and subagents: the selected row is what the list and effort below set ---
    if (orchestrate) {
        float ry = y + 5.f;
        auto role_row = [&](const std::string& id, const char* label, const SubagentChoice& choice, bool own,
                            const char* unset) {
            const Rect row{pop.x + 6.f, ry, pop.w - 12.f, kRoleRowH};
            ry += kRoleRowH;
            const bool sel = mp.picking_role == id;
            const bool hover = row.contains(ctx.mouse);
            if (sel) r.push_quad(row, tk.list_active, 7.f);
            else if (hover) r.push_quad(row, tk.list_hover, 7.f);
            constexpr float kLabelW = 72.f;
            r.push_clipped_text(label, Rect{row.x + 8.f, row.y, kLabelW, row.h}, metrics::TEXT_UI_XS,
                                sel ? tk.foreground : tk.text_secondary, FontStyle::UiMedium, true);
            float x = row.x + 8.f + kLabelW + 6.f;
            const float right = row.right() - 26.f;
            if (own) {
                std::string brand = id.empty() ? cur_backend : choice.model.substr(0, choice.model.find('/'));
                if (brand == "native") brand = model_provider(cur_model);
                r.draw_provider_badge(brand, Rect{x, row.y + 6.5f, 13.f, 13.f}, tk.accent);
                x += 19.f;
            }
            std::string text = own ? (id.empty() ? humanize_model(cur_model) : spec_label(choice.model)) : unset;
            if (own && !choice.effort.empty()) text += " \xC2\xB7 " + effort_label(choice.effort);
            r.push_clipped_text(text, Rect{x, row.y, std::max(0.f, right - x), row.h}, metrics::TEXT_UI_SM,
                                !own ? tk.text_tertiary : sel ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
            ctx.add_hit(row, HitKind::OrchestrationRole, 0, id);
            if (own && !id.empty() && (sel || hover)) {
                const Rect clear{row.right() - 24.f, row.y + 3.f, 20.f, 20.f};
                r.draw_icon(IconId::Close, clear.inset(5.f), tk.text_tertiary);
                ctx.add_hit(clear, HitKind::OrchestrationClear, 0, id);
            }
        };
        role_row("", tr(st, "Main", "メイン"), {cur_model, current_effort(ctx).value_or("")}, true, "");
        const bool task_set = !st.cfg.subagent_choice("task").model.empty();
        for (const SubagentRole& role : subagent_roles()) {
            const SubagentChoice own = st.cfg.subagent_choice(role.id);
            role_row(role.id, tr(st, role.label, role.label_ja), own, !own.model.empty(),
                     task_set ? tr(st, "Same as implementation", "実装と同じ") : tr(st, "Same as main", "メインと同じ"));
        }
        y += roles_h - 1.f;
        r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
        y += 1.f;
    }

    // --- Tabs (Favorites star first, providers, trailing '+' add button) ---
    {
        const float add_w = 28.f;
        const float avail_w = kPickerW - 2.f * kPad - add_w - 4.f;
        constexpr float kMinTabW = 28.f;
        constexpr float kMaxTabW = 34.f;
        constexpr float kArrowW = 18.f;
        const bool scrollable = static_cast<float>(tabs.size()) * kMinTabW > avail_w;
        const float strip_x = pop.x + kPad + (scrollable ? kArrowW + 2.f : 0.f);
        const float strip_w = avail_w - (scrollable ? 2.f * (kArrowW + 2.f) : 0.f);
        const float tab_w = tabs.empty()
                                ? 0.f
                                : (scrollable
                                       ? kMinTabW
                                       : std::min(kMaxTabW, strip_w / static_cast<float>(tabs.size())));
        const float total_w = static_cast<float>(tabs.size()) * tab_w;
        const float max_scroll = std::max(0.f, total_w - strip_w);
        mp.tab_max_scroll = max_scroll;
        mp.tab_scroll = clampf(mp.tab_scroll, 0.f, max_scroll);
        mp.tab_bar_rect = Rect{pop.x + kPad, y, avail_w, kTabH};

        // Keep the active tab revealed when overflowed.
        if (scrollable && tab) {
            for (size_t i = 0; i < tabs.size(); ++i) {
                if (&tabs[i] != tab) continue;
                const float lx = static_cast<float>(i) * tab_w;
                if (lx < mp.tab_scroll) mp.tab_scroll = lx;
                if (lx + tab_w > mp.tab_scroll + strip_w) mp.tab_scroll = lx + tab_w - strip_w;
                break;
            }
            mp.tab_scroll = clampf(mp.tab_scroll, 0.f, max_scroll);
        } else {
            mp.tab_scroll = 0.f;
        }

        const Rect strip_clip{strip_x, y, strip_w, kTabH};
        if (scrollable) {
            Rect left_btn{pop.x + kPad, y + (kTabH - 24.f) * 0.5f, kArrowW, 24.f};
            r.draw_icon(IconId::ChevronLeft, Rect{left_btn.x + 3.f, left_btn.y + 6.f, 12.f, 12.f},
                        mp.tab_scroll > 0.5f ? tk.text_secondary : tk.text_tertiary.with_alpha(0.35f));
            ctx.add_hit(left_btn, HitKind::PickerTabScroll, 0);

            Rect right_btn{strip_x + strip_w + 2.f, y + (kTabH - 24.f) * 0.5f, kArrowW, 24.f};
            r.draw_icon(IconId::ChevronRight, Rect{right_btn.x + 3.f, right_btn.y + 6.f, 12.f, 12.f},
                        mp.tab_scroll < max_scroll - 0.5f ? tk.text_secondary
                                                          : tk.text_tertiary.with_alpha(0.35f));
            ctx.add_hit(right_btn, HitKind::PickerTabScroll, 1);
        }

        const float icon = std::min(17.f, std::max(12.f, tab_w - 8.f));
        float tx = strip_x - mp.tab_scroll;
        r.push_clip(strip_clip);
        for (const PickerTab& t : tabs) {
            Rect tr_rect{tx, y + 4.f, tab_w, kTabH - 4.f};
            if (tr_rect.right() >= strip_clip.x && tr_rect.x <= strip_clip.right()) {
                const float cx = tr_rect.x + tab_w * 0.5f;
                const float cy = tr_rect.y + (tr_rect.h - 4.f) * 0.5f;
                if (t.id == kFavoritesTabId) {
                    r.draw_icon(&t == tab ? IconId::StarFilled : IconId::Star,
                                Rect{cx - icon * 0.5f, cy - icon * 0.5f, icon, icon},
                                &t == tab ? tk.accent : tk.text_tertiary);
                } else {
                    r.draw_provider_badge(t.id, Rect{cx - icon * 0.5f, cy - icon * 0.5f, icon, icon},
                                          tk.accent);
                }
                if (&t == tab) {
                    r.push_quad(Rect{cx - 9.f, tr_rect.bottom() - 4.f, 18.f, 2.f}, tk.accent, 1.f);
                }
                ctx.add_hit_clipped(tr_rect, strip_clip, HitKind::PickerTab, 0, t.id);
            }
            tx += tab_w;
        }
        r.pop_clip();
        Rect add_btn{pop.right() - kPad - add_w, y + (kTabH - 24.f) * 0.5f, add_w, 24.f};
        r.push_quad(add_btn, tk.foreground.with_alpha(0.05f), 6.f);
        r.draw_icon(IconId::Plus, add_btn.inset(6.f), tk.text_secondary);
        ctx.add_hit(add_btn, HitKind::PickerAddProvider);
    }
    y += kTabH;
    r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
    y += 1.f;

    // --- Search --------------------------------------------------------------
    {
        Rect sr{pop.x, y, pop.w, kSearchH};
        const float cy = sr.y + sr.h * 0.5f;
        r.draw_icon(IconId::Search, Rect{sr.x + 14.f, cy - 7.f, 14.f, 14.f}, tk.text_tertiary);
        const float tx = sr.x + 38.f;
        const float size = metrics::TEXT_UI_SM;
        const std::string qdisp = mp.query + mp.marked;
        const bool empty = qdisp.empty();
        const std::string shown =
            empty ? (is_ja(st) ? (tab ? tab->label : std::string("モデル")) + " を検索..."
                               : "Search " + (tab ? tab->label : std::string("models")) + " models...")
                  : qdisp;
        r.push_clipped_text(shown, Rect{tx, sr.y, sr.w - 52.f, sr.h}, size,
                            empty ? tk.text_tertiary : tk.foreground, FontStyle::Ui, true);
        if (!empty) {
            const float caret_x = std::min(tx + text_width(r, qdisp, size) + 1.f, sr.right() - 14.f);
            const float caret_a = caret_blink(r, r.animation_time());
            r.push_quad(Rect{caret_x, cy - 8.f, 1.5f, 16.f}, tk.accent.mul_alpha(caret_a));
        }
        if (st.window) st.window->set_ime_rect(sr);
    }
    y += kSearchH;
    r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
    y += 1.f;

    // --- Model list ----------------------------------------------------------
    const Rect list{pop.x, y, pop.w, list_h};
    if (mp.reveal_active) {
        mp.reveal_active = false;
        const float top = 4.f + static_cast<float>(mp.active) * kRowH;
        if (top < mp.scroll) mp.scroll = top - 4.f;
        if (top + kRowH > mp.scroll + list_h) mp.scroll = top + kRowH - list_h + 4.f;
    }
    mp.scroll = clampf(mp.scroll, 0.f, std::max(0.f, list_content - list_h));

    r.push_clip(list);
    const float size = metrics::TEXT_UI_SM;
    if (rows.empty()) {
        const char* empty_msg =
            (tab && tab->id == kFavoritesTabId && mp.query.empty())
                ? tr(st, "Star models to pin them here", "モデルに星を付けてここに追加")
                : tr(st, "No models match", "一致するモデルがありません");
        draw_text(r, empty_msg, list.x + 16.f,
                  list.y + 4.f + (kRowH - nat_line_h(r, size)) * 0.5f, size, tk.text_tertiary);
    }
    float ry = list.y + 4.f - mp.scroll;
    for (size_t i = 0; i < rows.size(); ++i, ry += kRowH) {
        if (ry + kRowH < list.y || ry > list.bottom()) continue;
        const PickerItem& it = *rows[i];
        const bool selected = is_current(it);
        const bool fanout = mp.fanout_selected.count(it.payload) != 0;
        const bool starred = is_favorite_model(st.cfg, it.payload);
        Rect rr{list.x + 6.f, ry + 1.f, list.w - 12.f, kRowH - 2.f};
        if (selected) r.push_quad(rr, tk.list_active, 7.f);
        else if (i == mp.active) r.push_quad(rr, tk.list_hover, 7.f);
        // Fan-out selection: subtle accent tint + ring, on top of any base fill.
        if (fanout) {
            r.push_quad(rr, Color::mix(tk.popover_bg, tk.accent, 0.18f), 7.f, 1.f,
                        tk.accent.with_alpha(0.6f));
        }
        const float cy = rr.y + rr.h * 0.5f;
        float ix = rr.x + 10.f;
        // Badge rows on Favorites tab or when provider differs from the tab.
        const std::string prov = model_provider(it.model).empty() ? std::string() : row_brand(it.model);
        const char* vendor = vendor_api(tab->id);
        const bool show_badge = (tab->id == kFavoritesTabId && !prov.empty()) ||
                                (!prov.empty() && prov != tab->id && !(vendor && prov == vendor));
        if (show_badge) {
            r.draw_provider_badge(prov, Rect{ix, cy - 7.f, 14.f, 14.f}, tk.accent);
            ix += 14.f + 8.f;
        }
        float right = rr.right() - 6.f;
        Rect star_btn{right - 22.f, cy - 11.f, 22.f, 22.f};
        r.draw_icon(starred ? IconId::StarFilled : IconId::Star, star_btn.inset(4.f),
                    starred ? tk.accent : tk.text_tertiary.with_alpha(i == mp.active ? 0.9f : 0.45f));
        right = star_btn.x - 4.f;
        if (i < 9) {
            const std::string key = "\xE2\x8C\x98" + std::to_string(i + 1);  // ⌘N
            const float kw = text_width(r, key, metrics::TEXT_UI_XS) + 10.f;
            Rect pill{right - kw, cy - 9.f, kw, 18.f};
            r.push_quad(pill, tk.foreground.with_alpha(0.06f), 5.f, 0.5f, tk.border);
            draw_text(r, key, pill.x + 5.f, cy - nat_line_h(r, metrics::TEXT_UI_XS) * 0.5f,
                      metrics::TEXT_UI_XS, tk.text_tertiary);
            right = pill.x - 8.f;
        }
        if (fanout) {
            r.draw_icon(IconId::Check, Rect{right - 12.f, cy - 6.f, 12.f, 12.f}, tk.accent);
            right -= 20.f;
        } else if (shift_now && i == mp.active) {
            r.draw_icon(IconId::Plus, Rect{right - 12.f, cy - 6.f, 12.f, 12.f}, tk.accent);
            right -= 20.f;
        }
        if (selected) {
            r.draw_icon(IconId::Check, Rect{right - 12.f, cy - 6.f, 12.f, 12.f}, tk.success);
            right -= 20.f;
        }
        r.push_clipped_text(it.label, Rect{ix, rr.y, std::max(0.f, right - ix), rr.h}, size,
                            selected ? tk.foreground : tk.text_secondary,
                            selected ? FontStyle::UiSemiBold : FontStyle::Ui, true);
        // Row hit first, star toggle on top so clicking the star toggles without closing.
        ctx.add_hit_clipped(rr, list, HitKind::ModelSelect, static_cast<uint32_t>(i), it.payload);
        ctx.add_hit_clipped(star_btn, list, HitKind::ModelFavoriteToggle, static_cast<uint32_t>(i), it.payload);
    }
    r.pop_clip();
    y += list_h;
    r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
    y += 1.f;

    // --- Effort stepped orange slider ----------------------------------------
    {
        const std::optional<std::string> cur_opt =
            mp.picking_role.empty() ? current_effort(ctx) : std::optional<std::string>(picking.effort);
        const std::string cur = ascii_lower(cur_opt.value_or(""));
        int active_idx = -1;
        for (int i = 0; i < kEffortLevelCount; ++i) {
            if (cur == kEffortLevels[i]) { active_idx = i; break; }
        }
        const float top_y = y + 7.f;
        r.draw_icon(IconId::Zap, Rect{pop.x + 14.f, top_y + 1.f, 13.f, 13.f}, tk.text_tertiary);
        const std::string lvl_lbl = active_idx >= 0 ? effort_label(kEffortLevels[active_idx])
                                                    : tr(st, "Default", "デフォルト");
        const float lvl_w = text_width(r, lvl_lbl, metrics::TEXT_UI_XS, FontStyle::UiSemiBold);
        draw_text(r, lvl_lbl, pop.x + (pop.w - lvl_w) * 0.5f, top_y,
                  metrics::TEXT_UI_XS, tk.accent, FontStyle::UiSemiBold);
        Rect reset_btn{pop.right() - 32.f, top_y - 3.f, 20.f, 20.f};
        r.draw_icon(IconId::RotateCcw, reset_btn.inset(4.f),
                    active_idx >= 0 ? tk.text_secondary : tk.text_tertiary.with_alpha(0.45f));
        ctx.add_hit(reset_btn, HitKind::EffortSelect, 0, "");

        const float track_x = pop.x + 14.f;
        const float track_w = pop.w - 28.f;
        const float track_h = 22.f;
        const float track_y = y + 40.f;
        const float pill_top = track_y - track_h * 0.5f;
        const float thumb_d = 24.f;
        const float thumb_r = thumb_d * 0.5f;
        const float travel_x0 = track_x + 11.f;
        const float travel_w = std::max(1.f, track_w - 22.f);
        ctx.effort_slider_rect = Rect{travel_x0, pill_top - 4.f, travel_w, track_h + 8.f};
        r.push_quad(Rect{track_x, pill_top, track_w, track_h},
                    tk.foreground.with_alpha(0.07f), 11.f, 1.f, tk.border);
        const int fill_idx = active_idx >= 0 ? active_idx : 1;
        const float frac = static_cast<float>(fill_idx) / static_cast<float>(kEffortLevelCount - 1);
        const float thumb_x = travel_x0 + frac * travel_w;
        const float fill_w = std::min(track_w, std::max(track_h, (thumb_x + 11.f) - track_x));
        r.push_quad(Rect{track_x, pill_top, fill_w, track_h}, tk.accent, 11.f);
        for (int i = 0; i < kEffortLevelCount; ++i) {
            const float tx = travel_x0 +
                             (static_cast<float>(i) / static_cast<float>(kEffortLevelCount - 1)) * travel_w;
            r.push_quad(Rect{tx - 2.f, track_y - 2.f, 4.f, 4.f},
                        i <= fill_idx ? Color::hex(0xffffff, 0.45f) : tk.text_tertiary.with_alpha(0.65f),
                        2.f);
        }
        r.push_quad(Rect{thumb_x - thumb_r, track_y - thumb_r, thumb_d, thumb_d},
                    Color::hex(0xffffff), thumb_r, 1.f, Color::hex(0x000000, 0.25f), 4.f);
        ctx.add_hit(Rect{track_x, pill_top - 4.f, track_w, track_h + 8.f}, HitKind::EffortSliderTrack, 0, "");
    }
    y += kFooterH;
    r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
    y += 1.f;

    // --- Orchestration switch ------------------------------------------------
    {
        const bool can = st.cfg.can_orchestrate(cur_backend);
        const Rect row{pop.x + 6.f, y + 3.f, pop.w - 12.f, kOrchestrationH - 6.f};
        if (can && row.contains(ctx.mouse)) r.push_quad(row, tk.list_hover, 7.f);
        const float text_w = row.w - 60.f;
        r.push_clipped_text(tr(st, "Orchestration", "オーケストレーション"),
                            Rect{row.x + 8.f, row.y + 4.f, text_w, 16.f}, metrics::TEXT_UI_XS,
                            can ? tk.text_secondary : tk.text_tertiary, FontStyle::UiMedium, true);
        r.push_clipped_text(can ? tr(st, "Main plans and reviews, subagents do the work",
                                     "メインが計画と確認、サブエージェントが作業")
                                : tr(st, "This agent cannot start subagents",
                                     "このエージェントはサブエージェントを呼べません"),
                            Rect{row.x + 8.f, row.y + 21.f, text_w, 16.f}, metrics::TEXT_UI_XS,
                            tk.text_tertiary, FontStyle::Ui, true);
        const Rect sw{row.right() - 40.f, row.y + (row.h - 18.f) * 0.5f, 32.f, 18.f};
        const float on = r.animate_value(0x04C4E57Aull, orchestrate ? 1.f : 0.f, 18.f);
        r.push_quad(sw, Color::mix(tk.border_heavy, tk.accent, on).mul_alpha(can ? 1.f : 0.5f), 9.f);
        r.push_quad(Rect{sw.x + 2.f + 14.f * on, sw.y + 2.f, 14.f, 14.f},
                    Color::hex(0xffffff, can ? 1.f : 0.6f), 7.f);
        if (can) ctx.add_hit(row, HitKind::OrchestrationToggle);
    }
    y += kOrchestrationH;
    r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
    y += 1.f;

    // --- Auto-compact row ----------------------------------------------------
    {
        std::string active_h = cur_backend;
        if (active_h.empty() || active_h == "native") {
            const std::string prov = model_provider(cur_model);
            if (!prov.empty()) active_h = prov;
        }
        const HarnessSettings hs = st.cfg.effective_harness(active_h);
        const std::string val = !hs.compaction_enabled
                                    ? std::string(tr(st, "Off", "オフ"))
                                    : (hs.auto_compact_mode || hs.compact_at == 0
                                           ? (is_ja(st) ? "自動 (" + Config::harness_display_name(active_h) + ")"
                                                        : "Auto (" + Config::harness_display_name(active_h) + ")")
                                           : std::to_string(hs.compact_at / 1000) + "K");
        Rect ac_row{pop.x + 6.f, y + 3.f, pop.w - 12.f, kAutoCompactH - 6.f};
        const float cy = ac_row.y + ac_row.h * 0.5f;
        draw_text(r, tr(st, "Auto-compact", "自動圧縮"), ac_row.x + 8.f,
                  cy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::UiMedium);
        const float vw = text_width(r, val, metrics::TEXT_UI_XS, FontStyle::Ui);
        const float chev_x = ac_row.right() - 16.f;
        r.draw_icon(IconId::ChevronRightSm, Rect{chev_x, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
        draw_text(r, val, chev_x - 6.f - vw,
                  cy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
        ctx.add_hit(ac_row, HitKind::AutoCompactToggle, 0, active_h);
    }
    y += kAutoCompactH;

    // --- Fan-out bar (only visible while Shift is held or models selected) ---
    if (show_fanout) {
        r.push_quad(Rect{pop.x, y, pop.w, 1.f}, tk.border);
        y += 1.f;
        const size_t n = mp.fanout_selected.size();
        const float cy = y + kFanoutH * 0.5f;
        const float fsize = metrics::TEXT_UI_XS;
        float right = pop.right() - 10.f;

        const std::string pill_label = n >= 2 ? "Fan out " + std::to_string(n) : "Fan out";
        const float pill_h = 22.f;
        const float pill_w = text_width(r, pill_label, fsize, FontStyle::UiMedium) + 20.f;
        Rect pill{right - pill_w, cy - pill_h * 0.5f, pill_w, pill_h};
        if (n >= 2) {
            r.push_quad(pill, Color::mix(tk.accent, tk.popover_bg, 0.25f), pill_h * 0.5f, 1.f,
                        tk.accent.with_alpha(0.8f));
        } else {
            r.push_quad(pill, Color{}, pill_h * 0.5f, 1.f, tk.border);
        }
        const float tw = text_width(r, pill_label, fsize, FontStyle::UiMedium);
        draw_text(r, pill_label, pill.x + (pill_w - tw) * 0.5f,
                  pill.y + (pill_h - nat_line_h(r, fsize, FontStyle::UiMedium)) * 0.5f, fsize,
                  n >= 2 ? tk.foreground : tk.text_tertiary, FontStyle::UiMedium);
        ctx.add_hit(pill, HitKind::ModelSelect, static_cast<uint32_t>(mp.active),
                    kFanoutLaunchPayload);
        right = pill.x - 10.f;

        if (n > 0) {
            const std::string clear_label = tr(st, "Clear", "クリア");
            const float cw = text_width(r, clear_label, fsize) + 12.f;
            Rect clear{right - cw, cy - pill_h * 0.5f, cw, pill_h};
            draw_text(r, clear_label, clear.x + 6.f,
                      clear.y + (pill_h - nat_line_h(r, fsize)) * 0.5f, fsize, tk.text_tertiary);
            ctx.add_hit(clear, HitKind::ModelSelect, static_cast<uint32_t>(mp.active),
                        kFanoutClearPayload);
            right = clear.x - 8.f;
        }

        std::string hint;
        if (n == 0) hint = tr(st, "Shift-click models to fan out", "Shift+クリックで複数モデル比較");
        else if (n == 1) hint = tr(st, "1 selected - shift-click one more", "1件選択中 - もう1つ選択");
        else hint = std::to_string(n) + (is_ja(st) ? "件選択 - Cmd+Enterで実行" : " selected - Cmd+Enter launches");
        r.push_clipped_text(hint,
                            Rect{pop.x + 14.f, y, std::max(0.f, right - (pop.x + 14.f)), kFanoutH},
                            fsize, (shift_now || n >= 2) ? tk.accent : tk.text_tertiary,
                            FontStyle::Ui, true);
    }
}

bool model_picker_handle_key(ChatCtx& ctx, const InputEvent& ev) {
    ModelPickerState& mp = ctx.model_picker;
    if (ev.key == KeyCode::Char && ev.mods.cmd && ev.codepoint >= '1' && ev.codepoint <= '9') {
        pick_row(ctx, ev.codepoint - '1', ev.mods.shift);
        return true;
    }
    // Cmd+Enter (Shift optional): launch the fan-out run for the shift-click
    // selection. While the picker is open this combo reaches no other handler.
    if (ev.key == KeyCode::Enter && ev.mods.cmd && !ev.mods.ctrl) {
        picker_launch_fanout(ctx);
        return true;
    }
    if (ev.mods.cmd || ev.mods.ctrl) return false;  // app shortcuts still work

    auto cycle_tab = [&](int dir) {
        const size_t n = mp.tab_ids.size();
        if (n == 0) return;
        size_t i = 0;
        while (i < n && mp.tab_ids[i] != mp.tab) ++i;
        select_tab(mp, mp.tab_ids[static_cast<size_t>(static_cast<int>(i + n) + dir) % n]);
    };
    switch (ev.key) {
        case KeyCode::Escape:
            if (!mp.marked.empty()) {
                mp.marked.clear();
                break;
            }
            ctx.state.model_picker_open = false;
            ctx.model_picker.handoff_on_select = false;
            mp.marked.clear();
            break;
        case KeyCode::Enter:
            // Shift+Enter toggles the highlighted row into the fan-out
            // selection (keyboard equivalent of shift-click); plain Enter
            // switches the active model as before.
            pick_row(ctx, mp.active, ev.mods.shift);
            break;
        case KeyCode::Up:
            if (mp.active > 0) --mp.active;
            mp.reveal_active = true;
            break;
        case KeyCode::Down:
            if (mp.active + 1 < mp.row_payloads.size()) ++mp.active;
            mp.reveal_active = true;
            break;
        case KeyCode::Tab:
            cycle_tab(ev.mods.shift ? -1 : 1);
            break;
        case KeyCode::Left:
            cycle_tab(-1);
            break;
        case KeyCode::Right:
            cycle_tab(1);
            break;
        case KeyCode::Backspace:
            mp.query.erase(utf8_prev(mp.query, mp.query.size()));
            mp.active = 0;
            mp.scroll = 0.f;
            break;
        default:
            break;  // printable keys arrive as TextInput
    }
    return true;
}

void model_picker_handle_text(ChatCtx& ctx, const InputEvent& ev) {
    ModelPickerState& mp = ctx.model_picker;
    if (ev.type == InputEvent::Type::ImeMarkedText) {
        mp.marked = ev.text;
        return;
    }
    if (ev.type == InputEvent::Type::ImeUnmark) {
        if (!mp.marked.empty()) {
            mp.query += mp.marked;
            mp.marked.clear();
            mp.active = 0;
            mp.scroll = 0.f;
        }
        return;
    }
    if (ev.type != InputEvent::Type::TextInput) return;
    mp.marked.clear();
    mp.query += ev.text;
    mp.active = 0;
    mp.scroll = 0.f;
}

void model_picker_select_tab(ChatCtx& ctx, const std::string& id) {
    select_tab(ctx.model_picker, id);
}

void render_mode_menu(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    const AppState& st = ctx.state;
    const float appear = appear_progress(r, ctx.mode_menu_appear, 0x0A11CE05ull, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    struct ModeCard {
        PermissionMode mode;
        const char* title_en;
        const char* title_ja;
        const char* desc_en;
        const char* desc_ja;
    };
    static const ModeCard kCards[] = {
        {PermissionMode::Ask, "Ask for approval", "承認を求める",
         "Prompt before editing files or running commands.",
         "ファイル編集やコマンド実行前に確認します。"},
        {PermissionMode::AutoApprove, "Approve for me", "自動で判断して承認",
         "Auto-approve routine edits and safe commands; ask on risky ops.",
         "通常の編集と安全なコマンドは自動承認し、危険な操作のみ確認。"},
        {PermissionMode::Full, "Full access", "フルアクセス",
         "Run all tools without confirmation prompts.",
         "確認なしで全てのツールを実行します。"},
    };
    static const PermissionMode kCompact[] = {PermissionMode::Plan, PermissionMode::ReadOnly};
    const PermissionMode cur = current_mode(ctx);

    const float w = 310.f;
    const float card_h = 52.f;
    const float compact_h = 34.f;
    const float h = 2.f * kPad + 3.f * card_h + 1.f + 4.f + compact_h;
    float x = ctx.mode_button_rect.x;
    if (x + w > bounds.x + bounds.w - 8.f) x = bounds.x + bounds.w - 8.f - w;
    if (x < bounds.x + 8.f) x = bounds.x + 8.f;
    const float bottom = ctx.tray_rect.y - 8.f;
    Rect pop{x, bottom - h, w, h};
    ctx.mode_menu_rect = pop;

    r.push_popover(pop, 12.f, 16.f);
    float ry = pop.y + kPad;
    for (size_t i = 0; i < 3; ++i) {
        Rect row{pop.x + 6.f, ry, w - 12.f, card_h - 4.f};
        const bool sel = (kCards[i].mode == cur);
        if (sel) r.push_quad(row, tk.list_active, 8.f, 1.f, mode_color(tk, cur).with_alpha(0.35f));
        Color col = mode_color(tk, kCards[i].mode);
        r.draw_icon(IconId::Shield, Rect{row.x + 10.f, row.y + 10.f, 14.f, 14.f}, col);
        const char* title = tr(st, kCards[i].title_en, kCards[i].title_ja);
        const char* desc = tr(st, kCards[i].desc_en, kCards[i].desc_ja);
        draw_text(r, title, row.x + 31.f, row.y + 7.f, metrics::TEXT_UI_SM,
                  sel ? tk.foreground : tk.text_secondary, FontStyle::UiSemiBold);
        r.push_clipped_text(desc, Rect{row.x + 31.f, row.y + 24.f, row.w - 58.f, 18.f},
                            metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);
        if (sel) {
            r.draw_icon(IconId::Check, Rect{row.right() - 22.f, row.y + (row.h - 12.f) * 0.5f, 12.f, 12.f},
                        tk.success);
        }
        ctx.add_hit(row, HitKind::ModeSelect, static_cast<uint32_t>(i));
        ry += card_h;
    }
    r.push_quad(Rect{pop.x + 10.f, ry, w - 20.f, 1.f}, tk.border);
    ry += 5.f;
    const float pw = (w - 12.f - 6.f) * 0.5f;
    for (size_t j = 0; j < 2; ++j) {
        const PermissionMode pm = kCompact[j];
        const bool sel = (pm == cur);
        Rect pill{pop.x + 6.f + static_cast<float>(j) * (pw + 6.f), ry, pw, compact_h - 4.f};
        r.push_quad(pill, sel ? tk.list_active : tk.foreground.with_alpha(0.04f), 7.f,
                    sel ? 1.f : 0.f, sel ? mode_color(tk, pm).with_alpha(0.5f) : Color{});
        const float cy = pill.y + pill.h * 0.5f;
        const char* lbl = mode_label(st, pm);
        const float lw = text_width(r, lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium);
        draw_text(r, lbl, pill.x + (pill.w - lw) * 0.5f,
                  cy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium) * 0.5f,
                  metrics::TEXT_UI_XS, sel ? tk.foreground : tk.text_secondary, FontStyle::UiMedium);
        ctx.add_hit(pill, HitKind::ModeSelect, static_cast<uint32_t>(3 + j));
    }
}

}  // namespace greencode::ui::chat
