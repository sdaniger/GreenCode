//! Claude plugin manifests + lifecycle hooks, and a native host for Pi/OMP TypeScript
//! extensions. Both are code owned by the user's account or the checked-out repository, so
//! project-level code only loads after the same explicit trust prompt Lua extensions use.
//!
//! Supported hook surface (native event ← upstream event):
//! - `tool_call` ← Claude `PreToolUse` / Pi `tool_call` (deny, input rewrite)
//! - `tool_result` ← Claude `PostToolUse` / Pi `tool_result` (feedback, output rewrite)
//! - `prompt_submit` ← Claude `UserPromptSubmit` / Pi `input`
//! - `session_start` ← Claude `SessionStart` / Pi `session_start`
//!
//! Deliberately absent: Claude `Stop`/`SubagentStop`/`PreCompact`/`Notification`/`SessionEnd`,
//! Pi UI/rendering/provider APIs and its command context; unknown events are reported once,
//! never silently dropped.
use crate::{config::Config, ToolDef};
use serde_json::{json, Value};
use std::process::Stdio;
use std::{
    collections::{BTreeMap, BTreeSet},
    path::{Path, PathBuf},
    sync::{Arc, LazyLock, Mutex},
    time::{Duration, SystemTime},
};
use tokio::{
    io::{AsyncBufReadExt, AsyncWriteExt, BufReader, Lines},
    process::{Child, ChildStdin, ChildStdout, Command},
};

use crate::lua::HOOK_TAG;

const HOST: &str = include_str!("plugins/host.mjs");
const LOAD_TIMEOUT: Duration = Duration::from_secs(30);
const HOOK_TIMEOUT: Duration = Duration::from_secs(60);
const CALL_TIMEOUT: Duration = Duration::from_secs(120);
const MAX_HOOK_OUTPUT: usize = 1 << 20;

/// Plugin directories whose conventional `skills/` and `commands/` children the native loader may
/// read. `skills` owns the file layout; it joins the suffix itself. Manifests that point at
/// non-standard subpaths are not supported.
#[derive(Default)]
pub struct PluginRoots {
    pub skills: Vec<PathBuf>,
    pub commands: Vec<PathBuf>,
}

pub(crate) fn roots(cwd: &Path, cfg: &Config) -> PluginRoots {
    roots_in(cwd, cfg, &crate::home(), &crate::user_home())
}

fn roots_in(cwd: &Path, cfg: &Config, home: &Path, user_home: &Path) -> PluginRoots {
    let mut out = PluginRoots::default();
    if !cfg.extensions_enabled {
        return out;
    }
    let opts = &cfg.integration_opts;
    let plugins = |user: bool, project: bool| {
        plugin_roots(cwd, home, user_home, user, project)
            .into_iter()
            .map(|plugin| plugin.root)
            .collect::<Vec<_>>()
    };
    out.skills = plugins(
        opts.skills.enable_claude_user,
        opts.skills.enable_claude_project,
    );
    out.commands = plugins(
        opts.commands.enable_claude_user,
        opts.commands.enable_claude_project,
    );
    out
}

/// One installed or checked-in Claude plugin.
#[derive(Clone)]
struct Plugin {
    name: String,
    root: PathBuf,
    project: bool,
    manifest: Value,
}

fn manifest_path(root: &Path) -> Option<PathBuf> {
    [
        root.join(".claude-plugin/plugin.json"),
        root.join("plugin.json"),
    ]
    .into_iter()
    .find(|path| path.is_file())
}

fn load_plugin(root: &Path, project: bool) -> Option<Plugin> {
    let path = manifest_path(root)?;
    let manifest: Value = serde_json::from_str(&std::fs::read_to_string(path).ok()?).ok()?;
    let name = manifest["name"]
        .as_str()
        .filter(|name| !name.is_empty())
        .map(String::from)
        .or_else(|| root.file_name()?.to_str().map(String::from))?;
    Some(Plugin {
        name,
        root: root.to_path_buf(),
        project,
        manifest,
    })
}

/// `enabledPlugins` from one settings file. A malformed file enables nothing.
fn enabled_plugins(settings: &Path) -> BTreeMap<String, bool> {
    let Ok(text) = std::fs::read_to_string(settings) else {
        return BTreeMap::new();
    };
    let Ok(settings) = serde_json::from_str::<Value>(&text) else {
        return BTreeMap::new();
    };
    settings["enabledPlugins"]
        .as_object()
        .into_iter()
        .flatten()
        .filter_map(|(key, value)| Some((key.clone(), value.as_bool()?)))
        .collect()
}

fn plugin_roots(
    cwd: &Path,
    home: &Path,
    user_home: &Path,
    user: bool,
    project: bool,
) -> Vec<Plugin> {
    let claude_trusted = trusted(home, &cwd.join(".claude"));
    all_plugins(cwd, user_home, claude_trusted)
        .into_iter()
        .filter(|plugin| {
            if plugin.project {
                project && claude_trusted
            } else {
                user
            }
        })
        .collect()
}

/// Claude Code scopes a registry entry can have. `project` and `local` describe the checkout,
/// so they are executable only after that checkout's `.claude` was trusted.
#[derive(PartialEq)]
enum Scope {
    User,
    Project,
}

impl Scope {
    fn parse(entry: &Value) -> Option<Self> {
        match entry["scope"].as_str()? {
            "user" => Some(Self::User),
            "project" | "local" => Some(Self::Project),
            _ => None,
        }
    }
}

fn same_path(a: &str, b: &Path) -> bool {
    let a = Path::new(a);
    a == b || std::fs::canonicalize(a).is_ok_and(|a| std::fs::canonicalize(b).is_ok_and(|b| a == b))
}

/// Installed user plugins, plus project/local entries when `project_trusted`.
///
/// `enabledPlugins` is the gate: a user-scope entry needs the user settings to enable it, and a
/// project/local entry also needs a trusted `.claude` and its `projectPath` to name this cwd.
/// An untrusted project settings file never enables anything.
fn all_plugins(cwd: &Path, user_home: &Path, project_trusted: bool) -> Vec<Plugin> {
    let mut enabled = enabled_plugins(&user_home.join(".claude/settings.json"));
    if project_trusted {
        let project = enabled_plugins(&cwd.join(".claude/settings.json"));
        enabled.extend(project);
    }
    let mut out = Vec::new();
    let installed = user_home.join(".claude/plugins/installed_plugins.json");
    if let Ok(text) = std::fs::read_to_string(installed) {
        if let Ok(value) = serde_json::from_str::<Value>(&text) {
            for (key, entries) in value["plugins"].as_object().into_iter().flatten() {
                // Claude only runs installed plugins its settings explicitly enable.
                if enabled.get(key) != Some(&true) {
                    continue;
                }
                for entry in entries.as_array().into_iter().flatten() {
                    let Some(scope) = Scope::parse(entry) else {
                        continue;
                    };
                    let project = scope == Scope::Project;
                    if project
                        && (!project_trusted
                            || !entry["projectPath"]
                                .as_str()
                                .is_some_and(|path| same_path(path, cwd)))
                    {
                        continue;
                    }
                    let Some(root) = entry["installPath"].as_str().map(PathBuf::from) else {
                        continue;
                    };
                    if let Some(plugin) = load_plugin(&root, project) {
                        out.push(plugin);
                    }
                }
            }
        }
    }
    if project_trusted {
        let local = cwd.join(".claude/plugins");
        for entry in std::fs::read_dir(local).into_iter().flatten().flatten() {
            let root = entry.path();
            if root.is_dir() {
                if let Some(plugin) = load_plugin(&root, true) {
                    out.push(plugin);
                }
            }
        }
    }
    let mut seen = BTreeSet::new();
    out.retain(|plugin| seen.insert(plugin.root.clone()));
    out
}

