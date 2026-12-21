# GreenCode

GreenCode is a **pure C++20 native agent workspace** for macOS and Linux. The desktop app is a
**Synara-style native UI** rendered by a **GPUI-class, low-memory GPU engine** built directly on
**Metal + CoreText + AppKit** — no WebView, no Electron, no Rust runtime, no JavaScript. The agent
engine, CLI, TUI, and tests are all C++20 built with CMake + Ninja.

- `greencode` — the native Metal desktop app (macOS; Synara-style workspace shell)
- `greencode-cli` — headless runner, ANSI/VT100 TUI, and ACP / MCP stdio servers (macOS + Linux)
- `greencode_tests` — unit & integration tests, driven by `ctest`

## Workspace layout

```
include/greencode/core/    public core headers (config, session, provider, tools, agent, git, auth)
include/greencode/ui/      public UI headers (app shell, GPU engine metrics)
src/core/                  agent engine: JSON/TOML, crypto, config, auth, sessions, git,
                           providers (Anthropic, OpenAI, Mistral, Gemini, ACP, external CLI),
                           tools (fs, bash, search, web, MCP, LSP, sandbox), agent loop, workflows
src/cli/                   greencode-cli: headless mode, TUI, ACP server, MCP server, subcommands
src/ui/engine/             GPUI-class renderer: arena allocator, themes, CoreText font atlas,
                           icons, Metal renderer, macOS platform layer (AppKit/Metal/QuartzCore)
src/ui/shell/              Synara-style shell: app state, top tab strip, icon rail, sidebar,
                           command palette, toasts, shortcuts modal
src/ui/chat/               Markdown + syntax highlighting, transcript, work log, composer,
                           model picker, chat view
src/ui/inspector/          POSIX PTY, VT100 emulator, terminal view, file explorer,
                           Git diff & commit viewer, file preview, inspector dock
src/ui/routes/             settings view and secondary views
tests/                     greencode_tests (registered with CTest)
assets/harness/            harness/provider icons bundled into the macOS app
packaging/macos/           AppIcon.icns and the Info.plist template (@VERSION@ placeholder)
```

## Prerequisites

- A **C++20 compiler**: Apple Clang (Xcode Command Line Tools) on macOS; GCC 12+ or Clang 16+ on Linux
- **CMake >= 3.24** and **Ninja**
- **macOS**: Command Line Tools (`xcode-select --install`) for the SDK frameworks the app links
  against: AppKit, Metal, QuartzCore, CoreText, CoreGraphics, Foundation, CoreFoundation,
  Security, and UniformTypeIdentifiers. Install build tools with `brew install cmake ninja`.
- **Linux**: libcurl, sqlite3, and OpenSSL development packages:

  ```sh
  sudo apt install build-essential cmake ninja-build \
    libcurl4-openssl-dev libsqlite3-dev libssl-dev
  ```

  The Metal desktop GUI is **macOS-only**. On Linux the UI engine compiles a headless platform
  stub (arena rendering, text measurement, and themes remain available to tests), so the
  CLI/TUI is the supported frontend there.

## Building

```sh
make            # list all targets
make check      # fast compile check of every C++20 target (debug build)
make test       # build greencode_tests and run them via ctest
make release    # optimized Release binaries in build/release/ (greencode, greencode-cli)
make app        # assemble build/GreenCode.app from the release build (macOS)
make run        # build and launch the Metal GUI (debug); extra args via ARGS='...'
make cli        # build and run the CLI/TUI (debug); e.g. make cli ARGS='-p "hello"'
make bundle     # make app + register the greencode:// URL scheme (macOS)
make clean      # delete build/
```

The equivalent direct CMake invocations:

```sh
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release
ctest --test-dir build/release --output-on-failure
```

`make app` copies `build/release/greencode` and `greencode-cli` into
`build/GreenCode.app/Contents/MacOS/`, bundles `packaging/macos/AppIcon.icns` and
`assets/harness/` into `Contents/Resources/`, strips the binaries, and stamps `Info.plist`
with the project version (currently `0.2.0`, from `CMakeLists.txt`).

## CLI

