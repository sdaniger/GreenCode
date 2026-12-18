#pragma once

// Embedded single-page web UI for `greencode-cli serve` (header-only so the
// test binary can include it directly, like service_shared.hpp).
//
// The page talks to the same token-authenticated JSON/SSE API the curl
// clients use: GET /api/threads, GET /api/threads/<id>, POST /api/threads,
// POST /api/threads/<id>/prompt with "stream": true. The token comes from the
// ?token= query parameter of the serve banner URL and is kept in
// sessionStorage; every request sends it as an Authorization: Bearer header.
// All rendering uses textContent (never innerHTML) so transcript text cannot
// inject markup.

namespace greencode::cli {

inline const char* web_ui_html() {
    return R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>GreenCode</title>
<style>
  :root { color-scheme: dark; }
  * { box-sizing: border-box; }
  body { margin: 0; font: 14px/1.5 -apple-system, system-ui, sans-serif; background: #0d1117; color: #e6edf3; display: flex; height: 100vh; }
  #sidebar { width: 260px; border-right: 1px solid #30363d; display: flex; flex-direction: column; flex-shrink: 0; }
  #sidebar header { padding: 10px 12px; border-bottom: 1px solid #30363d; display: flex; gap: 8px; align-items: center; }
  #sidebar header strong { flex: 1; }
  #threads { flex: 1; overflow-y: auto; }
  .thread { padding: 8px 12px; cursor: pointer; border-bottom: 1px solid #21262d; }
  .thread:hover { background: #161b22; }
  .thread.active { background: rgba(31,111,235,.25); }
  .thread .title { font-weight: 600; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  .thread .meta { color: #8b949e; font-size: 12px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  #main { flex: 1; display: flex; flex-direction: column; min-width: 0; }
  #messages { flex: 1; overflow-y: auto; padding: 16px; }
  .msg { margin: 0 auto 12px; max-width: 820px; white-space: pre-wrap; word-wrap: break-word; }
  .msg .role { font-size: 11px; text-transform: uppercase; letter-spacing: .05em; color: #8b949e; margin-bottom: 2px; }
  .msg.user .role { color: #58a6ff; }
  .msg.assistant .role { color: #3fb950; }
  .msg.thinking { color: #8b949e; font-style: italic; }
  .msg.tool { color: #d2a8ff; font-size: 12px; font-family: ui-monospace, SFMono-Regular, monospace; }
  #composer { border-top: 1px solid #30363d; padding: 10px 16px; display: flex; gap: 8px; width: 100%; max-width: 852px; margin: 0 auto; }
  #input { flex: 1; resize: none; background: #0d1117; color: #e6edf3; border: 1px solid #30363d; border-radius: 6px; padding: 8px; font: inherit; min-height: 40px; }
  button { background: #1f6feb; color: #fff; border: 0; border-radius: 6px; padding: 8px 14px; cursor: pointer; font: inherit; }
  button:disabled { opacity: .5; cursor: default; }
  button.secondary { background: #21262d; padding: 4px 10px; }
  #status { color: #8b949e; font-size: 12px; padding: 2px 16px; min-height: 20px; max-width: 852px; margin: 0 auto; width: 100%; }
  #empty { color: #8b949e; text-align: center; margin-top: 40px; }
  @media (max-width: 700px) { #sidebar { width: 160px; } }
</style>
</head>
<body>
<div id="sidebar">
  <header>
    <strong>GreenCode</strong>
    <button id="new" class="secondary" title="New thread">+</button>
    <button id="refresh" class="secondary" title="Refresh">&#8635;</button>
  </header>
  <div id="threads"></div>
</div>
<div id="main">
  <div id="messages"><div id="empty">Select a thread, or press + to start one.</div></div>
  <div id="status"></div>
  <div id="composer">
    <textarea id="input" placeholder="Message (Enter to send, Shift+Enter for newline)" rows="2"></textarea>
    <button id="send">Send</button>
  </div>
</div>
<script>
"use strict";
const params = new URLSearchParams(location.search);
const urlToken = params.get("token") || "";
if (urlToken) sessionStorage.setItem("gc_token", urlToken);
const token = urlToken || sessionStorage.getItem("gc_token") || "";
const authHeaders = { "Authorization": "Bearer " + token };
let currentId = null;
let sending = false;

const $ = (id) => document.getElementById(id);
const setStatus = (t) => { $("status").textContent = t; };

async function api(path, opts) {
  opts = opts || {};
  const res = await fetch(path, Object.assign({}, opts, {
    headers: Object.assign({}, authHeaders, opts.headers || {})
  }));
  if (!res.ok) {
    let msg = res.statusText;
    try { msg = (await res.json()).error || msg; } catch (e) {}
    throw new Error(msg);
  }
  return res;
}

function addMsg(role, text, cls) {
  const empty = $("empty");
  if (empty) empty.remove();
  const div = document.createElement("div");
  div.className = "msg " + role + (cls ? " " + cls : "");
  const r = document.createElement("div");
  r.className = "role";
  r.textContent = role;
  const body = document.createElement("div");
  body.textContent = text;
  div.appendChild(r);
  div.appendChild(body);
  $("messages").appendChild(div);
  $("messages").scrollTop = $("messages").scrollHeight;
  return body;
}

function renderBlock(role, b) {
  if (b.type === "text") addMsg(role, b.text || "");
  else if (b.type === "thinking") addMsg(role, b.thinking || b.text || "", "thinking");
  else if (b.type === "tool_use") addMsg("tool", "\u2699 " + (b.name || "") + " " + JSON.stringify(b.input || {}).slice(0, 160));
  else if (b.type === "tool_result") {
    let text = "";
    if (typeof b.content === "string") text = b.content;
    else if (Array.isArray(b.content)) {
      text = b.content.map((c) => c.text || "").join("\n");
    }
    addMsg("tool", (b.is_error ? "\u2717 " : "\u2713 ") + text.slice(0, 300));
  }
}

async function loadThreads() {
  try {
    const res = await api("/api/threads");
    const data = await res.json();
    const box = $("threads");
    box.textContent = "";
    for (const t of data.threads) {
      const div = document.createElement("div");
      div.className = "thread" + (t.id === currentId ? " active" : "");
      const title = document.createElement("div");
      title.className = "title";
      title.textContent = t.title || t.id.slice(0, 8);
      const meta = document.createElement("div");
      meta.className = "meta";
      const when = t.updated ? new Date(t.updated).toLocaleString() : "";
      meta.textContent = when + (t.model ? " \u00b7 " + t.model : "");
      div.appendChild(title);
      div.appendChild(meta);
      div.onclick = () => openThread(t.id);
      box.appendChild(div);
    }
  } catch (e) { setStatus("Error: " + e.message); }
}

async function openThread(id) {
  currentId = id;
  $("messages").textContent = "";
  try {
    const res = await api("/api/threads/" + id);
    const data = await res.json();
    if (!data.messages.length) addMsg("assistant", "(no messages yet)", "thinking");
    for (const m of data.messages) {
      for (const b of m.content) renderBlock(m.role, b);
    }
    loadThreads();
    setStatus("");
  } catch (e) { setStatus("Error: " + e.message); }
}

async function send() {
  const input = $("input");
  const text = input.value.trim();
  if (!text || sending) return;
  if (!currentId) { setStatus("Select a thread or press + to start one first."); return; }
  sending = true;
  $("send").disabled = true;
  input.value = "";
  addMsg("user", text);
  const body = addMsg("assistant", "");
  setStatus("Streaming\u2026");
  try {
    const res = await api("/api/threads/" + currentId + "/prompt", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ text: text, stream: true })
    });
    const reader = res.body.getReader();
    const decoder = new TextDecoder();
    let buf = "";
    for (;;) {
      const part = await reader.read();
      if (part.done) break;
      buf += decoder.decode(part.value, { stream: true });
      let idx;
      while ((idx = buf.indexOf("\n\n")) >= 0) {
        const frame = buf.slice(0, idx);
        buf = buf.slice(idx + 2);
        for (const line of frame.split("\n")) {
          if (line.indexOf("data: ") !== 0) continue;
          const payload = line.slice(6);
          if (payload === "[DONE]") continue;
          let ev;
          try { ev = JSON.parse(payload); } catch (e) { continue; }
          if (ev.type === "text") body.textContent += ev.text;
          else if (ev.type === "thinking") addMsg("assistant", ev.text, "thinking");
          else if (ev.type === "tool_start") addMsg("tool", "\u2699 " + ev.name);
          else if (ev.type === "error") addMsg("assistant", "Error: " + ev.message);
          $("messages").scrollTop = $("messages").scrollHeight;
        }
      }
    }
    await openThread(currentId);
  } catch (e) {
    setStatus("Error: " + e.message);
  } finally {
    sending = false;
    $("send").disabled = false;
    input.focus();
  }
}

$("send").onclick = send;
$("input").addEventListener("keydown", (e) => {
  if (e.key === "Enter" && !e.shiftKey) { e.preventDefault(); send(); }
});
$("refresh").onclick = () => { loadThreads(); if (currentId) openThread(currentId); };
$("new").onclick = async () => {
  try {
    const res = await api("/api/threads", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: "{}"
    });
    const meta = await res.json();
    await loadThreads();
    await openThread(meta.id);
    $("input").focus();
  } catch (e) { setStatus("Error: " + e.message); }
};

if (!token) setStatus("No token: open the URL printed by 'greencode-cli serve' (it contains ?token=...).");
loadThreads();
</script>
</body>
</html>
)HTML";
}

}  // namespace greencode::cli
