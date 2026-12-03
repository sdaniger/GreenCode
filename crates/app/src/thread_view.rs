//! What a thread shows: items built from core events or a saved session.

use std::sync::atomic::{AtomicBool, Ordering};
use gpui_kit::component::{
    text::{TextView, TextViewStyle},
    Theme,
};
use gpui_kit::prelude::FluentBuilder as _;
use gpui_kit::*;
use greencode_core::{context, permission, Block, Message, Role};
use serde_json::Value;

static WRAP_CODE: AtomicBool = AtomicBool::new(true);

pub enum Item {
    User(SharedString),
    Assistant(String),
    Tool { id: String, name: String, input: Value, output: Option<String>, is_error: bool, open: bool },
    Notice(SharedString),
    Error(SharedString),
    Thinking(SharedString),
    Image(std::sync::Arc<Image>),
}

/// For every item, `Some(start)` when it belongs to a collapsible work group starting at `start`.
/// A group is a run of tools/thinking (plus interim assistant text between them) that a later
/// assistant reply of the same turn follows. While the thread runs, `live` adds the trailing work as
/// one live group; otherwise (the classic view) the newest group stays open.
pub fn work_groups(items: &[Item], running: bool, live: bool) -> Vec<Option<usize>> {
    let mut out = vec![None; items.len()];
    let mut groups: Vec<(usize, usize)> = vec![];
    let mut turn = 0;
    while turn < items.len() {
        let mut end = turn + 1;
        while end < items.len() && !matches!(items[end], Item::User(_)) { end += 1; }
        let Some(last) = (turn..end).rev().find(|&i| matches!(items[i], Item::Assistant(_))) else { turn = end; continue };
        let mut i = turn;
        while i < last {
            if !matches!(items[i], Item::Tool { .. } | Item::Thinking(_)) { i += 1; continue }
            let start = i;
            let mut stop = i;
            while i < last && matches!(items[i], Item::Tool { .. } | Item::Thinking(_) | Item::Assistant(_)) {
                if !matches!(items[i], Item::Assistant(_)) { stop = i; }
                i += 1;
            }
            if stop > start { groups.push((start, stop)); }
        }
        turn = end;
    }
    if !live {
        if running { groups.pop(); }
    } else {
        groups.extend(live_start(items, running).map(|start| (start, items.len() - 1)));
    }
    for (start, stop) in groups {
        for slot in &mut out[start..=stop] { *slot = Some(start); }
    }
    out
}

/// Start of the tools/thinking a running turn is still working through, shown as T3's one live activity row.
pub fn live_start(items: &[Item], running: bool) -> Option<usize> {
    if !running {
        return None;
    }
    let start = items
        .iter()
        .rposition(|i| !matches!(i, Item::Tool { .. } | Item::Thinking(_)))
        .map_or(0, |p| p + 1);
    (start < items.len()).then_some(start)
}

/// What the live header says: a natural present-tense phase label like ChatGPT desktop.
pub fn live_label(items: &[Item]) -> String {
    match items.last() {
        Some(Item::Tool { name, input, output: None, .. }) => match name.as_str() {
            "read" => "ファイルを読み込み中".into(),
            "edit" | "write" => "コードを編集中".into(),
            "bash" => "コマンドを実行中".into(),
            "grep" | "glob" => "コードベースを検索中".into(),
            "web_search" => "Web を検索中".into(),
            "web_fetch" => "ページを確認中".into(),
            "task" => "サブエージェントで作業中".into(),
            "todo" => "タスクリストを更新中".into(),
            "memory" => "メモリを参照中".into(),
            "ext" => match input["tool"].as_str() {
                Some("hedit") => "コードを編集中".into(),
                Some("advisor") => "Advisor に相談中".into(),
                _ => "ツールを実行中".into(),
            },
            _ => "作業中".into(),
        },
        _ => "思考中".into(),
    }
}

/// One compact step shown inside the ChatGPT-style live activity preview under the shimmering header.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LiveStep {
    pub text: String,
    pub done: bool,
    pub error: bool,
    pub thinking: bool,
}