```sh
greencode-cli                           # interactive TUI (when stdin is a terminal)
greencode-cli -p "PROMPT"               # one headless turn ('-' reads the prompt from stdin)
greencode-cli --continue                # resume the latest session in this directory
greencode-cli --resume THREAD_ID        # resume a saved session
make cli ARGS='-p "hello"'              # build and run from a source checkout
```

Flags (from `greencode-cli --help`):

| Flag | Meaning |
|---|---|
| `-p`, `--prompt <text>` | run one headless turn (`-` reads the prompt from stdin) |
| `--export <path>` | export the resolved transcript (Markdown, or HTML for `.html` paths) and exit; resolves via `--resume <id>` or the latest session in the cwd, never overwrites |
| `--text` | line-oriented mode: one turn per stdin line |
| `--json` | stream NDJSON events on stdout (headless) |
| `--continue` | resume the latest session in this directory |
| `--resume <id>` | resume a saved session |
| `--model <spec>` | model to use, e.g. `anthropic/claude-sonnet-5-5` |
| `--backend <name>` | external backend (default: `native`) |
| `--mode <mode>` | `ask` \| `full` \| `plan` \| `readonly` |
| `--cwd <dir>` | working directory |
| `-v`, `--version` | print version and build commit, then exit |
| `-h`, `--help` | show help |

Subcommands: `auth list\|ls \| import \| login <provider> [--key <k>] \| logout <provider>`,
`thread list [--json] \| show <id> [--json] \| fork <id> \| delete <id> \| start [text…] \| send <id> <text…>`
(ids may be unambiguous prefixes; `start` prints the new session id, `send` runs one headless turn
on an existing thread),
`config path \| list \| get <key> \| set <key> <value> \| reset <key>` (dotted keys such as
`worktree.on_start`; edits preserve comments and unknown keys),
`workflow run <file.json\|toml>`, `triage [symptom…]` (open a scratch investigation thread:
read-only until the user confirms a fix), `serve [--port N] [--rotate]` (token-authenticated JSON
API on 127.0.0.1: `GET /api/health`, `GET /api/threads`, `GET /api/threads/<id>`,
`POST /api/threads/<id>/prompt`; no web UI yet), `service install [--dry-run] \| status \| restart \| uninstall`
(launchd user agent on macOS, systemd user unit on Linux, wrapping `serve`), `guest-link create <thread-id> [hours] \| list \| revoke <token>`
(read-only expiring links for `serve`, default 24h), `acp` (ACP JSON-RPC stdio server), `mcp` (MCP JSON-RPC stdio
server; exposes the workspace tools plus read-only `search_threads`, `wait_thread`, and
cooperative `stop_thread` over saved threads), and `update` (show current commit and update repo).

The desktop binary accepts `--cwd <dir>` and `greencode://` links
(`greencode://open?path=…`, `greencode://new?prompt=…`, `greencode://thread/ID`).

### Computer use (macOS)

Enable `computer_use` in Settings or with `greencode-cli config set computer_use true` (new
threads), then use the native `computer` tool. `greencode-cli mcp-computer` exposes the same
tool over newline-delimited MCP JSON-RPC for Codex, Vibe, and other MCP clients.

The normal flow is `create_display` → `launch_app` / `screenshot` → pointer or keyboard
actions → `end_display`. `create_display` reuses the latest virtual display owned by the
current agent session; pass `new: true` for an additional one (up to four per session), or
when requesting different dimensions. Display state and attachment are session-scoped. To operate a physical display, first call
`list_displays`, then explicitly `use_display` with its ID. Unattached physical displays are
rejected, and there is no implicit main-display or real-HID fallback.

Coordinates are pixels in the latest returned screenshot, including zoomed images. Pointer,
keyboard, and launch actions return a fresh screenshot and its geometry metadata by default;
pass `screenshot: false` to omit it. The common Agent Screen/Codex actions are available:
`cursor_position`, clicks (including `triple_click`), `mouse_move`, `left_click_drag`,
`left_mouse_down` / `left_mouse_up`, `scroll`, `type`, `key`, `hold_key`, `wait`, and `zoom`.
Pointer actions accept held modifiers such as `text: "cmd+shift"`.

