//! Orchestration settings: sub-agent roles, per-role backend/model routing, model roles, and delegation controls.
use super::*;
use greencode_core::config::advisor::Auto;
use greencode_core::subagents::{self, AgentDef, Eager, PerCallModel};

pub(super) const ORCHESTRATION_SETTINGS: &str = "オーケストレーション";

const AGENT_MODEL_PREFIX: &str = "ロールモデル[";
const AGENT_BACKEND_PREFIX: &str = "ロールバックエンド[";
const MODEL_ROLE_PREFIX: &str = "モデルロール[";
const EFFORT_DEFAULT: &str = "effort: 既定";
const EFFORTS: &[&str] = &["minimal", "low", "medium", "high", "xhigh", "max"];

/// Built-in model roles used across GreenCode (`[model_roles]` in `config.toml`).
pub(super) const MODEL_ROLES: &[(&str, &str, &str)] = &[
    ("task", "サブエージェント既定 (task)", "個別指定のないサブエージェントが使う既定モデル"),
    ("advisor", "Advisor (advisor)", "相談ツールや自動レビューに使うモデル"),
    ("plan", "計画 (plan)", "計画・設計フェーズで使うモデル"),
    ("smol", "軽量・高速 (smol)", "タイトル生成・要約など軽い処理に使うモデル"),
    ("slow", "高精度 (slow)", "深い推論や複雑な実装に使うモデル"),
    ("judge", "判定 (judge)", "自動並列化や品質判定に使うモデル"),
    ("vision", "画像認識 (vision)", "画像の解析に使うモデル"),
    ("learning", "自動学習 (learning)", "会話からの知見抽出に使うモデル"),
];

pub(super) fn agent_model_palette_label(role: &str) -> String {
    format!("{AGENT_MODEL_PREFIX}{role}]")
}

pub(super) fn agent_backend_palette_label(role: &str) -> String {
    format!("{AGENT_BACKEND_PREFIX}{role}]")
}

pub(super) fn model_role_palette_label(role: &str) -> String {
    format!("{MODEL_ROLE_PREFIX}{role}]")
}

fn role_summary(def: &AgentDef) -> String {
    if def.bundled {
        match def.name.as_str() {
            "task" => return "汎用ワーカー（全ツール利用可・既定ロール）".into(),
            "scout" => return "コードベース調査（読み取り専用）".into(),
            "reviewer" => return "コードレビュー（読み取り専用・git確認可）".into(),
            "security" => return "セキュリティ監査（読み取り専用）".into(),
            _ => {}
        }
    }
    def.description.clone()
}

fn eager_label(eager: Eager) -> &'static str {
    match eager {
        Eager::Default => "既定",
        Eager::Preferred => "優先",
        Eager::Always => "常時",
    }
}

fn auto_label(auto: Auto) -> &'static str {
    match auto {
        Auto::Off => "オフ",
        Auto::Suggest => "提案",
        Auto::On => "オン",
    }
}

fn per_call_label(mode: PerCallModel) -> &'static str {
    match mode {
        PerCallModel::On => "オン",
        PerCallModel::Eval => "評価のみ",
        PerCallModel::Off => "オフ",
    }
}

fn toml_string_array(items: &[String]) -> String {
    let encoded: Vec<String> = items
        .iter()
        .map(|s| serde_json::Value::String(s.clone()).to_string())
        .collect();
    format!("[{}]", encoded.join(", "))
}

impl Workspace {
    /// Available backends for sub-agent role routing (`native` plus policy-allowed external harnesses).
    fn orchestration_backends(&self) -> Vec<String> {
        let mut list = vec!["native".to_string()];
        for b in &self.cfg.backends {
            if self.cfg.policy.as_ref().is_some_and(|p| !p.backend_allowed(&b.name)) {
                continue;
            }
            if !list.iter().any(|existing| existing == &b.name) {
                list.push(b.name.clone());
            }
        }
        list
    }

    pub(super) fn toggle_agent_enabled(&mut self, name: &str, enable: bool) {
        let mut disabled = self.cfg.task.disabled_agents.clone();
        if enable {
            disabled.retain(|a| a != name);
        } else if !disabled.iter().any(|a| a == name) {
            disabled.push(name.to_string());
        }
        let value = (!disabled.is_empty()).then(|| toml_string_array(&disabled));
        self.advanced_write("task.disabled_agents", value);
    }