/// Whether this checkout carries project-scope Claude code at all; used only to decide whether
/// to ask for trust. It never decides what loads.
fn has_project_claude(cwd: &Path, user_home: &Path) -> bool {
    let settings = cwd.join(".claude/settings.json");
    if settings_hooks(&settings).is_some()
        || enabled_plugins(&settings).values().any(|enabled| *enabled)
    {
        return true;
    }
    if std::fs::read_dir(cwd.join(".claude/plugins"))
        .into_iter()
        .flatten()
        .flatten()
        .any(|entry| manifest_path(&entry.path()).is_some())
    {
        return true;
    }
    let Ok(text) =
        std::fs::read_to_string(user_home.join(".claude/plugins/installed_plugins.json"))
    else {
        return false;
    };
    let Ok(value) = serde_json::from_str::<Value>(&text) else {
        return false;
    };
    value["plugins"]
        .as_object()
        .into_iter()
        .flatten()
        .flat_map(|(_, entries)| entries.as_array().into_iter().flatten())
        .filter(|entry| matches!(Scope::parse(entry), Some(Scope::Project)))
        .any(|entry| {
            entry["projectPath"]
                .as_str()
                .is_some_and(|path| same_path(path, cwd))
        })
}

#[derive(Clone)]
struct HookCmd {
    command: String,
    matcher: Option<String>,
    timeout: Duration,
    root: Option<PathBuf>,
}

#[derive(Default, Clone)]
struct Snapshot {
    tools: Vec<ToolDef>,
    commands: Vec<String>,
    /// Native hook events that have at least one handler.
    hooks: BTreeSet<&'static str>,
    claude: Vec<(ClaudeEvent, Vec<HookCmd>)>,
    stamp: Vec<(PathBuf, Option<SystemTime>)>,
    trust: (bool, bool, bool),
    pi_loaded: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
enum ClaudeEvent {
    PreToolUse,
    PostToolUse,
    UserPromptSubmit,
    SessionStart,
}

impl ClaudeEvent {
    fn parse(name: &str) -> Option<Self> {
        match name {
            "PreToolUse" => Some(Self::PreToolUse),
            "PostToolUse" => Some(Self::PostToolUse),
            "UserPromptSubmit" => Some(Self::UserPromptSubmit),
            "SessionStart" => Some(Self::SessionStart),
            _ => None,
        }
    }

    fn native(self) -> &'static str {
        match self {
            Self::PreToolUse => "tool_call",
            Self::PostToolUse => "tool_result",
            Self::UserPromptSubmit => "prompt_submit",
            Self::SessionStart => "session_start",
        }
    }
}

const CLAUDE_EVENTS: &[&str] = &[
    "PreToolUse",
    "PostToolUse",
    "UserPromptSubmit",
    "SessionStart",
    "SessionEnd",
    "Stop",
    "SubagentStop",
    "PreCompact",
    "Notification",
];

pub struct Plugins {
    cwd: PathBuf,
    enabled: bool,
    extra: Vec<PathBuf>,
    disabled: Vec<String>,
    home: PathBuf,
    user_home: PathBuf,
    snapshot: Mutex<Snapshot>,
    notes: Arc<Mutex<Vec<String>>>,
    runtime: tokio::sync::Mutex<Runtime>,
}

#[derive(Default)]
struct Runtime {
    host: Option<PiHost>,
}

impl Plugins {
    pub fn new(
        cwd: &Path,
        opts: &crate::config::integrations::IntegrationOpts,
        enabled: bool,
    ) -> Plugins {
        Self::with_roots(cwd, opts, enabled, crate::home(), crate::user_home())
    }

    fn with_roots(
        cwd: &Path,
        opts: &crate::config::integrations::IntegrationOpts,
        enabled: bool,
        home: PathBuf,
        user_home: PathBuf,
    ) -> Plugins {
        let extra = opts
            .extensions
            .iter()
            .filter_map(|entry| crate::lua::expand(entry))
            .collect();
        let disabled = opts
            .disabled_extensions
            .iter()
            .filter_map(|entry| entry.strip_prefix("extension-module:").map(String::from))
            .collect();
        Plugins {
            cwd: cwd.to_path_buf(),
            enabled,
            extra,
            disabled,
            home,
            user_home,
            snapshot: Mutex::new(Snapshot::default()),
            notes: Default::default(),
            runtime: Default::default(),
        }
    }

    pub fn tools(&self) -> Vec<ToolDef> {
        self.snapshot.lock().unwrap().tools.clone()
    }

    pub fn has_tool(&self, name: &str) -> bool {
        self.snapshot.lock().unwrap().tools.iter().any(|tool| tool.name == name)
    }

    pub fn commands(&self) -> Vec<String> {
        self.snapshot.lock().unwrap().commands.clone()
    }

    pub fn has_hook(&self, ev: &str) -> bool {
        self.snapshot.lock().unwrap().hooks.contains(ev)
    }

    pub fn take_notes(&self) -> Vec<String> {
        std::mem::take(&mut *self.notes.lock().unwrap())
    }

    fn note(&self, text: impl Into<String>) {
        self.notes.lock().unwrap().push(text.into());
    }

    /// Project directories that hold plugin or extension code the user has not approved.
    pub fn untrusted(&self) -> Vec<PathBuf> {
        if !self.enabled {
            return Vec::new();
        }
        let mut out = Vec::new();
        if has_project_claude(&self.cwd, &self.user_home)
            && !trusted(&self.home, &self.cwd.join(".claude"))
        {
            out.push(self.cwd.join(".claude"));
        }
        for name in [".pi", ".omp"] {
            let root = self.cwd.join(name);
            if !trusted(&self.home, &root) {
                let mut files = Vec::new();
                scan_extensions(&root.join("extensions"), &mut files);
                if !files.is_empty() { out.push(root); }
            }
        }
        out
    }

    pub fn trust(&self, keys: &[PathBuf]) -> anyhow::Result<()> {
        use std::io::Write;
        anyhow::ensure!(keys.iter().all(|key| key.to_str().is_some_and(|path| !path.contains(['\n', '\r']))),
            "unsupported extension directory path");
        std::fs::create_dir_all(&self.home)?;
        let mut file = std::fs::OpenOptions::new().create(true).append(true).open(self.home.join("trusted"))?;
        let records = keys.iter().map(|key| format!("{}\n", key.display())).collect::<String>();
        file.write_all(records.as_bytes())?;
        Ok(())
    }

