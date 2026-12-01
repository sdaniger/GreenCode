//! Search and category views of native settings editable in OMP's `/settings` panel.
use super::*;
use greencode_core::config::settings::{self, Native, UiSetting};
use std::collections::{HashMap, HashSet};

/// Area names, in `settings::UI_TABS` order.
const RUNTIME_CATEGORIES: [&str; 10] = [
    "ターミナルの表示", "モデル", "操作", "会話履歴", "記憶", "ファイル", "シェル", "ツール", "タスク", "プロバイダ",
];

// shortcut: cap search results until the settings list is virtualized.
const SEARCH_LIMIT: usize = 80;

/// Native keys the GUI also keeps in `ui.json` (quick toggles elsewhere on the settings screen), with that field.
/// A `config.toml` edit drops the override so the edit takes effect.
const UI_OVERRIDES: [(&str, &str); 6] = [
    ("model", "model"),
    ("effort", "effort"),
    ("learning.auto", "learning_auto"),
    ("ext_off", "ext_off"),
    ("compaction_enabled", "compaction"),
    ("compaction", "compaction"),
];

pub(super) struct Advanced {
    filter: Entity<InputState>,
    pub(super) value: Entity<InputState>,
    _subs: [Subscription; 2],
    /// Loaded when the tab opens and after each edit, not on every frame.
    rows: HashMap<&'static str, settings::Row>,
    pub(super) key: Option<String>,
    /// Latest load/save result: (ok, message).
    pub(super) outcome: Option<(bool, String)>,
    catalog: Vec<UiSetting>,
    pub(super) runtime_category: usize,
    /// Catalog choices that the native key accepts, by native key; computed with `rows`.
    pub(super) choices: HashMap<&'static str, Vec<&'static str>>,
}

impl Advanced {
    pub(super) fn new(window: &mut Window, cx: &mut Context<Workspace>) -> Self {
        let filter = cx.new(|cx| InputState::new(window, cx).placeholder("設定を検索（例: 記号セット、symbolPreset）"));
        let value = cx.new(|cx| InputState::new(window, cx).placeholder("値（TOML: true / 12 / \"text\" / [\"a\", \"b\"]）"));
        let sub = cx.subscribe_in(&value, window, |this, _, ev: &InputEvent, window, cx| {
            if matches!(ev, InputEvent::PressEnter { .. }) {
                this.run(Act::SettingSave, window, cx);
            }
        });
        let filter_sub = cx.subscribe_in(&filter, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                this.settings_scroll.set_offset(point(px(0.), px(0.)));
                cx.notify();
            }
        });
        Self {
            filter,
            value,
            _subs: [sub, filter_sub],
            rows: HashMap::new(),
            key: None,
            outcome: None,
            catalog: settings::ui_settings(),
            runtime_category: 0,
            choices: HashMap::new(),
        }
    }

    fn entries<'a>(
        &'a self,
        tab: Option<&'static str>,
        query: &'a str,
    ) -> impl Iterator<Item = (usize, &'a UiSetting, Native)> + 'a {
        let query = query.as_bytes();
        let contains = move |text: &str| {
            text.as_bytes()
                .windows(query.len())
                .any(|part| part.eq_ignore_ascii_case(query))
        };
        let mut seen = HashSet::new();
        self.catalog.iter().enumerate().filter_map(move |(i, s)| {
            if tab.is_some_and(|tab| s.tab != tab) {
                return None;
            }
            let native = s.native?;
            let key = match native {
                Native::Key(key) | Native::Tool(key) => key,
            };
            if !query.is_empty() && ![s.label, s.key, key].into_iter().any(contains) {
                return None;
            }
            // Multiple OMP entries can target the same native setting.
            (tab.is_some() || seen.insert(key)).then_some((i, s, native))
        })
    }
}

/// The text a value is edited as: strings bare (as `config set` takes them), the rest as TOML.
fn edit_text(v: &Value) -> String {
    match v {
        Value::Null => String::new(),
        Value::String(s) => s.clone(),
        Value::Object(o) => {
            let fields: Vec<_> = o.iter().map(|(k, v)| format!("{} = {}", Value::String(k.clone()), toml_value(v))).collect();
            format!("{{ {} }}", fields.join(", "))
        }
        other => toml_value(other),
    }
}

/// JSON scalars and arrays are already TOML; nested tables need TOML inline syntax.
fn toml_value(v: &Value) -> String {
    match v {
        Value::Object(_) => edit_text(v),
        Value::Array(a) => format!("[{}]", a.iter().map(toml_value).collect::<Vec<_>>().join(", ")),
        other => other.to_string(),
    }
}