/// Recent thinking/tool steps for the current live work group (at most 4, newest last).
pub fn live_steps(items: &[Item]) -> Vec<LiveStep> {
    const MAX_STEPS: usize = 4;
    let mut steps = Vec::new();
    for item in items {
        match item {
            Item::Tool { name, input, output, is_error, .. } => {
                let summary = permission::summary(name, input);
                let text = if summary.trim().is_empty() {
                    name.clone()
                } else {
                    clip(&format!("{name} {summary}"), 96)
                };
                steps.push(LiveStep {
                    text,
                    done: output.is_some(),
                    error: *is_error,
                    thinking: false,
                });
            }
            Item::Thinking(body) => {
                if let Some(line) = body
                    .lines()
                    .rev()
                    .map(str::trim)
                    .find(|l| !l.is_empty())
                {
                    let text = clip(line, 110);
                    // Coalesce consecutive thinking chunks so the preview shows the latest thought.
                    if let Some(last) = steps.last_mut().filter(|s: &&mut LiveStep| s.thinking) {
                        last.text = text;
                    } else {
                        steps.push(LiveStep { text, done: false, error: false, thinking: true });
                    }
                }
            }
            _ => {}
        }
    }
    if steps.len() > MAX_STEPS {
        steps.drain(..steps.len() - MAX_STEPS);
    }
    steps
}

/// `12s`, `3m 4s`, `1h 2m`: how long a turn has been working.
pub fn elapsed(secs: u64) -> String {
    match secs {
        0..60 => format!("{secs}s"),
        60..3600 => format!("{}m {}s", secs / 60, secs % 60),
        _ => format!("{}h {}m", secs / 3600, secs % 3600 / 60),
    }
}

/// Per-character colors of the working label: a smooth cosine highlight band sweeps left to right
/// over muted text, like ChatGPT desktop's "Thinking" shimmer. `delta` is the animation phase in `0..=1`.
fn shimmer(text: &str, delta: f32, base: Hsla, shine: Hsla) -> Vec<(std::ops::Range<usize>, HighlightStyle)> {
    const BAND: f32 = 0.34;
    let n = text.chars().count().max(1) as f32;
    // The band starts and ends fully outside the text, so each sweep begins from plain muted text.
    let center = delta * (1. + 2. * BAND) - BAND;
    text.char_indices().enumerate().map(|(i, (at, c))| {
        let dist = ((i as f32 + 0.5) / n - center).abs();
        let glow = if dist < BAND {
            0.5 * (1. + (std::f32::consts::PI * dist / BAND).cos())
        } else {
            0.
        };
        (at..at + c.len_utf8(), HighlightStyle { color: Some(base.blend(shine.opacity(glow))), ..Default::default() })
    }).collect()
}

/// ChatGPT desktop-style live activity view: a breathing indicator dot, shimmering phase label,
/// muted metadata/chevron, and (while collapsed) a slim vertical-bar preview of recent steps.
pub fn live_activity(
    id: impl Into<ElementId>,
    label: String,
    trailing: String,
    steps: &[LiveStep],
    expanded: bool,
    pal: Pal,
) -> Stateful<Div> {
    let label = SharedString::from(label);
    let header = div()
        .flex()
        .items_center()
        .gap_2()
        .min_w_0()
        .text_sm()
        .child(
            div().flex_none().size(px(10.)).flex().items_center().justify_center().with_animation(
                "live-pulse",
                Animation::new(std::time::Duration::from_millis(1400)).repeat(),
                move |el, delta| {
                    let wave = 0.5 - 0.5 * (delta * std::f32::consts::TAU).cos();
                    let size = 6.0 + 2.5 * wave;
                    let opacity = 0.35 + 0.65 * wave;
                    el.child(
                        div()
                            .size(px(size))
                            .rounded_full()
                            .bg(pal.fg.opacity(opacity)),
                    )
                },
            ),
        )
        .child(
            div().min_w_0().truncate().font_weight(FontWeight::MEDIUM).with_animation(
                "live-shimmer",
                Animation::new(std::time::Duration::from_millis(1700)).repeat(),
                move |el, delta| {
                    el.child(
                        StyledText::new(label.clone())
                            .with_highlights(shimmer(&label, delta, pal.muted, pal.fg)),
                    )
                },
            ),
        )
        .when(!trailing.is_empty(), |d| {
            d.child(
                div()
                    .flex_none()
                    .text_xs()
                    .text_color(pal.muted)
                    .child(SharedString::from(trailing)),
            )
        });

    let mut container = div()
        .id(id)
        .flex()
        .flex_col()
        .gap_1()
        .min_w_0()
        .px_2()
        .py_1()
        .rounded_lg()
        .child(header);

    if !expanded && !steps.is_empty() {
        let mut trail = div()
            .ml(px(4.))
            .pl_3()
            .py_0p5()
            .border_l_2()
            .border_color(pal.line)
            .flex()
            .flex_col()
            .gap_1()
            .min_w_0();
        for step in steps {
            let line = if step.thinking {
                div()
                    .min_w_0()
                    .truncate()
                    .text_xs()
                    .italic()
                    .text_color(pal.muted)
                    .child(SharedString::from(step.text.clone()))
            } else {
                let (glyph, glyph_color, text_color) = if step.error {
                    ("×", pal.removed, pal.removed)
                } else if step.done {
                    ("✓", pal.muted, pal.muted)
                } else {
                    ("•", pal.accent, pal.fg)
                };
                div()
                    .flex()
                    .items_center()
                    .gap_1p5()
                    .min_w_0()
                    .text_xs()
                    .child(div().flex_none().text_color(glyph_color).child(glyph))
                    .child(
                        div()
                            .min_w_0()
                            .truncate()
                            .text_color(text_color)
                            .child(SharedString::from(step.text.clone())),
                    )
            };
            trail = trail.child(line);
        }
        container = container.child(trail);
    }

    container
}

