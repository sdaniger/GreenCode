// GreenCode host for Pi/OMP extensions. One process per extension set; NDJSON over stdio.
// The protocol is private to crates/core/src/plugins.rs: {id, method, params} in,
// {id, ok, value|error} and {event:"notify", text} out.
import * as readline from "node:readline";
import { spawn } from "node:child_process";
import { pathToFileURL } from "node:url";

const tools = new Map();
const commands = new Map();
const flags = new Map();
const hooks = [];
const listeners = new Map();
const once = new Set();
let cwd = process.cwd();
let settings = {};
let current = "";
let ids = 0;

const send = (value) => process.stdout.write(`${JSON.stringify(value)}\n`);
const note = (text) => send({ event: "notify", text: String(text) });

const format = (value) => {
  if (typeof value === "string") return value;
  try {
    return JSON.stringify(value);
  } catch {
    return String(value);
  }
};
// Pi extensions rely on console; stdout belongs to the protocol, so route it to notices.
for (const level of ["log", "info", "warn", "error", "debug"]) {
  console[level] = (...args) => note(`${current ? `${current}: ` : ""}${args.map(format).join(" ")}`);
}

const unsupported = new Set();
function unsupportedUse(what) {
  const key = `${current}|${what}`;
  if (unsupported.has(key)) return;
  unsupported.add(key);
  note(`Extension ${current || "(unknown)"} uses unsupported ${what}`);
}

const off = (handler) => () => {
  const index = hooks.findIndex((hook) => hook.handler === handler);
  if (index >= 0) hooks.splice(index, 1);
};

function on(event, handler) {
  if (typeof event !== "string" || typeof handler !== "function") {
    throw new TypeError("pi.on(event, handler) expects a string and a function");
  }
  hooks.push({ event, handler, name: current });
  return off(handler);
}

function registerTool(definition) {
  if (!definition || typeof definition.name !== "string" || !definition.name) {
    throw new TypeError("pi.registerTool requires a name");
  }
  if (typeof definition.execute !== "function") {
    throw new TypeError(`tool ${definition.name} requires execute()`);
  }
  if (!tools.has(definition.name)) once.add(definition.name);
  tools.set(definition.name, { ...definition, name: definition.name });
  return () => tools.delete(definition.name);
}

function registerCommand(name, options) {
  if (typeof name !== "string" || !name) throw new TypeError("pi.registerCommand requires a name");
  const definition = typeof options === "function" ? { handler: options } : { ...options };
  if (typeof definition.handler !== "function") {
    throw new TypeError(`command ${name} requires a handler`);
  }
  commands.set(name, { ...definition, name });
  return () => commands.delete(name);
}

async function exec(command, args = [], options = {}) {
  const options_ = options || {};
  const limit = Number.isFinite(options_.maxBuffer) ? options_.maxBuffer : 10 * 1024 * 1024;
  return await new Promise((resolve, reject) => {
    let child;
    try {
      child = spawn(command, Array.isArray(args) ? args.map(String) : [], {
        cwd: options_.cwd || cwd,
        env: { ...process.env, ...(options_.env || {}) },
        signal: options_.signal,
        shell: false,
      });
    } catch (error) {
      reject(error);
      return;
    }
    let stdout = "";
    let stderr = "";
    let truncated = false;
    let killed = false;
    let timer;
    const append = (current_, chunk) => {
      const text = String(chunk);
      if (current_.length + text.length > limit) {
        truncated = true;
        return current_ + text.slice(0, Math.max(0, limit - current_.length));
      }
      return current_ + text;
    };
    child.stdout?.on("data", (chunk) => {
      stdout = append(stdout, chunk);
    });
    child.stderr?.on("data", (chunk) => {
      stderr = append(stderr, chunk);
    });
    child.on("error", (error) => {
      clearTimeout(timer);
      reject(error);
    });
    child.on("close", (code) => {
      clearTimeout(timer);
      resolve({ stdout, stderr, code: code ?? 0, killed, truncated });
    });
    if (Number.isFinite(options_.timeout) && options_.timeout > 0) {
      timer = setTimeout(() => {
        killed = true;
        child.kill("SIGTERM");
        setTimeout(() => child.kill("SIGKILL"), 1000).unref?.();
      }, options_.timeout);
      timer.unref?.();
    }
    if (options_.stdin !== undefined) {
      child.stdin?.end(typeof options_.stdin === "string" ? options_.stdin : String(options_.stdin));
    } else {
      child.stdin?.end();
    }
  });
}

const events = {
  on(name, handler) {
    if (typeof name !== "string" || typeof handler !== "function") {
      throw new TypeError("pi.events.on(name, handler)");
    }
    if (!listeners.has(name)) listeners.set(name, []);
    listeners.get(name).push(handler);
    return () => events.off(name, handler);
  },
  off(name, handler) {
    const list = listeners.get(name);
    if (!list) return;
    listeners.set(
      name,
      list.filter((item) => item !== handler),
    );
  },
  emit(name, data) {
    for (const handler of [...(listeners.get(name) || [])]) handler(data);
  },
};