Accessibility and Screen Recording permission are required for the corresponding operations.
Virtual displays use Apple's private `CGVirtualDisplay` API and may be unavailable on some
macOS versions. This is the screenshot/coordinate computer-use surface; Agent Screen's AX
element-tree, collaborative takeover, and input-queue tools are not currently exposed.

### Slash commands

Commands the agent core handles itself — no model call, no persisted user message —
work in every frontend (headless `-p`, the TUI, and the desktop composer):

| Command | Action |
|---|---|
| `/help` | list the core commands |
| `/model [spec]` | show or set the active model |
| `/models` | list the configured models |
| `/mode [ask\|full\|plan\|readonly]` | show or set the permission mode |
| `/plan` | toggle plan mode (restores the previous mode) |
| `/thinking [off\|minimal\|low\|medium\|high\|max\|xhigh]` | show or set the reasoning effort |
| `/usage` | show the session's token usage |
| `/export [path]` | export the transcript (Markdown, or HTML for `.html` paths; never overwrites) |
| `/compact` | compact the context now (native sessions) |
| `/clear` | clear the context; the previous transcript is kept as a fork |

The TUI additionally intercepts `/resume`, `/fork`, `/quit` and friends itself.
Any other `/…` text is sent to the model as an ordinary prompt.

### TUI shortcuts

| Key | Action |
|---|---|
| `Enter` | send the prompt (queues as a follow-up while a turn runs) |
| `Alt+Enter` or `Ctrl+J` | insert a newline |
| `Up` / `Down` | recall prompt history |
| `Esc` | cancel the running turn (deny a pending permission request) |
| `Ctrl+C` | clear the draft; press twice to quit |
| `Ctrl+D` | quit when the draft is empty; otherwise delete the forward character |

## Desktop UI (macOS)

The Synara-inspired workspace shell is drawn entirely by the custom Metal renderer:

- **Top tab strip** — leading navigation cluster (back/forward) plus thread tabs; switch tabs
  with `⌘1`–`⌘9`, close the active tab with `⌘W`.
- **51px icon rail** (`metrics::RAIL_WIDTH`) on the far left — route icons, live **provider
  usage rings** (refreshed every few seconds), a help button, and a settings button.
- **Collapsible sidebar** — project groups and threads, resizable via its drag seam, toggled
  with `⌘B`.
- **Chat transcript** — Markdown rendering with **syntax-highlighted code blocks**, thinking
  and tool-activity rows, a work log, and a composer with a model picker.
- **Right inspector dock** (`⌘J`) with four tabs:
  - **Explorer** — project file tree
  - **Diff** — Git diff viewer with a commit-message bar for committing changes
  - **Terminal** — project-scoped **POSIX PTY** with a built-in **VT100** emulator
  - **Preview** — file preview for the selected file
- **Japanese IME support** — the Metal view conforms to `NSTextInputClient` (marked text,
  character coordinates), so inline IME composition works in the composer.
- **Command palette** (`⌘K`), toasts, and a keyboard-shortcuts cheat sheet (`⌘/`).

### Desktop shortcuts

| Key | Action |
|---|---|
| `⌘K` | command palette: threads, projects, routes, actions |
| `⌘B` | toggle the sidebar |
| `⌘[` / `⌘]` | navigate back / forward |
| `⌘W` | close the active thread tab |
| `⌘1`–`⌘9` | switch thread tab (9 = last) |
| `⌘N` | new thread |
| `Enter` / `Shift+Enter` | send / newline |
| `Esc` | cancel or dismiss dialogs, menus, overlays |
| `⌘J` | toggle the inspector dock |
| `⌘,` | open settings |
| `⌘/` | keyboard shortcuts reference |

## Tests and CI

`make test` (or `ctest --test-dir build/debug --output-on-failure` after `make check`) builds and
runs `greencode_tests`. The [Release workflow](.github/workflows/release.yml) builds every target
with CMake + Ninja on macOS (arm64, x86_64) and Linux (x86_64), runs `greencode_tests` via
`ctest`, smoke-tests `build/release/greencode-cli --version` and `--help`, and on macOS packages
`build/GreenCode.app` (version `0.2.0`, with `assets/harness` and `AppIcon.icns` bundled) before
publishing archives, `SHA256SUMS`, and `update.json` for tags and `main` builds.