/// Applies the `ui.json` fields that override `config.toml` (see `UI_OVERRIDES`), except `mode`.
pub(super) fn apply_ui(cfg: &mut greencode_core::config::Config, ui: &Value) {
    if let Some(effort) = ui["effort"].as_str() {
        cfg.effort = Some(effort.into());
    }
    if let Some(model) = ui["model"].as_str() {
        cfg.model = model.into();
    }
    if let Some(auto) = ui["learning_auto"].as_bool() {
        cfg.learning.auto = auto;
    }
    if let Some(off) = ui["ext_off"].as_array() {
        cfg.ext_off = off.iter().filter_map(Value::as_str).map(String::from).collect();
    }
    match ui["compaction"].as_str() {
        Some("off") => cfg.compaction_enabled = false,
        Some(method @ ("summary" | "snap")) => {
            cfg.compaction_enabled = true;
            cfg.compaction = method.into();
        }
        _ => {}
    }
}

impl Workspace {
    pub(super) fn advanced_load(&mut self) {
        self.advanced.rows = match settings::rows(self.advanced.catalog.iter().filter_map(|s| match s.native {
            Some(Native::Key(key)) => Some(key),
            _ => None,
        })) {
            Ok(rows) => rows,
            Err(e) => {
                self.advanced.outcome = Some((false, format!("設定を読み込めません: {e:#}")));
                HashMap::new()
            }
        };
        if self.advanced.choices.is_empty() {
            for s in &self.advanced.catalog {
                let Some(Native::Key(key)) = s.native else { continue };
                let valid: Vec<_> = s.values.iter().copied().filter(|v| settings::set_text("", key, &[v.to_string()]).is_ok()).collect();
                if !valid.is_empty() {
                    self.advanced.choices.insert(key, valid);
                }
            }
        }
    }

    pub(super) fn advanced_pick(&mut self, key: String, window: &mut Window, cx: &mut Context<Self>) {
        let Some(row) = self.advanced.rows.get(key.as_str()) else { return };
        let text = edit_text(&row.value);
        self.advanced.value.update(cx, |s, cx| {
            s.set_value(text, window, cx);
            s.focus(window, cx);
        });
        self.advanced.key = Some(key);
        self.advanced.outcome = None;
    }

    /// Writes (or with `reset`, removes) the picked key in the global config, then reloads it.
    pub(super) fn advanced_save(&mut self, reset: bool, window: &mut Window, cx: &mut Context<Self>) {
        let Some(key) = self.advanced.key.clone() else { return };
        let value = (!reset).then(|| self.advanced.value.read(cx).value().to_string());
        if self.advanced_write(&key, value) {
            // Show the value now in effect (the default after a reset).
            let outcome = self.advanced.outcome.take();
            self.advanced_pick(key, window, cx);
            self.advanced.outcome = outcome;
        }
    }

    /// Sets `key` in the global config (`None` removes it), reloads the config and reports the outcome.
    pub(super) fn advanced_write(&mut self, key: &str, value: Option<String>) -> bool {
        let values = value.map(|v| [v]);
        let result = settings::edit_global(key, values.as_ref().map(|v| &v[..]));
        let ok = result.is_ok();
        self.advanced.outcome = Some(match result {
            Ok(_) => {
                if let Some((_, field)) = UI_OVERRIDES.iter().find(|(k, _)| *k == key) {
                    if self.ui.as_object_mut().and_then(|o| o.remove(*field)).is_some() {
                        self.save_ui();
                    }
                }
                self.reload_config();
                self.advanced_load();
                (true, if values.is_none() { format!("{key} を既定に戻しました") } else { format!("{key} を保存しました") })
            }
            Err(e) => (false, format!("{e:#}")),
        });
        ok
    }

    /// Turns a native tool on or off: `ext` tools as the ツール tab does, the rest through the `tools` allowlist.
    pub(super) fn advanced_tool(&mut self, name: &'static str, on: bool, window: &mut Window, cx: &mut Context<Self>) {
        if greencode_core::tools::ext::NAMES.contains(&name) {
            if self.cfg.ext_off.iter().any(|o| o == name) == on {
                self.run(Act::ToggleExt(name), window, cx);
            }
            return;
        }
        let tools = greencode_core::tools::toggle_tool(&self.cfg.tools, name, on);
        self.advanced_write("tools", (!tools.is_empty()).then(|| toml_value(&json!(tools))));
    }

    fn tool_is_on(&self, name: &str) -> bool {
        if greencode_core::tools::ext::NAMES.contains(&name) {
            !self.cfg.ext_off.iter().any(|o| o == name)
        } else {
            greencode_core::tools::tool_on(&self.cfg.tools, name)
        }
    }