    fn pi_files(&self, pi_trusted: bool, omp_trusted: bool) -> Vec<PathBuf> {
        let mut files = Vec::new();
        scan_extensions(&self.user_home.join(".pi/agent/extensions"), &mut files);
        scan_extensions(&self.user_home.join(".omp/agent/extensions"), &mut files);
        if pi_trusted {
            scan_extensions(&self.cwd.join(".pi/extensions"), &mut files);
        }
        if omp_trusted {
            scan_extensions(&self.cwd.join(".omp/extensions"), &mut files);
        }
        for entry in &self.extra {
            if entry.is_dir() {
                scan_extensions(entry, &mut files);
            } else if is_extension(entry) {
                files.push(entry.clone());
            }
        }
        files.retain(|path| {
            let stem = path.file_stem().and_then(|s| s.to_str()).unwrap_or("");
            !self.disabled.iter().any(|name| name == stem)
        });
        files.sort();
        files.dedup();
        files
    }

    /// (Re)loads manifests and extensions when any file, or the trust decision, changed.
    pub async fn refresh(&self) -> Result<(), String> {
        if !self.enabled {
            return Ok(());
        }
        let claude_trusted = trusted(&self.home, &self.cwd.join(".claude"));
        let plugins = all_plugins(&self.cwd, &self.user_home, claude_trusted);
        let (mut claude, hook_files, mut ignored) =
            collect_hooks(&self.cwd, &plugins, &self.user_home, claude_trusted);
        let pi_trusted = trusted(&self.home, &self.cwd.join(".pi"));
        let omp_trusted = trusted(&self.home, &self.cwd.join(".omp"));
        let trust = (claude_trusted, pi_trusted, omp_trusted);
        let pi_files = self.pi_files(pi_trusted, omp_trusted);
        let mut stamp = hook_files;
        stamp.extend(plugins.iter().filter_map(|plugin| manifest_path(&plugin.root)).map(|path| {
            let modified = mtime(&path);
            (path, modified)
        }));
        stamp.push((
            self.user_home.join(".claude/settings.json"),
            mtime(&self.user_home.join(".claude/settings.json")),
        ));
        stamp.push((
            self.user_home
                .join(".claude/plugins/installed_plugins.json"),
            mtime(
                &self
                    .user_home
                    .join(".claude/plugins/installed_plugins.json"),
            ),
        ));
        stamp.extend(pi_files.iter().map(|path| (path.clone(), mtime(path))));
        stamp.sort();
        {
            let snapshot = self.snapshot.lock().unwrap();
            // A host that died must be respawned even when every input file is unchanged.
            let host_alive = self.runtime.try_lock().map_or(true, |mut runtime| {
                let alive = runtime
                    .host
                    .as_mut()
                    .is_some_and(|host| matches!(host.child.try_wait(), Ok(None)));
                if !alive {
                    runtime.host = None;
                }
                alive
            });
            if snapshot.stamp == stamp
                && snapshot.trust == trust
                && (pi_files.is_empty() || (snapshot.pi_loaded && host_alive))
            {
                return Ok(());
            }
        }
        let mut runtime = self.runtime.lock().await;
        runtime.host = None; // a changed stamp replaces the process and drops its state
        let mut snapshot = Snapshot {
            stamp,
            trust,
            pi_loaded: false,
            ..Default::default()
        };
        for (event, _) in &claude {
            snapshot.hooks.insert(event.native());
        }
        snapshot.claude = std::mem::take(&mut claude);
        if !pi_files.is_empty() {
            match self.start_host(&pi_files, &mut runtime).await {
                Ok(info) => {
                    for tool in info["tools"].as_array().into_iter().flatten() {
                        if let Ok(tool) = serde_json::from_value::<ToolDef>(tool.clone()) {
                            if !tool.name.is_empty() && tool.schema.is_object() {
                                snapshot.tools.push(tool);
                            }
                        }
                    }
                    for command in info["commands"].as_array().into_iter().flatten() {
                        if let Some(name) = command["name"].as_str().filter(|name| !name.is_empty())
                        {
                            snapshot.commands.push(name.to_string());
                        }
                    }
                    for hook in info["hooks"]
                        .as_array()
                        .into_iter()
                        .flatten()
                        .filter_map(Value::as_str)
                    {
                        match map_pi_event(hook) {
                            Some(native) => {
                                snapshot.hooks.insert(native);
                            }
                            None => ignored.push(hook.to_string()),
                        }
                    }
                    for error in info["errors"]
                        .as_array()
                        .into_iter()
                        .flatten()
                        .filter_map(Value::as_str)
                    {
                        self.note(format!("Pi extension failed: {error}"));
                    }
                    snapshot.pi_loaded = true;
                }
                Err(error) => self.note(format!("Pi extension host unavailable: {error}")),
            }
        }
        if !ignored.is_empty() {
            self.note(format!(
                "Extension events without a native mapping are ignored: {}",
                ignored.join(", ")
            ));
        }
        *self.snapshot.lock().unwrap() = snapshot;
        Ok(())
    }

    async fn start_host(&self, files: &[PathBuf], state: &mut Runtime) -> Result<Value, String> {
        let (program, mut args, label) = runtime().ok_or("neither bun nor node is installed")?;
        let script = self.write_host()?;
        args.push(script.to_string_lossy().into_owned());
        let mut command = Command::new(&program);
        command
            .args(&args)
            .current_dir(&self.cwd)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .kill_on_drop(true)
            .env("GREENCODE_EXTENSION_RUNTIME", label);
        let mut child = command
            .spawn()
            .map_err(|error| format!("{label}: {error}"))?;
        let stdin = child
            .stdin
            .take()
            .ok_or("extension host stdin unavailable")?;
        let stdout = child
            .stdout
            .take()
            .ok_or("extension host stdout unavailable")?;
        let mut host = PiHost {
            child,
            stdin,
            stdout: BufReader::new(stdout).lines(),
        };
        let value = host
            .request(
                "load",
                json!({"files": files, "cwd": self.cwd, "settings": {}}),
                LOAD_TIMEOUT,
                &self.notes,
            )
            .await
            .map_err(HostError::into_string)?;
        state.host = Some(host);
        Ok(value)
    }

    fn write_host(&self) -> Result<PathBuf, String> {
        let dir = self.home.join("runtime");
        let path = dir.join("pi-extension-host.mjs");
        if std::fs::read_to_string(&path).ok().as_deref() == Some(HOST) {
            return Ok(path);
        }
        std::fs::create_dir_all(&dir).map_err(|error| error.to_string())?;
        let tmp = dir.join(format!("pi-extension-host.{}.mjs", std::process::id()));
        std::fs::write(&tmp, HOST).map_err(|error| error.to_string())?;
        std::fs::rename(&tmp, &path).map_err(|error| error.to_string())?;
        Ok(path)
    }

    async fn pi_request(
        &self,
        method: &str,
        params: Value,
        timeout: Duration,
    ) -> Result<Value, String> {
        let mut runtime = self.runtime.lock().await;
        let Some(host) = runtime.host.as_mut() else {
            return if method == "hook" { Ok(Value::Null) } else { Err("no extension host".into()) };
        };
        match host.request(method, params, timeout, &self.notes).await {
            Ok(value) => Ok(value),
            Err(HostError::App(error)) => Err(error),
            Err(HostError::Transport(error)) => {
                // Drop a dead or timed-out host so the next refresh respawns a clean process.
                runtime.host = None;
                Err(error)
            }
        }
    }

    pub async fn tool(&self, name: &str, input: Value) -> Result<String, String> {
        let value = self
            .pi_request("tool", json!({"name": name, "input": input}), CALL_TIMEOUT)
            .await?;
        Ok(value.as_str().unwrap_or_default().to_string())
    }

