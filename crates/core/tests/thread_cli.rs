use serde_json::Value;
use std::{io::Write, process::{Command, Stdio}};
use tokio::{io::{AsyncReadExt, AsyncWriteExt}, net::TcpListener};

fn sse(text: &str) -> String {
    let delta = serde_json::json!({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":text}});
    format!(
        "data: {{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{{\"type\":\"text\",\"text\":\"\"}}}}\n\n\
         data: {delta}\n\n\
         data: {{\"type\":\"message_delta\",\"delta\":{{\"stop_reason\":\"end_turn\"}},\"usage\":{{\"output_tokens\":1}}}}\n\n"
    )
}

/// Accepts one fake Anthropic request per queued reply.
fn fake_provider(listener: TcpListener, replies: Vec<String>) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        for reply in replies {
            let (mut socket, _) = listener.accept().await.unwrap();
            let mut buf = Vec::new();
            let mut chunk = [0; 4096];
            loop {
                let n = socket.read(&mut chunk).await.unwrap();
                assert!(n > 0);
                buf.extend_from_slice(&chunk[..n]);
                if let Some(end) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                    let head = String::from_utf8_lossy(&buf[..end]).to_lowercase();
                    let len: usize = head.lines().find_map(|line| line.strip_prefix("content-length:")).unwrap().trim().parse().unwrap();
                    if buf.len() >= end + 4 + len {
                        break;
                    }
                }
            }
            socket.write_all(format!("HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\nconnection: close\r\n\r\n{reply}").as_bytes()).await.unwrap();
        }
    })
}

#[tokio::test(flavor = "multi_thread")]
async fn thread_cli_starts_lists_shows_and_sends_with_json() {
    let root = std::env::temp_dir().join(format!("greencode-thread-cli-{}", std::process::id()));
    let home = root.join("home");
    let project = root.join("project");
    std::fs::create_dir_all(&home).unwrap();
    std::fs::create_dir_all(&project).unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let provider = fake_provider(listener, vec![sse("first reply"), sse("second reply")]);
    std::fs::write(
        home.join("config.toml"),
        format!("model = \"local/test\"\n[providers.local]\nkind = \"anthropic\"\nbase_url = \"http://{addr}\"\napi_key = \"test\"\n"),
    ).unwrap();
    let binary = env!("CARGO_BIN_EXE_greencode-cli");
    let run = |args: &[&str]| {
        Command::new(binary).args(args)
            .env("GREENCODE_HOME", &home)
            .env("GREENCODE_NO_LAUNCHCTL", "1")
            .current_dir(&project)
            .output()
            .unwrap()
    };

    let started = run(&["thread", "start", "--project", project.to_str().unwrap(), "--backend", "native", "--model", "local/test", "--wait", "--json", "hello thread"]);
    assert!(started.status.success(), "{}", String::from_utf8_lossy(&started.stderr));
    let start: Value = serde_json::from_slice(&started.stdout).unwrap_or_else(|e| panic!("{e}: {}", String::from_utf8_lossy(&started.stdout)));
    let id = start["id"].as_str().unwrap().to_string();
    assert_eq!(start["running"], false);
    assert_eq!(start["text"], "first reply");

    let listed = run(&["thread", "list", "--json"]);
    assert!(listed.status.success(), "{}", String::from_utf8_lossy(&listed.stderr));
    let list: Value = serde_json::from_slice(&listed.stdout).unwrap();
    let thread = list.as_array().unwrap().iter().find(|m| m["id"] == id.as_str()).expect("started thread is listed");
    assert_eq!(thread["title"], "hello thread");

    let shown = run(&["thread", "show", &id, "--json"]);
    assert!(shown.status.success(), "{}", String::from_utf8_lossy(&shown.stderr));
    let shown: Value = serde_json::from_slice(&shown.stdout).unwrap();
    assert_eq!(shown["meta"]["id"], id.as_str());
    let messages = shown["messages"].as_array().unwrap();
    assert!(messages.iter().any(|m| m["role"] == "user" && m["content"][0]["text"] == "hello thread"), "{shown}");
    assert!(messages.iter().any(|m| m["role"] == "assistant" && m["content"][0]["text"] == "first reply"), "{shown}");

    let mut child = Command::new(binary)
        .args(["thread", "send", &id, "--wait", "--json", "-"])
        .env("GREENCODE_HOME", &home)
        .current_dir(&project)
        .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
        .spawn().unwrap();
    child.stdin.take().unwrap().write_all(b"second question\n").unwrap();
    let sent = child.wait_with_output().unwrap();
    assert!(sent.status.success(), "{}", String::from_utf8_lossy(&sent.stderr));
    let sent: Value = serde_json::from_slice(&sent.stdout).unwrap();
    assert_eq!(sent["id"], id.as_str());
    assert_eq!(sent["text"], "second reply");

    let usage = run(&["thread", "show", "--json"]);
    assert_eq!(usage.status.code(), Some(2));
    assert!(String::from_utf8_lossy(&usage.stderr).contains("thread show needs exactly one thread ID"));

    provider.abort();
    std::fs::remove_dir_all(root).unwrap();
}