    pub(super) fn set_agent_backend(&mut self, role: &str, backend: Option<String>) {
        // Switching back to native (or auto) while an external non-`provider/model` id is set
        // would fail native model validation, so clear incompatible model overrides first.
        let switching_to_native = backend.as_deref().is_none_or(|b| b == "native");
        if switching_to_native {
            if let Some(current_model) = self.cfg.task.agent_model_overrides.get(role) {
                if subagents::model_spec(current_model).is_err() {
                    let model_key = format!("task.agent_model_overrides.{role}");
                    self.advanced_write(&model_key, None);
                }
            }
        }
        let key = format!("task.agent_backend_overrides.{role}");
        self.advanced_write(&key, backend);
    }

    fn agent_model_fallback_label(&self, def: &AgentDef, backend: Option<&str>) -> String {
        if let Some(model) = &def.model {
            return format!("定義: {model}");
        }
        if backend.is_some_and(|b| b != "native") {
            return "バックエンド既定".into();
        }
        if let Some(model) = &self.cfg.subagent_model {
            return format!("既定: {model}");
        }
        self.subagent_model_fallback()
    }

    pub(super) fn orchestration_palette_acts(
        &self,
        label: &str,
        query: &str,
    ) -> Option<Vec<(String, Act)>> {
        if let Some(role) = label
            .strip_prefix(AGENT_MODEL_PREFIX)
            .and_then(|s| s.strip_suffix(']'))
        {
            let def = subagents::find(&self.thread().meta.cwd, role);
            let backend = self.cfg.task.agent_backend_overrides.get(role).map(String::as_str);
            let current = self.cfg.task.agent_model_overrides.get(role).map(String::as_str);
            let fallback = def
                .as_ref()
                .map(|d| self.agent_model_fallback_label(d, backend))
                .unwrap_or_else(|| self.subagent_model_fallback());
            let key = format!("task.agent_model_overrides.{role}");
            let mut models = match backend {
                Some(b) if b != "native" => self.models_for_backend(b),
                _ => self.models(),
            };
            if let Some(model) = current.filter(|m| !models.iter().any(|x| x == m)) {
                models.insert(0, model.to_string());
            }
            let row = |display: &str, value: Option<&str>| {
                let selected = if current == value { "（選択中）" } else { "" };
                let title = format!("{label}: {display}{selected}");
                title.to_lowercase().contains(query).then(|| {
                    (title, Act::SettingWrite(key.clone(), value.map(str::to_owned)))
                })
            };
            return Some(
                row(&format!("既定（{fallback}）"), None)
                    .into_iter()
                    .chain(models.iter().filter_map(|m| row(m, Some(m))))
                    .take(16)
                    .collect(),
            );
        }
        if let Some(role) = label
            .strip_prefix(AGENT_BACKEND_PREFIX)
            .and_then(|s| s.strip_suffix(']'))
        {
            let current = self.cfg.task.agent_backend_overrides.get(role).map(String::as_str);
            let backends = self.orchestration_backends();
            let row = |display: &str, value: Option<&str>| {
                let selected = if current == value { "（選択中）" } else { "" };
                let title = format!("{label}: {display}{selected}");
                title.to_lowercase().contains(query).then(|| {
                    (title, Act::SetAgentBackend(role.to_string(), value.map(str::to_owned)))
                })
            };
            return Some(
                row("自動（親と同じ）", None)
                    .into_iter()
                    .chain(backends.iter().filter_map(|b| row(b, Some(b))))
                    .take(16)
                    .collect(),
            );
        }
        if let Some(role) = label
            .strip_prefix(MODEL_ROLE_PREFIX)
            .and_then(|s| s.strip_suffix(']'))
        {
            let current = self.cfg.model_roles.get(role).map(String::as_str);
            let key = format!("model_roles.{role}");
            let mut models = self.models();
            if let Some(model) = current.filter(|m| !models.iter().any(|x| x == m)) {
                models.insert(0, model.to_string());
            }
            let row = |display: &str, value: Option<&str>| {
                let selected = if current == value { "（選択中）" } else { "" };
                let title = format!("{label}: {display}{selected}");
                title.to_lowercase().contains(query).then(|| {
                    (title, Act::SettingWrite(key.clone(), value.map(str::to_owned)))
                })
            };
            return Some(
                row("未設定（既定モデルを使用）", None)
                    .into_iter()
                    .chain(models.iter().filter_map(|m| row(m, Some(m))))
                    .take(16)
                    .collect(),
            );
        }
        None
    }