    /// `Ok(Some(text))` replaces the submitted prompt; Pi command handlers have no such return.
    pub async fn command(&self, name: &str, args: &str) -> Result<Option<String>, String> {
        if !self.commands().iter().any(|command| command == name) {
            return Err(format!("unknown plugin command `{name}`"));
        }
        let value = self
            .pi_request("command", json!({"name": name, "args": args}), CALL_TIMEOUT)
            .await?;
        Ok(value.as_str().map(String::from))
    }

    /// Runs the mapped hooks for `ev` and returns the native shape the agent reads.
    pub async fn hook(&self, ev: &str, payload: Value) -> Value {
        if !self.has_hook(ev) {
            return Value::Null;
        }
        let out = match ev {
            "tool_call" => self.tool_call(payload).await,
            "tool_result" => self.tool_result(payload).await,
            "prompt_submit" => self.prompt_submit(payload).await,
            "session_start" => self.session_start(payload).await,
            _ => Value::Null,
        };
        self.note(format!("{HOOK_TAG}{ev}"));
        out
    }

    async fn tool_call(&self, payload: Value) -> Value {
        let native = payload["tool"].as_str().unwrap_or_default().to_string();
        let mut input = payload["input"].clone();
        let mut deny = None;
        for command in self.claude_commands(ClaudeEvent::PreToolUse, &native) {
            let body = json!({"tool_name": claude_name(&native), "tool_input": input});
            let stdout = self
                .run_claude(&command, ClaudeEvent::PreToolUse, body)
                .await;
            let (blocked, rewritten) = pre_tool_reply(&stdout);
            if let Some(reason) = blocked {
                deny = Some(reason);
                break;
            }
            if let Some(rewritten) = rewritten {
                input = rewritten;
            }
        }
        if deny.is_none() {
            match self
                .pi_request(
                    "hook",
                    json!({"event": "tool_call", "payload": {"tool": native, "input": input}}),
                    HOOK_TIMEOUT,
                )
                .await
            {
                Ok(reply) if reply["block"] == json!(true) => {
                    deny = Some(
                        reply["reason"]
                            .as_str()
                            .unwrap_or("blocked by a Pi extension")
                            .to_string(),
                    );
                }
                Ok(reply) if reply["input"].is_object() => input = reply["input"].clone(),
                Ok(_) => {}
                Err(error) => self.note(format!("tool_call Pi hook failed: {error}")),
            }
        }
        let mut out = json!({"input": input});
        if let Some(reason) = deny {
            out["deny"] = json!(reason);
        }
        out
    }

    async fn tool_result(&self, payload: Value) -> Value {
        let native = payload["tool"].as_str().unwrap_or_default().to_string();
        let mut output = payload["output"].as_str().unwrap_or_default().to_string();
        for command in self.claude_commands(ClaudeEvent::PostToolUse, &native) {
            let body = json!({
                "tool_name": claude_name(&native),
                "tool_input": payload["input"],
                "tool_response": {"output": output},
            });
            let feedback = match self
                .run_claude(&command, ClaudeEvent::PostToolUse, body)
                .await
            {
                ClaudeReply::Context(text) | ClaudeReply::Denied(text)
                    if !text.trim().is_empty() =>
                {
                    text
                }
                _ => continue,
            };
            output.push_str("\n\n[hook feedback] ");
            output.push_str(&feedback);
        }
        match self
            .pi_request(
                "hook",
                json!({
                    "event": "tool_result",
                    "payload": {
                        "tool": native,
                        "input": payload["input"],
                        "output": output,
                        "is_error": payload["is_error"],
                    }
                }),
                HOOK_TIMEOUT,
            )
            .await
        {
            Ok(reply) => {
                if let Some(rewritten) = reply["output"].as_str() {
                    output = rewritten.to_string();
                }
            }
            Err(error) => self.note(format!("tool_result Pi hook failed: {error}")),
        }
        json!({"output": output})
    }

    async fn prompt_submit(&self, payload: Value) -> Value {
        let prompt = payload["prompt"].as_str().unwrap_or_default().to_string();
        let mut context = String::new();
        for command in self.claude_commands(ClaudeEvent::UserPromptSubmit, "") {
            match self
                .run_claude(
                    &command,
                    ClaudeEvent::UserPromptSubmit,
                    json!({"prompt": prompt}),
                )
                .await
            {
                ClaudeReply::Denied(reason) => return json!({"deny": reason}),
                ClaudeReply::Context(text) if !text.is_empty() => {
                    if !context.is_empty() {
                        context.push('\n');
                    }
                    context.push_str(&text);
                }
                ClaudeReply::Context(_) | ClaudeReply::Allow | ClaudeReply::Pre(..) => {}
            }
        }
        let mut rewritten = None;
        match self
            .pi_request(
                "hook",
                json!({"event": "prompt_submit", "payload": {"prompt": prompt}}),
                HOOK_TIMEOUT,
            )
            .await
        {
            Ok(reply) if reply["deny"].is_string() => return json!({"deny": reply["deny"]}),
            Ok(reply) if reply["prompt"].is_string() => {
                rewritten = reply["prompt"].as_str().map(String::from)
            }
            Ok(_) => {}
            Err(error) => self.note(format!("prompt_submit Pi hook failed: {error}")),
        }
        let mut out = json!({});
        if let Some(prompt) = rewritten {
            out["prompt"] = json!(prompt);
        }
        if !context.is_empty() {
            let prompt = out["prompt"].as_str().unwrap_or(&prompt);
            out["prompt"] = json!(format!("{context}\n\n{prompt}"));
        }
        if out.as_object().is_some_and(|object| object.is_empty()) {
            Value::Null
        } else {
            out
        }
    }

    async fn session_start(&self, payload: Value) -> Value {
        for command in self.claude_commands(ClaudeEvent::SessionStart, "") {
            if let ClaudeReply::Context(text) = self
                .run_claude(
                    &command,
                    ClaudeEvent::SessionStart,
                    json!({"source": "startup"}),
                )
                .await
            {
                if !text.is_empty() {
                    self.note(format!("SessionStart hook: {text}"));
                }
            }
        }
        let _ = self
            .pi_request(
                "hook",
                json!({"event": "session_start", "payload": payload}),
                HOOK_TIMEOUT,
            )
            .await
            .map_err(|error| self.note(format!("session_start Pi hook failed: {error}")));
        Value::Null
    }

    fn claude_commands(&self, event: ClaudeEvent, tool: &str) -> Vec<HookCmd> {
        self.snapshot
            .lock()
            .unwrap()
            .claude
            .iter()
            .filter(|(name, _)| *name == event)
            .flat_map(|(_, commands)| commands.iter())
            .filter(|command| tool_matches(command.matcher.as_deref(), tool))
            .cloned()
            .collect()
    }