#[tokio::test(flavor = "multi_thread")]
async fn output_schema_writes_only_a_valid_final_answer() {
    let root = tempfile::tempdir().unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let progress = sse("Checking the project").replace(
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}",
        concat!(
            "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"name\":\"glob\",\"id\":\"call1\",\"input\":{}}}\n\n",
            "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"pattern\\\":\\\"*.toml\\\"}\"}}\n\n",
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":1}}",
        ),
    );
    let provider = fake_provider(listener, vec![progress, sse(r#"{"count":2}"#), sse(r#"{"count":0}"#), sse("not JSON")]);
    std::fs::write(root.path().join("config.toml"), format!(
        "model = \"local/test\"\n[providers.local]\nkind = \"anthropic\"\nbase_url = \"http://{addr}\"\napi_key = \"test\"\n"
    )).unwrap();
    std::fs::write(root.path().join("schema.json"), r##"{
        "type":"object","required":["count"],"additionalProperties":false,
        "$defs":{"count":{"type":"integer","minimum":1}},
        "properties":{"count":{"$ref":"#/$defs/count"}}
    }"##).unwrap();
    let run = || Command::new(env!("CARGO_BIN_EXE_greencode-cli"))
        .args(["-p", "Count files", "--tools", "glob", "--output-schema", "schema.json"])
        .env("GREENCODE_HOME", root.path())
        .current_dir(root.path())
        .output().unwrap();
    let valid = run();
    assert!(valid.status.success(), "{}", String::from_utf8_lossy(&valid.stderr));
    assert_eq!(valid.stdout, b"{\"count\":2}\n");
    for expected in ["does not match the output schema", "is not one JSON value"] {
        let invalid = run();
        assert!(!invalid.status.success());
        assert!(invalid.stdout.is_empty());
        assert!(String::from_utf8_lossy(&invalid.stderr).contains(expected), "{invalid:?}");
    }
    provider.await.unwrap();
}

#[tokio::test]
async fn acp_streams_a_turn_and_cancels_a_pending_approval() {
    use serde_json::json;
    use tokio::io::{AsyncBufReadExt, BufReader};
    use std::time::Duration;

    let root = tempfile::tempdir().unwrap();
    let workspace = root.path().join("project");
    std::fs::create_dir(&workspace).unwrap();
    let home = root.path().join("home");
    std::fs::create_dir(&home).unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let tool = sse("Need permission").replace(
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}",
        concat!(
            "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"name\":\"write\",\"id\":\"call1\",\"input\":{}}}\n\n",
            "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"refused.txt\\\",\\\"content\\\":\\\"private\\\"}\"}}\n\n",
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":1}}",
        ),
    );
    let provider = fake_provider(listener, vec![tool.clone(), sse("Denied as requested"), tool]);
    std::fs::write(home.join("config.toml"), format!(
        "model = \"local/test\"\nextensions_enabled = false\n[providers.local]\nkind = \"anthropic\"\nbase_url = \"http://{addr}\"\napi_key = \"test\"\n"
    )).unwrap();
    let start = || tokio::process::Command::new(env!("CARGO_BIN_EXE_greencode-cli"))
        .arg("acp").current_dir(&workspace).env("GREENCODE_HOME", &home)
        .env("HOME", root.path()).env("GREENCODE_POLICY", root.path().join("no-policy"))
        .stdin(Stdio::piped()).stdout(Stdio::piped()).kill_on_drop(true).spawn().unwrap();
    async fn send(input: &mut tokio::process::ChildStdin, value: Value) {
        input.write_all(format!("{value}\n").as_bytes()).await.unwrap();
        input.flush().await.unwrap();
    }
    async fn next(lines: &mut tokio::io::Lines<BufReader<tokio::process::ChildStdout>>) -> Value {
        let row = tokio::time::timeout(Duration::from_secs(5), lines.next_line()).await
            .expect("ACP message timed out").unwrap().expect("ACP closed stdout");
        serde_json::from_str(&row).unwrap()
    }
    let init = json!({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":1,"clientCapabilities":{}}});
    let mut child = start();
    let mut input = child.stdin.take().unwrap();
    let mut lines = BufReader::new(child.stdout.take().unwrap()).lines();
    send(&mut input, init.clone()).await;
    assert_eq!(next(&mut lines).await["result"]["agentCapabilities"]["loadSession"], true);
    send(&mut input, json!({"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":workspace,"mcpServers":[]}})).await;
    let session = next(&mut lines).await["result"]["sessionId"].as_str().unwrap().to_owned();
    for id in [3, 4] {
        send(&mut input, json!({"jsonrpc":"2.0","id":id,"method":"session/prompt","params":{
            "sessionId":session,"prompt":[{"type":"text","text":format!("Request {id}")}]
        }})).await;
        let mut requested = false;
        let mut chunks = String::new();
        loop {
            let row = next(&mut lines).await;
            if row["method"] == "session/request_permission" {
                requested = true;
                assert!(row["params"]["toolCall"]["title"].as_str().unwrap().contains("refused.txt"));
                if id == 3 {
                    send(&mut input, json!({"jsonrpc":"2.0","id":row["id"],"result":{"outcome":{"outcome":"selected","optionId":"deny"}}})).await;
                } else {
                    send(&mut input, json!({"jsonrpc":"2.0","method":"session/cancel","params":{"sessionId":session}})).await;
                }
            } else if row["id"] == id {
                assert_eq!(row["result"]["stopReason"], if id == 3 { "end_turn" } else { "cancelled" }, "{row}");
                break;
            } else if row["params"]["update"]["sessionUpdate"] == "agent_message_chunk" {
                chunks.push_str(row["params"]["update"]["content"]["text"].as_str().unwrap());
            }
        }
        assert!(requested && !workspace.join("refused.txt").exists());
        if id == 3 { assert!(chunks.contains("Denied as requested"), "{chunks}"); }
    }
    drop(input);
    assert!(tokio::time::timeout(Duration::from_secs(5), child.wait()).await.unwrap().unwrap().success());
    provider.await.unwrap();
    let mut child = start();
    let mut input = child.stdin.take().unwrap();
    let mut lines = BufReader::new(child.stdout.take().unwrap()).lines();
    send(&mut input, init).await;
    assert_eq!(next(&mut lines).await["result"]["protocolVersion"], 1);
    send(&mut input, json!({"jsonrpc":"2.0","id":5,"method":"session/load","params":{"sessionId":session,"cwd":workspace,"mcpServers":[]}})).await;
    let mut replayed = false;
    loop {
        let row = next(&mut lines).await;
        if row["id"] == 5 {
            assert_eq!(row["result"], json!({}), "{row}");
            break;
        }
        replayed |= row["params"]["update"]["content"]["text"] == "Denied as requested";
    }
    assert!(replayed, "the editor did not receive saved history");
    drop(input);
    assert!(tokio::time::timeout(Duration::from_secs(5), child.wait()).await.unwrap().unwrap().success());
}
