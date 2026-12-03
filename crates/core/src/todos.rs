//! Session checklist: phases, one-op mutations, transcript replay and extension mirroring.
//! The transcript stays the source of truth; `List` only adds the auto-clear clock for the UIs.

use crate::{config::Config, Block, Message};
use anyhow::{bail, Result};
use serde::Serialize;
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::time::{Duration, Instant};

/// `todo.clear_delay` as a duration; `None` keeps completed items for the session (`-1`).
pub fn clear_after(delay: i64) -> Option<Duration> {
    (delay >= 0).then(|| Duration::from_secs(delay as u64))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum Status {
    Pending,
    InProgress,
    Completed,
    Abandoned,
}

impl Status {
    /// Parses status strings from native, Claude Code (`TodoWrite`), Codex (`update_plan`), ACP `plan`, and OMP/Pi.
    pub fn parse(raw: &str) -> Option<Self> {
        match raw.trim().to_ascii_lowercase().replace('-', "_").as_str() {
            "pending" | "todo" | "open" | "not_started" | "queued" => Some(Status::Pending),
            "in_progress" | "inprogress" | "active" | "running" | "working" => Some(Status::InProgress),
            "completed" | "complete" | "done" | "finished" => Some(Status::Completed),
            "abandoned" | "cancelled" | "canceled" | "dropped" | "skipped" => Some(Status::Abandoned),
            _ => None,
        }
    }

    /// The markdown marker `/todo`, the panels and the tool output share.
    pub fn marker(self) -> &'static str {
        match self {
            Status::Pending => "[ ]",
            Status::InProgress => "[/]",
            Status::Completed => "[x]",
            Status::Abandoned => "[-]",
        }
    }

    /// Completed or abandoned: the auto-clear delay applies to these.
    pub fn closed(self) -> bool {
        matches!(self, Status::Completed | Status::Abandoned)
    }

    /// The GUI panel's glyph; the ASCII markers stay for the terminal and the model.
    pub fn glyph(self) -> &'static str {
        match self {
            Status::Pending => "☐",
            Status::InProgress => "◐",
            Status::Completed => "☑",
            Status::Abandoned => "☒",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct Task {
    pub content: String,
    pub status: Status,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct Phase {
    pub name: String,
    pub tasks: Vec<Task>,
}

fn tasks(phases: &[Phase]) -> impl Iterator<Item = (&Phase, &Task)> {
    phases.iter().flat_map(|phase| phase.tasks.iter().map(move |task| (phase, task)))
}

fn plural(n: usize) -> &'static str {
    if n == 1 { "" } else { "s" }
}

/// Applies one successful `todo` call to `phases`; an error leaves them untouched.
pub fn apply(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let mut next = phases.clone();
    let text = mutate(&mut next, input)?;
    *phases = next;
    Ok(text)
}

fn mutate(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let Some(op) = input["op"].as_str() else { return infer(phases, input) };
    match op {
        "view" => Ok(render(phases, "", "Todo list is empty.")),
        "init" => init(phases, input),
        "start" => start(phases, input),
        "done" => close(phases, input, Status::Completed, "Completed"),
        "drop" => close(phases, input, Status::Abandoned, "Abandoned"),
        "rm" => rm(phases, input),
        "append" => append(phases, input),
        other => bail!("unknown todo op `{other}`; use init, start, done, drop, rm, append or view"),
    }
}

/// Whether a tool name refers to a todo/plan tool on any harness (native, Claude Code, Codex, OpenCode, Pi/OMP, ACP).
pub fn is_todo_tool(name: &str) -> bool {
    let tail = name.rsplit([':', '/', '.']).next().unwrap_or(name);
    let compact: String = tail
        .chars()
        .filter(|c| c.is_ascii_alphanumeric())
        .map(|c| c.to_ascii_lowercase())
        .collect();
    matches!(
        compact.as_str(),
        "todo"
            | "todos"
            | "todowrite"
            | "writetodos"
            | "todolist"
            | "managetodos"
            | "settodos"
            | "updatetodos"
            | "updateplan"
            | "planwrite"
            | "writeplan"
            | "tasklist"
    )
}

/// Whether a tool call carries a todo/plan update by tool name or payload shape.
pub fn is_todo_call(name: &str, input: &Value) -> bool {
    is_todo_tool(name)
        || input["todos"].is_array()
        || input["plan"].is_array()
        || input["entries"].is_array()
        || input["phases"].is_array()
}

fn item_content(item: &Value) -> Option<&str> {
    ["content", "text", "step", "title", "description"]
        .into_iter()
        .find_map(|k| item[k].as_str().map(str::trim).filter(|s| !s.is_empty()))
}

fn item_status(item: &Value) -> Status {
    if let Some(status) = item["status"].as_str().and_then(Status::parse) {
        return status;
    }
    if item["done"] == true || item["completed"] == true {
        Status::Completed
    } else {
        Status::Pending
    }
}

fn replace_flat_list(phases: &mut Vec<Phase>, items: &[Value], legacy_done_only: bool) -> String {
    let mut tasks = Vec::new();
    for item in items {
        let Some(content) = item_content(item) else {
            continue;
        };
        let status = item_status(item);
        tasks.push(Task { content: content.to_owned(), status });
    }
    *phases = if tasks.is_empty() {
        Vec::new()
    } else {
        vec![Phase { name: "Tasks".into(), tasks }]
    };
    if legacy_done_only {
        let text = phases
            .first()
            .map(|p| {
                p.tasks
                    .iter()
                    .map(|task| format!("{} {}", if task.status == Status::Completed { "☑" } else { "☐" }, task.content))
                    .collect::<Vec<_>>()
                    .join("\n")
            })
            .unwrap_or_default();
        return if text.is_empty() { "Todo list cleared.".into() } else { text };
    }
    render(phases, "Updated the list.", "Todo list cleared.")
}

/// Payloads without an op: legacy replacement, Claude Code/OpenCode `todos`, Codex `plan`,
/// ACP `plan` (`entries`), OMP/Pi `phases` / `ops`, and unambiguous native repairs.
fn infer(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    if let Some(todos) = input["todos"].as_array() {
        let has_status = todos.iter().any(|item| item["status"].is_string());
        return Ok(replace_flat_list(phases, todos, !has_status));
    }
    if let Some(plan) = input["plan"].as_array() {
        return Ok(replace_flat_list(phases, plan, false));
    }
    if let Some(entries) = input["entries"].as_array() {
        return Ok(replace_flat_list(phases, entries, false));
    }
    if let Some(raw_phases) = input["phases"].as_array() {
        let mut next = Vec::new();
        for entry in raw_phases {
            let name = entry["name"]
                .as_str()
                .or_else(|| entry["phase"].as_str())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .unwrap_or("Tasks");
            let raw_tasks = entry["tasks"]
                .as_array()
                .or_else(|| entry["items"].as_array())
                .map(Vec::as_slice)
                .unwrap_or(&[]);
            let mut tasks = Vec::new();
            for item in raw_tasks {
                let content = item
                    .as_str()
                    .map(str::trim)
                    .filter(|s| !s.is_empty())
                    .or_else(|| item_content(item));
                let Some(content) = content else { continue };
                let status = if item.is_object() { item_status(item) } else { Status::Pending };
                tasks.push(Task { content: content.to_owned(), status });
            }
            if !tasks.is_empty() {
                next.push(Phase { name: name.to_owned(), tasks });
            }
        }
        *phases = next;
        return Ok(render(phases, "Updated the list.", "Todo list cleared."));
    }
    if let Some(ops) = input["ops"].as_array() {
        let mut last = String::new();
        for op in ops {
            if let Ok(text) = mutate(phases, op) {
                last = text;
            }
        }
        return Ok(if last.is_empty() { render(phases, "", "Todo list is empty.") } else { last });
    }
    if input["list"].is_array() {
        return init(phases, input);
    }
    if input["items"].is_array() {
        if input["phase"].as_str().is_some_and(|phase| !phase.trim().is_empty()) {
            return append(phases, input);
        }
        if phases.is_empty() {
            return init(phases, input);
        }
        bail!("ambiguous todo arguments: name the `op` (init or append)");
    }
    bail!("missing `op`: use init, start, done, drop, rm, append or view, or a legacy `todos` array")
}

fn init(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let mut seen = Vec::new();
    let mut next = Vec::new();
    let list = input["list"].as_array();
    // An empty `list` must not shadow non-empty `items`: models fill unused params with `[]`.
    let flat = input["items"].as_array().filter(|items| !items.is_empty());
    match (list, flat) {
        (Some(entries), _) if !entries.is_empty() => {
            for entry in entries {
                let name = entry["phase"].as_str().map(str::trim).filter(|name| !name.is_empty()).unwrap_or("Tasks");
                if next.iter().any(|phase: &Phase| phase.name == name) {
                    bail!("duplicate phase \"{name}\" in the init list");
                }
                let items = entry["items"].as_array().ok_or_else(|| anyhow::anyhow!("missing items for phase \"{name}\""))?;
                let tasks = items_from(items, &mut seen, name)?;
                next.push(Phase { name: name.into(), tasks });
            }
        }
        (_, Some(items)) => {
            let name = input["phase"].as_str().map(str::trim).filter(|name| !name.is_empty()).unwrap_or("Tasks");
            let tasks = items_from(items, &mut seen, name)?;
            next.push(Phase { name: name.into(), tasks });
        }
        (Some(_), None) => {}
        (None, None) => bail!("missing `list` or `items` for init"),
    }
    *phases = next;
    normalize(phases);
    Ok(render(phases, "Replaced the list.", "Todo list cleared."))
}

fn items_from(items: &[Value], seen: &mut Vec<String>, phase: &str) -> Result<Vec<Task>> {
    if items.is_empty() {
        bail!("phase \"{phase}\" needs at least one item");
    }
    let mut tasks = Vec::new();
    for item in items {
        let content = item.as_str().map(str::trim).unwrap_or("");
        if content.is_empty() {
            bail!("missing task content in \"{phase}\"");
        }
        if seen.iter().any(|seen| seen == content) {
            bail!("duplicate task \"{content}\" in the init list");
        }
        seen.push(content.into());
        tasks.push(Task { content: content.into(), status: Status::Pending });
    }
    Ok(tasks)
}

fn start(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let target = task_arg(input)?;
    let Some((phase, task)) = find(phases, target) else { bail!("{}", not_found(target, phases)) };
    for other in phases.iter_mut().flat_map(|phase| &mut phase.tasks) {
        if other.status == Status::InProgress {
            other.status = Status::Pending;
        }
    }
    phases[phase].tasks[task].status = Status::InProgress;
    normalize(phases);
    Ok(render(phases, &format!("Started \"{target}\"."), "Todo list is empty."))
}

fn close(phases: &mut [Phase], input: &Value, status: Status, verb: &str) -> Result<String> {
    let count = retarget(phases, input, |task| task.status = status)?;
    normalize(phases);
    Ok(render(phases, &format!("{verb} {count} task{}.", plural(count)), "Todo list is empty."))
}

/// Applies `act` to the task named by `task`, every task of `phase`, or every task.
fn retarget(phases: &mut [Phase], input: &Value, mut act: impl FnMut(&mut Task)) -> Result<usize> {
    let (task, phase) = targets(input)?;
    if let Some(target) = task {
        let Some((p, t)) = find(phases, target) else { bail!("{}", not_found(target, phases)) };
        act(&mut phases[p].tasks[t]);
        return Ok(1);
    }
    let mut count = 0;
    let mut matched = phase.is_none();
    for entry in phases.iter_mut() {
        if let Some(name) = phase {
            if entry.name != name {
                continue;
            }
            matched = true;
        }
        for task in &mut entry.tasks {
            act(task);
            count += 1;
        }
    }
    if !matched {
        bail!("phase \"{}\" not found", phase.unwrap_or_default());
    }
    Ok(count)
}

fn rm(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let (task, phase) = targets(input)?;
    if let Some(target) = task {
        let Some((p, t)) = find(phases, target) else { bail!("{}", not_found(target, phases)) };
        phases[p].tasks.remove(t);
        normalize(phases);
        return Ok(render(phases, &format!("Removed \"{target}\"."), "Todo list cleared."));
    }
    let mut removed = 0;
    let mut matched = phase.is_none();
    for entry in phases.iter_mut() {
        if let Some(name) = phase {
            if entry.name != name {
                continue;
            }
            matched = true;
        }
        removed += entry.tasks.len();
        entry.tasks.clear();
    }
    if !matched {
        bail!("phase \"{}\" not found", phase.unwrap_or_default());
    }
    normalize(phases);
    Ok(render(phases, &format!("Removed {removed} task{}.", plural(removed)), "Todo list cleared."))
}

fn append(phases: &mut Vec<Phase>, input: &Value) -> Result<String> {
    let items = input["items"].as_array().ok_or_else(|| anyhow::anyhow!("missing items for append"))?;
    if items.is_empty() {
        bail!("missing items for append");
    }
    let name = match input["phase"].as_str() {
        Some(phase) if phase.trim().is_empty() => bail!("missing phase name for append"),
        Some(phase) => phase.trim().to_owned(),
        None => default_phase(phases),
    };
    let mut fresh: Vec<String> = Vec::new();
    for item in items {
        let content = item.as_str().map(str::trim).unwrap_or("");
        if content.is_empty() {
            bail!("missing task content");
        }
        if tasks(phases).any(|(_, task)| task.content == content) || fresh.iter().any(|seen| seen == content) {
            bail!("task \"{content}\" already exists");
        }
        fresh.push(content.into());
    }
    if !phases.iter().any(|phase| phase.name == name) {
        phases.push(Phase { name: name.clone(), tasks: Vec::new() });
    }
    let count = fresh.len();
    let entry = phases.iter_mut().find(|phase| phase.name == name).expect("phase was found or added");
    entry.tasks.extend(fresh.into_iter().map(|content| Task { content, status: Status::Pending }));
    normalize(phases);
    Ok(render(phases, &format!("Added {count} task{} to \"{name}\".", plural(count)), "Todo list is empty."))
}

/// `append` without a phase: the active task's phase, then the first pending task's, then the last phase.
fn default_phase(phases: &[Phase]) -> String {
    if let Some((phase, _)) = tasks(phases).find(|(_, task)| task.status == Status::InProgress) {
        return phase.name.clone();
    }
    if let Some((phase, _)) = tasks(phases).find(|(_, task)| task.status == Status::Pending) {
        return phase.name.clone();
    }
    phases.last().map(|phase| phase.name.clone()).unwrap_or_else(|| "Tasks".into())
}

fn task_arg(input: &Value) -> Result<&str> {
    match input["task"].as_str().map(str::trim) {
        Some(task) if !task.is_empty() => Ok(task),
        _ => bail!("missing task content"),
    }
}

/// Resolves `task`/`phase` targeting; as in OMP, `task` wins when both are sent.
fn targets(input: &Value) -> Result<(Option<&str>, Option<&str>)> {
    let task = input["task"].as_str().map(str::trim).filter(|task| !task.is_empty());
    let phase = input["phase"].as_str().map(str::trim).filter(|phase| !phase.is_empty());
    Ok((task, phase))
}

fn find(phases: &[Phase], content: &str) -> Option<(usize, usize)> {
    phases.iter().enumerate().find_map(|(p, phase)| {
        phase.tasks.iter().position(|task| task.content == content).map(|t| (p, t))
    })
}

fn not_found(task: &str, phases: &[Phase]) -> String {
    let mut message = format!("task \"{task}\" not found");
    if phases.iter().all(|phase| phase.tasks.is_empty()) {
        message.push_str(" (the todo list is empty)");
    }
    // Models that saw a transcript id instead of the content get told how targeting works.
    if task.strip_prefix("task-").is_some_and(|n| !n.is_empty() && n.chars().all(|c| c.is_ascii_digit())) {
        message.push_str("; tasks are referenced by their exact content, not by an id");
    }
    message
}

/// The single-active-task invariant: one `in_progress` task, else the first pending one becomes active.
fn normalize(phases: &mut [Phase]) {
    let mut active = false;
    for task in phases.iter_mut().flat_map(|phase| &mut phase.tasks) {
        if task.status == Status::InProgress {
            if active {
                task.status = Status::Pending;
            } else {
                active = true;
            }
        }
    }
    if !active {
        if let Some(task) = phases.iter_mut().flat_map(|phase| &mut phase.tasks).find(|task| task.status == Status::Pending) {
            task.status = Status::InProgress;
        }
    }
}

/// The model-facing summary: the lead line, counts, then the phase tree.
fn render(phases: &[Phase], lead: &str, empty: &str) -> String {
    let (mut done, mut active, mut open, mut dropped) = (0, 0, 0, 0);
    for (_, task) in tasks(phases) {
        match task.status {
            Status::Completed => done += 1,
            Status::InProgress => active += 1,
            Status::Pending => open += 1,
            Status::Abandoned => dropped += 1,
        }
    }
    if done + active + open + dropped == 0 {
        return empty.into();
    }
    let mut out = String::new();
    if !lead.is_empty() {
        out.push_str(lead);
        out.push('\n');
    }
    out.push_str(&format!("{done} done, {active} in progress, {open} pending"));
    if dropped > 0 {
        out.push_str(&format!(", {dropped} abandoned"));
    }
    for phase in phases {
        if phase.tasks.is_empty() {
            continue;
        }
        out.push('\n');
        out.push_str(&phase.name);
        for task in &phase.tasks {
            out.push_str(&format!("\n  {} {}", task.status.marker(), task.content));
        }
    }
    out
}

/// The latest list replayed from successful `todo` calls only; failed and `view` calls change nothing.
pub fn latest(messages: &[Message]) -> Vec<Phase> {
    replayed(messages).unwrap_or_default()
}

/// Like [`latest`], but `None` when no successful `todo` call exists, so a cleared list differs from an absent one.
pub fn replayed(messages: &[Message]) -> Option<Vec<Phase>> {
    let mut phases = Vec::new();
    let mut seen = false;
    // Each result is paired with the call it answers: a reused id never revives an earlier failed call.
    let mut pending: std::collections::HashMap<&str, &Value> = std::collections::HashMap::new();
    for block in messages.iter().flat_map(|message| &message.content) {
        match block {
            Block::ToolUse { id, name, input } if is_todo_call(name, input) => {
                pending.insert(id.as_str(), input);
            }
            Block::ToolResult { tool_use_id, is_error, .. } => {
                if let Some(input) = pending.remove(tool_use_id.as_str()) {
                    // `view` is a read, and a call this build cannot replay commits nothing: neither counts as
                    // "the list exists", so a reload never turns a future-format call into a cleared list.
                    if !is_error && input["op"].as_str() != Some("view") && apply(&mut phases, input).is_ok() {
                        seen = true;
                    }
                }
            }
            _ => {}
        }
    }
    seen.then_some(phases)
}

/// Tasks the agent still owes: pending and in progress, in phase order.
pub fn remaining(messages: &[Message]) -> Vec<String> {
    latest(messages)
        .into_iter()
        .flat_map(|phase| phase.tasks)
        .filter(|task| !task.status.closed())
        .map(|task| task.content)
        .collect()
}

/// Stable text for the generated title's replan check.
pub fn plan(phases: &[Phase]) -> String {
    serde_json::to_string(phases).unwrap_or_default()
}

/// The `/todo` read view: phases as headings, then one marker line per task.
pub fn checklist(phases: &[Phase]) -> String {
    phases.iter().filter(|phase| !phase.tasks.is_empty()).map(|phase| {
        let mut lines = vec![phase.name.clone()];
        lines.extend(phase.tasks.iter().map(|task| format!("{} {}", task.status.marker(), task.content)));
        lines.join("\n")
    }).collect::<Vec<_>>().join("\n")
}

/// The extension `todo.backend` names, when set.
pub fn backend(cfg: &Config) -> Option<&str> {
    cfg.bash_opts
        .todo
        .backend
        .as_deref()
        .map(str::trim)
        .filter(|name| !name.is_empty())
}

/// Hands the committed list to the extension's `gc.on("todo", ...)` handler.
/// A backend problem becomes a warning: unlike a failed call it must not discard the list.
pub async fn mirror(
    lua: &crate::lua::Lua,
    cfg: &Config,
    cwd: &std::path::Path,
    input: &Value,
    phases: &[Phase],
) -> Option<String> {
    let name = backend(cfg)?;
    if input["op"].as_str() == Some("view") {
        return None;
    }
    let warning = |message: String| Some(format!("warning: {message}"));
    let file = [crate::home().join("extensions"), cwd.join(".greencode/extensions")]
        .into_iter()
        .map(|dir| dir.join(format!("{name}.lua")))
        .find(|path| path.is_file());
    if file.is_none() {
        return warning(format!(
            "todo.backend is `{name}` but no extension named `{name}.lua` is installed (checked ~/.greencode/extensions and .greencode/extensions)"
        ));
    }
    if !lua.has_hook("todo") {
        return warning(format!("todo.backend is `{name}` but it registers no `gc.on(\"todo\", ...)` handler"));
    }
    let todos: Vec<Value> = tasks(phases)
        .map(|(_, task)| json!({"text": task.content, "done": task.status == Status::Completed}))
        .collect();
    lua.hook("todo", json!({"todos": todos, "phases": phases, "backend": name}))
        .await;
    None
}

/// What a UI shows: the replayed phases plus when each closed task entered its closed status.
#[derive(Default)]
pub struct List {
    phases: Vec<Phase>,
    stamps: BTreeMap<String, Instant>,
}

impl List {
    /// Replaces the list from the transcript, e.g. on reload. Closed items count as just closed.
    pub fn set(&mut self, phases: Vec<Phase>, now: Instant) {
        self.stamps.clear();
        for (_, task) in tasks(&phases) {
            if task.status.closed() {
                self.stamps.insert(task.content.clone(), now);
            }
        }
        self.phases = phases;
    }

    /// Applies a successful call; returns whether an item just closed, so the UI can schedule the clear.
    pub fn apply(&mut self, input: &Value, now: Instant) -> Result<bool> {
        // The free `apply` is transactional: a rejected call leaves `self.phases` and the stamps alone.
        apply(&mut self.phases, input)?;
        self.stamps.retain(|content, _| {
            tasks(&self.phases).any(|(_, task)| task.content == *content && task.status.closed())
        });
        let mut finished = false;
        for (_, task) in tasks(&self.phases) {
            if task.status.closed() && !self.stamps.contains_key(&task.content) {
                self.stamps.insert(task.content.clone(), now);
                finished = true;
            }
        }
        Ok(finished)
    }

    pub fn phases(&self) -> &[Phase] {
        &self.phases
    }

    /// Whether the widget still shows this task at `now`; open tasks always show.
    pub fn shown(&self, task: &Task, delay: i64, now: Instant) -> bool {
        if !task.status.closed() {
            return true;
        }
        let Some(delay) = clear_after(delay) else { return true };
        self.stamps
            .get(&task.content)
            .map_or(!delay.is_zero(), |at| now.saturating_duration_since(*at) < delay)
    }

    pub fn next_expiry(&self, delay: i64, now: Instant) -> Option<Instant> {
        let delay = clear_after(delay).filter(|delay| !delay.is_zero())?;
        tasks(&self.phases)
            .filter(|(_, task)| task.status.closed())
            .filter_map(|(_, task)| self.stamps.get(&task.content))
            .filter_map(|at| at.checked_add(delay))
            .filter(|at| *at > now)
            .min()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn phase(name: &str, items: &[&str]) -> Phase {
        Phase {
            name: name.into(),
            tasks: items.iter().map(|content| Task { content: (*content).into(), status: Status::Pending }).collect(),
        }
    }

    fn markers(phases: &[Phase]) -> Vec<String> {
        tasks(phases).map(|(_, task)| format!("{} {}", task.status.marker(), task.content)).collect()
    }

    #[test]
    fn ops_mutate_one_item_at_a_time_and_normalize_the_active_task() {
        let mut phases = Vec::new();
        apply(&mut phases, &json!({"op":"init","list":[
            {"phase":"api","items":["Add route","Write handler"]},
            {"phase":"docs","items":["Update readme"]}
        ]}))
        .unwrap();
        assert_eq!(markers(&phases), ["[/] Add route", "[ ] Write handler", "[ ] Update readme"]);

        apply(&mut phases, &json!({"op":"start","task":"Write handler"})).unwrap();
        assert_eq!(markers(&phases), ["[ ] Add route", "[/] Write handler", "[ ] Update readme"]);

        apply(&mut phases, &json!({"op":"done","task":"Add route"})).unwrap();
        apply(&mut phases, &json!({"op":"drop","phase":"docs"})).unwrap();
        assert_eq!(markers(&phases), ["[x] Add route", "[/] Write handler", "[-] Update readme"]);

        apply(&mut phases, &json!({"op":"append","items":["Ship it"]})).unwrap();
        assert_eq!(phases[0].name, "api");
        assert_eq!(phases[1].name, "docs");
        assert_eq!(
            markers(&phases),
            ["[x] Add route", "[/] Write handler", "[ ] Ship it", "[-] Update readme"]
        );

        let view = apply(&mut phases, &json!({"op":"view"})).unwrap();
        assert!(view.starts_with("1 done, 1 in progress, 1 pending, 1 abandoned"), "{view}");
        assert!(view.contains("\napi\n  [x] Add route"), "{view}");

        apply(&mut phases, &json!({"op":"rm","task":"Add route"})).unwrap();
        assert_eq!(markers(&phases), ["[/] Write handler", "[ ] Ship it", "[-] Update readme"]);
        apply(&mut phases, &json!({"op":"rm","phase":"docs"})).unwrap();
        assert!(phases.iter().any(|phase| phase.name == "docs" && phase.tasks.is_empty()));
    }

    #[test]
    fn invalid_calls_leave_the_list_untouched() {
        let mut phases = Vec::new();
        apply(&mut phases, &json!({"op":"init","items":["one","two"]})).unwrap();
        let before = phases.clone();
        for input in [
            json!({"op":"start","task":"nope"}),
            json!({"op":"start"}),
            json!({"op":"append","items":["one"]}),
            json!({"op":"done","phase":"missing"}),
            json!({"op":"rm","task":"nope"}),
            json!({"op":"rm","phase":"missing"}),
            json!({"op":"init","list":[{"phase":"a","items":["x"]},{"phase":"a","items":["y"]}]}),
            json!({"op":"init","list":[{"phase":"a","items":["x"]},{"phase":"b","items":["x"]}]}),
            json!({"op":"append","phase":"","items":["x"]}),
            json!({"op":"bogus"}),
        ] {
            assert!(apply(&mut phases, &input).is_err(), "{input}");
            assert_eq!(phases, before, "{input}");
        }
    }

    #[test]
    fn legacy_lists_keep_their_display_and_are_never_normalized() {
        let mut phases = Vec::new();
        let text = apply(&mut phases, &json!({"todos":[{"text":"done","done":true},{"text":"open"}]})).unwrap();
        assert_eq!(text, "☑ done\n☐ open");
        assert_eq!(markers(&phases), ["[x] done", "[ ] open"]);
        assert_eq!(apply(&mut phases, &json!({"todos":[]})).unwrap(), "Todo list cleared.");
        assert!(phases.is_empty());
    }

    #[test]
    fn latest_replays_successful_calls_in_order_and_skips_views_and_failures() {
        let pair = |id: &str, input, is_error| {
            [
                Message { role: crate::Role::Assistant, content: vec![Block::ToolUse {
                    id: id.into(), name: "todo".into(), input,
                }] },
                Message { role: crate::Role::User, content: vec![Block::ToolResult {
                    tool_use_id: id.into(), content: String::new(), is_error,
                }] },
            ]
        };
        let mut messages = Vec::new();
        messages.extend(pair("set", json!({"todos":[{"text":"still open"}]}), false));
        messages.extend(pair("failed", json!({"todos":[]}), true));
        messages.extend(pair("start", json!({"op":"start","task":"still open"}), false));
        messages.extend(pair("view", json!({"op":"view"}), false));
        messages.extend(pair("note", json!({"op":"append","items":["later"]}), false));
        let phases = latest(&messages);
        assert_eq!(markers(&phases), ["[/] still open", "[ ] later"]);
        assert_eq!(remaining(&messages), ["still open", "later"]);
        assert!(replayed(&messages).is_some());
        messages.extend(pair("clear", json!({"todos":[]}), false));
        assert!(latest(&messages).is_empty());
        // A successful clear is present, so a reload must not treat it as "no call yet".
        assert_eq!(replayed(&messages), Some(Vec::new()));
        assert!(remaining(&messages).is_empty());
        // Only failed calls, `view` reads, or a future-format op this build cannot replay: nothing was committed.
        let mut untouched = Vec::new();
        untouched.extend(pair("failed", json!({"todos":[{"text":"never"}]}), true));
        untouched.extend(pair("view", json!({"op":"view"}), false));
        untouched.extend(pair("future", json!({"op":"reorder","order":[1,0]}), false));
        assert_eq!(replayed(&untouched), None);
        assert!(latest(&untouched).is_empty());
    }

    #[test]
    fn todo_visibility_keeps_the_original_completion_deadline() {
        let now = Instant::now();
        let later = now + Duration::from_secs(3);
        let deadline = now + Duration::from_secs(5);
        let mut list = List::default();
        let input = json!({"todos":[{"text":"done","done":true},{"text":"open"}]});
        assert!(list.apply(&input, now).unwrap());
        assert!(!list.apply(&input, later).unwrap());
        assert_eq!(list.next_expiry(5, later), Some(deadline));
        let shown = |list: &List, delay, at| {
            tasks(list.phases()).filter(|(_, task)| list.shown(task, delay, at))
                .map(|(_, task)| format!("{} {}", task.status.marker(), task.content))
                .collect::<Vec<_>>()
        };
        assert_eq!(shown(&list, 5, later), ["[x] done", "[ ] open"]);
        assert_eq!(shown(&list, 5, deadline), ["[ ] open"]);
        assert_eq!(shown(&list, 0, now), ["[ ] open"]);
        assert_eq!(shown(&list, -1, deadline), ["[x] done", "[ ] open"]);
        assert!(!list.apply(&json!({"op":"start","task":"open"}), later).unwrap());
        assert_eq!(shown(&list, -1, later), ["[x] done", "[/] open"]);
    }

    #[test]
    fn backend_only_reads_a_configured_name() {
        let mut cfg = Config::default();
        assert_eq!(backend(&cfg), None);
        cfg.bash_opts.todo.backend = Some("  ".into());
        assert_eq!(backend(&cfg), None);
        cfg.bash_opts.todo.backend = Some("tracker".into());
        assert_eq!(backend(&cfg), Some("tracker"));
    }

    #[test]
    fn init_prefers_a_non_empty_list_but_honors_flat_items_otherwise() {
        let mut phases = Vec::new();
        // An empty `list` must not shadow non-empty `items` (models fill unused params with `[]`).
        apply(&mut phases, &json!({"op":"init","list":[],"items":["only"]})).unwrap();
        assert_eq!(markers(&phases), ["[/] only"]);
        // A non-empty list wins over stray items.
        apply(&mut phases, &json!({"op":"init","list":[{"phase":"a","items":["one"]}],"items":["ignored"]})).unwrap();
        assert_eq!(markers(&phases), ["[/] one"]);
        assert_eq!(phases[0].name, "a");
        // `list: []` alone still clears.
        apply(&mut phases, &json!({"op":"init","list":[]})).unwrap();
        assert!(phases.is_empty());
        assert!(apply(&mut phases, &json!({"op":"init"})).is_err());
    }

    #[test]
    fn task_targeting_wins_over_phase_and_rm_renormalizes() {
        let mut phases = Vec::new();
        apply(&mut phases, &json!({"op":"init","list":[
            {"phase":"a","items":["one","two"]},
            {"phase":"b","items":["three"]}
        ]})).unwrap();
        // Both keys: OMP resolves `task` first instead of rejecting the call.
        apply(&mut phases, &json!({"op":"done","task":"two","phase":"a"})).unwrap();
        assert_eq!(markers(&phases), ["[/] one", "[x] two", "[ ] three"]);
        // Removing the active task passes the pointer to the next pending one.
        apply(&mut phases, &json!({"op":"rm","task":"one"})).unwrap();
        assert_eq!(markers(&phases), ["[x] two", "[/] three"]);
        // Removing every remaining task leaves nothing active.
        apply(&mut phases, &json!({"op":"rm"})).unwrap();
        assert!(phases.iter().all(|phase| phase.tasks.is_empty()));
    }

    #[test]
    fn checklist_lists_phases_and_markers_without_a_summary_line() {
        let mut phases = Vec::new();
        apply(&mut phases, &json!({"op":"init","list":[
            {"phase":"Plan","items":["Read code"]},
            {"phase":"Build","items":["Write fix"]}
        ]})).unwrap();
        apply(&mut phases, &json!({"op":"done","task":"Read code"})).unwrap();
        assert_eq!(checklist(&phases), "Plan\n[x] Read code\nBuild\n[/] Write fix");
        assert_eq!(checklist(&[]), "");
    }

    #[test]
    fn external_harness_todo_and_plan_payloads_normalize_into_phases() {
        let mut phases = Vec::new();
        // Claude Code / OpenCode `TodoWrite`
        assert!(is_todo_call("TodoWrite", &json!({})));
        assert!(is_todo_call("todowrite", &json!({})));
        apply(&mut phases, &json!({"todos":[
            {"content":"Read files","status":"completed"},
            {"content":"Patch code","status":"in_progress"},
            {"content":"Run tests","status":"pending"},
            {"content":"Old idea","status":"cancelled"}
        ]})).unwrap();
        assert_eq!(markers(&phases), ["[x] Read files", "[/] Patch code", "[ ] Run tests", "[-] Old idea"]);

        // Codex `update_plan`
        assert!(is_todo_call("update_plan", &json!({})));
        apply(&mut phases, &json!({"plan":[
            {"step":"Inspect crate","status":"completed"},
            {"step":"Add support","status":"in_progress"}
        ]})).unwrap();
        assert_eq!(markers(&phases), ["[x] Inspect crate", "[/] Add support"]);

        // ACP `sessionUpdate: "plan"` entries
        apply(&mut phases, &json!({"sessionUpdate":"plan","entries":[
            {"content":"Step A","status":"completed","priority":"high"},
            {"content":"Step B","status":"in_progress"}
        ]})).unwrap();
        assert_eq!(markers(&phases), ["[x] Step A", "[/] Step B"]);

        // OMP / Pi `phases` details
        apply(&mut phases, &json!({"phases":[
            {"name":"Setup","tasks":[{"content":"Init","status":"done"}]},
            {"name":"Verify","tasks":[{"content":"Cargo test","status":"in_progress"}]}
        ]})).unwrap();
        assert_eq!(phases.len(), 2);
        assert_eq!(checklist(&phases), "Setup\n[x] Init\nVerify\n[/] Cargo test");
    }

    #[test]
    fn empty_phase_objects_stay_out_of_the_summary() {
        let mut phases = vec![phase("api", &["one"])];
        phases.push(Phase { name: "empty".into(), tasks: Vec::new() });
        let text = render(&phases, "", "Todo list is empty.");
        assert!(text.contains("api"), "{text}");
        assert!(!text.contains("empty"), "{text}");
    }
}