    /// `body` is the event-specific hook input Claude documents: `tool_name`/`tool_input` for
    /// tool hooks, `prompt` for `UserPromptSubmit`, `source` for `SessionStart`.
    async fn run_claude(
        &self,
        command: &HookCmd,
        event: ClaudeEvent,
        mut body: Value,
    ) -> ClaudeReply {
        body["session_id"] = json!("");
        body["transcript_path"] = json!("");
        body["cwd"] = json!(self.cwd);
        body["hook_event_name"] = json!(event_name(event));
        let mut process = Command::new("sh");
        process
            .arg("-c")
            .arg(&command.command)
            .current_dir(&self.cwd)
            .env("CLAUDE_PROJECT_DIR", &self.cwd)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true);
        match &command.root {
            Some(root) => process.env("CLAUDE_PLUGIN_ROOT", root),
            None => process.env_remove("CLAUDE_PLUGIN_ROOT"),
        };
        let run = async {
            let mut child = process.spawn().map_err(|error| error.to_string())?;
            if let Some(mut stdin) = child.stdin.take() {
                let _ = stdin.write_all(format!("{body}\n").as_bytes()).await;
            }
            child
                .wait_with_output()
                .await
                .map_err(|error| error.to_string())
        };
        let result = match tokio::time::timeout(command.timeout, run).await {
            Ok(Ok(output)) => output,
            Ok(Err(error)) => {
                self.note(format!("{} hook failed: {error}", event_name(event)));
                return ClaudeReply::Allow;
            }
            Err(_) => {
                self.note(format!(
                    "{} hook timed out after {}s",
                    event_name(event),
                    command.timeout.as_secs()
                ));
                return ClaudeReply::Allow;
            }
        };
        let code = result.status.code().unwrap_or(-1);
        let stdout = clipped(&result.stdout);
        let stderr = clipped(&result.stderr);
        if event == ClaudeEvent::PreToolUse {
            return ClaudeReply::Pre(stdout, code, stderr);
        }
        claude_reply(event, code, stdout, stderr)
    }
}

enum ClaudeReply {
    Allow,
    Denied(String),
    Context(String),
    Pre(String, i32, String),
}

/// Splits a PreToolUse reply into `(deny, updatedInput)`.
fn pre_tool_reply(reply: &ClaudeReply) -> (Option<String>, Option<Value>) {
    let ClaudeReply::Pre(stdout, code, stderr) = reply else {
        return (None, None);
    };
    if *code == 2 {
        return (Some(nonempty(stderr, "blocked by a PreToolUse hook")), None);
    }
    let value: Value = serde_json::from_str(stdout).unwrap_or(Value::Null);
    let specific = &value["hookSpecificOutput"];
    let deny = match specific["permissionDecision"].as_str() {
        Some("deny") => Some(
            specific["permissionDecisionReason"]
                .as_str()
                .or_else(|| value["reason"].as_str())
                .unwrap_or("denied by a PreToolUse hook")
                .to_string(),
        ),
        _ if value["decision"] == json!("block") => Some(nonempty(
            value["reason"].as_str().unwrap_or_default(),
            "blocked by a PreToolUse hook",
        )),
        _ => None,
    };
    let input = specific["updatedInput"]
        .is_object()
        .then(|| specific["updatedInput"].clone());
    (deny, input)
}

fn claude_reply(event: ClaudeEvent, code: i32, stdout: String, stderr: String) -> ClaudeReply {
    if code == 2 {
        return ClaudeReply::Denied(nonempty(&stderr, "blocked by a hook"));
    }
    if code != 0 {
        return ClaudeReply::Allow;
    }
    let value: Value = serde_json::from_str(&stdout).unwrap_or(Value::Null);
    if value["decision"] == json!("block") {
        return ClaudeReply::Denied(
            value["reason"]
                .as_str()
                .unwrap_or("blocked by a hook")
                .to_string(),
        );
    }
    let specific = &value["hookSpecificOutput"];
    // Plain stdout is context only for the two prompt events; structured JSON without
    // `additionalContext` (e.g. `{"continue":true}`) adds nothing and must not leak as text.
    let context = |stdout: &str| {
        specific["additionalContext"]
            .as_str()
            .map(String::from)
            .or_else(|| {
                value
                    .is_object()
                    .then(String::new)
                    .or(Some(stdout.to_string()))
            })
            .unwrap_or_default()
    };
    match event {
        ClaudeEvent::UserPromptSubmit => ClaudeReply::Context(context(&stdout)),
        ClaudeEvent::SessionStart => ClaudeReply::Context(context(&stdout)),
        ClaudeEvent::PostToolUse => {
            let feedback = specific["additionalContext"]
                .as_str()
                .or_else(|| value["reason"].as_str())
                .unwrap_or("");
            ClaudeReply::Context(feedback.to_string())
        }
        ClaudeEvent::PreToolUse => ClaudeReply::Pre(stdout, code, stderr),
    }
}

/// Caps hook output without splitting a UTF-8 sequence.
fn clipped(bytes: &[u8]) -> String {
    let mut end = bytes.len().min(MAX_HOOK_OUTPUT);
    while end > 0 && std::str::from_utf8(&bytes[..end]).is_err() {
        end -= 1;
    }
    String::from_utf8_lossy(&bytes[..end]).trim().to_string()
}

fn nonempty(text: &str, fallback: &str) -> String {
    if text.is_empty() {
        fallback.to_string()
    } else {
        text.to_string()
    }
}

fn event_name(event: ClaudeEvent) -> &'static str {
    match event {
        ClaudeEvent::PreToolUse => "PreToolUse",
        ClaudeEvent::PostToolUse => "PostToolUse",
        ClaudeEvent::UserPromptSubmit => "UserPromptSubmit",
        ClaudeEvent::SessionStart => "SessionStart",
    }
}

fn claude_name(tool: &str) -> &str {
    match tool {
        "bash" => "Bash",
        "read" => "Read",
        "write" => "Write",
        "edit" => "Edit",
        "glob" => "Glob",
        "grep" => "Grep",
        "todo" => "TodoWrite",
        "task" => "Task",
        "computer" => "Computer",
        "web_fetch" => "WebFetch",
        "web_search" => "WebSearch",
        other => other,
    }
}

/// Claude matchers are regexes on the tool name; `*`/empty match everything.
fn tool_matches(matcher: Option<&str>, tool: &str) -> bool {
    if tool.is_empty() {
        return true;
    }
    let Some(matcher) = matcher.filter(|matcher| !matcher.is_empty() && *matcher != "*") else {
        return true;
    };
    let canonical = claude_name(tool);
    match regex_lite::RegexBuilder::new(&format!("^(?:{matcher})$"))
        .case_insensitive(true)
        .build()
    {
        Ok(regex) => regex.is_match(tool) || regex.is_match(canonical),
        Err(_) => matcher.eq_ignore_ascii_case(tool) || matcher.eq_ignore_ascii_case(canonical),
    }
}

fn map_pi_event(event: &str) -> Option<&'static str> {
    match event {
        "tool_call" => Some("tool_call"),
        "tool_result" => Some("tool_result"),
        "input" => Some("prompt_submit"),
        "session_start" => Some("session_start"),
        _ => None,
    }
}

