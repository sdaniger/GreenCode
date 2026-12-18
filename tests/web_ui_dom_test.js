// Drives the embedded web UI script (extracted from web_ui.hpp) with a
// minimal DOM shim and a mocked fetch, verifying the thread list rendering,
// message rendering (all block types), and the chunked SSE send flow.
const fs = require('fs');

// Run with: node tests/web_ui_dom_test.js   (requires node >= 18)
// Verifies the embedded serve web UI script (src/cli/web_ui.hpp) without a
// browser: thread-list rendering, every message block type, chunked SSE
// frame parsing (split mid-frame), and the post-send transcript reload.
const path = require('path');
const html = fs.readFileSync(path.join(__dirname, '..', 'src', 'cli', 'web_ui.hpp'), 'utf8');
const js = html.match(/<script>\n([\s\S]*?)\n<\/script>/)[1];

// ---- minimal DOM shim ----
function makeEl(tag) {
  const el = {
    tag, children: [], _text: '', className: '', value: '', disabled: false,
    scrollTop: 0, scrollHeight: 0, _onclick: null,
    appendChild(c) { this.children.push(c); return c; },
    remove() {},
    addEventListener() {},
    focus() {},
    setonclick(f) { this._onclick = f; },
  };
  Object.defineProperty(el, 'textContent', {
    configurable: true,
    get() { return this._text; },
    set(v) { this._text = v; if (v === '') this.children = []; },
  });
  Object.defineProperty(el, 'onclick', {
    get() { return this._onclick; },
    set(f) { this._onclick = f; },
  });
  return el;
}
const elements = {};
global.document = {
  getElementById(id) { return elements[id] || (elements[id] = makeEl('div#' + id)); },
  createElement(tag) { return makeEl(tag); },
};
global.sessionStorage = {
  _d: {},
  getItem(k) { return this._d[k] || null; },
  setItem(k, v) { this._d[k] = String(v); },
};
global.location = { search: '?token=tok123' };

// ---- fetch mock ----
const THREAD_ID = 'aaaa1111-2222-3333-4444-555555555555';
const threadsPayload = { threads: [
  { id: THREAD_ID, title: 'Test thread', model: 'mock/m1', updated: 1797624118220 },
] };
const threadPayload = { meta: { id: THREAD_ID }, messages: [
  { role: 'user', content: [{ type: 'text', text: 'hello there' }] },
  { role: 'assistant', content: [
    { type: 'thinking', thinking: 'hmm' },
    { type: 'text', text: 'general kenobi' },
    { type: 'tool_use', name: 'read_file', input: { path: 'a.txt' } },
  ] },
  { role: 'user', content: [
    { type: 'tool_result', tool_use_id: 'x', content: 'file contents' },
    { type: 'tool_result', tool_use_id: 'y', content: [{ type: 'text', text: 'line1' }, { type: 'text', text: 'line2' }], is_error: true },
  ] },
] };

// SSE stream split mid-frame on purpose to exercise the buffering logic.
const sseChunks = [
  'data: {"type":"text","text":"rep',
  'ly-1"}\n\nda',
  'ta: {"type":"tool_start","name":"read_file"}\n\ndata: {"type":"done"}\n\ndata: [DONE]\n\n',
];

let promptCalls = [];
global.fetch = async (path, opts = {}) => {
  const auth = (opts.headers || {})['Authorization'];
  if (auth !== 'Bearer tok123') throw new Error('bad auth header: ' + auth);
  if (path === '/api/threads' && !opts.method) {
    return { ok: true, json: async () => threadsPayload };
  }
  if (path === '/api/threads/' + THREAD_ID && !opts.method) {
    return { ok: true, json: async () => threadPayload };
  }
  if (path === '/api/threads/' + THREAD_ID + '/prompt' && opts.method === 'POST') {
    const sent = JSON.parse(opts.body);
    promptCalls.push(sent);
    // Simulate server-side persistence of the exchange.
    threadPayload.messages.push({ role: 'user', content: [{ type: 'text', text: sent.text }] });
    threadPayload.messages.push({ role: 'assistant', content: [{ type: 'text', text: 'reply-1' }] });
    let i = 0;
    return {
      ok: true,
      body: {
        getReader() {
          return {
            async read() {
              if (i >= sseChunks.length) return { done: true };
              const value = new TextEncoder().encode(sseChunks[i++]);
              return { done: false, value };
            },
          };
        },
      },
    };
  }
  throw new Error('unexpected fetch: ' + path + ' ' + (opts.method || 'GET'));
};

// ---- run the UI script ----
const failures = [];
function check(label, cond) {
  console.log((cond ? 'PASS ' : 'FAIL ') + label);
  if (!cond) failures.push(label);
}

// Expose internals for assertions: run the script, then poke at the DOM.
eval(js);

setTimeout(async () => {
  // 1. Thread list rendered from /api/threads.
  const threadsBox = elements['threads'];
  check('thread list rendered', threadsBox.children.length === 1);
  check('thread title shown', threadsBox.children[0] && threadsBox.children[0].children[0]._text === 'Test thread');

  // 2. Open the thread: all block types render.
  await elements['threads'].children[0]._onclick();
  const msgs = elements['messages'].children;
  const texts = msgs.map((m) => m.children[1] ? m.children[1]._text : '');
  check('user message rendered', texts.includes('hello there'));
  check('assistant text rendered', texts.includes('general kenobi'));
  check('thinking rendered', texts.includes('hmm'));
  check('tool_use rendered', texts.some((t) => t.includes('read_file')));
  check('tool_result string rendered', texts.some((t) => t.includes('file contents')));
  check('tool_result array rendered', texts.some((t) => t.includes('line1') && t.includes('line2')));
  check('no innerHTML usage', !js.includes('innerHTML'));

  // 3. Send flow: chunked SSE parsing appends deltas and reloads.
  // Spy on the #messages clear so we capture the streamed state before the
  // post-send reload wipes it (openThread clears, then fetches).
  const messagesEl = elements['messages'];
  const proto = Object.getOwnPropertyDescriptor(messagesEl, 'textContent');
  Object.defineProperty(messagesEl, 'textContent', {
    get() { return proto.get.call(this); },
    set(v) {
      if (v === '' && this.children.length > 0 && !global.__snapshot) {
        global.__snapshot = this.children
          .map((m) => (m.children[1] ? m.children[1]._text : '')).join('|');
      }
      proto.set.call(this, v);
    },
  });
  elements['input'].value = 'hi from the shim';
  const before = elements['messages'].children.length;
  await elements['send']._onclick();
  check('prompt called with stream:true', promptCalls.length === 1 && promptCalls[0].stream === true && promptCalls[0].text === 'hi from the shim');
  const after = elements['messages'].children;
  const allText = after.map((m) => (m.children[1] ? m.children[1]._text : '')).join('|');
  check('streamed reply-1 assembled across chunk boundary', (global.__snapshot || '').includes('reply-1'));
  check('tool_start frame rendered during stream', (global.__snapshot || '').includes('read_file'));
  check('transcript reloaded with the persisted exchange', allText.includes('hi from the shim') && allText.includes('reply-1'));
  check('composer re-enabled', elements['send'].disabled === false);
  check('input cleared', elements['input'].value === '');

  console.log(failures.length === 0 ? 'RESULT: PASS' : 'RESULT: FAIL (' + failures.length + ')');
  process.exit(failures.length === 0 ? 0 : 1);
}, 50);