/// Simple one-line live activity row (before the first tool/thinking event arrives).
pub fn live_row(id: impl Into<ElementId>, label: String, trailing: String, pal: Pal) -> Stateful<Div> {
    live_activity(id, label, trailing, &[], false, pal)
}

fn text<'a>(input: &'a Value, keys: &[&str]) -> &'a str {
    keys.iter().find_map(|k| input[*k].as_str()).unwrap_or("")
}

/// `(added, removed)` lines of a replacement; lines the old and new text share at both ends are not counted.
fn changed_lines(old: &str, new: &str) -> (usize, usize) {
    let (old, new): (Vec<_>, Vec<_>) = (old.lines().collect(), new.lines().collect());
    let head = old.iter().zip(&new).take_while(|(a, b)| a == b).count();
    let tail = old[head..].iter().rev().zip(new[head..].iter().rev()).take_while(|(a, b)| a == b).count();
    (new.len() - head - tail, old.len() - head - tail)
}

/// Files changed by the turn ending at `end`: `(path, added, removed)` line counts, merged by path.
pub fn turn_changes(items: &[Item], end: usize) -> Vec<(String, usize, usize)> {
    let mut changes: Vec<(String, usize, usize)> = vec![];
    let end = end.min(items.len().saturating_sub(1));
    let begin = items.get(..=end).map_or(0, |s| s.iter().rposition(|i| matches!(i, Item::User(_))).map_or(0, |p| p + 1));
    for item in items.get(begin..=end).unwrap_or(&[]) {
        let Item::Tool { name, input, output: Some(_), is_error: false, .. } = item else { continue };
        let args = if name == "ext" { &input["args"] } else { input };
        let (added, removed) = match name.as_str() {
            // External agents spell the arguments differently (`newString`, `new_str`, ...).
            "edit" => changed_lines(text(input, &["old_string", "oldString", "old_str", "oldText"]), text(input, &["new_string", "newString", "new_str", "newText"])),
            "write" => (text(input, &["content", "file_text", "text"]).lines().count(), 0),
            "ext" if input["tool"] == "hedit" => {
                let ops = args["ops"].as_array().map_or(&[][..], |o| o.as_slice());
                let span = |o: &Value| { let start = o["start"].as_u64().unwrap_or(0); o["end"].as_u64().unwrap_or(start).saturating_sub(start) as usize + 1 };
                (ops.iter().map(|o| o["text"].as_str().map_or(0, |t| t.lines().count())).sum(),
                 ops.iter().filter(|o| o["op"] != "insert").map(span).sum())
            }
            _ => continue,
        };
        let Some(path) = args["path"].as_str().or_else(|| args["file_path"].as_str()) else { continue };
        match changes.iter_mut().find(|c| c.0 == path) {
            Some(c) => { c.1 += added; c.2 += removed; }
            None => changes.push((path.to_string(), added, removed)),
        }
    }
    changes
}

/// A user message as shown: absolute image paths are dropped, since their images show below it.
pub fn without_image_paths(text: &str) -> String {
    let image = |word: &str| {
        let path = std::path::Path::new(word);
        path.is_absolute()
            && path.extension().and_then(|e| e.to_str()).is_some_and(|e| {
                ["png", "jpg", "jpeg", "gif", "webp"].contains(&e.to_ascii_lowercase().as_str())
            })
    };
    text.split(' ').filter(|w| !image(w)).collect::<Vec<_>>().join(" ").trim().to_string()
}