function api() {
  return {
    on,
    registerTool,
    registerCommand,
    registerFlag(name, options = {}) {
      if (typeof name !== "string" || !name) throw new TypeError("pi.registerFlag requires a name");
      flags.set(name, { ...options });
      return () => flags.delete(name);
    },
    getFlag(name) {
      return flags.get(name)?.default;
    },
    exec,
    events,
    getActiveTools: () => [...tools.keys()],
    getAllTools: () => [...tools.values()].map((tool) => ({ name: tool.name, description: tool.description || "", parameters: tool.parameters })),
    getCommands: () => [...commands.keys()],
    getSettings: () => settings,
    getSessionName: () => undefined,
    setSessionName: (name) => unsupportedUse(`pi.setSessionName(${format(name)})`),
    setActiveTools: () => unsupportedUse("pi.setActiveTools"),
    setModel: () => {
      unsupportedUse("pi.setModel");
      return false;
    },
    getThinkingLevel: () => "off",
    setThinkingLevel: () => unsupportedUse("pi.setThinkingLevel"),
    registerMessageRenderer: () => unsupportedUse("pi.registerMessageRenderer"),
    registerMarkdownTransformer: () => unsupportedUse("pi.registerMarkdownTransformer"),
    registerEntryRenderer: () => unsupportedUse("pi.registerEntryRenderer"),
    registerToolRenderer: () => unsupportedUse("pi.registerToolRenderer"),
    registerShortcut: () => unsupportedUse("pi.registerShortcut"),
    registerProvider: () => unsupportedUse("pi.registerProvider"),
    unregisterProvider: () => unsupportedUse("pi.unregisterProvider"),
    registerVirtualModel: () => unsupportedUse("pi.registerVirtualModel"),
    unregisterVirtualModel: () => unsupportedUse("pi.unregisterVirtualModel"),
    registerMcpServer: () => unsupportedUse("pi.registerMcpServer"),
    unregisterMcpServer: () => unsupportedUse("pi.unregisterMcpServer"),
    getMcpServers: () => [],
    sendMessage: () => unsupportedUse("pi.sendMessage"),
    sendUserMessage: () => unsupportedUse("pi.sendUserMessage"),
    appendEntry: () => unsupportedUse("pi.appendEntry"),
    setLabel: () => unsupportedUse("pi.setLabel"),
  };
}

const ui = {
  notify: (text) => note(text),
  confirm: async () => {
    unsupportedUse("ctx.ui.confirm (answered no)");
    return false;
  },
  select: async () => {
    unsupportedUse("ctx.ui.select (returned undefined)");
    return undefined;
  },
  input: async () => {
    unsupportedUse("ctx.ui.input (returned undefined)");
    return undefined;
  },
  editor: async () => {
    unsupportedUse("ctx.ui.editor (returned undefined)");
    return undefined;
  },
  custom: async () => {
    unsupportedUse("ctx.ui.custom (returned undefined)");
    return undefined;
  },
  setStatus: () => {},
  setWidget: () => {},
  setFooter: () => {},
  setHeader: () => {},
  setTitle: () => {},
  setEditorText: () => {},
  getEditorText: () => "",
  onTerminalInput: () => () => {},
};

const context = {
  cwd,
  mode: "rpc",
  hasUI: false,
  ui,
  model: undefined,
  thinkingLevel: "off",
  scopedModels: [],
  modelRegistry: {
    getAvailable: () => [],
    find: () => undefined,
  },
  signal: undefined,
  isProjectTrusted: () => true,
  isIdle: () => true,
  hasPendingMessages: () => false,
  abort() {},
  shutdown() {},
  getContextUsage: () => undefined,
  compact: async () => unsupportedUse("ctx.compact"),
  getSystemPrompt: () => "",
  getSystemPromptOptions: () => ({}),
  waitForIdle: async () => {},
  newSession: async () => unsupportedUse("ctx.newSession"),
  fork: async () => unsupportedUse("ctx.fork"),
  navigateTree: async () => unsupportedUse("ctx.navigateTree"),
  switchSession: async () => unsupportedUse("ctx.switchSession"),
  reload: async () => unsupportedUse("ctx.reload"),
  executeTool: async () => unsupportedUse("ctx.executeTool"),
  sessionManager: {
    getCwd: () => cwd,
    getSessionFile: () => undefined,
    getHeader: () => undefined,
    getEntries: () => [],
    getBranch: () => [],
    getEntry: () => undefined,
    buildSessionContext: () => ({ messages: [] }),
  },
};