    pub(super) fn config_settings_section(
        &self,
        mut col: SettingsPage,
        search: bool,
        pal: Pal,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> SettingsPage {
        let adv = &self.advanced;
        let button = |id, label, act: Act, cx: &mut Context<Self>| {
            control_button(id, label, pal)
                .border_1()
                .border_color(pal.line)
                .bg(pal.panel)
                .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| this.run(act.clone(), window, cx)))
        };
        let query = search.then(|| adv.filter.read(cx).value());
        let tab = if search {
            col = col.child(Input::new(&adv.filter));
            None
        } else {
            let category = adv.runtime_category;
            col = col.child(settings_row(
                "分類".into(),
                "ターミナルの表示、会話履歴、シェルなどの動作を設定します。",
                settings_select(
                    "runtime-category",
                    "分類",
                    RUNTIME_CATEGORIES[category],
                    RUNTIME_CATEGORIES.iter().enumerate().map(|(i, &label)| (label, vec![Act::RuntimeCategory(i)])).collect(),
                    pal,
                    window,
                    cx,
                ),
                pal,
            ));
            Some(settings::UI_TABS[category])
        };
        col = col.children(adv.outcome.as_ref().map(|(ok, text)| {
            div().text_xs().text_color(if *ok { pal.muted } else { gpui_kit::red() }).child(text.clone())
        }));
        let mut group = ("", "");
        let mut shown = 0;
        for (i, s, native) in adv.entries(tab, query.as_ref().map_or("", |q| q.trim())) {
            if search && shown == SEARCH_LIMIT {
                col = col.child(div().text_sm().text_color(pal.muted).child("検索条件を追加するとさらに絞り込めます。"));
                break;
            }
            let mut controls = div().flex().flex_wrap().gap_2().items_center();
            let mut editing = false;
            let toggle = |on: bool, act: Act, cx: &mut Context<Self>| {
                let click = cx.listener(move |this, _: &ClickEvent, window, cx| this.run(act.clone(), window, cx));
                switch(("runtime-switch", i), s.label, on, pal).on_change(move |_, event, window, cx| click(event, window, cx))
            };
            match native {
                Native::Tool(name) => {
                    let on = self.tool_is_on(name);
                    controls = controls.child(toggle(on, Act::RuntimeTool(name, !on), cx));
                }
                Native::Key(key) => {
                    let Some(row) = adv.rows.get(key) else { continue };
                    let value = &row.value;
                    if let Value::Bool(on) = value {
                        controls = controls.child(toggle(*on, Act::SettingWrite(key.into(), Some((!on).to_string())), cx));
                    } else if let Some(choices) = adv.choices.get(key) {
                        controls = controls.child(settings_select(
                            ("runtime-select", i),
                            s.label,
                            &edit_text(value),
                            choices.iter().map(|&v| (v, vec![Act::SettingWrite(key.into(), Some(v.into()))])).collect(),
                            pal,
                            window,
                            cx,
                        ));
                    } else {
                        editing = adv.key.as_deref() == Some(key);
                        controls = controls
                            .child(div().max_w(px(180.)).truncate().text_xs().text_color(pal.muted).child(edit_text(value)))
                            .child(button(("runtime-edit", i), "編集…", Act::SettingPick(key.into()), cx));
                    }
                    if row.set && !editing {
                        controls = controls.child(button(("runtime-reset", i), "既定に戻す", Act::SettingWrite(key.into(), None), cx));
                    }
                }
            }
            shown += 1;
            if (s.tab, s.group) != group {
                group = (s.tab, s.group);
                col = col.section(s.group);
            }
            col = col.child(
                div().flex().flex_col().gap_2()
                    .child(settings_row(s.label.into(), s.description, controls, pal))
                    .when(editing, |d| {
                        d.child(
                            div()
                                .flex()
                                .gap_2()
                                .items_center()
                                .child(div().flex_1().min_w_0().child(Input::new(&adv.value)))
                                .child(button(("runtime-save", i), "保存", Act::SettingSave, cx))
                                .child(button(("runtime-reset-edit", i), "既定に戻す", Act::SettingReset, cx)),
                        )
                    }),
            );
        }
        if search && shown == 0 {
            col = col.child(div().text_sm().text_color(pal.muted).child("該当する設定はありません。"));
        }
        col
    }
}

#[cfg(test)]
mod tests {
    use crate::workspace::tests::open;
    use gpui_kit::TestAppContext;

    #[gpui_kit::test]
    async fn advanced_settings_search_matches_editable_settings(cx: &mut TestAppContext) {
        let (ws, cx) = open(cx);
        ws.read_with(cx, |ws, _| {
            let keys = |query| ws.advanced.entries(None, query).map(|(_, s, _)| s.key).collect::<Vec<_>>();
            for query in ["記号セット", "SYMBOLPRESET", "tui.symbol_preset"] {
                assert_eq!(keys(query), ["symbolPreset"]);
            }
            assert!(keys("retry.max_delay_ms").is_empty());
        });
    }

    #[test]
    fn edit_text_round_trips_through_toml() {
        let v = serde_json::json!({"a b": [1, {"x": "y"}], "on": true});
        assert_eq!(super::edit_text(&v), r#"{ "a b" = [1, { "x" = "y" }], "on" = true }"#);
        assert_eq!(super::edit_text(&serde_json::json!("plain")), "plain");
        assert_eq!(super::edit_text(&serde_json::Value::Null), "");
    }
}