/// A displayable image from an image block; formats the UI cannot decode are skipped.
pub fn image_item(block: &Value) -> Option<Item> {
    let (media, bytes) = greencode_core::context::image_bytes(block)?;
    let format = match media {
        "image/png" => ImageFormat::Png,
        "image/jpeg" => ImageFormat::Jpeg,
        "image/gif" => ImageFormat::Gif,
        "image/webp" => ImageFormat::Webp,
        _ => return None,
    };
    Some(Item::Image(std::sync::Arc::new(Image::from_bytes(format, bytes))))
}

fn hex(c: u32) -> Hsla {
    rgb(c).into()
}

/// Built-in UI color themes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ThemeId {
    System,
    Emerald,
    EmeraldLight,
    Paper,
    Sand,
    Graphite,
    Light,
    Dark,
}

impl ThemeId {
    pub const ALL: [ThemeId; 8] = [
        Self::System,
        Self::Emerald,
        Self::EmeraldLight,
        Self::Paper,
        Self::Sand,
        Self::Graphite,
        Self::Light,
        Self::Dark,
    ];

    pub fn id(self) -> &'static str {
        match self {
            Self::System => "system",
            Self::Emerald => "emerald",
            Self::EmeraldLight => "emerald-light",
            Self::Paper => "paper",
            Self::Sand => "sand",
            Self::Graphite => "graphite",
            Self::Light => "light",
            Self::Dark => "dark",
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            Self::System => "システム",
            Self::Emerald => "エメラルド",
            Self::EmeraldLight => "エメラルド ライト",
            Self::Paper => "ペーパー",
            Self::Sand => "サンド",
            Self::Graphite => "グラファイト",
            Self::Light => "ライト",
            Self::Dark => "ダーク",
        }
    }

    pub fn palette_label(self) -> &'static str {
        match self {
            Self::System => "テーマ: システムに合わせる",
            Self::Emerald => "テーマ: エメラルド（GreenCode ダーク）",
            Self::EmeraldLight => "テーマ: エメラルド ライト（GreenCode ライト）",
            Self::Paper => "テーマ: ペーパー（ウォームライト）",
            Self::Sand => "テーマ: サンド（ナチュラルモダン）",
            Self::Graphite => "テーマ: グラファイト（マットダーク）",
            Self::Light => "テーマ: ライト（ニュートラル）",
            Self::Dark => "テーマ: ダーク（ニュートラル）",
        }
    }

    pub fn from_json(v: &Value) -> Self {
        match v {
            Value::Bool(false) => Self::Light,
            Value::Bool(true) => Self::Dark,
            Value::String(s) => Self::parse(s).unwrap_or(Self::System),
            _ => Self::System,
        }
    }

    pub fn to_json(self) -> Value {
        match self {
            Self::System => Value::Null,
            other => Value::String(other.id().into()),
        }
    }

    pub fn parse(s: &str) -> Option<Self> {
        match s.trim().to_ascii_lowercase().as_str() {
            "system" | "auto" | "システム" => Some(Self::System),
            "emerald" | "emerald-dark" | "greencode" | "エメラルド" => Some(Self::Emerald),
            "emerald-light" | "エメラルドライト" | "エメラルド ライト" => {
                Some(Self::EmeraldLight)
            }
            "paper" | "ivory" | "ペーパー" => Some(Self::Paper),
            "sand" | "linen" | "stone" | "サンド" => Some(Self::Sand),
            "graphite" | "charcoal" | "グラファイト" => Some(Self::Graphite),
            "light" | "ライト" => Some(Self::Light),
            "dark" | "ダーク" => Some(Self::Dark),
            _ => None,
        }
    }

    pub fn resolve(self, window_dark: bool) -> Self {
        match self {
            Self::System => {
                if window_dark {
                    Self::Dark
                } else {
                    Self::Light
                }
            }
            other => other,
        }
    }

    pub fn is_dark(self, window_dark: bool) -> bool {
        matches!(
            self.resolve(window_dark),
            Self::Dark | Self::Emerald | Self::Graphite
        )
    }
}

/// Resolved UI color palette for the active theme.
#[derive(Clone, Copy)]
pub struct Pal {
    pub sidebar: Hsla,
    pub panel: Hsla,
    /// Composer, bubbles and popovers.
    pub card: Hsla,
    pub fg: Hsla,
    pub muted: Hsla,
    pub line: Hsla,
    pub hover: Hsla,
    pub selected: Hsla,
    pub accent: Hsla,
    pub accent_fg: Hsla,
    pub added: Hsla,
    pub removed: Hsla,
    pub warn: Hsla,
}