const text = (content) => {
  if (typeof content === "string") return content;
  if (!Array.isArray(content)) return "";
  return content
    .map((part) => {
      if (typeof part === "string") return part;
      if (part?.type === "text" && typeof part.text === "string") return part.text;
      if (part?.type === "image") {
        unsupportedUse("image content (dropped)");
        return "";
      }
      return "";
    })
    .filter(Boolean)
    .join("\n");
};

async function load(params) {
  cwd = params.cwd || cwd;
  context.cwd = cwd;
  settings = params.settings || {};
  const errors = [];
  for (const file of params.files || []) {
    current = file;
    try {
      const module = await import(pathToFileURL(file).href);
      const factory = module.default ?? module.activate;
      if (typeof factory !== "function") throw new Error("extension must default-export a function");
      await factory(api(), context);
    } catch (error) {
      errors.push(`${file}: ${error?.stack || error}`);
    }
  }
  current = "";
  return {
    tools: [...tools.values()].map((tool) => ({
      name: tool.name,
      description: tool.description || "",
      schema: tool.parameters && typeof tool.parameters === "object" ? tool.parameters : { type: "object" },
    })),
    commands: [...commands.values()].map((command) => ({ name: command.name, description: command.description || "" })),
    hooks: [...new Set(hooks.map((hook) => hook.event))],
    errors,
  };
}

const handlers = (event) => hooks.filter((hook) => hook.event === event);

async function dispatch(native, payload) {
  if (native === "tool_call") {
    const event = {
      type: "tool_call",
      toolCallId: `gc-${++ids}`,
      toolName: payload.tool,
      input: payload.input && typeof payload.input === "object" ? structuredClone(payload.input) : {},
    };
    for (const hook of handlers("tool_call")) {
      current = hook.name;
      const reply = await hook.handler(event, context);
      if (reply?.block) return { block: true, reason: reply.reason ?? "", input: event.input };
    }
    return { input: event.input };
  }
  if (native === "tool_result") {
    const event = {
      type: "tool_result",
      toolCallId: `gc-${++ids}`,
      toolName: payload.tool,
      input: payload.input,
      content: [{ type: "text", text: String(payload.output ?? "") }],
      isError: Boolean(payload.is_error),
    };
    for (const hook of handlers("tool_result")) {
      current = hook.name;
      const reply = await hook.handler(event, context);
      if (reply && Object.hasOwn(reply, "content")) event.content = reply.content;
      if (reply && typeof reply.isError === "boolean") event.isError = reply.isError;
    }
    return { output: text(event.content), is_error: event.isError };
  }
  if (native === "prompt_submit") {
    const original = String(payload.prompt ?? "");
    const event = { type: "input", text: original, images: [], source: "interactive" };
    for (const hook of handlers("input")) {
      current = hook.name;
      const reply = await hook.handler(event, context);
      if (reply?.action === "handled") return { deny: `handled by ${hook.name}` };
      if (reply?.action === "transform" && typeof reply.text === "string") event.text = reply.text;
    }
    return event.text === original ? null : { prompt: event.text };
  }
  if (native === "session_start") {
    for (const hook of handlers("session_start")) {
      current = hook.name;
      await hook.handler({ type: "session_start", reason: "startup", cwd }, context);
    }
    return null;
  }
  throw new Error(`unsupported hook ${native}`);
}

async function callTool(params) {
  const tool = tools.get(params.name);
  if (!tool) throw new Error(`unknown extension tool ${params.name}`);
  current = tool.name;
  const result = await tool.execute(`gc-${++ids}`, params.input ?? {}, undefined, undefined, context);
  if (typeof result === "string") return result;
  return text(result?.content);
}

async function callCommand(params) {
  const command = commands.get(params.name);
  if (!command) throw new Error(`unknown extension command ${params.name}`);
  current = command.name;
  const result = await command.handler(String(params.args ?? ""), context);
  return typeof result === "string" ? result : null;
}

async function handle(line) {
  let request;
  try {
    request = JSON.parse(line);
  } catch {
    note(`extension host: ignoring non-JSON output: ${line.slice(0, 200)}`);
    return;
  }
  const id = request.id;
  try {
    let value;
    if (request.method === "load") value = await load(request.params || {});
    else if (request.method === "hook") value = await dispatch(request.params?.event, request.params?.payload || {});
    else if (request.method === "tool") value = await callTool(request.params || {});
    else if (request.method === "command") value = await callCommand(request.params || {});
    else throw new Error(`unknown method ${request.method}`);
    send({ id, ok: true, value });
  } catch (error) {
    send({ id, ok: false, error: String(error?.stack || error) });
  }
}

let queue = Promise.resolve();
const input = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
input.on("line", (line) => {
  queue = queue.then(() => handle(line));
});
input.on("close", () => {
  queue.then(() => process.exit(0));
});