    pub(super) fn orchestration_settings_section(
        &self,
        mut col: SettingsPage,
        pal: Pal,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> SettingsPage {
        let task = &self.cfg.task;
        let defs = subagents::discover(&self.thread().meta.cwd);

        col = col.section("サブエージェント・ロールとモデル");
        for (i, def) in defs.iter().enumerate() {
            let name = def.name.clone();
            let enabled = task.agent_enabled(&name);
            let backend_override = task.agent_backend_overrides.get(&name).cloned();
            let backend_label = backend_override
                .clone()
                .unwrap_or_else(|| "自動（親と同じ）".into());
            let model_label = task
                .agent_model_overrides
                .get(&name)
                .cloned()
                .unwrap_or_else(|| self.agent_model_fallback_label(def, backend_override.as_deref()));
            let badge = if !def.bundled {
                "カスタム"
            } else if subagents::TaskConfig::is_read_only(def) {
                "読み取り専用"
            } else {
                "標準"
            };
            let title = format!("{}  [{}]", name, badge);
            let hint = role_summary(def);

            let toggle_name = name.clone();
            let toggle_click = cx.listener(move |this, _: &ClickEvent, window, cx| {
                this.run(Act::ToggleAgentEnabled(toggle_name.clone(), !enabled), window, cx)
            });
            let backend_name = name.clone();
            let model_name = name.clone();
            let effort_key = format!("task.agent_effort_overrides.{name}");
            let effort_current = task.agent_effort_overrides.get(&name).map_or(EFFORT_DEFAULT, |e| e.as_str());
            let effort_options = std::iter::once((EFFORT_DEFAULT, None))
                .chain(EFFORTS.iter().map(|&e| (e, Some(e))))
                .map(|(label, value)| (label, vec![Act::SettingWrite(effort_key.clone(), value.map(str::to_owned))]))
                .collect();
            let controls = div()
                .flex()
                .flex_wrap()
                .items_center()
                .gap_2()
                .child(
                    control_button(("orch-backend", i), format!("{backend_label} ▾"), pal)
                        .accessibility_label(format!("{name} バックエンド: {backend_label}"))
                        .max_w(px(170.))
                        .truncate()
                        .border_1()
                        .border_color(pal.line)
                        .bg(pal.panel)
                        .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                            this.run(Act::AgentRoleBackendPalette(backend_name.clone()), window, cx)
                        })),
                )
                .child(
                    control_button(("orch-model", i), format!("{model_label} ▾"), pal)
                        .accessibility_label(format!("{name} モデル: {model_label}"))
                        .max_w(px(240.))
                        .truncate()
                        .border_1()
                        .border_color(pal.line)
                        .bg(pal.panel)
                        .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                            this.run(Act::AgentRoleModelPalette(model_name.clone()), window, cx)
                        })),
                )
                // Thinking level only reaches native spawns; external harnesses pick their own.
                .when(backend_override.as_deref().is_none_or(|b| b == "native"), |d| {
                    d.child(settings_select(
                        ("orch-effort", i),
                        &format!("{name} effort"),
                        effort_current,
                        effort_options,
                        pal,
                        window,
                        cx,
                    ))
                })
                .child(
                    switch(("orch-enable", i), format!("{name} を有効にする"), enabled, pal)
                        .on_change(move |_, event, window, cx| toggle_click(event, window, cx)),
                );
            col = col.child(settings_row(title.into(), &hint, controls, pal));
        }
        col = col.child(
            div()
                .px_1()
                .text_xs()
                .text_color(pal.muted)
                .child("カスタムロールは .greencode/agents/<ロール名>.md または ~/.greencode/agents/<ロール名>.md に配置すると自動で一覧に追加されます。"),
        );

        col = col.section("用途別モデルロール");
        let mut listed_roles: HashSet<&str> = HashSet::new();
        for (i, &(role, label, hint)) in MODEL_ROLES.iter().enumerate() {
            listed_roles.insert(role);
            let value = self
                .cfg
                .model_roles
                .get(role)
                .cloned()
                .unwrap_or_else(|| "未設定（既定モデル）".into());
            let role_key = role.to_string();
            let btn = control_button(("orch-mrole", i), format!("{value} ▾"), pal)
                .accessibility_label(format!("{label}: {value}"))
                .max_w(px(280.))
                .truncate()
                .border_1()
                .border_color(pal.line)
                .bg(pal.panel)
                .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                    this.run(Act::ModelRolePalette(role_key.clone()), window, cx)
                }));
            col = col.child(settings_row(label.into(), hint, btn, pal));
        }
        for (extra_i, (role, model)) in self
            .cfg
            .model_roles
            .iter()
            .filter(|(k, _)| !listed_roles.contains(k.as_str()))
            .enumerate()
        {
            let role_key = role.clone();
            let btn = control_button(("orch-mrole-extra", extra_i), format!("{model} ▾"), pal)
                .accessibility_label(format!("{role}: {model}"))
                .max_w(px(280.))
                .truncate()
                .border_1()
                .border_color(pal.line)
                .bg(pal.panel)
                .on_click(cx.listener(move |this, _: &ClickEvent, window, cx| {
                    this.run(Act::ModelRolePalette(role_key.clone()), window, cx)
                }));
            col = col.child(settings_row(
                format!("{role}（カスタムロール）").into(),
                "config.toml で定義されたモデルロール",
                btn,
                pal,
            ));
        }

        let toggle_setting = |id: &'static str, label: &'static str, hint: &'static str, key: &'static str, on: bool, cx: &mut Context<Self>| {
            let click = cx.listener(move |this, _: &ClickEvent, window, cx| {
                this.run(Act::SettingWrite(key.into(), Some((!on).to_string())), window, cx)
            });
            settings_row(
                label.into(),
                hint,
                switch(id, label, on, pal).on_change(move |_, event, window, cx| click(event, window, cx)),
                pal,
            )
        };

        let conc_current = match task.max_concurrency {
            1 => "1",
            2 => "2",
            4 => "4",
            6 => "6",
            8 => "8",
            12 => "12",
            16 => "16",
            _ => "4",
        };
        let depth_current = match task.max_recursion_depth {
            0 => "0（無効）",
            1 => "1",
            2 => "2",
            3 => "3",
            4 => "4",
            _ => "2",
        };

        col = col
            .section("オーケストレーション動作")
            .child(settings_row(
                "委譲の積極性".into(),
                "メインエージェントがサブエージェントへ作業を分割・委譲する方針",
                settings_select(
                    "orch-eager",
                    "委譲の積極性",
                    eager_label(task.eager),
                    vec![
                        ("既定", vec![Act::SettingWrite("task.eager".into(), Some("default".into()))]),
                        ("優先", vec![Act::SettingWrite("task.eager".into(), Some("preferred".into()))]),
                        ("常時", vec![Act::SettingWrite("task.eager".into(), Some("always".into()))]),
                    ],
                    pal,
                    window,
                    cx,
                ),
                pal,
            ))
            .child(settings_row(
                "同時実行数".into(),
                "同時に実行できるサブエージェントの上限数",
                settings_select(
                    "orch-concurrency",
                    "同時実行数",
                    conc_current,
                    ["1", "2", "4", "6", "8", "12", "16"]
                        .into_iter()
                        .map(|n| (n, vec![Act::SettingWrite("task.max_concurrency".into(), Some(n.into()))]))
                        .collect(),
                    pal,
                    window,
                    cx,
                ),
                pal,
            ))
            .child(settings_row(
                "最大ネスト深度".into(),
                "サブエージェントがさらに子エージェントを起動できる階層数（0 で無効）",
                settings_select(
                    "orch-depth",
                    "最大ネスト深度",
                    depth_current,
                    vec![
                        ("0（無効）", vec![Act::SettingWrite("task.max_recursion_depth".into(), Some("0".into()))]),
                        ("1", vec![Act::SettingWrite("task.max_recursion_depth".into(), Some("1".into()))]),
                        ("2", vec![Act::SettingWrite("task.max_recursion_depth".into(), Some("2".into()))]),
                        ("3", vec![Act::SettingWrite("task.max_recursion_depth".into(), Some("3".into()))]),
                        ("4", vec![Act::SettingWrite("task.max_recursion_depth".into(), Some("4".into()))]),
                    ],
                    pal,
                    window,
                    cx,
                ),
                pal,
            ))
            .child(settings_row(
                "自動並列化".into(),
                "judge ロールを使って並列実行可能なタスクを自動判定します",
                settings_select(
                    "orch-auto-parallel",
                    "自動並列化",
                    auto_label(task.auto_parallel),
                    vec![
                        ("オフ", vec![Act::SettingWrite("task.auto_parallel".into(), Some("off".into()))]),
                        ("提案", vec![Act::SettingWrite("task.auto_parallel".into(), Some("suggest".into()))]),
                        ("オン", vec![Act::SettingWrite("task.auto_parallel".into(), Some("on".into()))]),
                    ],
                    pal,
                    window,
                    cx,
                ),
                pal,
            ))
            .child(settings_row(
                "呼び出しごとのモデル・ハーネス指定".into(),
                "サブエージェント起動時にモデルや外部バックエンドを動的に指定できるようにします",
                settings_select(
                    "orch-per-call-model",
                    "呼び出しごとのモデル・ハーネス指定",
                    per_call_label(task.per_call_model),
                    vec![
                        ("オン", vec![Act::SettingWrite("task.per_call_model".into(), Some("on".into()))]),
                        ("評価のみ", vec![Act::SettingWrite("task.per_call_model".into(), Some("eval".into()))]),
                        ("オフ", vec![Act::SettingWrite("task.per_call_model".into(), Some("off".into()))]),
                    ],
                    pal,
                    window,
                    cx,
                ),
                pal,
            ))
            .child(toggle_setting(
                "orch-background",
                "バックグラウンド実行",
                "サブエージェントをバックグラウンドで非同期実行できるようにします",
                "task.background",
                task.background,
                cx,
            ))
            .child(toggle_setting(
                "orch-isolation",
                "Worktree 隔離",
                "サブエージェントごとに独立した git worktree で作業できるようにします",
                "task.isolation.enabled",
                task.isolation.enabled,
                cx,
            ))
            .child(toggle_setting(
                "orch-model-badge",
                "解決済みモデルバッジを表示",
                "サブエージェントのステータス行に実際に使用されたモデルIDを表示します",
                "task.show_resolved_model_badge",
                task.show_resolved_model_badge,
                cx,
            ))
            .children(self.advanced.outcome.as_ref().map(|(ok, message)| {
                div()
                    .text_xs()
                    .text_color(if *ok { pal.muted } else { pal.removed })
                    .child(message.clone())
            }));

        col
    }
}