impl Pal {
    pub fn for_theme(theme: ThemeId, window_dark: bool) -> Pal {
        match theme.resolve(window_dark) {
            // Neutral greys with one violet accent, after Zeron's default and GitHub Light themes.
            ThemeId::Light => {
                let fg = hex(0x18181B);
                Pal {
                    sidebar: hex(0xF4F4F5),
                    panel: hex(0xFFFFFF),
                    card: hex(0xF4F4F5),
                    fg,
                    muted: fg.opacity(0.58),
                    line: fg.opacity(0.08),
                    hover: fg.opacity(0.05),
                    selected: fg.opacity(0.08),
                    accent: hex(0x6E56CF),
                    accent_fg: gpui_kit::white(),
                    added: hex(0x1A7F37),
                    removed: hex(0xCF222E),
                    warn: hex(0x9A6700),
                }
            }
            ThemeId::Dark => {
                let fg = hex(0xEDEDEF);
                Pal {
                    sidebar: hex(0x141416),
                    panel: hex(0x0F0F11),
                    card: hex(0x1E1E21),
                    fg,
                    muted: fg.opacity(0.52),
                    line: fg.opacity(0.07),
                    hover: fg.opacity(0.05),
                    selected: fg.opacity(0.09),
                    accent: hex(0x8B7CF6),
                    accent_fg: gpui_kit::white(),
                    added: hex(0x3FB950),
                    removed: hex(0xF47067),
                    warn: hex(0xD29922),
                }
            }
            ThemeId::Emerald => Pal {
                sidebar: hex(0x08120F),
                panel: hex(0x0C1814),
                card: hex(0x132620),
                fg: hex(0xE6F2ED),
                muted: hex(0x85A698),
                line: hsla(158. / 360., 0.38, 0.55, 0.14),
                hover: hsla(158. / 360., 0.45, 0.52, 0.08),
                selected: hsla(158. / 360., 0.52, 0.48, 0.16),
                accent: hex(0x18BA83),
                accent_fg: hex(0x051F16),
                added: hex(0x34D399),
                removed: hex(0xF07167),
                warn: hex(0xF2A93B),
            },
            ThemeId::EmeraldLight => Pal {
                sidebar: hex(0xEAF3EE),
                panel: hex(0xF7FBF9),
                card: hex(0xEDF5F0),
                fg: hex(0x0F241C),
                muted: hex(0x4A6B5D),
                line: hsla(158. / 360., 0.35, 0.22, 0.11),
                hover: hsla(158. / 360., 0.40, 0.28, 0.065),
                selected: hsla(158. / 360., 0.48, 0.32, 0.12),
                accent: hex(0x067A55),
                accent_fg: gpui_kit::white(),
                added: hex(0x067A55),
                removed: hex(0xC0352E),
                warn: hex(0xB4690E),
            },
            ThemeId::Paper => {
                let fg = hex(0x1F1D1A);
                Pal {
                    sidebar: hex(0xEFECE4),
                    panel: hex(0xF8F6F0),
                    card: hex(0xF1EEE6),
                    fg,
                    muted: hex(0x69645B),
                    line: fg.opacity(0.09),
                    hover: fg.opacity(0.055),
                    selected: fg.opacity(0.095),
                    accent: hex(0xAD482B),
                    accent_fg: gpui_kit::white(),
                    added: hex(0x2D6A4F),
                    removed: hex(0xB53832),
                    warn: hex(0xB06B14),
                }
            }
            ThemeId::Sand => {
                let fg = hex(0x1C2021);
                Pal {
                    sidebar: hex(0xE7E4DC),
                    panel: hex(0xF3F1EC),
                    card: hex(0xEAE7DF),
                    fg,
                    muted: hex(0x5E6464),
                    line: fg.opacity(0.095),
                    hover: fg.opacity(0.06),
                    selected: fg.opacity(0.10),
                    accent: hex(0x2A585D),
                    accent_fg: gpui_kit::white(),
                    added: hex(0x2E6F52),
                    removed: hex(0xAE3E38),
                    warn: hex(0xAD6C16),
                }
            }
            ThemeId::Graphite => {
                let fg = hex(0xE8E5DE);
                Pal {
                    sidebar: hex(0x161615),
                    panel: hex(0x1C1C1A),
                    card: hex(0x252522),
                    fg,
                    muted: hex(0x9A968D),
                    line: fg.opacity(0.09),
                    hover: fg.opacity(0.06),
                    selected: fg.opacity(0.11),
                    accent: hex(0xD48E50),
                    accent_fg: hex(0x181614),
                    added: hex(0x68B384),
                    removed: hex(0xDE6F68),
                    warn: hex(0xDF9F45),
                }
            }
            ThemeId::System => unreachable!("resolved above"),
        }
    }