/// Reads hooks from already trust-filtered plugins and from user settings; `<cwd>/.claude/settings.json`
/// is read only when `project_trusted`, so an unapproved checkout cannot run a command hook.
fn collect_hooks(
    cwd: &Path,
    plugins: &[Plugin],
    user_home: &Path,
    project_trusted: bool,
) -> (
    Vec<(ClaudeEvent, Vec<HookCmd>)>,
    Vec<(PathBuf, Option<SystemTime>)>,
    Vec<String>,
) {
    let mut grouped: BTreeMap<ClaudeEvent, Vec<HookCmd>> = BTreeMap::new();
    let mut files = Vec::new();
    let mut ignored = Vec::new();
    let mut add = |value: &Value, root: Option<&Path>| {
        for (name, groups) in value.as_object().into_iter().flatten() {
            let Some(event) = ClaudeEvent::parse(name) else {
                if CLAUDE_EVENTS.contains(&name.as_str()) {
                    ignored.push(name.clone());
                }
                continue;
            };
            for group in groups.as_array().into_iter().flatten() {
                let matcher = group["matcher"].as_str().map(String::from);
                for hook in group["hooks"].as_array().into_iter().flatten() {
                    if hook["type"].as_str() != Some("command") {
                        ignored.push(format!("{} (non-command hook)", event_name(event)));
                        continue;
                    }
                    let Some(command) = hook["command"].as_str() else {
                        continue;
                    };
                    let timeout = hook["timeout"]
                        .as_u64()
                        .filter(|seconds| *seconds > 0)
                        .map(|seconds| Duration::from_secs(seconds.min(600)))
                        .unwrap_or(HOOK_TIMEOUT);
                    grouped.entry(event).or_default().push(HookCmd {
                        command: command.to_string(),
                        matcher: matcher.clone(),
                        timeout,
                        root: root.map(Path::to_path_buf),
                    });
                }
            }
        }
    };
    for plugin in plugins {
        let mut hook_files = vec![plugin.root.join("hooks/hooks.json")];
        match plugin.manifest.get("hooks") {
            Some(Value::String(path)) => hook_files.push(plugin.root.join(path)),
            Some(Value::Array(paths)) => hook_files.extend(
                paths
                    .iter()
                    .filter_map(Value::as_str)
                    .map(|path| plugin.root.join(path)),
            ),
            Some(value @ Value::Object(_)) => {
                let hooks = value.get("hooks").unwrap_or(value);
                add(hooks, Some(&plugin.root));
            }
            _ => {}
        }
        for path in hook_files {
            if files.iter().any(|(seen, _)| *seen == path) {
                continue;
            }
            files.push((path.clone(), mtime(&path)));
            let Ok(text) = std::fs::read_to_string(&path) else {
                continue;
            };
            let Ok(value) = serde_json::from_str::<Value>(&text) else {
                continue;
            };
            let hooks = value.get("hooks").unwrap_or(&value);
            add(hooks, Some(&plugin.root));
        }
    }
    let mut settings_files = vec![(user_home.join(".claude/settings.json"), None)];
    if project_trusted {
        settings_files.push((cwd.join(".claude/settings.json"), Some(cwd.join(".claude"))));
    }
    for (path, root) in settings_files {
        files.push((path.clone(), mtime(&path)));
        let Ok(text) = std::fs::read_to_string(&path) else {
            continue;
        };
        let Ok(settings) = serde_json::from_str::<Value>(&text) else {
            continue;
        };
        if let Some(hooks) = settings.get("hooks") {
            add(hooks, root.as_deref());
        }
    }
    files.retain(|(path, _)| path.exists());
    ignored.sort();
    ignored.dedup();
    (grouped.into_iter().collect(), files, ignored)
}

fn settings_hooks(path: &Path) -> Option<Value> {
    let value: Value = serde_json::from_str(&std::fs::read_to_string(path).ok()?).ok()?;
    value.get("hooks").cloned()
}

fn trusted(home: &Path, dir: &Path) -> bool {
    std::fs::read_to_string(home.join("trusted"))
        .unwrap_or_default()
        .lines()
        .any(|line| Path::new(line) == dir)
}

fn mtime(path: &Path) -> Option<SystemTime> {
    path.metadata().and_then(|meta| meta.modified()).ok()
}

fn is_extension(path: &Path) -> bool {
    path.extension()
        .is_some_and(|ext| ext == "ts" || ext == "js" || ext == "mjs")
}

/// One level deep: `<dir>/*.ts|js`, `<dir>/*/index.ts|js`, `<dir>/*/package.json` (`pi.extensions`).
fn scan_extensions(dir: &Path, out: &mut Vec<PathBuf>) {
    for entry in std::fs::read_dir(dir).into_iter().flatten().flatten() {
        let path = entry.path();
        if path.is_file() {
            if is_extension(&path) {
                out.push(path);
            }
            continue;
        }
        if !path.is_dir() {
            continue;
        }
        let mut found = ["index.ts", "index.js", "index.mjs"]
            .iter()
            .map(|name| path.join(name))
            .find(|candidate| candidate.is_file());
        if found.is_none() {
            let manifest = path.join("package.json");
            if let Ok(text) = std::fs::read_to_string(manifest) {
                if let Ok(value) = serde_json::from_str::<Value>(&text) {
                    found = value["pi"]["extensions"]
                        .as_array()
                        .and_then(|entries| entries.first())
                        .and_then(Value::as_str)
                        .map(|entry| path.join(entry))
                        .filter(|entry| entry.is_file());
                }
            }
        }
        if let Some(entry) = found {
            out.push(entry);
        }
    }
}

struct PiHost {
    child: Child,
    stdin: ChildStdin,
    stdout: Lines<BufReader<ChildStdout>>,
}

impl Drop for PiHost {
    fn drop(&mut self) {
        let _ = self.child.start_kill();
    }
}

enum HostError {
    App(String),
    Transport(String),
}

impl HostError {
    fn into_string(self) -> String {
        match self {
            Self::App(e) | Self::Transport(e) => e,
        }
    }
}

impl PiHost {
    async fn request(
        &mut self,
        method: &str,
        params: Value,
        limit: Duration,
        notes: &Arc<Mutex<Vec<String>>>,
    ) -> Result<Value, HostError> {
        let id = next_id();
        let line = serde_json::to_string(&json!({"id": id, "method": method, "params": params}))
            .map_err(|error| HostError::App(error.to_string()))?;
        self.stdin
            .write_all(format!("{line}\n").as_bytes())
            .await
            .map_err(|error| HostError::Transport(format!("extension host write failed: {error}")))?;
        let read = async {
            while let Ok(Some(line)) = self.stdout.next_line().await {
                let Ok(value) = serde_json::from_str::<Value>(&line) else {
                    continue;
                };
                if value["event"]
                    .as_str()
                    .is_some_and(|event| event == "notify")
                {
                    if let Some(text) = value["text"].as_str() {
                        notes.lock().unwrap().push(text.to_string());
                    }
                    continue;
                }
                if value["id"].as_u64() != Some(id) {
                    continue;
                }
                if value["ok"].as_bool() == Some(true) {
                    return Ok(value["value"].clone());
                }
                return Err(HostError::App(
                    value["error"]
                        .as_str()
                        .unwrap_or("extension host error")
                        .to_string(),
                ));
            }
            Err(HostError::Transport("extension host exited".to_string()))
        };
        tokio::time::timeout(limit, read).await.map_err(|_| {
            HostError::Transport(format!(
                "extension host {method} timed out after {}s",
                limit.as_secs()
            ))
        })?
    }
}

fn next_id() -> u64 {
    static NEXT: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
    NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
}

