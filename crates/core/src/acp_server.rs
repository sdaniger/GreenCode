//! ACP v1 over newline-delimited JSON-RPC on stdio.
use crate::{config::Config, permission::{Mode, Perms}, session::{Meta, Session}, Block, Command, Decision, Event, Role};
use anyhow::{bail, ensure, Context, Result};
use serde_json::{json, Value};
use std::{collections::HashMap, path::Path, sync::{Arc, Mutex, atomic::{AtomicU64, Ordering}}};
use tokio::{io::{AsyncBufReadExt, AsyncWriteExt, BufReader}, sync::{mpsc, oneshot}, task::JoinSet};

type Out = mpsc::UnboundedSender<Value>;
type Approvals = Arc<Mutex<HashMap<u64, oneshot::Sender<Decision>>>>;
struct Thread {
    command: mpsc::UnboundedSender<Command>,
    events: Arc<tokio::sync::Mutex<mpsc::UnboundedReceiver<Event>>>,
    cancelled: Arc<std::sync::atomic::AtomicBool>,
}

fn response(id: Value, result: Result<Value>) -> Value {
    match result {
        Ok(data) => json!({"jsonrpc":"2.0","id":id,"result":data}),
        Err(error) => fault(id, -32000, &format!("{error:#}")),
    }
}

fn fault(id: Value, code: i64, message: &str) -> Value {
    json!({"jsonrpc":"2.0","id":id,"error":{"code":code,"message":message}})
}

fn update(out: &Out, session: &str, update: Value) -> Result<()> {
    out.send(json!({"jsonrpc":"2.0","method":"session/update","params":{"sessionId":session,"update":update}}))?;
    Ok(())
}

fn text(kind: &str, text: &str) -> Value {
    json!({"sessionUpdate":kind,"content":{"type":"text","text":text}})
}

fn open(cfg: &Arc<Config>, threads: &mut HashMap<String, Thread>, out: &Out, params: &Value, load: bool) -> Result<Value> {
    ensure!(params["mcpServers"].is_null() || params["mcpServers"].as_array().is_some_and(Vec::is_empty),
        "client-supplied MCP servers are not supported; configure them in GreenCode");
    let cwd = Path::new(params["cwd"].as_str().context("cwd is required")?);
    ensure!(cwd.is_absolute(), "cwd must be an absolute path");
    let cwd = cwd.canonicalize()?;
    ensure!(cwd.is_dir(), "cwd must be a directory");
    // ACP clients grant each requested permission; do not inherit the GUI's Full default.
    let mode = if cfg.mode == Mode::Full { Mode::Ask } else { cfg.mode };
    if let Some(policy) = &cfg.policy { policy.check_mode(mode)?; }
    let (meta, history) = if load {
        let id = params["sessionId"].as_str().context("sessionId is required")?;
        ensure!(!threads.contains_key(id), "session is already loaded");
        ensure!(!crate::handoff::is_open(id) && !crate::delegate::is_running(id), "session is in use");
        let (meta, history) = Session::load(id)?;
        ensure!(meta.id == id && meta.backend == "native" && meta.cwd.canonicalize()? == cwd,
            "session is not a native session in this workspace");
        (meta, history)
    } else {
        let meta = Meta::new(cwd, cfg.model.clone(), "native".into());
        Session::create(&meta)?;
        (meta, Vec::new())
    };
    let id = meta.id.clone();
    for message in history {
        let role = if message.role == Role::User { "user_message_chunk" } else { "agent_message_chunk" };
        for block in message.content {
            if let Block::Text { text: chunk } = block {
                if !crate::context::is_update(&chunk) { update(out, &id, text(role, &chunk))?; }
            }
        }
    }
    let (command, events) = crate::spawn(&tokio::runtime::Handle::current(), cfg.clone(), meta, Arc::new(Perms::new(mode)));
    threads.insert(id.clone(), Thread { command, events: Arc::new(tokio::sync::Mutex::new(events)), cancelled: Default::default() });
    Ok(if load { json!({}) } else { json!({"sessionId":id}) })
}

fn prompt(params: &Value) -> Result<String> {
    let mut chunks = Vec::new();
    for block in params["prompt"].as_array().context("prompt must be an array")? {
        ensure!(block["type"] == "text", "only text prompts are supported");
        chunks.push(block["text"].as_str().context("text content is required")?);
    }
    let prompt = chunks.join("\n");
    ensure!(!prompt.trim().is_empty(), "prompt is empty");
    Ok(prompt)
}