#[cfg(test)]
mod tests {
    use super::{
        agent_backend_palette_label, agent_model_palette_label, model_role_palette_label,
        ORCHESTRATION_SETTINGS,
    };
    use crate::workspace::{tests::open, Act, SETTINGS_TABS};
    use gpui_kit::TestAppContext;
    use gpui_kit::test::{TestQueryExt, TestWindowExt};
    use greencode_core::subagents::{Effort, Eager};

    #[gpui_kit::test]
    async fn orchestration_settings_route_role_models_backends_and_flags(cx: &mut TestAppContext) {
        let (ws, cx) = open(cx);
        let _home = std::env::temp_dir().join(format!(
            "greencode-orch-ui-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&_home);
        std::fs::create_dir_all(&_home).unwrap();
        let prev = std::env::var_os("GREENCODE_HOME");
        std::env::set_var("GREENCODE_HOME", &_home);

        cx.update(|window, cx| {
            ws.update(cx, |ws, cx| {
                ws.run(Act::SettingsTab(ORCHESTRATION_SETTINGS), window, cx);
                assert_eq!(SETTINGS_TABS[ws.settings_tab].0, ORCHESTRATION_SETTINGS);

                // Assign a native model to the `scout` sub-agent role.
                ws.run(
                    Act::SettingWrite(
                        "task.agent_model_overrides.scout".into(),
                        Some("openai/gpt-5-mini".into()),
                    ),
                    window,
                    cx,
                );
                assert_eq!(
                    ws.cfg.task.agent_model_overrides.get("scout").map(String::as_str),
                    Some("openai/gpt-5-mini")
                );

                // Assign an external backend and external model id to `reviewer`.
                ws.run(
                    Act::SetAgentBackend("reviewer".into(), Some("codex".into())),
                    window,
                    cx,
                );
                ws.run(
                    Act::SettingWrite(
                        "task.agent_model_overrides.reviewer".into(),
                        Some("gpt-5.4".into()),
                    ),
                    window,
                    cx,
                );
                assert_eq!(
                    ws.cfg.task.agent_backend_overrides.get("reviewer").map(String::as_str),
                    Some("codex")
                );
                assert_eq!(
                    ws.cfg.task.agent_model_overrides.get("reviewer").map(String::as_str),
                    Some("gpt-5.4")
                );

                // Switching `reviewer` back to auto clears the incompatible bare model id safely.
                ws.run(Act::SetAgentBackend("reviewer".into(), None), window, cx);
                assert!(!ws.cfg.task.agent_backend_overrides.contains_key("reviewer"));
                assert!(!ws.cfg.task.agent_model_overrides.contains_key("reviewer"));

                // Toggle a role off and back on.
                ws.run(Act::ToggleAgentEnabled("security".into(), false), window, cx);
                assert!(!ws.cfg.task.agent_enabled("security"));
                ws.run(Act::ToggleAgentEnabled("security".into(), true), window, cx);
                assert!(ws.cfg.task.agent_enabled("security"));

                // Set a model role (`judge`) and delegation eagerness.
                ws.run(
                    Act::SettingWrite("model_roles.judge".into(), Some("openai/gpt-5-mini".into())),
                    window,
                    cx,
                );
                ws.run(
                    Act::SettingWrite("task.eager".into(), Some("preferred".into())),
                    window,
                    cx,
                );
                assert_eq!(
                    ws.cfg.model_roles.get("judge").map(String::as_str),
                    Some("openai/gpt-5-mini")
                );
                assert_eq!(ws.cfg.task.eager, Eager::Preferred);

                // Per-role effort writes the enum and clears back to inheritance.
                ws.run(Act::SettingWrite("task.agent_effort_overrides.scout".into(), Some("low".into())), window, cx);
                assert_eq!(ws.cfg.task.agent_effort_overrides.get("scout").copied(), Some(Effort::Low));
                ws.run(Act::SettingWrite("task.agent_effort_overrides.scout".into(), None), window, cx);
                assert!(!ws.cfg.task.agent_effort_overrides.contains_key("scout"));
            });
            // The rendered settings page offers that picker for native roles only.
            window.render_frame(cx);
            assert!(window.try_find_by_label("scout effort").is_some());
            ws.update(cx, |ws, cx| {
                ws.run(Act::SetAgentBackend("scout".into(), Some("codex".into())), window, cx)
            });
            window.render_frame(cx);
            assert!(window.try_find_by_label("scout effort").is_none());
        });

        // Verify palette acts resolve for role model, role backend, and model role.
        ws.read_with(cx, |ws, _| {
            let scout_rows = ws
                .orchestration_palette_acts(&agent_model_palette_label("scout"), "")
                .expect("scout model rows");
            assert!(scout_rows.iter().any(|(t, _)| t.contains("openai/gpt-5-mini")));
            let backend_rows = ws
                .orchestration_palette_acts(&agent_backend_palette_label("reviewer"), "")
                .expect("reviewer backend rows");
            assert!(backend_rows.iter().any(|(t, _)| t.contains("自動（親と同じ）")));
            assert!(backend_rows.iter().any(|(t, _)| t.contains("native")));
            let role_rows = ws
                .orchestration_palette_acts(&model_role_palette_label("judge"), "")
                .expect("judge model role rows");
            assert!(role_rows.iter().any(|(t, _)| t.contains("openai/gpt-5-mini")));
        });

        match prev {
            Some(v) => std::env::set_var("GREENCODE_HOME", v),
            None => std::env::remove_var("GREENCODE_HOME"),
        }
        let _ = std::fs::remove_dir_all(&_home);
    }
}