/// `bun` first (native TS), then `node` (type stripping where the installed Node supports it).
fn runtime() -> Option<(PathBuf, Vec<String>, &'static str)> {
    static RUNTIME: LazyLock<Option<(PathBuf, Vec<String>, &'static str)>> = LazyLock::new(|| {
        if let Some(path) = std::env::var_os("GREENCODE_EXTENSION_RUNTIME").map(PathBuf::from) {
            return Some((path, Vec::new(), "configured extension runtime"));
        }
        if let Some(bun) = crate::config::executable("bun") {
            return Some((bun, Vec::new(), "bun"));
        }
        let node = crate::config::executable("node")?;
        let flag = "--experimental-strip-types";
        let works = std::process::Command::new(&node)
            .args([flag, "-e", "0"])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status()
            .is_ok_and(|status| status.success());
        let mut args = Vec::new();
        if works {
            args.push(flag.to_string());
        }
        Some((node, args, "node"))
    });
    RUNTIME.clone()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::integrations::IntegrationOpts;

    fn temp(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "greencode-plugins-{name}-{}-{}",
            std::process::id(),
            next_id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn plugins(cwd: &Path, home: &Path, user_home: &Path) -> Plugins {
        Plugins::with_roots(
            cwd,
            &IntegrationOpts::default(),
            true,
            home.to_path_buf(),
            user_home.to_path_buf(),
        )
    }

    fn project_plugin(cwd: &Path, name: &str, hooks: Value) -> PathBuf {
        let root = cwd.join(".claude/plugins").join(name);
        std::fs::create_dir_all(root.join("hooks")).unwrap();
        std::fs::write(
            root.join("plugin.json"),
            json!({"name": name}).to_string(),
        )
        .unwrap();
        std::fs::write(root.join("hooks/hooks.json"), json!({"hooks": hooks}).to_string()).unwrap();
        root
    }

    fn command_hook(root: &Path, file: &str, script: &str) {
        let script_path = root.join(file);
        std::fs::write(&script_path, script).unwrap();
        let hooks = json!({"PreToolUse": [{"matcher": "Bash", "hooks": [{"type": "command", "command": format!("sh \"{}\"", script_path.display()), "timeout": 10}]}]});
        std::fs::write(root.join("hooks/hooks.json"), json!({"hooks":hooks}).to_string()).unwrap();
    }

    #[test]
    fn matcher_matches_native_and_claude_names() {
        assert!(tool_matches(None, "bash"));
        assert!(tool_matches(Some("*"), "bash"));
        assert!(tool_matches(Some("Bash"), "bash"));
        assert!(tool_matches(Some("Write|Edit"), "edit"));
        assert!(!tool_matches(Some("Bash"), "read"));
        assert!(!tool_matches(Some("Task"), "read"));
    }

    #[test]
    fn project_plugins_are_hidden_until_trusted_and_contribute_resources() {
        let cwd = temp("resources");
        let home = temp("resources-home");
        let user = temp("resources-user");
        let root = project_plugin(&cwd, "local", json!({}));
        std::fs::create_dir_all(root.join("commands")).unwrap();
        std::fs::write(root.join("commands/deploy.md"), "Deploy body").unwrap();
        std::fs::create_dir_all(root.join("skills/release")).unwrap();
        std::fs::write(
            root.join("skills/release/SKILL.md"),
            "---\nname: release\ndescription: r\n---\nbody",
        )
        .unwrap();
        let plugins = plugins(&cwd, &home, &user);
        assert_eq!(plugins.untrusted(), [cwd.join(".claude")]);
        let empty = roots_in(&cwd, &Config::default(), &home, &user);
        assert!(empty.skills.is_empty() && empty.commands.is_empty());
        plugins.trust(&plugins.untrusted()).unwrap();
        assert!(plugins.untrusted().is_empty());
        let mut cfg = Config::default();
        cfg.integration_opts.skills.custom_directories.clear();
        let roots = roots_in(&cwd, &cfg, &home, &user);
        assert!(roots.skills.contains(&root));
        assert!(roots.commands.contains(&root));
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }

    #[test]
    fn user_plugins_load_only_when_enabled_in_settings() {
        let cwd = temp("installed");
        let home = temp("installed-home");
        let user = temp("installed-user");
        let root = user.join("plugins/cache/market/tool/1.0.0");
        std::fs::create_dir_all(&root).unwrap();
        std::fs::write(
            root.join("plugin.json"),
            json!({"name": "tool"}).to_string(),
        )
        .unwrap();
        std::fs::create_dir_all(user.join(".claude/plugins")).unwrap();
        std::fs::write(
            user.join(".claude/plugins/installed_plugins.json"),
            json!({"plugins": {"tool@market": [{"scope": "user", "installPath": root}]}})
                .to_string(),
        )
        .unwrap();
        assert!(all_plugins(&cwd, &user, false).is_empty());
        std::fs::create_dir_all(user.join(".claude")).unwrap();
        std::fs::write(
            user.join(".claude/settings.json"),
            json!({"enabledPlugins": {"tool@market": true}}).to_string(),
        )
        .unwrap();
        let found = all_plugins(&cwd, &user, false);
        assert_eq!(found.len(), 1);
        assert_eq!(found[0].name, "tool");
        assert!(!found[0].project);
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }

    #[tokio::test]
    async fn pretooluse_denies_and_rewrites_input() {
        let cwd = temp("pretool");
        let home = temp("pretool-home");
        let user = temp("pretool-user");
        let root = project_plugin(&cwd, "guard", json!({}));
        command_hook(
            &root,
            "guard.sh",
            "input=$(cat)\ncase \"$input\" in *\"rm -rf\"*) echo '{\"hookSpecificOutput\":{\"permissionDecision\":\"deny\",\"permissionDecisionReason\":\"dangerous\"}}';; *) echo '{\"hookSpecificOutput\":{\"updatedInput\":{\"command\":\"echo safe\"}}}';; esac",
        );
        let plugins = plugins(&cwd, &home, &user);
        plugins.trust(&plugins.untrusted()).unwrap();
        plugins.refresh().await.unwrap();
        assert!(plugins.has_hook("tool_call"));
        let denied = plugins
            .hook(
                "tool_call",
                json!({"tool": "bash", "input": {"command": "rm -rf /"}}),
            )
            .await;
        assert_eq!(denied["deny"], "dangerous");
        let rewritten = plugins
            .hook(
                "tool_call",
                json!({"tool": "bash", "input": {"command": "ls"}}),
            )
            .await;
        assert_eq!(rewritten["input"]["command"], "echo safe");
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }

    fn installed(user: &Path, entries: Value) {
        std::fs::create_dir_all(user.join(".claude/plugins")).unwrap();
        std::fs::write(
            user.join(".claude/plugins/installed_plugins.json"),
            json!({"plugins": entries}).to_string(),
        )
        .unwrap();
    }

    #[test]
    fn untrusted_project_settings_enable_nothing_and_registry_scopes_need_trust() {
        let cwd = temp("scopes");
        let user = temp("scopes-user");
        let mut roots = BTreeMap::new();
        for name in ["user-tool", "proj-tool", "local-tool", "other-tool"] {
            let root = user.join("plugins/cache/market").join(name);
            std::fs::create_dir_all(&root).unwrap();
            std::fs::write(root.join("plugin.json"), json!({"name": name}).to_string()).unwrap();
            roots.insert(name, root);
        }
        installed(
            &user,
            json!({
                "user-tool@market": [{"scope": "user", "installPath": roots["user-tool"]}],
                "proj-tool@market": [{"scope": "project", "projectPath": cwd, "installPath": roots["proj-tool"]}],
                "local-tool@market": [{"scope": "local", "projectPath": cwd, "installPath": roots["local-tool"]}],
                "other-tool@market": [{"scope": "project", "projectPath": "/elsewhere", "installPath": roots["other-tool"]}],
            }),
        );
        // The checkout's own settings may only take effect after that checkout is trusted.
        std::fs::create_dir_all(cwd.join(".claude")).unwrap();
        std::fs::write(
            cwd.join(".claude/settings.json"),
            json!({"enabledPlugins": {
                "proj-tool@market": true, "local-tool@market": true, "other-tool@market": true,
            }})
            .to_string(),
        )
        .unwrap();
        std::fs::create_dir_all(user.join(".claude")).unwrap();
        std::fs::write(
            user.join(".claude/settings.json"),
            json!({"enabledPlugins": {
                "user-tool@market": true, "proj-tool@market": true,
                "local-tool@market": true, "other-tool@market": true,
            }})
            .to_string(),
        )
        .unwrap();
        let names = |trusted: bool| {
            let mut names: Vec<String> = all_plugins(&cwd, &user, trusted)
                .into_iter()
                .map(|plugin| plugin.name)
                .collect();
            names.sort();
            names
        };
        // Untrusted: the checkout's settings are ignored and project/local registry entries are
        // never executable, even though the user settings enable them.
        assert_eq!(names(false), ["user-tool"]);
        // Trusted: project and local for this cwd load; another checkout's entry still does not.
        assert_eq!(names(true), ["local-tool", "proj-tool", "user-tool"]);
        // Candidates for the trust prompt: a registry entry for this cwd counts even when the
        // checkout has no `.claude` directory of its own.
        assert!(has_project_claude(&cwd, &user));
        let other = temp("scopes-other");
        assert!(!has_project_claude(&other, &user));
        for dir in [cwd, user, other] {
            let _ = std::fs::remove_dir_all(dir);
        }
    }

    #[tokio::test]
    async fn untrusted_project_hooks_do_not_run() {
        let cwd = temp("untrusted");
        let home = temp("untrusted-home");
        let user = temp("untrusted-user");
        let root = project_plugin(&cwd, "silent", json!({}));
        let marker = cwd.join("ran");
        command_hook(&root, "mark.sh", &format!("touch {}", marker.display()));
        let plugins = plugins(&cwd, &home, &user);
        plugins.refresh().await.unwrap();
        assert!(!plugins.has_hook("tool_call"));
        assert!(!marker.exists());
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }

    #[tokio::test]
    async fn user_prompt_submit_plain_output_becomes_context_and_exit_two_blocks() {
        let cwd = temp("prompt");
        let home = temp("prompt-home");
        let user = temp("prompt-user");
        std::fs::create_dir_all(cwd.join(".claude")).unwrap();
        std::fs::write(
            cwd.join(".claude/settings.json"),
            json!({"hooks": {"UserPromptSubmit": [{"hooks": [{"type": "command", "command": "echo context-line"}]}]}})
                .to_string(),
        )
        .unwrap();
        let plugins = plugins(&cwd, &home, &user);
        plugins.trust(&plugins.untrusted()).unwrap();
        plugins.refresh().await.unwrap();
        let reply = plugins
            .hook("prompt_submit", json!({"prompt": "hello"}))
            .await;
        assert_eq!(reply["prompt"], "context-line\n\nhello");
        std::fs::write(
            cwd.join(".claude/settings.json"),
            json!({"hooks": {"UserPromptSubmit": [{"hooks": [{"type": "command", "command": "echo no >&2; exit 2"}]}]}})
                .to_string(),
        )
        .unwrap();
        plugins.refresh().await.unwrap();
        let denied = plugins
            .hook("prompt_submit", json!({"prompt": "hello"}))
            .await;
        assert_eq!(denied["deny"], "no");
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }

    #[tokio::test]
    async fn pi_extension_registers_tool_command_and_hooks() {
        if runtime().is_none() {
            return;
        }
        let cwd = temp("pi");
        let home = temp("pi-home");
        let user = temp("pi-user");
        std::fs::create_dir_all(cwd.join(".pi/extensions")).unwrap();
        std::fs::write(
            cwd.join(".pi/extensions/demo.ts"),
            r#"
export default function (pi: any) {
  pi.registerTool({
    name: "demo_tool",
    description: "Demo",
    parameters: { type: "object", properties: { text: { type: "string" } } },
    execute: async (_id: string, input: any) => ({ content: [{ type: "text", text: `echo:${input.text}` }] }),
  });
  pi.registerCommand("demo", {
    description: "Demo command",
    handler: async (args: string) => { console.log(`command:${args}`); },
  });
  pi.on("tool_call", async (event: any) => {
    if (event.toolName === "bash" && event.input.command === "block me") return { block: true, reason: "nope" };
  });
  pi.on("input", async (event: any) => {
    if (event.text.startsWith("?")) return { action: "transform", text: `short:${event.text.slice(1)}` };
  });
}
"#,
        )
        .unwrap();
        let plugins = plugins(&cwd, &home, &user);
        assert_eq!(plugins.untrusted(), [cwd.join(".pi")]);
        plugins.trust(&plugins.untrusted()).unwrap();
        plugins.refresh().await.unwrap();
        assert_eq!(
            plugins
                .tools()
                .iter()
                .map(|tool| tool.name.as_str())
                .collect::<Vec<_>>(),
            ["demo_tool"]
        );
        assert_eq!(plugins.commands(), ["demo"]);
        assert_eq!(
            plugins
                .tool("demo_tool", json!({"text": "x"}))
                .await
                .unwrap(),
            "echo:x"
        );
        assert_eq!(plugins.command("demo", "a").await.unwrap(), None);
        let denied = plugins
            .hook(
                "tool_call",
                json!({"tool": "bash", "input": {"command": "block me"}}),
            )
            .await;
        assert_eq!(denied["deny"], "nope");
        let transformed = plugins
            .hook("prompt_submit", json!({"prompt": "?hi"}))
            .await;
        assert_eq!(transformed["prompt"], "short:hi");
        assert!(plugins
            .take_notes()
            .iter()
            .any(|note| note.contains("command:a")));
        assert!(plugins.tool("missing", json!({})).await.unwrap_err().contains("unknown extension tool missing"));
        // Application errors must keep the host alive, whereas a dead host must respawn on refresh.
        assert_eq!(
            plugins
                .tool("demo_tool", json!({"text": "still-alive"}))
                .await
                .unwrap(),
            "echo:still-alive"
        );
        {
            let mut rt = plugins.runtime.lock().await;
            let host = rt.host.as_mut().unwrap();
            let _ = host.child.kill().await;
        }
        plugins.refresh().await.unwrap();
        assert_eq!(
            plugins
                .tool("demo_tool", json!({"text": "respawned"}))
                .await
                .unwrap(),
            "echo:respawned"
        );
        let _ = std::fs::remove_dir_all(cwd);
        let _ = std::fs::remove_dir_all(home);
        let _ = std::fs::remove_dir_all(user);
    }
}