async fn turn(out: &Out, session: &str, events: &mut mpsc::UnboundedReceiver<Event>, cancelled: &std::sync::atomic::AtomicBool, approvals: &Approvals) -> Result<Value> {
    static NEXT: AtomicU64 = AtomicU64::new(1);
    let mut pending = Vec::new();
    let mut failure = None;
    let result = async {
        while let Some(event) = events.recv().await {
            let data = match event {
                Event::Text(chunk) => text("agent_message_chunk", &chunk),
                Event::Thinking(chunk) => text("agent_thought_chunk", &chunk),
                Event::ToolStart { id, name, input } => json!({"sessionUpdate":"tool_call","toolCallId":id,"title":name,"status":"in_progress","rawInput":input}),
                Event::ToolEnd { id, output, is_error } => json!({"sessionUpdate":"tool_call_update","toolCallId":id,"status":if is_error {"failed"} else {"completed"},"content":[{"type":"content","content":{"type":"text","text":output}}]}),
                Event::Permission { tool, summary, reply } => {
                    let id = NEXT.fetch_add(1, Ordering::Relaxed);
                    pending.push(id);
                    approvals.lock().unwrap().insert(id, reply);
                    let call = format!("permission-{id}");
                    out.send(json!({"jsonrpc":"2.0","id":id,"method":"session/request_permission","params":{
                        "sessionId":session,"toolCall":{"toolCallId":call,"title":format!("{tool}: {summary}")},
                        "options":[{"optionId":"allow","name":"Allow once","kind":"allow_once"},{"optionId":"deny","name":"Deny","kind":"reject_once"}]
                    }}))?;
                    continue;
                }
                Event::Dialog { reply, .. } => { let _ = reply.send(json!({"cancelled":true})); continue; }
                Event::Error(error) => { failure = Some(error); continue; }
                Event::Done { waiting_for_delegates: true } if !cancelled.load(Ordering::Relaxed) && failure.is_none() => continue,
                Event::Done { .. } => {
                    if cancelled.load(Ordering::Relaxed) { return Ok(json!({"stopReason":"cancelled"})); }
                    if let Some(error) = failure { bail!(error); }
                    return Ok(json!({"stopReason":"end_turn"}));
                }
                _ => continue,
            };
            update(out, session, data)?;
        }
        bail!("native session closed during prompt")
    }.await;
    let mut approvals = approvals.lock().unwrap();
    for id in pending { approvals.remove(&id); }
    result
}

pub async fn stdio(cfg: Config) -> Result<()> {
    crate::tools::SANDBOX.store(cfg.sandbox, Ordering::Relaxed);
    let cfg = Arc::new(cfg);
    let mut input = BufReader::new(tokio::io::stdin()).lines();
    let (out, mut output) = mpsc::unbounded_channel::<Value>();
    let writer = tokio::spawn(async move {
        let mut stdout = tokio::io::stdout();
        while let Some(value) = output.recv().await {
            stdout.write_all(format!("{value}\n").as_bytes()).await?;
            stdout.flush().await?;
        }
        Ok::<_, std::io::Error>(())
    });
    let mut threads = HashMap::<String, Thread>::new();
    let mut turns = JoinSet::new();
    let approvals = Approvals::default();
    let mut initialized = false;
    while let Some(line) = input.next_line().await? {
        while turns.try_join_next().is_some() {}
        let Ok(request) = serde_json::from_str::<Value>(&line) else {
            out.send(fault(Value::Null, -32700, "Parse error"))?;
            continue;
        };
        let id = request.get("id").cloned();
        if request["jsonrpc"] != "2.0" {
            out.send(fault(id.unwrap_or_default(), -32600, "Invalid Request"))?;
            continue;
        }
        let Some(method) = request["method"].as_str() else {
            if let Some(reply) = id.and_then(|id| id.as_u64()).and_then(|id| approvals.lock().unwrap().remove(&id)) {
                let outcome = &request["result"]["outcome"];
                let allow = request.get("error").is_none() && outcome["outcome"] == "selected" && outcome["optionId"] == "allow";
                let _ = reply.send(if allow { Decision::Allow } else { Decision::Deny });
            }
            continue;
        };
        let params = &request["params"];
        let session = params["sessionId"].as_str().unwrap_or_default();
        if method == "session/cancel" && id.is_none() {
            if let Some(thread) = threads.get(session).filter(|thread| thread.events.try_lock().is_err()) {
                thread.cancelled.store(true, Ordering::Relaxed);
                let _ = thread.command.send(Command::Cancel);
            }
            continue;
        }
        let Some(id) = id else { continue; };
        let result = match method {
            "initialize" => {
                initialized = true;
                Ok(json!({"protocolVersion":1,"agentInfo":{"name":"greencode","title":"GreenCode","version":env!("CARGO_PKG_VERSION")},"agentCapabilities":{"loadSession":true},"authMethods":[]}))
            }
            _ if !initialized => Err(anyhow::anyhow!("initialize first")),
            "session/new" | "session/load" => open(&cfg, &mut threads, &out, params, method == "session/load"),
            "session/prompt" => {
                let prepared = (|| {
                    let thread = threads.get(session).context("unknown session")?;
                    let prompt = prompt(params)?;
                    let mut events = thread.events.clone().try_lock_owned().map_err(|_| anyhow::anyhow!("session has an active prompt"))?;
                    while events.try_recv().is_ok() {} // discard idle events from the previous turn
                    thread.cancelled.store(false, Ordering::Relaxed);
                    thread.command.send(Command::Prompt(prompt))?;
                    Ok::<_, anyhow::Error>((thread.cancelled.clone(), events))
                })();
                match prepared {
                    Err(error) => Err(error),
                    Ok((cancelled, mut events)) => {
                        let (out, session, approvals) = (out.clone(), session.to_owned(), approvals.clone());
                        turns.spawn(async move {
                            let result = turn(&out, &session, &mut events, &cancelled, &approvals).await;
                            drop(events);
                            let _ = out.send(response(id, result));
                        });
                        continue;
                    }
                }
            }
            _ => { out.send(fault(id, -32601, "Method not found"))?; continue; }
        };
        out.send(response(id, result))?;
    }
    for thread in threads.values() { let _ = thread.command.send(Command::Cancel); }
    turns.shutdown().await;
    drop(out);
    writer.await??;
    Ok(())
}