    #[cfg(test)]
    pub fn new(dark: bool) -> Pal {
        Self::for_theme(if dark { ThemeId::Dark } else { ThemeId::Light }, dark)
    }

    /// Projects this palette onto `gpui-kit` global theme colors so inputs, markdown, and scrollbars match.
    pub fn sync_kit_theme(&self, theme: &mut Theme, dark: bool) {
        let c = &mut theme.colors;
        c.background = gpui_kit::transparent_black();
        c.foreground = self.fg;
        c.muted = self.card;
        c.muted_foreground = self.muted;
        c.secondary = self.card;
        c.secondary_hover = self.hover;
        c.secondary_foreground = self.fg;
        c.border = self.line;
        c.input = self.line;
        c.caret = self.accent;
        c.ring = self.accent.opacity(0.45);
        c.selection = self.accent.opacity(if dark { 0.28 } else { 0.20 });
        c.primary = self.accent;
        c.primary_hover = self.accent.opacity(0.9);
        c.primary_foreground = self.accent_fg;
        c.accent = self.hover;
        c.accent_foreground = self.fg;
        c.link = self.accent;
        c.link_hover = self.accent.opacity(0.85);
        c.link_active = self.accent;
        c.popover = self.card;
        c.popover_foreground = self.fg;
        c.sidebar = self.sidebar;
        c.sidebar_foreground = self.fg;
        c.sidebar_border = self.line;
        c.list = self.panel;
        c.list_hover = self.hover;
        c.list_active = self.selected;
        c.list_active_border = self.accent.opacity(0.5);
        c.scrollbar_thumb = self.fg.opacity(0.18);
        c.scrollbar_thumb_hover = self.fg.opacity(0.32);
    }
}

pub fn items_from(messages: &[Message]) -> Vec<Item> {
    let mut items: Vec<Item> = Vec::new();
    for m in messages {
        if m.content.iter().any(|b| matches!(b, Block::Text { text } if context::is_update(text))) { continue; }
        for b in &m.content {
            match b {
                Block::Text { text } if m.role == Role::User => items.push(Item::User(text.clone().into())),
                Block::Text { text } => items.push(Item::Assistant(text.clone())),
                Block::ToolUse { id, name, input } => items.push(Item::Tool {
                    id: id.clone(),
                    name: name.clone(),
                    input: input.clone(),
                    output: None,
                    is_error: false,
                    open: false,
                }),
                Block::ToolResult { tool_use_id, content, is_error } => {
                    finish_tool(&mut items, tool_use_id, content.clone(), *is_error);
                }
                Block::Other(v) if v["type"] == "thinking" => {
                    if let Some(t) = v["thinking"].as_str().filter(|t| !t.trim().is_empty()) { items.push(Item::Thinking(t.to_string().into())); }
                }
                Block::Other(v) => items.extend(image_item(v)),
            };
        }
    }
    items
}

pub const NEW_SESSION: &str = "── 新しいセッション ──";

/// What a saved thread shows: every message, with a marker where `/clear` started a new session.
pub fn session_items(id: &str) -> Result<Vec<Item>, String> {
    let (_, messages, resets) = greencode_core::session::Session::load_all(id).map_err(|e| format!("{e:#}"))?;
    let (mut items, mut from) = (Vec::new(), 0);
    for at in resets {
        items.extend(items_from(&messages[from..at]));
        items.push(Item::Notice(NEW_SESSION.into()));
        from = at;
    }
    items.extend(items_from(&messages[from..]));
    Ok(items)
}

/// Records a tool's result; returns the item's index.
pub fn finish_tool(items: &mut [Item], tool_id: &str, out: String, err: bool) -> Option<usize> {
    let ix = items.iter().rposition(|i| matches!(i, Item::Tool { id, .. } if id == tool_id))?;
    if let Item::Tool { output, is_error, .. } = &mut items[ix] {
        *output = Some(out);
        *is_error = err;
    }
    Some(ix)
}

