# GreenCode

A native agent workspace for macOS, Linux and Windows: Rust + GPUI, no WebView. Native mode runs in-process; external agents are lazy subprocesses.

T3 Code / OMP feature parity is in progress, not complete. The [feature ledger](docs/parity.md) records the remaining surface and verification gaps.

Start with [Downloads](#downloads), the [native terminal UI](#native-terminal-ui), or
[installed agents](#use-installed-agents). For automation, see [thread scripting](#thread-scripting),
[remote access](#remote-access), and [workflows](#workflows). The
[cache-efficiency report](docs/cache-efficiency.md) contains benchmarks and reproduction steps.
Check `greencode-cli --help` for which automation commands your build includes.

## Downloads

Download a [release archive](https://github.com/sdaniger/GreenCode/releases) for macOS (Apple Silicon or Intel),
Linux x86-64 (built on Ubuntu 24.04), or Windows x86-64. Each contains `greencode` (desktop GUI) and
`greencode-cli` (CLI/TUI), with `.exe` extensions on Windows. `SHA256SUMS` lists the SHA-256 of each archive.
The macOS archive also includes `GreenCode.app` with its Finder and Dock icon.

On Linux, the GUI needs X11 or Wayland, Vulkan, Fontconfig and XKB libraries. On Windows, install
Git for Windows to use the native `bash` tool. The Windows embedded terminal uses ConPTY;
Pi/OMP session handoff from the GUI is not available there. GreenCode's built-in Claude and
ChatGPT subscription credential storage and CLI login import require macOS or Linux.
In-app updates remain macOS-only.

### Windows Subsystem for Linux

On x86-64 Ubuntu 24.04 in WSL, use the **Linux** archive, not the Windows
`.exe` files. Keep both binaries in the same directory. From Ubuntu:

```sh
sudo apt update
sudo apt install git ca-certificates
tar -xzf greencode-linux-x86_64.tar.gz
./greencode-cli
```

The TUI does not need a display. Browser sign-in tries the Windows default
browser through WSL interop; if it does not open, use the URL printed in the terminal.

For the desktop app, enable [WSLg](https://learn.microsoft.com/en-us/windows/wsl/tutorials/gui-apps)
in WSL 2 (Windows 11 or Windows 10 build 19044+). In Ubuntu, install the
runtime libraries and open a Linux-side project folder:

```sh
sudo apt install libfontconfig1 libwayland-client0 libx11-xcb1 libxkbcommon-x11-0 \
  libvulkan1 mesa-vulkan-drivers
./greencode-cli app /path/to/project
```

Keep active Git worktrees under your WSL home directory rather than under
`/mnt/c` for Linux filesystem performance and permissions. If the folder picker
cannot open, the app accepts a typed path instead. If Wayland fails but WSLg's
`DISPLAY` is set, try `env -u WAYLAND_DISPLAY -u WAYLAND_SOCKET ./greencode`
to use X11. Without WSLg, use the TUI.

### Update channels (macOS)

`stable` follows tagged GitHub Releases. `main` follows the commit builds published
by GitHub Actions in the [`main-build` prerelease](https://github.com/sdaniger/GreenCode/releases/tag/main-build).
No GitHub sign-in, token, or `gh` command is needed. Both channels read a public `update.json`
with the published commit, its Git ancestry, and archive checksums.
`stable` installs a newer tagged release. `main` installs a published build descended from
the running build, so an older or unrelated build is never installed silently. Source builds
record the commit they were built from, and a build without a recorded commit can install the
published `main` build when you choose that channel explicitly. If the running build is
unrelated to the published history, the updater explains why instead of installing it.
If release CI is still building or failed before publishing, `main-build` may be
older than your installed build. Check the
[Release workflow](https://github.com/sdaniger/GreenCode/actions/workflows/release.yml);
once it publishes a newer build, check for updates again.
`source` works like `hermes update`: it fetches `main` into `~/.greencode/src`, builds the
newest commit there with `make app`, and installs it the same way, so a pushed commit is
available without waiting for release CI. It needs Git, `make`, and a Rust toolchain; the
first build takes a while, later builds are incremental. Build output goes to
`~/.greencode/src/update-build.log`.

```sh
greencode-cli update --check --channel main  # show the available commit without installing
greencode-cli update --channel main          # install a newer main build, if available
greencode-cli update                         # follow the installed channel
greencode-cli update --channel stable        # install a newer stable release, if available
greencode-cli update --channel source        # build and install the newest main commit locally
```

On macOS, the desktop app checks for updates at launch and periodically while open.
When a new build is available, the toolbar shows **更新あり** and opens the update panel.
Click **更新して再起動** to download, verify, install, and relaunch in one step.
The **アップデート** panel also lets you check manually and choose a channel; it remembers that choice.
The composer accepts `/update check main`, `/update main`, and `/update stable`.
The update installs even while work is in progress. The app then relaunches automatically
once active turns finish, terminals are closed, and attachments or recordings are done.

The updater verifies the offered archive's SHA-256 before replacing `GreenCode.app`
as a unit, or replacing standalone binaries. CLI updates still require a manual restart.
Settings, sessions, and Git checkouts are not changed. On Linux and Windows, install
a new archive from the downloads above. If an older build reports a GitHub API rate
limit, install a current archive once.
The update source defaults to `sdaniger/GreenCode`; to use a trusted public fork,
set `update_repo` in `config.toml`, `GREENCODE_UPDATE_REPO`, or CLI `--repo OWNER/REPO`.

## Native terminal UI

```sh
greencode-cli                           # opens the native TUI in a terminal
greencode-cli --continue                # latest native session in this directory
greencode-cli --resume THREAD_ID
make cli                                # build and run from a source checkout
```

This runs GreenCode's Rust agent, not OMP. Use `-p "PROMPT"` for one turn,
`--text` for line-oriented input, and `--tui` to require a terminal. This is not
a drop-in OMP replacement: use the installed OMP backend or its own terminal UI
for OMP-only features. See the [supported mappings and differences](docs/parity.md#omp-execution-features).

Use `greencode-cli -p "PROMPT" --output-schema schema.json` for a native turn
whose stdout must be one JSON value. GreenCode buffers the final answer and
validates it against the schema; invalid output exits nonzero without writing
to stdout. Tool logs stay on stderr. Use embedded schema references (`$defs`);
schemas are not fetched from URLs or other files. This flag is separate from
`--json`, which streams events.

To use GreenCode from an ACP editor such as Zed, register the absolute path to
`greencode-cli` as the agent command with `["acp"]` as its arguments. The agent
uses GreenCode's configured native model and credentials. It accepts text
prompts, streams replies and tool activity, asks the editor for approvals, and
can cancel or reload a saved session. The default `full` mode becomes `ask`
over ACP. Configure MCP servers in GreenCode; client-supplied servers, image
prompts, and interactive questions are not supported by this endpoint.

The native agent uses Ponytail (full) by default: make the smallest complete change,
reuse existing code, and verify it without cutting safety or error handling. No
plugin installation is required. A custom `system_prompt` in `config.toml` (or
`--system-prompt TEXT` in the CLI) replaces the default, including Ponytail;
`--append-system-prompt TEXT` keeps it. External backends keep their own prompts.

Type `/help` for commands and `/hotkeys` for active application shortcuts.
By default, `Alt+M` or `Ctrl+L` opens the model picker, `Ctrl+P` cycles models,
and `Alt+Shift+P` toggles plan mode. `Ctrl+R` searches the current thread's
prompt history; Enter restores the selection to the composer without sending it.
When no turn is running, `Ctrl+C` clears the draft. `Up`/`Down` can recover
the last 100 cleared drafts alongside submitted prompts, newest first. Cleared
drafts never enter session storage or `Ctrl+R` search. Use
`/settings recall_cleared_drafts false` to stop retaining future clears.
`Alt+Enter` inserts a newline, `Ctrl+S` steers a running turn, and `Esc` interrupts it.
`Ctrl+G` opens the draft in `$VISUAL` (falling back to `$EDITOR`). Save and
exit to bring the edited text back without sending it. A failed editor leaves
the original draft intact.
`/mode`, `/plan`, `/thinking`, `/resume`, `/fork`, and `/compact` are available without leaving the TUI.
Use `/goal pause`, `/goal resume`, or `/goal drop` to control a TUI goal.
`/review [FOCUS]` opens a picker for tracked staged/unstaged changes, a base
branch (merge base to `HEAD`), or a recent commit. It sends the selected diff to
the current model in plan mode. Review the diff for sensitive content first;
untracked files are excluded. Use `/plan` afterward to restore the previous mode.
For a remote diff, use `/review owner/repo#123 [FOCUS]` or pass a
`https://github.com/OWNER/REPO/pull/123` or
`https://gitlab.com/GROUP/REPO/-/merge_requests/123` URL after `/review`.
This uses the locally authenticated `gh` or `glab` to read the diff, then sends
it to the current model without tools or local image attachments. Only specify
diffs you can share with that provider. `Esc` cancels the fetch; no comments are posted.
While a turn runs, Enter queues the next prompt by default. `Ctrl+Q` (or `Ctrl+Enter`
if the terminal distinguishes it) queues explicitly even when Enter is set to steer.
The activity row shows how many prompts are queued.
`Alt+Up` or `Shift+Up` recalls the last queued prompt into an empty composer.
After interruption, `/queue run` resumes held prompts and `/queue clear` discards them.
With `follow_up_mode = "all"`, queued messages are sent together in one turn, in the order entered.
`Ctrl+O` expands or collapses tool output. `Ctrl+Shift+O` toggles tool activity
and `Ctrl+T` toggles thinking traces. Tool failures remain visible.
If your terminal cannot distinguish `Ctrl+Shift+O` from `Ctrl+O`, remap it.

Use `/settings` to find a terminal preference and Enter to fill in the edit
command. For example, `/settings show_usage false` hides token counts and
`/settings show_usage default` resets the setting. UI changes apply immediately;
`auto_resume` is only used at startup. Changes are saved to global `config.toml`,
except when launched with `--config`, where the edits last only for that launch.
Set `show_turn_usage` and/or `show_turn_time` to `true` to show per-turn model
tokens and elapsed time below future successful replies, including time spent
on tools. These rows are not restored with the transcript.

Use `/export [PATH]` in a saved session or `greencode-cli --export-html THREAD_ID [PATH]`
to write a local HTML copy of the Markdown transcript. It contains no executable HTML,
does not upload anything, and refuses to overwrite an existing file. The default
destination is `~/.greencode/exports/THREAD_ID.html`. Review the transcript before sharing it.

## Thread scripting

These commands work with locally saved threads; they do not control an active desktop turn.

```sh
greencode-cli thread list --json
greencode-cli thread start --project . --wait --json "Summarize the README"
greencode-cli thread show THREAD_ID         # Markdown; add --json for structured messages
greencode-cli thread send THREAD_ID --wait "List the setup commands"
```

Replace `THREAD_ID` with the ID returned by `start`. `start` accepts `--backend`
and `--model`; `send` uses the thread's saved backend and model. Both accept `-`
instead of a prompt to read stdin. `--wait` also waits for turns triggered by
delegated results. Without it, the command returns the ID and runs in a
background process. Do not send to a thread that is also open in the desktop
app: the desktop app does not share the CLI's turn lock.

## Use installed agents

Open ⌘K and select a backend in a new thread: `pi`, `omp`, `opencode`, `codex`, `claude-code`, or `antigravity`.
Pi, OMP and OpenCode are discovered in common installation directories even when Finder's PATH is minimal.
Kiro, Grok Build and fx appear as `kiro`, `grok` and `fx` when their executables are installed.
Google Antigravity replaces Gemini CLI as a backend; open **設定 → 接続 → antigravity** to set it up.
Existing Gemini CLI threads remain readable, but continuing work requires a new thread on a supported backend.
The Google Gemini API provider (`google`) remains available separately.
Those directories are also appended to subprocess PATH so script-based agents can find Node/Bun.
They use their own credentials, skills, extensions, MCP setup and native conversation state. Codex/Claude use pinned ACP adapters via npx. Google Antigravity runs the official agy CLI (`agy acp`, installed from Google's SHA-512-checked release manifest) with Google OAuth sign-in, so its full model list (including the Orchestrator models) and its slash commands (`/goal`, `/teamwork`, `/boost`, `/swarm`, `/schedule`, …) are available.

```sh
greencode-cli --backends
greencode-cli --backend pi -p "Inspect this project"
greencode-cli --backend opencode -p "Inspect this project"
greencode-cli --backend omp -p "Inspect this project"
greencode-cli --resume THREAD_ID -p "Continue"
greencode-cli --backend pi --rpc '{"type":"get_state"}'
greencode-cli --backend pi --rpc '{"type":"get_available_models"}' --json
```

Typing `/` discovers slash commands before the first prompt without making a model request. Advertised commands,
including Pi/OMP aliases and later catalog updates, appear in completion and take precedence over GreenCode commands.
If discovery times out before a conflicting command can be resolved, its input is restored instead of guessing.
OMP `ask` dialogs accept multiple questions, multiple-choice selections and free-text answers in the native composer.
In `greencode-cli`, answer each question with option numbers (comma-separated for multiple choice) or free text.
Pi `/reload` reloads its extensions, skills, prompts, themes and context files in the current session.
Pi `/changelog` shows the installed Pi's changelog without a model request.
Pi `/hotkeys` lists the installed Pi's configured terminal keybindings, not GreenCode shortcuts or extension shortcuts.
Pi `/trust` shows the current and saved project trust, and confirms the exact paths before saving; restart the Pi session to apply it.
Pi `/export path.jsonl` exports the current branch; replacing an existing file requires confirmation.
OpenCode project and global Markdown commands also appear in completion. Pi/OMP commands with RPC equivalents
are available directly; to use terminal-only commands or custom terminal widgets, choose “Pi / OMP の端末 UI に引き継ぐ”
in the palette on an idle Pi/OMP thread. Exit the terminal UI to return to GreenCode. GreenCode stops its RPC
process before launch and checks the terminal's session and branch before importing changes. If the histories
diverge after a confirmed terminal exit, the same GreenCode instance can adopt the terminal history after
confirmation and a backup. An unclean or unverifiable exit leaves the thread blocked rather than risking lost
history; do not open the same session manually in another Pi/OMP process. Handoff is unavailable in plan mode or
with a GreenCode policy or sandbox enabled.
Configure an alternate executable or extra flags with a backend entry:

```toml
[[backends]]
name = "pi"
protocol = "pi"                 # pi | omp | acp (default)
command = ["/absolute/path/to/pi"]
```

Enter during a run queues a follow-up. ⇧⌘⏎ steers a running Pi/OMP or native turn (when no approval is pending).
Native threads steer at the next model request boundary.
Stopping holds the queue; resume it from the composer or palette. Drafts, held queues, pin/archive state and
per-thread permission modes survive restarts. Use the palette to pin, archive or find archived threads.
Desktop replies update on the next display frame. If you scroll back during a reply, incoming text keeps your reading position instead of jumping to the end.
Pi/OMP's permission hook changes execution approval only; it adds no system text or tool definitions.

```sh
export ANTHROPIC_API_KEY=...          # and/or OPENAI_API_KEY
make run                              # GUI, debug build with backtraces
make cli ARGS='-p "prompt"'           # headless
make debug                            # GUI under lldb
make test                             # all tests; make test ARGS=name for one
make test-input                       # composer regressions, also required on PRs and before release
make release                          # optimized binaries in target/release
```

`make` alone lists every target. Set `GREENCODE_HOME=/some/dir` to debug against a scratch home instead of `~/.greencode`.

The model picker (model chip, ⇧⌘M, `/model`, `/models`) works like OpenCode's: a backend rail, models grouped by provider
(`opencode · ollama`, …), recently used first, multi-word search, ⌘1–⌘9, four rows per section plus Show more, and a
思考の強さ column for the thread's own reasoning control. Choosing a model of another backend switches the backend, or opens
a new thread when the current one already has history. Native models come from each provider's `/models` endpoint; external
agents are asked for theirs on first use, cached in `~/.greencode/backend-models.json` (OpenCode per project) and refreshed
with "外部エージェントのモデル一覧を再取得" or `greencode-cli --models BACKEND`.
The reasoning column offers model-specific native effort levels, Pi/OMP thinking levels, and advertised ACP reasoning options; agents that expose none show an explanation.

`/login` works like `opencode auth login`: a searchable picker shows every provider with its sign-in state.

- **Claude Pro/Max**: opens the browser, paste the code shown there. Tokens go to `~/.greencode/anthropic-oauth.json` (600) and refresh automatically.
- **ChatGPT Plus/Pro** (`/login chatgpt`): device flow like Copilot; the native loop then talks to the Codex Responses endpoint as `chatgpt/<model>`. Tokens go to `~/.greencode/chatgpt-oauth.json` (600) and refresh automatically.
- **GitHub Copilot**: device flow. The code is copied to the clipboard and the browser opens; approve there and GreenCode finishes by itself.
- **Mistral Vibe** (`/login vibe`, or the browser chip in `/login mistral`): the same browser sign-in as the Vibe CLI and OMP. Approve in the browser; GreenCode exchanges it for a regular Mistral API key billed against the plan's Vibe quota and stores it as the `mistral` key in `~/.greencode/auth.json`.
- **Google Antigravity** (`/login antigravity`, or Settings → 接続): runs the official agy CLI as `agy acp` (auto-installed and updated from Google's release manifest, or an installed `agy`; the older registry `antigravity-acp` server is replaced on first use) and signs in via Google OAuth (`oauth-personal` / `oauth-business`) or `GEMINI_API_KEY`; credentials stay in agy's own storage (macOS keychain `gemini`/`antigravity`). Backend commands with the same name as a GreenCode command go to agy.
- **API-key providers** (`/login openai`): one masked field. The key is stored in `~/.greencode/auth.json` (600), replacing any earlier one.
- `/logout [provider]` (also in the palette and Settings → 接続) removes a stored key or subscription. `/usage` shows Claude and Copilot subscription limits. Select text in a reply and press ⇧⌘C to quote it into the draft with a comment.

Settings → 接続 shows providers and agents in a two-pane list with status, sign-in, runtime details and enable controls.

The same from a terminal: `greencode-cli auth login [provider]`, `auth list`, `auth logout PROVIDER`. Keep several accounts per provider with `auth save PROVIDER NAME` / `auth switch PROVIDER NAME` (or the palette's アカウント切替).
Precedence for one provider: `api_key` written in config.toml > auth.json > subscription > environment variable.
Using a subscription token from a third-party client may conflict with the provider's terms; the account risk is yours.

Other built-in commands: `/new`, `/clear`,
`/mode ask|auto-edit|full|plan`, `/plan`, `/compact`, `/status`, `/diff`, `/login [provider]`, `/logout [provider]`, `/usage`, `/provider`, `/undo`, `/fork`, `/export`, `/attach`,
`/effort`, `/sandbox`, `/settings`, `/init`, `/review`, `/commit`, `/skill NAME`, `/help`; `!command` runs a shell command directly.

In a saved native thread, `/branch-new NAME` starts a conversation branch from
the current history. `/branch-points` lists earlier user prompts; pass a listed
number to `/branch-new NAME NUMBER` to start before that prompt. Use `/tree`
to list branches and `/tree NAME` to switch. This switches conversation history
within the same thread, not Git branches or working files. `/undo` remains
unavailable once a thread has multiple conversation branches; `/fork` still
creates a separate thread.

In the desktop composer and native TUI, `/skill NAME` loads the skill into the draft.
`/skill NAME PROMPT` sends one message; the prompt can start on the next line or start with `/`.
An advertised backend command of the same name still takes precedence. Unknown skills leave the draft intact.
Desktop commands that take no arguments (such as `/clear`) leave the draft intact if you add text after them.

`/webhook PROMPT` creates a loopback URL for the current thread while the app is running. Use `{{body.a.b}}`,
`{{headers.name}}`, `{{query.name}}`, `{{body}}` or `{{request}}` to include untrusted request data;
`/webhook` lists URLs and deletion actions, and `/webhook-secret ID SECRET` requires a GitHub-style HMAC-SHA256 signature.
The listener is local only; a public URL requires your own tunnel, such as `cloudflared`. The port defaults to
47321 and can be changed with `webhook_port` in `ui.json`. Without a secret, anyone who can reach the URL can trigger it.

- **Tools**: `read`, `write`, `edit`, `bash` (`background: true` for servers and watchers), `grep`, `glob`, `web_fetch`,
  `web_search` (DuckDuckGo, no key), `todo`, `memory`, `task` (`task`, `scout`, `reviewer`, `security` agents), `mcp`, and `computer` on macOS.
  The native agent is instructed to create a TODO list before multi-step work, without a separate
  request. Direct answers and one-step tasks skip it. In `[todo]`, `eager = "always"` also asks
  for a checklist for one-step tool work; `eager = "default"` disables the extra instruction.
  A checklist can group tasks into phases: `op: "init"` takes `list: [{"phase":"Build","items":["Edit","Test"]}]`.
  `start`, `done`, `drop`, and `rm` target a task by its exact text; `done`, `drop`, and `rm` can also
  target a phase. Use `append` to add tasks and `view` to read the list without changing it.
  Desktop and TUI show the phases and active task above the composer. Successful updates survive
  resume while their calls remain in the transcript. In `[todo]`, `clear_delay = -1` (default) keeps
  finished items visible, `0` hides them immediately, and a positive number keeps them for that many
  seconds during the current run. TUI `/todo` always shows the full list.
  The native `lsp` tool queries installed Rust, Go, TypeScript/JavaScript, Python, Swift and C/C++ language
  servers. Use `{"action":"move","path":"old.ts","destination":"new.ts"}` to move a UTF-8 file
  within the workspace and apply reference edits from `workspace/willRenameFiles` when offered
  by the server. If no installed server supports that request, the result says that references
  were not updated. A refused or invalid server edit leaves the files unchanged.
  To override a server, use `[lsp.servers.NAME]` in `config.toml` with
  `extensions = ["ext"]` and optional `command`, `args`, `env`,
  `initialization_options`, and `settings`. `command` defaults to `NAME`.
  Move stays on the same filesystem and refuses to overwrite a destination.
  The lazy `ext` tool adds OMP-style tools listed by name only: `hread`/`hedit`, `ast`, `eval`, `debug`, `advisor`, `learn`, `ask`,
  `checkpoint`/`rewind`, `new_context`, `recall`, `wait`, `manage_skill`, `find` (files ranked by how many words of a plain-language
  query they contain), `github` (read-only `gh`: issues, PRs, diffs, checks, searches, Actions runs and failed logs) and
  `tts` (speech into a file: on-device `say` for .wav/.aiff/.m4a/.caf, xAI Grok Voice for other formats). Each can be turned off in Settings (`ext_off` in `ui.json`).
- **Approvals**: new threads start in `full` (YOLO): nothing asks. Pick `ask`, `auto-edit` or `plan` per thread (⇧⌘A) or as the default in Settings. In the other modes, reads inside the project and shell commands that only look (`ls`, `cat`, `grep`, `find`, `git status|diff|log`, … joined by `|`, `&&`, `;`, with no redirection, `$()` or paths outside the project) never ask, in every mode. Anything else asks unless the mode or an "always allow" rule covers it. Writes to `.git/` always ask, because git hooks and config run commands.
- **Plan mode** is read-only: tools that change anything are refused until you switch modes.
- **Undo** (`/undo`, ⇧⌘Z) removes the last turn, restores files changed by `write`, `edit`, or an LSP
  rename/move (not by `bash`), and puts the prompt back in the composer. `/fork` copies the thread;
  `/export` writes Markdown to `~/.greencode/exports`.
- **Images**: paste with ⌘V, `/attach`, or name an image file in the prompt (`@shot.png`); screenshots and reasoning are shown in the thread.
- **File previews**: click a project file link in a reply or choose a file in the right-hand Files panel (⇧⌘E).
  On macOS, supported local video and audio files (such as MP4, MOV, and M4A) play in the panel with playback and seek controls.
  Use **外部で開く** for formats the system player cannot decode or on Windows/Linux.
  Open files refresh when they change; HTML/SVG/PDF use Quick Look thumbnails (no JavaScript) and can be attached as snapshots.
- **Shell isolation** (`sandbox = true`): GreenCode's native `bash` runs with no
  network and a clean environment. It can read and write the working directory
  and a sandbox temp directory, and read system runtime files. On macOS, file
  names and metadata outside those directories may still be visible. macOS uses
  `sandbox-exec`; Linux needs Bubblewrap and usable namespaces. If isolation is
  unavailable (including on Windows), the command does not run. This is not a
  sandbox for the entire app, an external agent, or an interactive terminal.
  Native eval, new debugger actions, and Claude/Pi/OMP compatibility hooks
  are unavailable while shell isolation is on.
- **Cost**: add `[prices]` with `"provider/model" = [input, output, cache_read, cache_write]` in USD per million tokens to see dollars.
- **Composer**: **添付** adds a file; **音声入力** opens dictation or its settings. The send button names the
  action it will take, and **停止** remains separate while work is running. ↑/↓ recall messages, ⌘S
  stashes/restores the draft, ⌥↑ edits the last queued message, and ⌘⏎ on a new thread opens the next draft
  after sending. **設定 → 入力と会話** controls the send key, follow-up delivery and work history.
- **Threads**: `/rename`, snooze, and threads without a project (⌥⌘N, in `~/.greencode/scratch`).
  Right-click a thread to open it in a tab or a live, read-only window, open a terminal in its working directory,
  rename, pin, mark unread, choose a color, copy its ID, fork, export, archive, or delete it.
  Moving to another project changes its sidebar group, not its working directory.
  Choose the current permissions using **権限** under the composer; ⇧⌘A cycles them. Project-specific defaults are available in settings.
- **Git**: the header shows the branch; the palette switches branches, commits through the agent, pushes and opens a pull request
  with `gh`. `/branch NAME`, `/push`, `/pr` do the same.
- **Terminal** (⌘J): project-scoped PTY tabs with 5,000 lines of history; the terminal resizes with the panel. Close or add tabs in the drawer; selected output can be inserted into the composer. The last 500 lines are saved locally when a tab closes or the app exits.
- **Settings**: open **設定** in the sidebar or press `⌘,`. Run `/settings` to go straight to **動作設定**.
  **一般** contains notifications, quitting, screenshots and automatic archiving. In **外観**, pick
  an appearance mode, then a color theme for
  that mode. **システムに合わせる** edits the theme for the current system appearance; switch to **ライト**
  or **ダーク** to edit the other theme. **入力と会話** has send, work history and automatic writing options.
  On macOS, **すりガラス** is on by default and blurs what's behind the conversation window.
  It is suspended while a background image is visible or macOS Reduce Transparency is on.
  **音声入力**, **モデルと権限**, **接続**, and **自動化** have separate pages. Settings rows show the current
  choice in a dropdown and use switches for on/off options.
  **ショートカットとファイル** contains custom keybindings and configuration files. Changes
  save as you make them; UI preferences and custom bindings such as `{"keys": {"cmd-shift-p": "/plan"}}`
  are stored in `~/.greencode/ui.json`.
- A notification appears when a turn finishes or needs approval while GreenCode is in the background. ⌘K with `?text` searches conversations.

## Remote access

Run `greencode-cli serve` and open the printed URL in a browser. The server defaults to
`127.0.0.1:47322`; use `--port` to change the port or explicitly pass `--host 0.0.0.0`
to allow network access. For a phone, replace `0.0.0.0` in the printed URL with the
machine's LAN address. The URL contains a secret that grants control over agents and
their tools: anyone who has it can read conversations and operate the machine.
Keep it private, use a trusted network, and avoid exposing the unencrypted HTTP server
to the internet. The secret is stored in `~/.greencode/remote-token`; restart with
`--rotate` to invalidate the old URL.

### Login service

On macOS (launchd) or Linux (systemd user session), install from the final
location of your `greencode-cli` binary: the service records its absolute path.

```sh
greencode-cli service install
greencode-cli service status
greencode-cli service restart
greencode-cli service uninstall
```

`service install --lan` enables network access. `serve` reads `KEY=VALUE`
settings from `~/.greencode/service.env` without shell expansion and the
service logs to `~/.greencode/service.log`. On Windows, run `serve` manually.

### Guest links

In the remote UI, select a thread and click **Share** to create a read-only
link to that thread, valid for 24 hours. A guest can read the transcript and
submit a request, but only the owner can send that request to the agent or
dismiss it. Guests do not receive the owner's approval or question dialogs.
**Unshare** revokes all guest links for the selected thread and closes their live streams.
Remote prompts use the thread's saved permission mode, or the server default for a new thread.

### Sign in to a remote MCP server

For a remote server in `~/.greencode/mcp.json` or the workspace's `.mcp.json`,
run `greencode-cli mcp auth SERVER` from that workspace and open the printed
URL. The server entry under `mcpServers` needs a `url` (HTTPS or loopback HTTP).
Set `oauth.client_id` for a pre-registered client; otherwise GreenCode attempts
dynamic registration. `oauth.client_secret` and `oauth.scopes` are optional.
An explicit `Authorization` header takes precedence.

GreenCode refreshes saved credentials as needed. `greencode-cli mcp logout
SERVER` removes the local credentials without revoking them at the provider.
Remote tool discovery follows all `tools/list` pages. This sign-in is for the
MCP client; it does not change the server below.

### Outside agents via MCP

Run `greencode-cli mcp` as a local newline-delimited stdio MCP server. For Claude Code,
choose **他のアプリから GreenCode を使う（MCP）** in the palette to copy the registration
command, or run `claude mcp add greencode -- /absolute/path/to/greencode-cli mcp`.
Other MCP clients can launch the same command. The server exposes projects, threads,
text transcripts, models, and synchronous thread turns (10 minute timeout). Approval
requests are denied; actions already allowed by the thread's permission mode still run.

`greencode-cli serve` also accepts single JSON-RPC requests at `POST /mcp` with the
same bearer token as remote access, returning JSON rather than SSE. Notifications return
HTTP 202. This endpoint does not provide OAuth: protect the token and use TLS or a
trusted local network. Anyone with the token can read threads and run agents.

## Workflows

Enable **設定 → 自動化 → ワークフローを有効にする** or set `"labs_workflows": true` in
`~/.greencode/ui.json`. Save a definition as `~/.greencode/workflows/check-in.toml`
(override the definitions directory with `GREENCODE_WORKFLOWS`):

```toml
name = "check-in"

[[steps]]
type = "ask"
id = "review"
question = "Is the draft ready?"
options = ["yes", "no"]
```

Run `greencode-cli workflow start check-in`, then use the returned run ID:

```sh
greencode-cli workflow show RUN_ID
greencode-cli workflow answer RUN_ID review yes
greencode-cli workflow list
```

Runs are saved under `~/.greencode/workflow-runs/`. Use `resume RUN_ID` for
a paused run or `cancel RUN_ID` to stop it, both under `greencode-cli workflow`.
Schedules follow the highest version of each definition. The desktop app and `serve`
coordinate schedules when they share a GreenCode home.
Run only workflow definitions you trust: shell steps execute local commands.

## Keys

| | |
|---|---|
| ⏎ / ⇧⏎ | send / newline |
| ⌘N / ⇧⌘N | new thread / new thread in its own git worktree |
| ⌘1–9 | switch thread |
| ⌘K | palette: commands, models, permission mode, backends, threads |
| ⌘D | uncommitted-changes panel |
| ⌘O | open a project folder |
| ⌘⏎ / ⇧⌘⏎ / esc | allow / always allow / deny an approval; esc also stops a run |
| tab | complete `/command` or `@file` |

## Files

Everything lives in `~/.greencode` (override with `GREENCODE_HOME`).

| Path | Purpose |
|---|---|
| `config.toml` | settings, below |
| `sessions/*.jsonl` | one append-only file per thread |
| `memory/MEMORY.md`, `<project>/.greencode/MEMORY.md` | persistent memory the agent edits with its `memory` tool |
| `skills/<name>/SKILL.md` | skills; the agent writes new ones itself. `~/.claude/skills` and `<project>/.claude/skills` are read too |
| `commands/<name>.md` | `/name` prompt templates; `$ARGUMENTS` is replaced |
| `extensions/*.lua` | Lua extensions; `<project>/.greencode/extensions` loads after you approve it once |
| `mcp.json`, `<project>/.mcp.json` | MCP servers, Claude Code format |
| `allow` | "always allow" grants, one per line |

```toml
# ~/.greencode/config.toml
update_repo = "sdaniger/GreenCode"  # optional; trusted GitHub source for stable and main updates
models = ["anthropic/claude-sonnet-5-5", "openrouter/openai/gpt-5"]  # extra picker entries
mode = "full"                             # full (default, nothing asks) | auto-edit | ask | plan
effort = "high"                           # Anthropic output_config.effort; unset = API default
compact_at = 250000                       # summarize history above this many context tokens
model_compact_at = { "openai/gpt-5*" = 120000, "openai/gpt-5.4" = 180000 }
compaction_mid_turn = true                 # false delays main-agent auto-compaction until the next user turn
compaction = "summary"                    # summary | snap
old_read_previews = false                 # opt in to replaying older successful reads as recoverable excerpts

[providers.my-llm]                        # custom provider; the GUI palette's "カスタムプロバイダを追加…" appends this block
kind = "openai"                           # openai (any OpenAI-compatible server) or anthropic
base_url = "http://localhost:8080/v1"
api_key_env = "MY_LLM_KEY"                # or api_key = "..." stored here; omit both for keyless local servers
models = ["qwen3-coder"]                  # shown in the picker as my-llm/qwen3-coder

[[backends]]                              # external agents over ACP
name = "claude-code"
command = ["npx", "-y", "@agentclientprotocol/claude-agent-acp"]

[[backends]]
name = "codex"
command = ["npx", "-y", "@agentclientprotocol/codex-acp"]
```

Native provider IDs include `anthropic`, `openai`, `openrouter`, `google`,
`amazon-bedrock`, `google-vertex`, `azure`, and the keyless `ollama` and `lmstudio`.
See **設定 → 接続** for the full list and the credentials each provider needs.
A `[providers.NAME]` entry overrides the built-in configuration for that provider.

On macOS, native threads can use `computer` to inspect apps, click, drag, paste, use keyboard shortcuts,
scroll, select text, set values, and type. `list_apps` lists names and bundle IDs; `get_app_state` can
open the approved app in the background and returns indexed accessibility elements, a screenshot when
available, and a `state_id`. Pass the latest `state_id` with each action. Use `element_index` when available;
pixel coordinates refer to the last screenshot. Input is rejected if the observed window is no longer current.
Use `disable_diff` to return the full accessibility tree instead of changes.

App access requires approval even in Full mode. Saved access is keyed to the resolved bundle ID and path and
can be revoked in **Settings → モデルと権限 → 常に許可**. It covers observation, not input: each input requires a
one-time confirmation. The helper blocks known terminal, agent, and system settings apps. It needs macOS
Accessibility permission, Screen Recording for images, and `swiftc` for the first build. Window-addressed
pointer input uses SkyLight where available; some apps ignore synthetic input. Only `computer.takeover = "always"`
may bring the target forward after input approval. Locked sessions, Windows Computer Use, and Codex's
managed app rules are not supported by the native helper.

- Claude Code and Codex sessions of the current project appear in the palette as `…のセッションをインポート`.
- Open any saved Claude Code/Codex transcript from the palette action `Claude Code / Codex セッションをファイルから開く…`, or use `/import PATH` in the GUI. Multiple files can be selected at once; each opens as a new native thread and the source remains unchanged.
- The CLI accepts the same formats with `greencode-cli --import-session FILE`; GreenCode exports and OpenCode JSON exports are also detected automatically. Imported conversations keep text only; source tool calls, tool output, and reasoning are not replayed.


Native agent settings include:
`model_roles`, `tools`, `max_tool_calls`, `compact_at`, `compaction_enabled`, `compaction`, and `context_files` are read from `~/.greencode/config.toml`. An empty `tools` list preserves the full native catalog. `learning.auto` is on by default, but the default path is local-only: it stores an explicit `Lesson:` or `Durable lesson:` line from the final reply and adds no model request or tokens. Set `learning.model` (or `advisor_model`) only when a separate one-request-per-turn distillation pass is wanted.

```sh
greencode-cli config list
greencode-cli config get task.max_concurrency
greencode-cli config set tui.follow_up steer
greencode-cli config reset tui.follow_up
greencode-cli --config ./work.toml --config ./local.toml
```

`config set` and `config reset` edit the global TOML and preserve unrelated comments.
`--config FILE` explicitly layers TOML over the global file; the last file wins,
tables merge recursively, and arrays are replaced. `config list/get` show the TOML
settings and built-in defaults, with credentials redacted; managed policy and
runtime flags are applied separately. Only pass overlay files you trust.

To migrate settings from an OMP YAML file, generate and review a separate overlay:

```sh
greencode-cli config import-omp ~/.omp/agent/config.yml > omp-settings.toml
greencode-cli --config omp-settings.toml
```

The converter writes only to stdout and imports only explicitly set OMP keys with a native
equivalent. Those keys are also available through the native `config` CLI (the native TUI's
`/settings` edits `[tui]` preferences).

On desktop, **設定 → 詳細設定** searches native equivalents of settings editable from
[OMP 19.1.1's `/settings` panel](https://github.com/can1357/oh-my-pi/blob/v19.1.1/packages/tui/src/overlays/settings-defs.ts)
by label, OMP name, or native key. **動作設定** groups the same settings by category.
Both views include entries that only appear under certain conditions in OMP.
File-only settings are still read from `config.toml` and can be inspected with
`greencode-cli config list`. Provider credentials and backend environments stay under
**接続**. This does not change `config import-omp`.

| Area | Native tables / keys |
|---|---|
| Models and providers | `enabled_models`, `enabled_providers`, `disabled_providers`, `model_provider_order`, `models_offline`, `max_in_flight`, `[retry]`, `[sampling]`, `text_verbosity`, `[thinking]` budgets, `[cost]` warn/max, `[web.searxng]`, `[web.exa]` |
| Agent loop | `steering_mode`, `interrupt_mode`, `[power] sleep_prevention`, `[loop_guard]`, `[tool_call_loop_guard]`, `include_model_in_prompt`, `include_workspace_tree`, `encourage_edits`, `personality`, `[system_prompt_templates]`, `features.unexpected_stop_detection` |
| Shell and tool output | `[artifact]` spill budgets, `output_max_columns`, `approval`, `restricted_folders`, `intent_tracing`, `max_timeout`, `shell_path`, `[bash]` (compound commands, git guard, patterns, env, direnv, auto-background), `[bash_interceptor]`, `[todo]`, `[async]`, `[out]` |
| Files | `[images] block_images`, `[edit]` fuzzy match/threshold, generated-file guard, seen-line guard, `[read]` line numbers/default limit, `[grep]` context |
| Integrations | `[lsp]` lazy/format/diagnostics/timeout, `[mcp]` startup/idle stop, `[eval]`, `[python]`, `[skills]`/`[commands]` sources, `extensions`, `disabled_extensions`, `[autolearn]`, `[commit]`, `[computer]` capture size |
| Compaction | `[maintenance]` method order, percent/reserve thresholds (with `context_window`), recent-history budget, idle compaction, handoff file, read supersede and empty-search pruning; `[snapcompact] shape` |
| Sub-agents and worktrees | `[task]` batch, eager, effort and its ceiling, LSP, advisor, soft request budgets, compaction overrides, `[task.isolation]` apply/merge/commits; `[worktree]` base, clone, on_start, on_exit |
| Terminal UI | `[tui]` symbols, dark/light theme, color-blind palette, cycle order, git status, composer shape/predictions/token rate, title and spinner, FPS/motion, streaming, `/loop`, double Escape, bare commands, paste menu, notifications, ask timeout, update check/channel, plan autosave, title generator |

Where native behavior already existed, defaults keep it rather than OMP's value (for example the
8 KB tool-output preview, 400-line read window, no auto-backgrounding, MCP servers kept for the
session, isolated task changes left in their worktree, `unicode` symbols, no composer predictions,
no automatic update install); the OMP value applies when the imported file sets it.
Settings without a native mapping are skipped. This includes OMP marketplace
settings and browser cookie import.
Speech and realtime voice are native: `speech.*`/`tts.*` drive the `tts` tool and spoken output,
`live.*` configures `greencode-cli live`, and `providers.tinyModel*` maps to `tiny_model.device|dtype`
for `tiny/<repo>` and `local/<repo>` models.
`extensions` entries load only `.lua` files from absolute or `~/` paths (OMP's TypeScript extensions are skipped).
It does not copy credentials, providers, or executable configuration. To layer
explicit YAML files, pass them in order; later values replace earlier ones.
OMP `compaction.thresholdTokens: -1` maps to GreenCode's default of 250,000.
For `modelThresholds`, the importer accepts fixed triggers such as `f90000` and
per-entry `null` resets; it rejects percentages and numeric base windows rather
than treating them as fixed counts. `model_compact_at` prefers an exact model,
then the longest matching `*` prefix, then `compact_at`. Use `0` to clear an
inherited entry or `model_compact_at_enabled = false` to ignore the entire map.

Alternatively, select an OMP profile by name:

```sh
greencode-cli config import-omp --profile work > omp-settings.toml
greencode-cli --config omp-settings.toml
```

This reads the selected profile's `config.yml` (or `config.yaml`) and adds
absolute paths for its keymap and the inherited default keymap, default first.
Use `--profile default` to import only the default profile. `PI_CODING_AGENT_DIR`
relocates the default profile. Normal startup does not read OMP profiles.

Native run flags include `--mode`, `--thinking`, `--tools read,grep`, `--no-tools`,
`--no-skills`, `--no-rules`, `--no-extensions`, `--no-context-files`, and
`--system-prompt` / `--append-system-prompt`. In TOML, `mcp_project_config = false`
ignores project `.mcp.json` while keeping global MCP settings. `[task]` controls
concurrency, recursion depth, runtime limit, disabled agents, model overrides,
structured results, isolation and background execution. `[tui]` controls
`hide_tools`, `hide_thinking`, `expand_tools`, `tight`, `show_usage` (footer),
`show_turn_usage`, `show_turn_time`, and `follow_up`.

Native threads read instructions from the nearest Git root down to the working
directory, or just the working directory outside Git. At each level the first
readable file wins: `AGENTS.override.md`, `AGENTS.md`, then `CLAUDE.md`.
`context_files_extra = ["TEAM.md"]` adds files from the working directory after
those instructions. Use filenames only; instruction-file symlinks are not
followed. `--no-context-files` disables both.

```toml
[tui]
auto_resume = true                  # latest modified native session in this directory; default false
autocomplete_max_visible = 10        # 3–20; short terminals may show fewer
show_terminal_progress = true        # OSC 9;4 for terminals that support it; default false
# expand_tools = true                # show all retained tool output from launch
# tight = true                       # remove the outer one-column margin
# theme = "/absolute/path/to/omp-theme.json"
# keybindings = "/absolute/path/to/keybindings.yml"
```

`--no-resume` bypasses `auto_resume` once. `tui.theme` imports foreground colors
and background colors for the selected item, user message, tool rows, and status
line from an OMP-style JSON palette (`colors`, optional `vars`). It supports hex
RGB, ANSI indices and variable references. It does not import symbol, syntax or
HTML export styling. Relative paths are resolved from the launch directory.

`tui.keybindings` explicitly loads OMP-format YAML or JSON keymaps. Use a single
path or `keybindings = ["base.yml", "profile.yml"]`; the last file wins for each
action. Each action accepts one chord or an array; `[]` disables it:

```yaml
app.model.select: [Alt+B, Ctrl+L]
app.plan.toggle: []
app.history.search: Ctrl+R
tui.editor.cursorWordLeft: [Alt+Left, Ctrl+Left, Alt+B]
```

Supported IDs: `app.model.{select,cycleForward,cycleBackward}`, `app.plan.toggle`,
`app.thinking.{cycle,toggle}`, `app.history.search`, `app.message.{followUp,dequeue}`,
`app.tools.{expand,toggleVisibility}`, and `app.editor.external`.
The `tui.editor` actions `cursor{Up,Down,Left,Right,WordLeft,WordRight,LineStart,LineEnd}`
and `delete{CharBackward,CharForward,WordBackward,WordForward,ToLineStart,ToLineEnd}`
are also configurable. `Ctrl+C` and `Ctrl+D` retain their GreenCode behavior;
picker arrows, editing actions outside this list, and approval bindings are
not imported. Paths are relative to the launch directory unless absolute.

Manual self-improvement uses the lazy native tool: ask the agent to call `ext` with `tool = "learn"`, or use `/learn LESSON`. Lessons are stored through the existing `memory` boundary and remain editable in `.greencode/MEMORY.md` or `~/.greencode/memory/MEMORY.md`.

Example:
```toml
# ~/.greencode/config.toml
model_roles = { task = "openai/gpt-6-luna" }
tools = []                         # empty = all native tools
max_tool_calls = 0                  # zero = unlimited per response
compaction_enabled = true
context_files = true

[learning]
enabled = true
auto = true                        # local Lesson: extraction; no extra request
# model = "provider/model"         # optional: one bounded distillation request per turn
scope = "project"
max_chars = 600
```
ACP adapters use their own login, not the native provider API keys. Reported ACP model/config selectors are used when available.
For OpenCode, choose OpenCode in the `/login` picker (macOS Terminal), or run `greencode-cli --opencode-login`; follow its prompts, then select the OpenCode backend. This signs in to OpenCode, not the native provider.
Arguments after `--opencode-login` are passed to `opencode auth login`, for example `--opencode-login openai --method oauth` (available methods depend on OpenCode).
For example, after signing in with `codex login`, run
`cargo run -p greencode-core --bin greencode-cli -- --backend codex -p "Hello"`.
Reopening an ACP thread resumes its external session when the agent supports loading sessions; otherwise an explicit error prevents silent context loss.

## Sub-agent and Advisor models (native mode)

Open **設定 → モデルと権限** to choose the sub-agent model for **this thread**, the default for **new threads**, or the **Advisor** model. The picker uses the native model catalog, including models added under **接続**. From the command palette (⌘K), search `サブエージェント既定モデル` or `Advisor モデル`.

The thread's sub-agent selection is saved with the conversation. Clearing it uses the `task` model role if set, or the parent model otherwise. The new-thread default is saved as `subagent_model` in `~/.greencode/config.toml` and does not rewrite existing threads. Changes to a running thread apply after its current turn, without clearing its context. CLI overrides also work on resume:

```sh
greencode-cli --model anthropic/claude-opus-5-5 --subagent-model openai/gpt-6-luna -p "Delegate a repository search"
greencode-cli --resume THREAD_ID --subagent-model parent -p "Continue"
```

`greencode-cli config set subagent_model provider/model` sets the default for new threads. Set or reset the Advisor model with `greencode-cli config set advisor_model provider/model` or `greencode-cli config reset advisor_model`. The Advisor setting applies to both the on-demand tool and automatic reviews; clearing it returns to `model_roles.advisor` if set. Automatic reviews still require **動作設定 → モデル → アドバイザーを有効化** (`advisor.enabled = true`).

Native `task` calls accept `tasks[]` for parallel work, with optional shared `context`. Choose `task`, read-only `scout` or `reviewer`, or custom agents from `.greencode/agents/*.md` and `.claude/agents/*.md`. Set `isolated` on a task to retain its changes in a separate git worktree, or `background` on the call to receive results later. List definitions with `greencode-cli --subagents`.
Sub-agents may start sub-agents of their own one level deep; a grandchild cannot.
A task can specify a JSON `schema` to receive a structured result submitted by the sub-agent, checked for required fields and primitive types.
The Agent Hub card shows native sub-agent progress and offers steering and cancellation, including `/to NAME TEXT` for instructions.

An individual task can override the model default with `{"tasks":[{"prompt":"Inspect tests","model":"openai/gpt-6-luna"}]}`.
Order: task override → agent-specific model → thread default → `task` role → parent model. Cross-provider choices use the selected provider's configured credentials;
missing credentials or unknown providers return a tool error, with no fallback to a different model.
Pi/OMP/Hermes and other external backends manage their own sub-agent settings; this selector does not change them.

## Cross-harness delegation

A thread on any backend can hand work to a child agent on another backend or model, as T3 Code's `delegate_task` does.
Each child is a thread of its own (titled `↳ NAME: …`), runs with that harness's own tools, login and history, and starts with only the task text.

- Native threads: add `backend` to a `task` item, for example `{"prompt": "Review the diff", "backend": "codex", "model": "gpt-6"}`. `model` is then that backend's model id; `schema` is not available there. The call waits for the child like any sub-agent.
- ACP threads (Codex, Claude, OpenCode, Gemini, …) receive a `greencode` MCP server (HTTP when the agent supports it, otherwise a `greencode-cli mcp-relay` stdio bridge); Pi and OMP threads receive the same tools through an extension. The tools follow T3 Code's orchestrator:
  - `orchestrator_capabilities`, `delegate_task` (`target.backend`, `target.model`, `target.mode`, `target.environmentId`, `isolation: "worktree"`, `mode: "async" | "wait"`), `task_status`, `task_cancel`. An async child's completion wakes its idle parent with the result as a new turn.
  - `create_threads`, `thread_list`, `thread_read`, `thread_update` (rename), `thread_send` (`auto` / `queue` / `steer` / `restart`), `thread_wait`, `thread_interrupt`: other threads, shown in the sidebar as they are created.
  - `request_secret`: a masked card asks the user; the value is saved under `~/.greencode/secrets/NAME` and never sent to the model.
  - `schedule_task`, `list_scheduled_tasks`, `delete_scheduled_task`: interval or fixed-time (`HH:MM`, optional weekdays) prompts, the same list as `/schedule`; they run while the desktop app is open (the TUI and CLI refuse them).
  - `background_wait` keeps the thread marked as working in the sidebar; `workflow_runs` / `workflow_stop` reach Labs workflows; `environment_links` / `environment_link` / `environment_unlink` link other machines running `greencode-cli serve` (the token is asked in a private card) so tasks and threads can run there.
- The Agent Hub card lists delegated children: 開く shows the child thread live, 指示 and `/to NAME` steer it, 停止 cancels it, also after the parent's turn ended. Child threads are indented under their parent in the sidebar. A running child's thread does not accept prompts of its own.
- Children inherit the parent's permission mode or a narrower `target.mode`; a broader one is refused. Their approvals and questions appear in the parent (or in the child thread once opened). Children cannot delegate further. Task records are saved owner-only in `~/.greencode/delegations.json`; a task that was running when GreenCode stopped reports `interrupted`, and results that finished unseen wake the parent when it runs again.
- `greencode-cli -p` keeps running until async children have reported back and the parent's wake turn ended.

## Extra native tools (`ext`)

One tool, `ext`, reaches OMP-style tools without adding their schemas to every request: its description is a one-line catalog, `help` returns a tool's arguments only when asked, and `call` runs it (same pattern as `mcp`). The system prompt and tool list stay within the limits in `native_prompt_stays_lean`.

- `hread` / `hedit`: read with line numbers and a 4-digit tag, then edit by line number (`replace`, `insert`, `delete`). A stale tag is refused and nothing is written. Approval, plan mode and undo treat `hedit` as `edit`.
- `ast`: structural search and single-file rewrite through [ast-grep](https://ast-grep.github.io) (`brew install ast-grep`).
- `eval`: a persistent Python or JS kernel per project (state survives between calls; `reset` clears it). Honors `sandbox`.
- `debug`: a Debug Adapter Protocol client (`launch`, `break`, `continue`, `step`, `stack`, `vars`, `eval`, `stop`). `.py` programs use `debugpy` (`python3 -m pip install debugpy`), anything else `lldb-dap`; an `adapter` argv overrides.
- `advisor`: one tool-less request to the configured Advisor model with the tail of the conversation; its usage appears with the thread's. The tool runs only when the agent calls it, independently of automatic reviews.

Rules (OMP's TTSR): a markdown file in `~/.greencode/rules/` or `.greencode/rules/` with `trigger: <regex>` in its frontmatter. When the model's own reply (text or tool arguments) matches, the file body is sent as the next message, once per session. Rules cost no prompt bytes until they apply.

## Import a Hermes profile

In the GUI, open ⌘K and search `Hermes`. Choose a discovered profile or
`Hermesプロファイルをフォルダからインポート…`. Importing opens a new thread with that profile;
existing threads and GreenCode settings are left intact.

```sh
greencode-cli --hermes-profiles                    # list local profiles
greencode-cli --import-hermes default              # or a named profile, e.g. coder
greencode-cli --import-hermes ~/.hermes/profiles/coder
greencode-cli --backend hermes:coder -p "Hello"
```

This imports a persistent ACP connection to the installed Hermes, not a conversion to GreenCode's
native agent. Hermes loads its own model, credentials, SOUL, memory, skills, plugins and MCP configuration.
GreenCode does not read or copy credential files or add a second system prompt or tool catalog.
Hermes may update the original profile's memory and session state during use, just as its own UI does.
Existing Hermes chat history is not imported into GreenCode's thread list; new threads have their own sessions.

Install Hermes with ACP support first (`hermes acp --check`). Discovery respects `HERMES_HOME`
(including named-profile homes), otherwise `~/.hermes`. Only the selected name and absolute directory
are saved in `~/.greencode/hermes-profiles/<name>.json`; repeated imports are idempotent and a conflicting
name is never overwritten. Keep the source profile in place. For an exported Hermes archive,
first restore it with `hermes profile import FILE`, then import the resulting profile here.

See the official [Hermes profiles](https://hermes-agent.nousresearch.com/docs/user-guide/profiles)
and [ACP setup](https://hermes-agent.nousresearch.com/docs/user-guide/features/acp) documentation.

## Extensions

```lua
-- ~/.greencode/extensions/example.lua — reloaded when the file changes
gc.tool{
  name = "word_count", description = "Count words in a file",
  schema = { type = "object", properties = { path = { type = "string" } }, required = { "path" } },
  run = function(input) local _, n = (gc.read(input.path) or ""):gsub("%S+", ""); return n end,
}
gc.command("standup", function(args) return "Summarize today's commits. " .. args end)  -- returned text is the prompt
gc.on("tool_call", function(c)            -- return { deny = "why" } or { input = {...} }
  if c.tool == "bash" and c.input.command:find("rm %-rf") then return { deny = "no rm -rf" } end
end)
-- other events: session_start {cwd}, prompt_submit {prompt}, tool_result {tool,input,output,is_error}, context {messages}
-- helpers: gc.notify(text), gc.exec(cmd) -> output, code, gc.read(path)
```

Native threads also load enabled Claude plugins and supported command hooks
from Claude settings. Plugins can contribute `skills/` and `commands/`; supported
hook events are `SessionStart`, `UserPromptSubmit`, `PreToolUse` and `PostToolUse`.
The native Pi/OMP host loads JavaScript or TypeScript from `~/.pi/agent/extensions`,
`~/.omp/agent/extensions`, `.pi/extensions`, and `.omp/extensions`, using Bun
or Node with TypeScript support. It maps tool and command registration and
the `session_start`, `input`, `tool_call` and `tool_result` events. Project
plugin code requires approval before it loads. Install dependencies separately;
the compatibility host does not implement the upstream UI, renderer, or
provider APIs. Use the original backend when an extension needs those APIs.

## Token use

Native threads keep a stable system prompt and initial workspace snapshot across restarts
unless the configured or built-in system prompt changes.
On the next prompt, changed project rules, memory, or skills are appended as a superseding
workspace snapshot, preserving the existing cache prefix. Compaction refreshes the snapshot;
extension tool changes intentionally change the prefix. OpenAI's supported first-party models and
Anthropic receive explicit static-prefix cache breakpoints alongside automatic history caching. Hits still depend
on model thresholds, cache lifetime and provider behavior; they are not guaranteed on every request.

Native `/compact` uses the configured method; `/compact summary` and `/compact snap` override it.
Snap archives older history as pixel-font PNG images without a model call and preserves recent turns;
it requires an Anthropic or supported first-party OpenAI vision model. Automatic snap compaction falls
back to a summary on unsupported providers. Archives and their source are stored in the session.

For long native sessions, `old_read_previews = true` keeps the latest two or three turns intact
and sends excerpts of older successful `read` results. The original stays in the transcript, and
the excerpt points to a saved copy in `~/.greencode/spill/` that can be read even after the source
changes. Deleting a thread does not remove these spill files.
Below the automatic compaction threshold, `/compact summary` can keep the original history without
a model call if it fits the retained tail, has older reads to preview, and needs no workspace rebase.
When summary compaction runs, it still receives full results.

Skills cost one catalog line until read; MCP schemas are discovered through one `mcp` tool. Long tool output keeps
both ends and a path to the complete text. Pi/OMP retain their own prompts, history and caching without an added
GreenCode system prompt. Native usage includes cache writes, compaction and subagent calls.

See [cache measurements and reproduction](docs/cache-efficiency.md). Live model benchmarks use GPT-6 Luna; only when GPT reports a rate limit does `scripts/benchmark_tasks.py` switch the whole run to Claude Haiku 5.5 (`--model auto|luna|haiku`).
With default settings, a GPT-6 Luna coding-task run measured native at 1.02x Pi's total input with 20/20 passes
each ([details](docs/cache-efficiency.md#native-defaults-vs-pi--gpt-6-luna-2026-11-18)). For simple sessions,
`greencode-cli --tui --tools read,bash,edit,write` trims the fixed prompt further.

The Pi wrapper's deterministic read/denial probe added 0 prompt bytes and no model requests. OMP's wrapper also
added 0, but the OMP engine itself sent more prompt bytes than Pi even with only four tools enabled; this is not
a claim that every backend matches Pi's total token use. See [the parity ledger](docs/parity.md) and its raw reports.