fn clip(s: &str, max: usize) -> String {
    let line = s.lines().next().unwrap_or("");
    if line.chars().count() > max || s.lines().count() > 1 {
        format!("{}…", line.chars().take(max).collect::<String>())
    } else {
        line.to_string()
    }
}

/// The body of an expanded tool row: an inline diff for edits, otherwise the output.
fn tool_detail(name: &str, input: &Value, output: Option<&str>, pal: Pal, mono: SharedString) -> Div {
    let mut body = div().flex().flex_col().font_family(mono).text_xs().pl_5().pt_1();
    let line = |text: &str, color: Hsla| div().text_color(color).child(SharedString::from(text.to_string()));
    if name == "edit" {
        for l in input["old_string"].as_str().unwrap_or("").lines().take(40) {
            body = body.child(line(&format!("- {l}"), pal.removed));
        }
        for l in input["new_string"].as_str().unwrap_or("").lines().take(40) {
            body = body.child(line(&format!("+ {l}"), pal.added));
        }
    } else if name == "write" {
        for l in input["content"].as_str().unwrap_or("").lines().take(40) {
            body = body.child(line(&format!("+ {l}"), pal.added));
        }
    }
    for l in output.unwrap_or("").lines().take(60) {
        body = body.child(line(l, pal.muted));
    }
    body
}

/// Renders one item. `toggle` is attached to tool rows to expand them.
pub fn render_item(
    ix: usize,
    item: &Item,
    pal: Pal,
    mono: SharedString,
    toggle: impl Fn(&ClickEvent, &mut Window, &mut App) + 'static,
    open_link: impl Fn(&SharedString, &ClickEvent, &mut Window, &mut App) + Send + Sync + 'static,
) -> AnyElement {
    let row = || div().w_full().max_w(px(760.)).px_6().py_1p5();
    let wrap = |d: Div| div().w_full().flex().justify_center().child(d).into_any_element();
    match item {
        Item::User(text) => {
            let shown = without_image_paths(text);
            wrap(row()
                .flex()
                .justify_end()
                .when(!shown.is_empty(), |r| r.child(div().max_w(relative(0.8)).px_4().py_2().rounded_2xl().bg(pal.card).child(shown))))
        }
        Item::Assistant(text) => {
            let mut code_style = StyleRefinement::default();
            if !WRAP_CODE.load(Ordering::Relaxed) {
                code_style.overflow.x = Some(Overflow::Scroll);
                code_style.text.white_space = Some(WhiteSpace::Nowrap);
            }
            let label = if WRAP_CODE.load(Ordering::Relaxed) { "折返し" } else { "横スクロール" };
            let view = TextView::markdown(("md", ix), text.clone()).selectable(true).style(TextViewStyle::default().code_block(code_style)).code_block_actions(move |code, _, _cx| {
                let source = code.code().to_string();
                let label = label.to_string();
                div().flex().gap_1()
                    .child(div().id("copy-code").px_2().py_0p5().rounded_md().text_xs().text_color(pal.muted).cursor_pointer().hover(|s| s.bg(pal.hover).text_color(pal.fg))
                        .child("コピー").on_click(move |_, _, cx| cx.write_to_clipboard(ClipboardItem::new_string(source.clone()))))
                    .child(div().id("toggle-code-wrap").px_2().py_0p5().rounded_md().text_xs().text_color(pal.muted).cursor_pointer().hover(|s| s.bg(pal.hover))
                        .child(label).on_click(move |_, _, cx| { WRAP_CODE.fetch_xor(true, Ordering::Relaxed); cx.refresh_windows(); }))
            }).on_link_click(move |url, event, window, cx| {
                // Match the default Markdown activation; right clicks and long presses don't open files.
                if match event {
                    ClickEvent::Mouse(click) => matches!(click.up.button, MouseButton::Left | MouseButton::Middle),
                    ClickEvent::Keyboard(_) => true,
                    ClickEvent::Touch(click) => !click.long_press,
                } {
                    open_link(url, event, window, cx);
                }
            });
            wrap(row().child(view))
        }
        Item::Tool { name, input, output, is_error, open, .. } => {
            let (mark, color) = match (output.is_some(), *is_error) {
                (false, _) => ("○", pal.muted),
                (true, false) => ("✓", pal.added),
                (true, true) => ("✕", pal.removed),
            };
            let summary = clip(&permission::summary(name, input), 90);
            wrap(row().py_0p5()
                .child(
                    div()
                        .id(("tool", ix))
                        .flex()
                        .gap_2()
                        .items_center()
                        .px_2()
                        .py_0p5()
                        .rounded_md()
                        .text_sm()
                        .cursor_pointer()
                        .hover(|s| s.bg(pal.hover))
                        .on_click(toggle)
                        .child(div().text_color(color).child(mark))
                        .child(div().font_family(mono.clone()).child(SharedString::from(name.clone())))
                        .child(div().font_family(mono.clone()).text_color(pal.muted).truncate().child(SharedString::from(summary))),
                )
                .when(*open, |d| d.child(tool_detail(name, input, output.as_deref(), pal, mono))))
        }
        Item::Notice(text) => wrap(row().text_sm().text_color(pal.muted).child(text.clone())),
        Item::Error(text) => wrap(row().text_sm().text_color(pal.removed).child(text.clone())),
        Item::Thinking(text) => wrap(row().py_0p5().text_xs().italic().text_color(pal.muted).child(text.clone())),
        // A fixed height keeps the virtualized list stable while the image decodes.
        Item::Image(image) => wrap(row().child(img(image.clone()).h(px(260.)).max_w(relative(0.9)).object_fit(ObjectFit::Contain).rounded_md())),
    }
}

#[cfg(test)]
mod tests {
    // A glob import would shadow `#[test]` with gpui's test macro.
    use super::{hsla, live_label, live_steps, shimmer, Item};
    use serde_json::json;

    #[test]
    fn shimmer_band_sweeps_across_multibyte_labels() {
        let (base, shine) = (hsla(0., 0., 0.5, 1.), hsla(0., 0., 1., 1.));
        let lightness = |delta| shimmer("考え中です", delta, base, shine).iter().map(|(_, s)| s.color.unwrap().l).collect::<Vec<_>>();
        // Each sweep starts and ends on plain muted text, so the loop has no visible jump.
        assert!(lightness(0.).iter().chain(&lightness(1.)).all(|l| (l - 0.5).abs() < 1e-3));
        let mid = lightness(0.5);
        assert!(mid[2] > 0.95 && mid[0] < mid[1] && mid[1] < mid[2] && mid[4] < mid[3]);
        let ranges: Vec<_> = shimmer("考え中です", 0.5, base, shine).into_iter().map(|(r, _)| r).collect();
        assert_eq!(ranges.first(), Some(&(0..3)));
        assert_eq!(ranges.last(), Some(&(12..15)));
    }

    #[test]
    fn live_label_and_steps_summarize_current_phase_and_recent_activity() {
        let running_tool = |name: &str, input: serde_json::Value| Item::Tool {
            id: "1".into(),
            name: name.into(),
            input,
            output: None,
            is_error: false,
            open: false,
        };
        let done_tool = |name: &str, input: serde_json::Value, is_error: bool| Item::Tool {
            id: "2".into(),
            name: name.into(),
            input,
            output: Some("ok".into()),
            is_error,
            open: false,
        };

        assert_eq!(live_label(&[]), "思考中");
        assert_eq!(live_label(&[running_tool("read", json!({"path": "a.rs"}))]), "ファイルを読み込み中");
        assert_eq!(live_label(&[running_tool("edit", json!({"path": "a.rs"}))]), "コードを編集中");
        assert_eq!(live_label(&[running_tool("bash", json!({"command": "cargo test"}))]), "コマンドを実行中");
        assert_eq!(live_label(&[running_tool("task", json!({"prompt": "check"}))]), "サブエージェントで作業中");
        assert_eq!(live_label(&[done_tool("bash", json!({"command": "cargo test"}), false)]), "思考中");

        let items = vec![
            Item::Thinking("first thought\nsecond thought".into()),
            done_tool("read", json!({"path": "a.rs"}), false),
            done_tool("grep", json!({"pattern": "foo"}), false),
            done_tool("bash", json!({"command": "false"}), true),
            Item::Thinking("checking next step".into()),
            running_tool("edit", json!({"path": "b.rs"}), ),
        ];
        let steps = live_steps(&items);
        assert_eq!(steps.len(), 4);
        assert!(steps[0].done && !steps[0].error);
        assert!(steps[1].done && steps[1].error);
        assert!(steps[2].thinking && steps[2].text == "checking next step");
        assert!(!steps[3].done && !steps[3].thinking && steps[3].text.contains("edit"));
    }
}
