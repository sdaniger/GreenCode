#include "internal.hpp"

#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../../core/tools/computer.hpp"

namespace greencode::ui::chat {
namespace {

// Space IDs for per-overlay entrance keys in the renderer's transition map.
constexpr uint64_t kAppearPlus = 0x0A11CE01ull;
constexpr uint64_t kAppearAt = 0x0A11CE02ull;
constexpr uint64_t kAppearSlash = 0x0A11CE03ull;
constexpr uint64_t kAppearQuestion = 0x0A11CE07ull;
constexpr uint64_t kAppearPermission = 0x0A11CE08ull;

constexpr float kComposerMaxW = 760.f;
constexpr float kMinSideMargin = 24.f;
constexpr float kBottomMargin = 14.f;
constexpr float kTrayPad = 5.f;           // outer tray padding all around
constexpr float kControlH = 34.f;         // integrated control bar height
constexpr float kProjectContextH = 28.f;  // minimal-draft computer/project/branch row
constexpr float kProjectContextGap = 6.f;
constexpr float kControlPadX = 8.f;       // control bar horizontal padding
constexpr float kInnerPadX = 12.f;        // inner composer surface horizontal padding
constexpr float kInnerPadY = 11.f;        // inner composer surface vertical padding
constexpr float kBottomRowH = 30.f;       // send/mic/attach button size
// Synara single-row composer: [+] text ... [mic][send] share one line.
constexpr float kLeadW = kBottomRowH + 6.f;               // attach button
constexpr float kPanelsW = kBottomRowH + 2.f;             // Plan panel button (only with a plan)
constexpr float kTasksChipH = 26.f;
constexpr float kGoalBarH = 34.f;
constexpr float kQuestionCardPad = 12.f;
constexpr float kQuestionPillH = 26.f;
constexpr float kQuestionPillGap = 6.f;
constexpr float kQuestionLineGap = 3.f;
constexpr float kPlusMenuW = 248.f;
constexpr float kPlusMenuRowH = 30.f;
constexpr float kPlusMenuPad = 6.f;
constexpr size_t kSlashPopMaxRows = 10;
constexpr float kTrailW = 2.f * kBottomRowH + 4.f + 6.f;  // mic + send column
constexpr float kMaxVisualLines = 7.f;
constexpr float kBannerH = 58.f;
constexpr float kGap = 8.f;
constexpr size_t kAtMaxRows = 12;
constexpr float kImageChipH = 56.f;    // attached-image thumbnail row height
constexpr float kImageThumbSize = 56.f;
constexpr float kImageThumbGap = 8.f;
constexpr float kImageThumbRadius = 8.f;
constexpr float kImageChipGap = 8.f;   // gap between text area and chips row
constexpr size_t kMaxAttachments = 8;
constexpr size_t kPromptHistoryLimit = 100;

// Queued follow-up strip (synara-style per-message Steer/Edit/Delete), docked
// above the permission banner / composer tray.
constexpr float kQueuedPadX = 10.f;      // strip horizontal padding
constexpr float kQueuedPadY = 7.f;       // strip vertical padding
constexpr float kQueuedHeaderH = 16.f;   // "Queued (N)" header row height
constexpr float kQueuedHeaderGap = 6.f;  // header -> first row gap
constexpr float kQueuedRowH = 28.f;      // one queued message row height
constexpr float kQueuedRowGap = 4.f;     // gap between queued rows
constexpr float kQueuedBtnH = 20.f;      // Steer/Edit/Delete button height
constexpr float kQueuedMoreH = 16.f;     // "+N more" overflow line height
constexpr size_t kQueuedMaxRows = 4;     // rows shown before the overflow line

// Effort meter, one bar per kEffortLevels entry, geometry (Synara clickable signal bars).
constexpr float kEffortBarW = 3.5f;
constexpr float kEffortBarGap = 3.f;
constexpr float kEffortBarHeights[kEffortLevelCount] = {4.5f, 6.5f, 8.5f, 10.5f, 12.5f};
constexpr float kEffortBarBaseline = 12.5f;

struct SlashCmd {
    const char* name;
    const char* desc;
    bool insert_only;
};

const SlashCmd kSlashCmds[] = {
    {"goal", "Run autonomously until criteria are met", true},
    {"side", "Ask a side question without context pollution", true},
    {"plan", "Switch to plan mode", false},
    {"auto", "Approve safe edits and commands automatically", false},
    {"full", "Switch to full access", false},
    {"ask", "Ask before edits", false},
    {"readonly", "Switch to read-only mode", false},
    {"model", "Open the model picker", false},
    {"compact", "Compact the conversation context", false},
    {"clear", "Start a fresh thread", false},
    {"new", "Start a new thread", false},
    {"fork", "Fork this thread", false},
    {"usage", "Show session token usage", true},
    {"export", "Export transcript to Markdown/HTML", true},
    {"help", "Show keyboard shortcuts", false},
};
constexpr size_t kSlashCmdCount = sizeof(kSlashCmds) / sizeof(kSlashCmds[0]);

// Cached skill discovery (5s per cwd) and external backend command cache (2s).
const std::vector<Skill>& cached_workspace_skills(const std::filesystem::path& cwd) {
    static std::string s_skill_cwd;
    static uint64_t s_skill_ms = 0;
    static std::vector<Skill> s_skills;
    const uint64_t now = unix_time_ms();
    const std::string key = cwd.string();
    if (key != s_skill_cwd || now - s_skill_ms > 5000) {
        s_skill_cwd = key;
        s_skill_ms = now;
        s_skills = key.empty() ? std::vector<Skill>{} : discover_skills(cwd);
    }
    return s_skills;
}

const std::map<std::string, std::vector<BackendCommand>>& cached_ext_backend_commands() {
    static uint64_t s_cmd_ms = 0;
    static std::map<std::string, std::vector<BackendCommand>> s_cmds;
    const uint64_t now = unix_time_ms();
    if (s_cmd_ms == 0 || now - s_cmd_ms > 2000) {
        s_cmd_ms = now;
        s_cmds = load_backend_commands();
    }
    return s_cmds;
}

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void rebuild_slash_items(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    c.slash_items.clear();
    std::set<std::string> seen;
    auto push_unique = [&](ComposerState::SlashPopupItem item) {
        const std::string lk = lower_copy(item.name);
        if (lk.empty() || !seen.insert(lk).second) return;
        c.slash_items.push_back(std::move(item));
    };
    for (size_t k = 0; k < kSlashCmdCount; ++k) {
        push_unique({kSlashCmds[k].name, kSlashCmds[k].desc, "", kSlashCmds[k].insert_only, false, {}});
    }
    for (const Skill& sk : cached_workspace_skills(ctx.state.active_cwd)) {
        push_unique({sk.name, sk.description.empty() ? "Skill" : sk.description, "skill", true,
                     true, sk.path});
    }
    const std::string backend = current_backend(ctx);
    if (!backend.empty() && backend != "native") {
        const auto& all_cmds = cached_ext_backend_commands();
        if (auto it = all_cmds.find(backend); it != all_cmds.end()) {
            for (const BackendCommand& bc : it->second) {
                push_unique({bc.name, bc.description.empty() ? bc.usage : bc.description, backend,
                             true, false, {}});
            }
        }
    }
}

std::optional<Skill> find_local_skill(const std::filesystem::path& cwd, std::string_view cmd_lower) {
    for (const Skill& sk : cached_workspace_skills(cwd)) {
        if (lower_copy(sk.name) == cmd_lower) return sk;
    }
    return std::nullopt;
}

std::string expand_local_skill_prompt(const Skill& sk, const std::string& trailing) {
    constexpr size_t kSkillMaxBytes = 16 * 1024;
    std::string body;
    std::ifstream in(sk.path, std::ios::binary);
    if (in) {
        body.resize(kSkillMaxBytes);
        in.read(body.data(), static_cast<std::streamsize>(body.size()));
        body.resize(static_cast<size_t>(in.gcount()));
    }
    std::string out = "Apply skill \"" + sk.name + "\"";
    if (!sk.path.empty()) out += " (" + sk.path.generic_string() + ")";
    if (!body.empty()) {
        out += ":\n\n" + body;
        if (body.size() == kSkillMaxBytes) out += "\n[...truncated]";
    }
    if (!trailing.empty()) out += "\n\nUser request:\n" + trailing;
    return out;
}

// Recognition test for the composer_send() slash guard (expects a lowercased
// name without the leading '/'). Covers UI-dispatched commands (those where
// insert_only is false).
bool slash_command_recognized(std::string_view name) {
    static const char* kDispatchedCmds[] = {"help", "new", "clear", "fork", "plan",
                                            "full", "ask", "readonly", "model", "compact"};
    for (const char* d : kDispatchedCmds) {
        if (name == d) return true;
    }
    return false;
}

bool heavy_dir(const std::string& name) {
    static const char* kHeavy[] = {"node_modules", "target", "build", "dist", "DerivedData",
                                   "__pycache__", "venv", "Pods", ".git", ".svn", ".hg"};
    for (const char* h : kHeavy) {
        if (name == h) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Caret / line helpers (operate on the cached layout; no renderer needed)
// ---------------------------------------------------------------------------

size_t line_index_for_offset(const ComposerState& c, size_t off) {
    size_t result = 0;
    for (size_t i = 0; i < c.visual_lines.size(); ++i) {
        const LineGeom& ln = c.visual_lines[i];
        if (off >= ln.start && off < ln.end) return i;
        if (off >= ln.start) result = i;
    }
    return result;
}

size_t logical_line_start(const std::string& t, size_t off) {
    if (off == 0) return 0;
    size_t p = t.rfind('\n', off - 1);
    return p == std::string::npos ? 0 : p + 1;
}

size_t logical_line_end(const std::string& t, size_t off) {
    size_t p = t.find('\n', off);
    return p == std::string::npos ? t.size() : p;
}

float caret_x_in_line(const ComposerState& c, size_t li, size_t off) {
    if (li >= c.line_cp_off.size() || c.line_cp_off[li].empty()) return 0.f;
    const auto& offs = c.line_cp_off[li];
    const auto& xs = c.line_cp_x[li];
    size_t best = 0;
    for (size_t i = 0; i < offs.size(); ++i) {
        if (offs[i] <= off) best = i;
        if (offs[i] == off) return xs[i];
    }
    return xs[best];
}

size_t closest_offset_in_line(const ComposerState& c, size_t li, float x) {
    if (li >= c.visual_lines.size()) return 0;
    if (li >= c.line_cp_off.size() || c.line_cp_off[li].empty()) return c.visual_lines[li].start;
    const auto& offs = c.line_cp_off[li];
    const auto& xs = c.line_cp_x[li];
    size_t best = 0;
    float best_d = std::fabs(xs[0] - x);
    for (size_t i = 1; i < xs.size(); ++i) {
        float d = std::fabs(xs[i] - x);
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return offs[best];
}

// ---------------------------------------------------------------------------
// Editing operations
// ---------------------------------------------------------------------------

void update_popups(ChatCtx& ctx);
bool composer_empty(const ComposerState& c);
void preserve_live_draft_for_edit(ChatCtx& ctx);

std::string active_history_session(const ChatCtx& ctx) {
    if (ctx.state.route != RouteKind::Thread) return {};
    return ctx.state.active_session_id;
}

void append_prompt_history(ComposerState& c, const std::string& text) {
    if (text.empty()) return;
    if (c.history.empty() || c.history.back() != text) c.history.push_back(text);
    while (c.history.size() > kPromptHistoryLimit) {
        c.history.erase(c.history.begin());
    }
}

// Hydrate recall from the persisted transcript rather than a second, possibly
// stale history file. Only real user text messages participate: tool results,
// image-only messages, and local slash-command results are not sent prompts.
// New submissions are appended by composer_send(), which also covers a queued
// prompt before its worker has persisted it.
void ensure_prompt_history(ChatCtx& ctx, bool preserve_recall = true) {
    ComposerState& c = ctx.composer;
    const std::string sid = active_history_session(ctx);
    // Finish an active vertical recall gesture before replacing its history
    // vector or indexes. In particular, Down must still be able to restore
    // live_saved after a transient load failure or a thread switch. The next
    // gesture after recall exits retries the hydration.
    if (preserve_recall && c.hist_pos != std::string::npos) return;
    if (c.history_loaded && c.history_session == sid) return;

    // Headless callers may seed history directly before the first key event.
    // Treat that as an already-hydrated vector instead of discarding it.
    if (!c.history_loaded && !c.history.empty() && c.history_session.empty()) {
        c.history_loaded = true;
        c.history_session = sid;
        return;
    }

    // A failed attempt remains retryable: loaded is set only after the store
    // returns a transcript. The empty vector also prevents stale recalls from
    // a previously active thread while this attempt is unresolved. Active
    // recalls were deferred above, so no saved live draft is cleared here.
    c.history_loaded = false;
    c.history_session = sid;
    c.history.clear();
    c.clear_history_recall();
    if (sid.empty() || !ctx.state.store || ctx.state.is_ephemeral_draft(sid)) {
        // Draft history is memory-only and empty. Most importantly, do not
        // call load_full: MutationGuard would leave a .mutation.lock sidecar.
        c.history_loaded = true;
        return;
    }

    auto full = ctx.state.store->load_full(sid);
    if (!full) return;
    for (const Message& message : full.value().messages) {
        if (message.role != Role::User) continue;
        std::string text;
        for (const Block& block : message.content) {
            if (block.kind != Block::Kind::Text) continue;
            if (!text.empty()) text.push_back('\n');
            text += block.text;
        }
        append_prompt_history(c, text);
    }
    c.history_loaded = true;
}

bool ensure_prompt_stash(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.stash_loaded) return !c.stash_load_failed;
    // Preserve directly seeded state in focused headless harnesses, but never
    // use it to bypass a failed load/refused-save state.
    if (!c.stashes.empty() && !c.stash_load_failed) {
        c.stash_loaded = true;
        return true;
    }
    auto loaded = load_prompt_stash();
    if (!loaded) {
        c.stash_loaded = false;  // the next shortcut retries the load
        c.stash_load_failed = true;
        ctx.state.push_toast("Unable to load prompt stash", loaded.err, true);
        return false;
    }
    c.stashes = std::move(loaded).value();
    c.stash_loaded = true;
    c.stash_load_failed = false;
    return true;
}

bool composer_empty(const ComposerState& c) {
    return trim_copy(c.text).empty() && c.images.empty();
}

bool is_prompt_stash_shortcut(const InputEvent& ev) {
    if (ev.key != KeyCode::Char || ev.codepoint != static_cast<uint32_t>('s') ||
        ev.mods.alt || ev.mods.shift) {
        return false;
    }
#ifdef __APPLE__
    return ev.mods.cmd && !ev.mods.ctrl;
#else
    return ev.mods.ctrl && !ev.mods.cmd;
#endif
}

// Stash a nonempty draft, or pop the newest stash into an empty composer.
// Persistence happens before the visible state changes: a failed write never
// clears the live draft or drops the entry being restored. A full stash refuses
// the new entry instead of silently discarding the oldest one.
bool stash_or_restore_prompt(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    // This both retries a previous failure and refuses to mutate/save while
    // the last load is unresolved. The core independently enforces the same
    // save guard for non-UI callers.
    if (!ensure_prompt_stash(ctx)) return true;
    // Stashing is an edit/exit too: never silently drop the draft that was
    // saved when a legacy history recall began. The append policy keeps both
    // texts in the entry that is persisted.
    preserve_live_draft_for_edit(ctx);

    if (!composer_empty(c)) {
        if (c.stashes.size() >= kPromptStashLimit) {
            ctx.state.push_toast("Prompt stash full",
                                 "Restore a stash before adding another draft", true);
            return true;
        }
        PromptStashEntry entry;
        entry.text = c.text;
        entry.images = c.images;
        c.stashes.push_back(std::move(entry));
        auto saved = save_prompt_stash(c.stashes);
        if (!saved) {
            c.stashes.pop_back();
            ctx.state.push_toast("Unable to stash prompt", saved.err, true);
            return true;
        }

        c.text.clear();
        c.images.clear();
        c.cursor = 0;
        c.clear_selection();
        c.marked.clear();
        c.ime_active = false;
        c.clear_history_recall();
        c.at_open = false;
        c.slash_open = false;
        update_popups(ctx);
        ctx.state.push_toast("Prompt stashed",
                             std::to_string(c.stashes.size()) + " saved", false);
        return true;
    }

    if (c.stashes.empty()) return true;
    PromptStashEntry restored = std::move(c.stashes.back());
    c.stashes.pop_back();
    auto saved = save_prompt_stash(c.stashes);
    if (!saved) {
        c.stashes.push_back(std::move(restored));
        ctx.state.push_toast("Unable to restore prompt", saved.err, true);
        return true;
    }

    c.text = std::move(restored.text);
    c.images = std::move(restored.images);
    c.cursor = c.text.size();
    c.clear_selection();
    c.marked.clear();
    c.ime_active = false;
    if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
    c.clear_history_recall();
    c.at_open = false;
    c.slash_open = false;
    c.focused = true;
    ctx.state.push_toast("Prompt restored", "Edit and press Enter to send", false);
    return true;
}

void delete_range(ChatCtx& ctx, size_t s, size_t e) {
    ComposerState& c = ctx.composer;
    if (s >= e || e > c.text.size()) return;
    preserve_live_draft_for_edit(ctx);
    c.text.erase(s, e - s);
    c.cursor = s;
    c.clear_selection();
    update_popups(ctx);
}

void history_prev(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.history.empty()) return;
    if (c.hist_pos == std::string::npos) {
        c.live_saved = c.text;
        c.history_live_draft = !composer_empty(c);
        c.hist_pos = c.history.size();
    }
    if (c.hist_pos == 0) return;
    --c.hist_pos;
    c.text = c.history[c.hist_pos];
    c.cursor = c.text.size();
    c.clear_selection();
    // A recall is a draft preview, not active token editing; keep @ and /
    // popups closed so the next ArrowUp still moves through history.
    c.at_open = false;
    c.slash_open = false;
}

void history_next(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.hist_pos == std::string::npos) return;
    ++c.hist_pos;
    if (c.hist_pos >= c.history.size()) {
        c.text = c.live_saved;
        c.clear_history_recall();
    } else {
        c.text = c.history[c.hist_pos];
    }
    c.cursor = c.text.size();
    c.clear_selection();
    c.at_open = false;
    c.slash_open = false;
}

// Actual edits turn a recalled preview into a normal draft. If the recall
// started from an in-progress draft, append that saved text instead of
// discarding it; appending at the end keeps existing caret/selection offsets
// valid for the edit that follows. The toast makes the recovery policy visible.
void preserve_live_draft_for_edit(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (c.hist_pos == std::string::npos) return;
    if (c.has_live_draft_recall() && !c.live_saved.empty()) {
        std::string saved = std::move(c.live_saved);
        if (!c.text.empty()) c.text += "\n\n";
        c.text += saved;
        ctx.state.push_toast("In-progress draft restored",
                             "Original draft appended below the recalled prompt", false);
    }
    c.clear_history_recall();
}

// Caret/mouse movement is not an edit. Preserve HEAD's recoverable legacy
// fallback when a real live draft was saved; only an empty-composer recall
// exits immediately and becomes an ordinary draft.
void exit_history_recall(ComposerState& c) {
    if (c.has_live_draft_recall()) return;
    c.clear_history_recall();
}

struct RecallDraftSnapshot {
    bool active = false;
    std::string text;
    std::vector<ImageAttachment> images;
};

RecallDraftSnapshot snapshot_live_draft_recall(const ComposerState& c) {
    if (!c.has_live_draft_recall()) return {};
    return RecallDraftSnapshot{true, c.live_saved, c.images};
}

// Sending a recalled preview must not consume the draft that was in progress
// before ArrowUp. Restore a snapshot only after the submit/command path has
// completed; rejected sends return before this point and leave recall intact.
void restore_live_draft_after_submit(ChatCtx& ctx, const RecallDraftSnapshot& saved) {
    if (!saved.active) return;
    ComposerState& c = ctx.composer;
    c.text = saved.text;
    c.images = saved.images;
    c.cursor = c.text.size();
    c.clear_selection();
    c.marked.clear();
    c.ime_active = false;
    if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
    c.clear_history_recall();
    c.at_open = false;
    c.slash_open = false;
    ctx.state.push_toast("In-progress draft restored",
                         "Recalled prompt submitted; original draft and attachments restored", false);
}

void move_horizontal(ChatCtx& ctx, int dir, bool extend) {
    ComposerState& c = ctx.composer;
    // Empty recalls become normal drafts on caret movement. Legacy recalls
    // with a saved live draft stay recoverable via ArrowDown (HEAD behavior).
    exit_history_recall(c);
    if (extend && !c.has_selection) {
        c.sel_anchor = c.cursor;
        c.has_selection = true;
    }
    c.cursor = dir < 0 ? utf8_prev(c.text, c.cursor) : utf8_next(c.text, c.cursor);
    if (extend) {
        if (c.cursor == c.sel_anchor) c.has_selection = false;
    } else {
        c.clear_selection();
    }
}

void move_vertical(ChatCtx& ctx, int dir, bool extend) {
    ComposerState& c = ctx.composer;
    // History is modal only while an unedited recall is on screen. Otherwise
    // it is reachable from an empty composer. Nonempty drafts keep normal
    // multiline movement, with the pre-existing history fallback when no
    // vertical target exists (including an unlaid-out draft).
    if (c.hist_pos != std::string::npos) {
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    if (composer_empty(c)) {
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    if (c.visual_lines.empty()) {
        // Preserve the pre-existing nonempty-draft gesture: before layout (or
        // at a vertical boundary below), arrows still fall back to history.
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    size_t li = line_index_for_offset(c, c.cursor);
    size_t target = std::string::npos;
    if (dir < 0) {
        if (li > 0) target = li - 1;
    } else if (li + 1 < c.visual_lines.size()) {
        target = li + 1;
    }
    if (target == std::string::npos) {
        if (dir < 0) history_prev(ctx);
        else history_next(ctx);
        return;
    }
    float caret_x = caret_x_in_line(c, li, c.cursor);
    if (extend && !c.has_selection) {
        c.sel_anchor = c.cursor;
        c.has_selection = true;
    }
    c.cursor = closest_offset_in_line(c, target, caret_x);
    if (extend) {
        if (c.cursor == c.sel_anchor) c.has_selection = false;
    } else {
        c.clear_selection();
    }
}

// ---------------------------------------------------------------------------
// "@file" autocomplete
// ---------------------------------------------------------------------------

void refresh_at_candidates(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const uint64_t now = unix_time_ms();
    const std::string dir = ctx.state.active_cwd.string();
    if (dir == c.at_scan_dir && c.at_query == c.at_scan_query && now - c.at_scan_ms < 700) return;

    // Cache full relative file list per cwd for 5s so typing characters after '@'
    // filters in memory without re-walking the filesystem on every keystroke.
    static std::string s_cached_dir;
    static uint64_t s_cached_ms = 0;
    static std::vector<std::string> s_cached_files;

    if (dir != s_cached_dir || now - s_cached_ms > 5000) {
        s_cached_dir = dir;
        s_cached_ms = now;
        s_cached_files.clear();
        if (!dir.empty()) {
            namespace fs = std::filesystem;
            const fs::path root(dir);
            std::error_code ec;
            struct Frame {
                fs::path dir;
                int depth;
            };
            std::vector<Frame> stack;
            stack.push_back(Frame{root, 0});
            size_t scanned = 0;
            while (!stack.empty() && scanned < 4000) {
                Frame fr = std::move(stack.back());
                stack.pop_back();
                fs::directory_iterator it(fr.dir, ec);
                const fs::directory_iterator end;
                if (ec) continue;
                for (; it != end && scanned < 4000; it.increment(ec)) {
                    if (ec) break;
                    ++scanned;
                    const fs::path p = it->path();
                    std::string name = p.filename().string();
                    if (name.empty() || name[0] == '.') continue;
                    bool is_dir = it->is_directory(ec);
                    if (ec) continue;
                    if (is_dir) {
                        if (fr.depth < 3 && !heavy_dir(name)) stack.push_back(Frame{p, fr.depth + 1});
                        continue;
                    }
                    if (!it->is_regular_file(ec)) continue;
                    std::string rel = p.lexically_relative(root).string();
                    if (!rel.empty()) s_cached_files.push_back(std::move(rel));
                }
            }
        }
    }

    c.at_scan_dir = dir;
    c.at_scan_query = c.at_query;
    c.at_scan_ms = now;
    c.at_candidates.clear();
    if (dir.empty()) return;

    namespace fs = std::filesystem;
    const std::string qlower = lower_copy(c.at_query);
    for (const auto& rel : s_cached_files) {
        if (qlower.empty() || lower_copy(rel).find(qlower) != std::string::npos) {
            c.at_candidates.push_back(rel);
            if (c.at_candidates.size() >= 60) break;
        }
    }

    // Rank: basename prefix matches first, then substring matches, then shorter.
    std::sort(c.at_candidates.begin(), c.at_candidates.end(),
              [&](const std::string& a, const std::string& b) {
                  auto rank = [&](const std::string& s) {
                      std::string bl = lower_copy(fs::path(s).filename().string());
                      if (!qlower.empty() && bl.rfind(qlower, 0) == 0) return 0;
                      if (!qlower.empty() && bl.find(qlower) != std::string::npos) return 1;
                      return 2;
                  };
                  int ra = rank(a);
                  int rb = rank(b);
                  if (ra != rb) return ra < rb;
                  if (a.size() != b.size()) return a.size() < b.size();
                  return a < b;
              });
}

void update_popups(ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    if (!c.focused || c.ime_active) {
        c.at_open = false;
        c.slash_open = false;
        return;
    }
    // Token start: scan back to whitespace (ASCII delimiters are UTF-8 safe).
    size_t i = c.cursor;
    while (i > 0) {
        char ch = c.text[i - 1];
        if (ch == ' ' || ch == '\n' || ch == '\t') break;
        --i;
    }
    std::string_view tok(c.text.data() + i, c.cursor - i);

    if (!tok.empty() && tok[0] == '@') {
        std::string q(tok.substr(1));
        if (q != c.at_query) {
            c.at_query = q;
            c.at_index = 0;
        }
        c.at_token_start = i;
        refresh_at_candidates(ctx);
        c.at_open = !c.at_candidates.empty();
        if (c.at_index >= c.at_candidates.size()) c.at_index = 0;
        c.slash_open = false;
        return;
    }
    c.at_open = false;

    if (!tok.empty() && tok[0] == '/') {
        std::string q = lower_copy(tok.substr(1));
        if (q != c.slash_query) {
            c.slash_query = q;
            c.slash_index = 0;
        }
        c.slash_token_start = i;
        rebuild_slash_items(ctx);
        c.slash_matches.clear();
        for (size_t k = 0; k < c.slash_items.size(); ++k) {
            const std::string name = lower_copy(c.slash_items[k].name);
            if (q.empty() || name.rfind(q, 0) == 0) c.slash_matches.push_back(k);
        }
        // Fallback substring match when no prefix matches exist.
        if (c.slash_matches.empty() && !q.empty()) {
            for (size_t k = 0; k < c.slash_items.size(); ++k) {
                const std::string name = lower_copy(c.slash_items[k].name);
                if (name.find(q) != std::string::npos) c.slash_matches.push_back(k);
            }
        }
        c.slash_open = !c.slash_matches.empty();
        if (c.slash_index >= c.slash_matches.size()) c.slash_index = 0;
        return;
    }
    c.slash_open = false;
}

void accept_at_candidate(ChatCtx& ctx, const std::string& path) {
    ComposerState& c = ctx.composer;
    size_t start = c.at_token_start;
    size_t end = c.cursor;
    if (start > end || end > c.text.size()) return;
    preserve_live_draft_for_edit(ctx);
    std::string insert = "@" + path + " ";
    c.text.replace(start, end - start, insert);
    c.cursor = start + insert.size();
    c.clear_selection();
    c.clear_history_recall();
    c.at_open = false;
    update_popups(ctx);
}

void accept_slash(ChatCtx& ctx, size_t match_pos) {
    ComposerState& c = ctx.composer;
    if (match_pos >= c.slash_matches.size()) return;
    const size_t idx = c.slash_matches[match_pos];
    if (idx >= c.slash_items.size()) return;
    preserve_live_draft_for_edit(ctx);
    const ComposerState::SlashPopupItem item = c.slash_items[idx];
    size_t start = c.slash_token_start;
    size_t end = c.cursor;
    c.slash_open = false;
    c.clear_selection();
    c.clear_history_recall();
    if (item.insert_only) {
        const std::string insert = "/" + item.name + " ";
        if (start <= end && end <= c.text.size()) {
            c.text.replace(start, end - start, insert);
            c.cursor = start + insert.size();
        }
        update_popups(ctx);
        return;
    }
    if (start <= end && end <= c.text.size()) {
        c.text.erase(start, end - start);
        c.cursor = start;
    }
    run_slash_command(ctx, item.name);
    update_popups(ctx);
}

// ---------------------------------------------------------------------------
// Bottom-block rendering pieces
// ---------------------------------------------------------------------------

// Measures the dynamic height of the interactive ask_user question card.
float measure_question_card_h(IRenderer& r, const PendingQuestion& pq, float card_w) {
    const float inner_w = std::max(80.f, card_w - 2.f * kQuestionCardPad);
    const float q_lh = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium) + kQuestionLineGap;
    std::vector<LineGeom> q_lines;
    wrap_text_block(r, pq.question, std::max(60.f, inner_w - 22.f), metrics::TEXT_UI_SM,
                    FontStyle::UiMedium, q_lh, 0.f, q_lines);
    const float q_h = q_lines.empty() ? q_lh : q_lines.back().y + q_lh;

    const float pill_size = metrics::TEXT_UI_XS;
    const float pad_x = 12.f;
    float x = 0.f;
    int rows = 1;
    for (const auto& ch : pq.choices) {
        const float w = std::min(inner_w,
                                 text_width(r, ch.label, pill_size, FontStyle::UiMedium) + 2.f * pad_x);
        if (x > 0.f && x + w > inner_w) {
            ++rows;
            x = 0.f;
        }
        x += w + kQuestionPillGap;
    }
    const float dismiss_w = text_width(r, "Dismiss", pill_size, FontStyle::UiMedium) + 2.f * pad_x;
    if (x > 0.f && x + dismiss_w > inner_w) {
        ++rows;
    }
    const float pills_h = static_cast<float>(rows) * kQuestionPillH +
                          static_cast<float>(std::max(0, rows - 1)) * kQuestionPillGap;
    return kQuestionCardPad + q_h + 10.f + pills_h + kQuestionCardPad;
}

void render_question_card(IRenderer& r, ChatCtx& ctx, const PendingQuestion& pq) {
    const Rect b = ctx.question_rect;
    if (b.empty()) return;
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, ctx.question_appear, kAppearQuestion, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    r.push_popover(b, 12.f, 8.f, tk.border_heavy);

    const float x0 = b.x + kQuestionCardPad;
    const float inner_w = std::max(80.f, b.w - 2.f * kQuestionCardPad);
    float y = b.y + kQuestionCardPad;

    r.draw_icon(IconId::HelpCircle, Rect{x0, y + 1.f, 15.f, 15.f}, tk.blue);
    const float q_lh = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium) + kQuestionLineGap;
    const float q_nat = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium);
    std::vector<LineGeom> q_lines;
    wrap_text_block(r, pq.question, std::max(60.f, inner_w - 22.f), metrics::TEXT_UI_SM,
                    FontStyle::UiMedium, q_lh, 0.f, q_lines);
    for (const LineGeom& ln : q_lines) {
        draw_text(r, std::string_view(pq.question).substr(ln.start, ln.end - ln.start),
                  x0 + 22.f, y + ln.y + (ln.h - q_nat) * 0.5f, metrics::TEXT_UI_SM,
                  tk.foreground, FontStyle::UiMedium);
    }
    const float q_h = q_lines.empty() ? q_lh : q_lines.back().y + q_lh;
    y += q_h + 10.f;

    const float pill_size = metrics::TEXT_UI_XS;
    const float pill_nat = nat_line_h(r, pill_size, FontStyle::UiMedium);
    const float pad_x = 12.f;
    float x = x0;
    const float max_x = x0 + inner_w;
    for (size_t i = 0; i < pq.choices.size(); ++i) {
        const auto& ch = pq.choices[i];
        const float raw_w = text_width(r, ch.label, pill_size, FontStyle::UiMedium) + 2.f * pad_x;
        const float w = std::min(inner_w, raw_w);
        if (x > x0 && x + w > max_x) {
            x = x0;
            y += kQuestionPillH + kQuestionPillGap;
        }
        const Rect pill{x, y, w, kQuestionPillH};
        const float pht = r.animate_value(0x90E57000ull + i, pill.contains(ctx.mouse) ? 1.f : 0.f, 22.f);
        r.push_quad(pill, Color::mix(tk.btn_secondary_bg, tk.list_hover, pht),
                    kQuestionPillH * 0.5f, 1.f, tk.border);
        const std::string shown = truncate_to_width(r, ch.label, pill_size, FontStyle::UiMedium,
                                                    std::max(12.f, w - 2.f * pad_x));
        const float tw = text_width(r, shown, pill_size, FontStyle::UiMedium);
        draw_text(r, shown, pill.x + (pill.w - tw) * 0.5f,
                  pill.y + (pill.h - pill_nat) * 0.5f, pill_size, tk.foreground,
                  FontStyle::UiMedium);
        ctx.add_hit(pill, HitKind::QuestionOption, static_cast<uint32_t>(i), ch.label);
        x += w + kQuestionPillGap;
    }
    const float dismiss_w = text_width(r, "Dismiss", pill_size, FontStyle::UiMedium) + 2.f * pad_x;
    if (x > x0 && x + dismiss_w > max_x) {
        x = x0;
        y += kQuestionPillH + kQuestionPillGap;
    }
    const Rect dismiss{x, y, dismiss_w, kQuestionPillH};
    const float dht = r.animate_value(0x90E57FFFull, dismiss.contains(ctx.mouse) ? 1.f : 0.f, 22.f);
    r.push_quad(dismiss, Color::mix(tk.foreground.with_alpha(0.04f), tk.list_hover, dht),
                kQuestionPillH * 0.5f, 1.f, tk.border_light);
    const float dtw = text_width(r, "Dismiss", pill_size, FontStyle::UiMedium);
    draw_text(r, "Dismiss", dismiss.x + (dismiss.w - dtw) * 0.5f,
              dismiss.y + (dismiss.h - pill_nat) * 0.5f, pill_size, tk.text_secondary,
              FontStyle::UiMedium);
    ctx.add_hit(dismiss, HitKind::QuestionDismiss);
}

void render_permission_banner(IRenderer& r, ChatCtx& ctx, const PendingPermission& pp) {
    const Theme& tk = r.theme();
    Rect b = ctx.banner_rect;
    if (b.empty()) return;
    const float appear = appear_progress(r, ctx.permission_appear, kAppearPermission, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    r.push_popover(b, 12.f, 3.f, tk.border);

    const float cy = b.y + b.h * 0.5f;
    const float size = metrics::TEXT_UI_SM;
    const float nat = nat_line_h(r, size, FontStyle::Ui);

    // Right-side decision pills.
    const float pill_h = 26.f;
    const float pad_x = 12.f;
    auto pill_w = [&](const char* label) {
        return text_width(r, label, size, FontStyle::UiMedium) + 2.f * pad_x;
    };
    const char* allow_lbl = tr(ctx.state, "Allow", "許可");
    const char* always_lbl = tr(ctx.state, "Always", "常に許可");
    const char* deny_lbl = tr(ctx.state, "Deny", "拒否");
    const float w_allow = pill_w(allow_lbl);
    const float w_always = pill_w(always_lbl);
    const float w_deny = pill_w(deny_lbl);
    Rect allow{b.x + b.w - 10.f - w_allow, cy - pill_h * 0.5f, w_allow, pill_h};
    Rect always{allow.x - 6.f - w_always, cy - pill_h * 0.5f, w_always, pill_h};
    Rect deny{always.x - 6.f - w_deny, cy - pill_h * 0.5f, w_deny, pill_h};

    auto draw_pill = [&](Rect rc, const char* label, Color fill, Color fg, Color border, HitKind kind) {
        r.push_quad(rc, fill, 7.f, border.a > 0.f ? 1.f : 0.f, border);
        float tw = text_width(r, label, size, FontStyle::UiMedium);
        draw_text(r, label, rc.x + (rc.w - tw) * 0.5f,
                  rc.y + (rc.h - nat_line_h(r, size, FontStyle::UiMedium)) * 0.5f, size, fg,
                  FontStyle::UiMedium);
        ctx.add_hit(rc, kind);
    };
    draw_pill(allow, allow_lbl, tk.accent, tk.on_accent(), Color{}, HitKind::PermAllow);
    draw_pill(always, always_lbl, tk.btn_secondary_bg, tk.foreground, Color{}, HitKind::PermAlways);
    draw_pill(deny, deny_lbl, tk.btn_secondary_bg, tk.foreground, Color{}, HitKind::PermDeny);

    // Left: the question, with exactly what would run underneath.
    draw_thread_state(r, ThreadState::NeedsYou, Rect{b.x + 14.f, cy - 8.f, 16.f, 16.f});
    const float x = b.x + 40.f;
    const float avail = std::max(20.f, deny.x - 12.f - x);
    const std::string question =
        pp.tool == "bash" ? std::string(tr(ctx.state, "Run this command?", "実行してよいですか？"))
        : is_ja(ctx.state) ? pp.tool + " を使ってよいですか？"
                           : "Allow " + pp.tool + "?";
    const bool two_lines = !pp.summary.empty();
    draw_text(r, truncate_to_width(r, question, size, FontStyle::UiMedium, avail), x,
              two_lines ? b.y + 11.f : cy - nat * 0.5f, size, tk.foreground, FontStyle::UiMedium);
    if (two_lines)
        draw_text(r, truncate_to_width(r, pp.summary, metrics::TEXT_UI_XS, FontStyle::Mono, avail), x,
                  b.y + 32.f, metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::Mono);
}

void render_control_strip(IRenderer& r, ChatCtx& ctx) {
    const Theme& tk = r.theme();
    Rect strip = ctx.control_rect;
    if (strip.empty()) return;
    const float cy = strip.y + strip.h * 0.5f;

    // --- Left: access mode trigger (Shield 13x13 + label + ChevronDown) ---
    PermissionMode mode = current_mode(ctx);
    const char* label = tr(ctx.state, "Ask", "確認");
    Color col = tk.text_secondary;
    switch (mode) {
        case PermissionMode::Full:
            label = tr(ctx.state, "Full access", "フルアクセス");
            col = tk.full_access;  // #fe8549
            break;
        case PermissionMode::AutoApprove:
            label = tr(ctx.state, "Approve for me", "自動で承認");
            col = tk.accent;
            break;
        case PermissionMode::Ask:
            label = tr(ctx.state, "Ask", "確認");
            col = tk.text_secondary;
            break;
        case PermissionMode::Plan:
            label = tr(ctx.state, "Plan", "プラン");
            col = tk.purple;
            break;
        case PermissionMode::ReadOnly:
            label = tr(ctx.state, "Read-only", "読み取り専用");
            col = tk.text_tertiary;
            break;
    }
    const float mode_size = 12.f;
    float x = strip.x + kControlPadX;
    const float micon = 13.f;
    r.draw_icon(IconId::Shield, Rect{x, cy - micon * 0.5f, micon, micon}, col);
    x += micon + 5.f;
    draw_text(r, label, x, cy - nat_line_h(r, mode_size, FontStyle::Ui) * 0.5f, mode_size, col,
              FontStyle::Ui);
    x += text_width(r, label, mode_size, FontStyle::Ui) + 3.f;
    const float chev = 10.f;
    r.draw_icon(IconId::ChevronDown, Rect{x, cy - chev * 0.5f, chev, chev}, tk.text_tertiary);
    x += chev + 2.f;
    ctx.mode_button_rect = Rect{strip.x, strip.y, x - strip.x, strip.h};
    const bool mode_hov = ctx.state.access_picker_open || ctx.mode_button_rect.contains(ctx.mouse);
    const float mode_ht = r.animate_value(0x40DE8701ull, mode_hov ? 1.f : 0.f, 18.f);
    if (mode_ht > 0.01f) {
        r.push_quad(ctx.mode_button_rect.inset(0.f, 3.f), tk.list_hover.mul_alpha(mode_ht), 12.f);
    }
    ctx.add_hit(ctx.mode_button_rect, HitKind::ModeButton);

    // --- Right side: model pill + effort bars (right-aligned) ---
    // Compute widths right-to-left so everything hugs the right edge.
    const std::string spec = current_model_spec(ctx);
    const std::string cur_backend = current_backend(ctx);
    std::string provider;
    std::string name;
    if (!cur_backend.empty() && cur_backend != "native") {
        provider = cur_backend;
        if (spec.empty()) {
            name = Config::harness_display_name(cur_backend);
        } else {
            name = ctx.state.cfg.model_display_name(cur_backend, spec);
            if (name.empty()) name = humanize_model(spec);
        }
    } else {
        provider = model_provider(spec);
        if (provider.empty()) provider = cur_backend;
        name = humanize_model(spec);
    }
    const std::string eff = effort_label(current_effort(ctx));
    std::string helper;  // the model that writes the code, while orchestrating
    if (orchestrating(ctx) && strip.w > 620.f) {
        helper = ctx.state.cfg.subagent_choice("task").model;
        helper = "\xE2\x86\x92 " + (helper.empty() ? tr(ctx.state, "Subagents", "サブエージェント") : spec_label(helper));  // →
    }

    float right_x = strip.x + strip.w - kControlPadX;

    // Context window label (left of effort bars) + 5 effort bars + 16x16 live usage ring (rightmost).
    // Right-to-left order matches Synara: [ring] <- [(128K)] <- [bars] <- [model pill].
    const bool dark = tk.variant == ThemeVariant::Dark;
    auto rt = ctx.state.active_runtime();
    std::string ctx_harness = cur_backend;
    if (ctx_harness.empty() || ctx_harness == "native") {
        const std::string prov = model_provider(spec);
        if (!prov.empty()) ctx_harness = prov;
    }
    const uint64_t window_tokens = ctx.state.cfg.effective_context_window(ctx_harness, spec);
    const uint64_t used_tokens = rt ? rt->usage.context() : 0;
    const float progress = window_tokens > 0
                               ? clampf(static_cast<float>(used_tokens) / static_cast<float>(window_tokens), 0.f, 1.f)
                               : 0.f;
    const Color arc_col = progress >= 0.85f ? tk.destructive
                          : progress >= 0.70f ? tk.warning
                                              : tk.text_secondary;
    const float ring_d = 16.f;
    const Rect ring_rc{right_x - ring_d, cy - ring_d * 0.5f, ring_d, ring_d};
    r.push_ring(ring_rc, 2.f, tk.border_heavy, arc_col, progress);
    ctx.context_ring_rect = ring_rc.inset(-2.f);
    ctx.add_hit(ctx.context_ring_rect, HitKind::ContextCompact);
    right_x = ring_rc.x - 8.f;

    // Context window label "(1M)" / "(400K)" / "(128K)" between effort bars and context ring.
    std::string win_lbl;
    if (window_tokens >= 950000) {
        win_lbl = "(" + std::to_string(std::llround(static_cast<double>(window_tokens) / 1000000.0)) + "M)";
    } else if (window_tokens >= 32768 && (window_tokens % 1024 == 0)) {
        win_lbl = "(" + std::to_string(window_tokens / 1024) + "K)";
    } else if (window_tokens >= 1000) {
        win_lbl = "(" + std::to_string(std::llround(static_cast<double>(window_tokens) / 1000.0)) + "K)";
    }
    ctx.context_label_rect = Rect{};
    if (!win_lbl.empty()) {
        const float lw = text_width(r, win_lbl, metrics::TEXT_UI_XS, FontStyle::Ui);
        const Rect lbl_rc{right_x - lw - 2.f, cy - 11.f, lw + 4.f, 22.f};
        draw_text(r, win_lbl, right_x - lw,
                  cy - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
        ctx.context_label_rect = lbl_rc;
        ctx.add_hit(lbl_rc, HitKind::ContextCompact);
        right_x -= lw + 10.f;
    }

    // Clickable effort meter (5 signal bars, left of context window label).
    const float bars_w = kEffortLevelCount * kEffortBarW + (kEffortLevelCount - 1) * kEffortBarGap;
    const float bars_x = right_x - bars_w;
    const float bars_baseline_y = cy + kEffortBarBaseline * 0.5f;
    std::optional<std::string> cur_effort = current_effort(ctx);
    int active_idx = -1;
    if (cur_effort.has_value()) {
        std::string e = lower_copy(*cur_effort);
        for (int i = 0; i < kEffortLevelCount; ++i) {
            if (e == kEffortLevels[i]) { active_idx = i; break; }
        }
    }
    const int filled_through = ctx.hovered_effort_bar >= 0 ? ctx.hovered_effort_bar : active_idx;
    ctx.effort_bars_rect = Rect{bars_x - 2.f, cy - 10.f, bars_w + 4.f, 20.f};
    const float fill_alpha = ctx.hovered_effort_bar >= 0 ? 0.85f : (dark ? 0.65f : 0.68f);
    for (int i = 0; i < kEffortLevelCount; ++i) {
        const float bh = kEffortBarHeights[i];
        const float bx = bars_x + static_cast<float>(i) * (kEffortBarW + kEffortBarGap);
        const float by = bars_baseline_y - bh;
        Rect bar{bx, by, kEffortBarW, bh};
        const bool filled = (i <= filled_through);
        Color bar_col = filled ? tk.foreground.with_alpha(fill_alpha)
                               : tk.text_tertiary.with_alpha(0.28f);
        r.push_quad(bar, bar_col, 1.75f);
        // Generous hit target around each thin bar.
        Rect hit{bx - 2.f, cy - 10.f, kEffortBarW + 4.f, 20.f};
        ctx.add_hit(hit, HitKind::EffortBarClick, static_cast<uint32_t>(i));
    }
    right_x = bars_x - 10.f;

    // Model trigger pill: badge 14x14 + name 12.5px + effort word + ChevronDown.
    const float model_size = 12.5f;
    const float eff_size = 12.f;
    const float mbadge = 14.f;
    const float mchev = 10.f;
    float model_content_w = mbadge + 6.f;
    model_content_w += text_width(r, name, model_size, FontStyle::Ui);
    if (!eff.empty()) {
        model_content_w += 6.f + text_width(r, eff, eff_size, FontStyle::Ui);
    }
    if (!helper.empty()) model_content_w += 6.f + text_width(r, helper, model_size, FontStyle::Ui);
    model_content_w += 4.f + mchev;
    const float model_pill_w = model_content_w + 16.f;  // 8px pad each side
    Rect model_pill{right_x - model_pill_w, cy - 14.f, model_pill_w, 28.f};
    const bool model_hov = ctx.state.model_picker_open || model_pill.contains(ctx.mouse);
    const float model_ht = r.animate_value(0x40DE1001ull, model_hov ? 1.f : 0.f, 18.f);
    if (ctx.state.model_picker_open) {
        r.push_quad(model_pill, tk.list_active, 14.f, 0.5f, tk.border);
    } else if (model_ht > 0.01f) {
        r.push_quad(model_pill, tk.list_hover.mul_alpha(model_ht), 14.f);
    }
    float mx = model_pill.x + 8.f;
    const Color prov_col = (provider == "anthropic" || provider == "claude") ? tk.claude_accent
                         : (provider == "openai")                            ? Color::hex(0x10a37f)
                         : (provider == "google" || provider == "gemini")    ? tk.blue
                         : (provider == "native" || provider == "greencode") ? tk.success
                         : (provider == "mistral")                           ? Color::hex(0xf2612d)
                                                                             : tk.text_secondary;
    r.draw_provider_badge(provider, Rect{mx, cy - mbadge * 0.5f, mbadge, mbadge}, prov_col);
    mx += mbadge + 6.f;
    draw_text(r, name, mx, cy - nat_line_h(r, model_size, FontStyle::Ui) * 0.5f, model_size,
              tk.foreground, FontStyle::Ui);
    mx += text_width(r, name, model_size, FontStyle::Ui);
    if (!eff.empty()) {
        mx += 6.f;
        draw_text(r, eff, mx, cy - nat_line_h(r, eff_size, FontStyle::Ui) * 0.5f, eff_size,
                  tk.text_tertiary, FontStyle::Ui);
        mx += text_width(r, eff, eff_size, FontStyle::Ui);
    }
    if (!helper.empty()) {
        mx += 6.f;
        draw_text(r, helper, mx, cy - nat_line_h(r, model_size, FontStyle::Ui) * 0.5f, model_size,
                  tk.text_secondary, FontStyle::Ui);
        mx += text_width(r, helper, model_size, FontStyle::Ui);
    }
    mx += 4.f;
    r.draw_icon(IconId::ChevronDown, Rect{mx, cy - mchev * 0.5f, mchev, mchev}, tk.text_tertiary);
    ctx.model_button_rect = model_pill;
    ctx.add_hit(model_pill, HitKind::ModelButton);
}

void render_at_popup(IRenderer& r, ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, ctx.at_appear, kAppearAt, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    Rect tray = ctx.tray_rect;
    if (tray.empty()) return;

    const float w = std::min(420.f, tray.w - 28.f);
    const float x = tray.x + 14.f;
    const float row_h = 24.f;
    const size_t total = c.at_candidates.size();
    const size_t rows = std::min(total, kAtMaxRows);
    size_t first = 0;
    if (c.at_index >= kAtMaxRows) first = c.at_index - kAtMaxRows + 1;
    if (first + rows > total) first = total - rows;
    const float h = static_cast<float>(rows) * row_h + 8.f;
    Rect pop{x, tray.y - kGap - h, w, h};

    r.push_popover(pop, 12.f, 14.f);
    r.push_clip(pop.inset(1.f));
    const float nat = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui);
    for (size_t i = 0; i < rows; ++i) {
        const size_t idx = first + i;
        Rect row{pop.x + 4.f, pop.y + 4.f + static_cast<float>(i) * row_h, w - 8.f, row_h};
        const bool sel = (idx == c.at_index);
        if (sel) r.push_quad(row, tk.list_active, 6.f);
        r.draw_icon(IconId::File, Rect{row.x + 6.f, row.y + (row_h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_tertiary);
        draw_text(r, c.at_candidates[idx], row.x + 24.f, row.y + (row_h - nat) * 0.5f,
                  metrics::TEXT_UI_SM, sel ? tk.foreground : tk.text_secondary, FontStyle::Ui);
        ctx.add_hit(row, HitKind::AtSelect, 0, c.at_candidates[idx]);
    }
    r.pop_clip();
}

void render_slash_popup(IRenderer& r, ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, ctx.slash_appear, kAppearSlash, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    Rect tray = ctx.tray_rect;
    if (tray.empty()) return;

    const size_t total = c.slash_matches.size();
    const size_t rows = std::min(total, kSlashPopMaxRows);
    if (rows == 0) return;
    size_t first = 0;
    if (c.slash_index >= rows) first = std::min(total - rows, c.slash_index - rows + 1);

    const float w = std::min(460.f, tray.w - 28.f);
    const float x = tray.x + 14.f;
    const float row_h = 26.f;
    const bool has_overflow = total > rows;
    const float footer_h = has_overflow ? 18.f : 0.f;
    const float h = static_cast<float>(rows) * row_h + footer_h + 8.f;
    Rect pop{x, ctx.composer_block_top - kGap - h, w, h};

    // Align descriptions to a single column across the visible rows.
    float max_nw = 0.f;
    for (size_t vi = 0; vi < rows; ++vi) {
        const size_t idx = c.slash_matches[first + vi];
        if (idx >= c.slash_items.size()) continue;
        const std::string nm = "/" + c.slash_items[idx].name;
        max_nw = std::max(max_nw, text_width(r, nm, metrics::TEXT_UI_SM, FontStyle::Mono));
    }
    const float desc_col_offset = std::clamp(max_nw + 14.f, 92.f, 150.f);

    r.push_popover(pop, 12.f, 14.f);
    r.push_clip(pop.inset(1.f));
    const float nat = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui);
    for (size_t vi = 0; vi < rows; ++vi) {
        const size_t i = first + vi;
        const size_t idx = c.slash_matches[i];
        if (idx >= c.slash_items.size()) continue;
        const ComposerState::SlashPopupItem& cmd = c.slash_items[idx];
        Rect row{pop.x + 4.f, pop.y + 4.f + static_cast<float>(vi) * row_h, w - 8.f, row_h};
        const bool sel = (i == c.slash_index);
        if (sel) r.push_quad(row, tk.list_active, 6.f);
        std::string name = "/" + cmd.name;
        draw_text(r, name, row.x + 8.f, row.y + (row_h - nat) * 0.5f, metrics::TEXT_UI_SM,
                  sel ? tk.foreground : tk.text_secondary, FontStyle::Mono);
        float nw = text_width(r, name, metrics::TEXT_UI_SM, FontStyle::Mono);
        float badge_reserve = 0.f;
        if (!cmd.badge.empty()) {
            const float bw = text_width(r, cmd.badge, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 10.f;
            const Rect br{row.right() - 6.f - bw, row.y + (row_h - 16.f) * 0.5f, bw, 16.f};
            r.push_quad(br, tk.foreground.with_alpha(0.08f), 4.f);
            draw_text(r, cmd.badge, br.x + 5.f,
                      br.y + (br.h - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f,
                      metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiMedium);
            badge_reserve = bw + 12.f;
        }
        const float desc_x = row.x + 8.f + std::max(desc_col_offset, nw + 10.f);
        const float desc_w = std::max(0.f, row.right() - 8.f - badge_reserve - desc_x);
        if (desc_w > 20.f && !cmd.desc.empty()) {
            draw_text(r, truncate_to_width(r, cmd.desc, metrics::TEXT_UI_SM, FontStyle::Ui, desc_w),
                      desc_x, row.y + (row_h - nat) * 0.5f, metrics::TEXT_UI_SM, tk.text_tertiary,
                      FontStyle::Ui);
        }
        ctx.add_hit(row, HitKind::SlashSelect, static_cast<uint32_t>(i), cmd.name);
    }
    if (has_overflow) {
        const size_t below = total > first + rows ? total - (first + rows) : 0;
        const std::string hint = below > 0
                                     ? "\xE2\x86\x91/\xE2\x86\x93  " + std::to_string(below) + " more"
                                     : "\xE2\x86\x91/\xE2\x86\x93  " + std::to_string(first) + " above";
        const float fy = pop.y + 4.f + static_cast<float>(rows) * row_h;
        draw_text(r, hint, pop.x + 12.f,
                  fy + (footer_h - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui)) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
    }
    r.pop_clip();
}

void render_plus_menu(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    const Theme& tk = r.theme();
    const float appear = appear_progress(r, ctx.plus_appear, kAppearPlus, 32.f);
    const FadeSlide layer(r, appear, 0.f, 2.f);
    if (const auto& branches = ctx.composer.branch_menu; !branches.empty()) {
        const float h = 2.f * kPlusMenuPad + static_cast<float>(branches.size()) * kPlusMenuRowH;
        const Rect anchor = ctx.project_context_rect;
        const Rect pop{anchor.x, std::max(bounds.y + 8.f, anchor.y - 8.f - h), kPlusMenuW, h};
        ctx.plus_menu_rect = pop;
        r.push_popover(pop, 12.f, 14.f);
        const std::string current = current_branch_chip_text(ctx.state);
        float ry = pop.y + kPlusMenuPad;
        for (const std::string& name : branches) {
            const Rect row{pop.x + 5.f, ry, kPlusMenuW - 10.f, kPlusMenuRowH};
            const bool on = name == current;
            if (on) r.push_quad(row, tk.list_active, 7.f);
            r.draw_icon(IconId::GitBranch, {row.x + 8.f, row.y + 8.5f, 13.f, 13.f},
                        on ? tk.accent : tk.text_secondary);
            r.push_clipped_text(truncate_to_width(r, name, metrics::TEXT_UI_SM, FontStyle::Ui, row.w - 54.f),
                                {row.x + 28.f, row.y, row.w - 50.f, row.h}, metrics::TEXT_UI_SM,
                                on ? tk.foreground : tk.text_secondary, FontStyle::Ui, true);
            if (on) r.draw_icon(IconId::Check, {row.right() - 20.f, row.y + 9.f, 12.f, 12.f}, tk.accent);
            ctx.add_hit(row, HitKind::BranchSelect, 0, name);
            ry += kPlusMenuRowH;
        }
        return;
    }
    struct PlusMenuItem {
        IconId icon;
        const char* label;
        const char* desc;
        HitKind kind;
        bool checked;
        bool submenu;
    };
    const AppState& st = ctx.state;
    const float menu_w = ctx.composer.window_submenu_open
                             ? 290.f
                             : std::min(420.f, std::max(280.f, bounds.w - 24.f));
    const Rect anchor = ctx.plus_btn_rect.empty() ? ctx.composer_rect : ctx.plus_btn_rect;

    if (ctx.composer.window_submenu_open) {
        const auto& wins = ctx.composer.window_menu_items;
        const size_t row_count = std::max<size_t>(1, wins.size()) + 1;
        const float h = 2.f * kPlusMenuPad + 22.f + static_cast<float>(row_count) * kPlusMenuRowH;
        float x = clampf(anchor.x, bounds.x + 8.f, std::max(bounds.x + 8.f, bounds.right() - menu_w - 8.f));
        float y = std::max(bounds.y + 8.f, anchor.y - 8.f - h);
        Rect pop{x, y, menu_w, h};
        ctx.plus_menu_rect = pop;
        r.push_popover(pop, 12.f, 14.f);
        draw_text(r, tr(st, "Attach window", "ウィンドウを添付"), pop.x + 12.f, pop.y + 7.f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::UiSemiBold);
        float ry = pop.y + kPlusMenuPad + 22.f;
        Rect back_row{pop.x + 5.f, ry, menu_w - 10.f, kPlusMenuRowH};
        r.draw_icon(IconId::ChevronLeft, {back_row.x + 8.f, back_row.y + 8.5f, 13.f, 13.f}, tk.text_secondary);
        draw_text(r, tr(st, "Back", "戻る"), back_row.x + 28.f,
                  back_row.y + (back_row.h - nat_line_h(r, metrics::TEXT_UI_SM)) * 0.5f,
                  metrics::TEXT_UI_SM, tk.text_secondary);
        ctx.add_hit(back_row, HitKind::PlusMenuAttachWindow, 1);
        ry += kPlusMenuRowH;
        if (wins.empty()) {
            draw_text(r, tr(st, "No capturable windows", "添付できるウィンドウがありません"),
                      pop.x + 14.f, ry + 7.f, metrics::TEXT_UI_XS, tk.text_tertiary);
        } else {
            for (const auto& winfo : wins) {
                Rect row{pop.x + 5.f, ry, menu_w - 10.f, kPlusMenuRowH};
                std::string label = winfo.owner;
                if (!winfo.title.empty()) {
                    if (!label.empty()) label += " — ";
                    label += winfo.title;
                }
                r.draw_icon(IconId::Window, {row.x + 8.f, row.y + 8.5f, 13.f, 13.f}, tk.text_secondary);
                r.push_clipped_text(truncate_to_width(r, label, metrics::TEXT_UI_SM, FontStyle::Ui, row.w - 38.f),
                                    {row.x + 28.f, row.y, row.w - 34.f, row.h}, metrics::TEXT_UI_SM,
                                    tk.foreground, FontStyle::Ui, true);
                ctx.add_hit(row, HitKind::PlusMenuWindowSelect, winfo.window_id, label);
                ry += kPlusMenuRowH;
            }
        }
        return;
    }

    const PermissionMode mode = current_mode(ctx);
    bool goal_on = ctx.composer.pending_goal_mode;
    if (!goal_on && st.route == RouteKind::Thread) {
        for (const auto& m : st.sessions) {
            if (m.id == st.active_session_id && m.goal && !m.goal->paused) {
                goal_on = true;
                break;
            }
        }
    }
    const PlusMenuItem items[] = {
        {IconId::File, tr(st, "Files and folders", "ファイルとフォルダ"),
         tr(st, "Attach images or mention workspace files", "画像添付またはファイルを@参照"),
         HitKind::PlusMenuFiles, false, false},
        {IconId::Window, tr(st, "Attach window", "ウィンドウを添付"),
         tr(st, "Capture a screenshot of another app window", "他のウィンドウをスクリーンショット添付"),
         HitKind::PlusMenuAttachWindow, false, true},
        {IconId::Sparkles, tr(st, "Goal", "ゴールモード"),
         tr(st, "Keep iterating until criteria are met", "条件達成まで自律的に反復実行"),
         HitKind::PlusMenuGoal, goal_on, false},
        {IconId::Layout, tr(st, "Plan mode", "プランモード"),
         tr(st, "Read-only exploration with a plan first", "読み取り専用で計画を先に作成"),
         HitKind::PlusMenuPlan, mode == PermissionMode::Plan, false},
        {IconId::Bug, tr(st, "Debug mode", "デバッグモード"),
         tr(st, "Inject diagnostic logging and root-cause checks", "原因特定と診断チェックを優先"),
         HitKind::PlusMenuDebug, ctx.composer.pending_debug_mode, false},
        {IconId::Zap, tr(st, "Fast mode", "高速モード"),
         tr(st, "Use low effort for quick turnarounds", "低推論レベルで高速に応答"),
         HitKind::PlusMenuFast, ctx.composer.pending_fast_mode, false},
    };
    constexpr size_t kItemCount = sizeof(items) / sizeof(items[0]);
    const float row_h = 34.f;
    const float h = 2.f * kPlusMenuPad + static_cast<float>(kItemCount) * row_h;
    float x = clampf(anchor.x, bounds.x + 8.f, std::max(bounds.x + 8.f, bounds.right() - menu_w - 8.f));
    float y = anchor.y - 8.f - h;
    if (y < bounds.y + 8.f) y = bounds.y + 8.f;
    Rect pop{x, y, menu_w, h};
    ctx.plus_menu_rect = pop;

    r.push_popover(pop, 12.f, 14.f);
    float ry = pop.y + kPlusMenuPad;
    for (size_t i = 0; i < kItemCount; ++i, ry += row_h) {
        const auto& it = items[i];
        Rect row{pop.x + 6.f, ry + 1.f, menu_w - 12.f, row_h - 2.f};
        const float rcy = row.y + row.h * 0.5f;
        const float pht = r.animate_value(0x91050000ull + i, row.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
        if (it.checked) r.push_quad(row, tk.list_active, 8.f);
        else if (pht > 0.01f) r.push_quad(row, tk.list_hover.mul_alpha(pht), 8.f);
        r.draw_icon(it.icon, Rect{row.x + 10.f, rcy - 7.f, 14.f, 14.f},
                    it.checked ? tk.accent : tk.text_secondary);
        const float label_x = row.x + 32.f;
        const float label_y = rcy - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium) * 0.5f;
        draw_text(r, it.label, label_x, label_y, metrics::TEXT_UI_SM,
                  tk.foreground, FontStyle::UiMedium);
        const float label_w = text_width(r, it.label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
        const float right_pad = (it.checked || it.submenu) ? 26.f : 12.f;
        const float desc_x = label_x + label_w + 8.f;
        const float desc_w = row.right() - right_pad - desc_x;
        if (desc_w > 24.f) {
            r.push_clipped_text(truncate_to_width(r, it.desc, metrics::TEXT_UI_XS, FontStyle::Ui, desc_w),
                                Rect{desc_x, row.y, desc_w, row.h},
                                metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui, true);
        }
        if (it.checked) {
            r.draw_icon(IconId::Check, Rect{row.right() - 22.f, rcy - 6.f, 12.f, 12.f}, tk.accent);
        } else if (it.submenu) {
            r.draw_icon(IconId::ChevronRightSm, Rect{row.right() - 18.f, rcy - 5.f, 10.f, 10.f},
                        tk.text_tertiary);
        }
        ctx.add_hit(row, it.kind);
    }
}

void render_goal_bar(IRenderer& r, ChatCtx& ctx) {
    const Rect bar = ctx.goal_bar_rect;
    if (bar.empty()) return;
    const Theme& tk = r.theme();
    const ComposerState& c = ctx.composer;
    const float cy = bar.y + bar.h * 0.5f;
    const float sz = metrics::TEXT_UI_SM;

    if (c.pending_goal_mode) {
        r.push_quad(bar, Color::mix(tk.card_bg, tk.accent, 0.08f), 10.f, 1.f,
                    Color::mix(tk.border, tk.accent, 0.40f));
        r.draw_icon(IconId::Sparkles, Rect{bar.x + 10.f, cy - 6.5f, 13.f, 13.f}, tk.accent);
        const std::string msg = tr(ctx.state,
                                   "Goal mode \u00b7 next message runs autonomously until met",
                                   "ゴールモード \u00b7 条件達成まで自律実行");
        const Rect close_rc{bar.right() - 28.f, cy - 11.f, 22.f, 22.f};
        draw_text(r, truncate_to_width(r, msg, sz, FontStyle::UiMedium, close_rc.x - (bar.x + 30.f)),
                  bar.x + 29.f, cy - nat_line_h(r, sz, FontStyle::UiMedium) * 0.5f, sz,
                  tk.foreground, FontStyle::UiMedium);
        r.draw_icon(IconId::Close, close_rc.inset(5.f), tk.text_tertiary);
        ctx.add_hit(close_rc, HitKind::GoalClear);
        return;
    }

    std::optional<GoalState> goal;
    for (const auto& m : ctx.state.sessions) {
        if (m.id == ctx.state.active_session_id) {
            goal = m.goal;
            break;
        }
    }
    if (!goal) return;

    auto rt = ctx.state.active_runtime();
    const bool armed = rt && rt->agent && rt->agent->goal_armed();
    const uint32_t count = (rt && rt->agent) ? rt->agent->goal_continuation_count() : 0;
    const bool paused = goal->paused;
    const bool active_loop = !paused && armed;
    const Color accent_col = active_loop ? tk.accent : (paused ? tk.text_tertiary : tk.warning);
    const std::string status_label =
        active_loop ? (count > 0 ? "Goal " + std::to_string(count) + "/" +
                                       std::to_string(AgentSession::kGoalContinuationCap)
                                 : "Goal")
                    : (paused ? "Goal \u00b7 paused" : "Goal \u00b7 waiting");

    r.push_quad(bar, Color::mix(tk.card_bg, accent_col, 0.06f), 10.f, 1.f,
                Color::mix(tk.border, accent_col, 0.35f));

    // Right-side action pills: [Pause|Resume] [Clear]
    const float pill_h = 22.f;
    const char* clear_lbl = tr(ctx.state, "Clear", "解除");
    const float clear_w = text_width(r, clear_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 14.f;
    const Rect clear_rc{bar.right() - 8.f - clear_w, cy - pill_h * 0.5f, clear_w, pill_h};
    const char* toggle_lbl = active_loop ? tr(ctx.state, "Pause", "一時停止")
                                         : tr(ctx.state, "Resume", "再開");
    const float toggle_w =
        text_width(r, toggle_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 14.f;
    const Rect toggle_rc{clear_rc.x - 6.f - toggle_w, cy - pill_h * 0.5f, toggle_w, pill_h};

    auto draw_goal_pill = [&](Rect rc, const char* lbl, HitKind kind, Color fg) {
        r.push_quad(rc, tk.btn_secondary_bg, 6.f);
        const float tw = text_width(r, lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium);
        draw_text(r, lbl, rc.x + (rc.w - tw) * 0.5f,
                  rc.y + (rc.h - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::UiMedium)) * 0.5f,
                  metrics::TEXT_UI_XS, fg, FontStyle::UiMedium);
        ctx.add_hit(rc, kind);
    };
    draw_goal_pill(toggle_rc, toggle_lbl, active_loop ? HitKind::GoalPause : HitKind::GoalResume,
                   tk.foreground);
    draw_goal_pill(clear_rc, clear_lbl, HitKind::GoalClear, tk.text_secondary);

    float gx = bar.x + 10.f;
    r.push_quad(Rect{gx, cy - 3.5f, 7.f, 7.f}, accent_col, 3.5f);
    gx += 13.f;
    draw_text(r, status_label, gx, cy - nat_line_h(r, sz, FontStyle::UiSemiBold) * 0.5f, sz,
              accent_col, FontStyle::UiSemiBold);
    gx += text_width(r, status_label, sz, FontStyle::UiSemiBold) + 10.f;
    const float avail = toggle_rc.x - 10.f - gx;
    if (avail > 20.f && !goal->criteria.empty()) {
        draw_text(r, truncate_to_width(r, goal->criteria, sz, FontStyle::Ui, avail), gx,
                  cy - nat_line_h(r, sz, FontStyle::Ui) * 0.5f, sz, tk.text_secondary,
                  FontStyle::Ui);
    }
}

// ---------------------------------------------------------------------------
// Slash command execution
// ---------------------------------------------------------------------------

void run_compact(ChatCtx& ctx) {
    AppState& st = ctx.state;
    auto rt = st.active_runtime();
    if (!rt || !rt->agent) {
        st.push_toast("Nothing to compact", "", true);
        return;
    }
    if (rt->running) {
        st.push_toast("Wait for the turn to finish", "", true);
        return;
    }
    if (st.is_ephemeral_draft(rt->session_id) || rt->agent->is_ephemeral()) {
        // UI-dispatched /compact must honor the same no-hydration/no-provider
        // rule as the core command path.
        st.push_toast("Nothing to compact", "Send the first message before compacting", false);
        return;
    }
    static std::atomic<bool> s_compacting{false};
    if (s_compacting.exchange(true)) {
        st.push_toast("Compaction already in progress");
        return;
    }
    if (const std::string backend = rt->agent->meta().backend; backend != "native") {
        st.push_toast("Nothing to compact here", Config::harness_display_name(backend) + " manages its own context", false);
        return;
    }
    const std::string session_id = rt->session_id;
    const Config cfg_copy = st.cfg;
    auto store = st.store;
    auto agent = rt->agent;
    st.push_toast("Compacting context...");
    // Run LLM summarization off the UI thread so the macOS runloop never freezes.
    std::thread([agent, store, cfg_copy, session_id]() {
        struct Guard {
            ~Guard() { s_compacting.store(false); }
        } guard;
        agent->wait_idle();
        std::vector<Message> msgs = agent->messages();
        if (msgs.size() < 2) {
            Event ev;
            ev.kind = Event::Kind::Notify;
            ev.text = "Nothing to compact";
            agent->events().push(std::move(ev));
            return;
        }
        const std::string model = agent->meta().model;
        auto prov = ProviderRegistry::create_provider(cfg_copy, model);
        if (!prov.ok) {
            Event ev;
            ev.kind = Event::Kind::Error;
            ev.text = "Compact failed: " + prov.err;
            agent->events().push(std::move(ev));
            return;
        }
        auto out = ContextCompactor::compact(prov.value().get(), model, msgs, cfg_copy.compaction_method);
        if (!out.ok) {
            Event ev;
            ev.kind = Event::Kind::Error;
            ev.text = "Compact failed: " + out.err;
            agent->events().push(std::move(ev));
            return;
        }
        auto saved = store->rewrite_messages(session_id, out.value());
        Event ev;
        if (!saved.ok) {
            ev.kind = Event::Kind::Error;
            ev.text = "Compact failed: " + saved.err;
        } else {
            ev.kind = Event::Kind::Notify;
            ev.text = "Context compacted (" + std::to_string(out.value().size()) + " messages kept)";
        }
        agent->events().push(std::move(ev));
    }).detach();
}

// ---------------------------------------------------------------------------
// Attached-image chips (rendered inside the inner card, above the bottom row)
// ---------------------------------------------------------------------------

void render_image_chips(IRenderer& r, ChatCtx& ctx) {
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    const Rect card = ctx.composer_rect;
    const float max_x = card.x + card.w - kInnerPadX;
    const float y = c.chips_y;
    const float size = metrics::TEXT_UI_SM;
    const float nat = nat_line_h(r, size, FontStyle::UiMedium);
    float x = c.text_x;

    for (size_t i = 0; i < c.images.size(); ++i) {
        const ImageAttachment& img = c.images[i];
        const std::string raw_name = img.name.empty() ? std::string("image") : img.name;
        const std::string more = "+" + std::to_string(c.images.size() - i);
        const float more_w = text_width(r, more, size, FontStyle::UiMedium) + 16.f;
        const bool has_more = (i + 1 < c.images.size());
        const float pill_h = 28.f;
        const float pill_y = y + (kImageChipH - pill_h) * 0.5f;

        if (x + kImageThumbSize > max_x ||
            (has_more && x + kImageThumbSize + kImageThumbGap + more_w > max_x)) {
            if (x + more_w <= max_x) {
                Rect chip{x, pill_y, more_w, pill_h};
                r.push_quad(chip, tk.card_bg, pill_h * 0.5f, 1.f, tk.border_light);
                draw_text(r, more, x + 8.f, pill_y + (pill_h - nat) * 0.5f, size,
                          tk.text_secondary, FontStyle::UiMedium);
            }
            return;
        }

        const uint64_t key = image_content_key(img.data_base64);
        const Rect thumb{x, y, kImageThumbSize, kImageThumbSize};
        ImageMetrics metrics{};
        if (r.draw_image(key, img.data_base64, thumb, kImageThumbRadius, true, 256, &metrics)) {
            const Rect rm{thumb.right() - 19.f, thumb.y + 3.f, 16.f, 16.f};
            const Rect rm_hit{rm.x - 2.f, rm.y - 2.f, rm.w + 4.f, rm.h + 4.f};
            const bool rm_hov = rm_hit.contains(ctx.mouse);
            const bool thumb_hov = thumb.contains(ctx.mouse) && !rm_hov;

            r.push_quad(thumb, Color{}, kImageThumbRadius, 1.f,
                        thumb_hov ? tk.border_focus : tk.border_light);
            ctx.add_hit(thumb, HitKind::ComposerImagePreview, static_cast<uint32_t>(i));

            r.push_quad(rm, Color::rgba(0.08f, 0.08f, 0.10f, rm_hov ? 0.92f : 0.72f),
                        rm.h * 0.5f, 1.f, Color::rgba(1.f, 1.f, 1.f, 0.22f));
            r.draw_icon(IconId::Close,
                        Rect{rm.x + 4.f, rm.y + 4.f, 8.f, 8.f},
                        Color::rgba(1.f, 1.f, 1.f, 0.95f));
            ctx.add_hit(rm_hit, HitKind::ComposerImageRemove, static_cast<uint32_t>(i));

            if (thumb_hov) {
                ctx.hovered_image_rect = thumb;
                ctx.hovered_image_tooltip = raw_name;
                if (metrics.width > 0 && metrics.height > 0) {
                    ctx.hovered_image_tooltip +=
                        " \u00b7 " + std::to_string(metrics.width) + "\u00d7" + std::to_string(metrics.height);
                }
            }
            x += kImageThumbSize + kImageThumbGap;
            continue;
        }

        // Fallback pill when the image cannot be decoded or the renderer lacks image support.
        std::string label = truncate_to_width(r, raw_name, size, FontStyle::UiMedium, 132.f);
        const float label_w = text_width(r, label, size, FontStyle::UiMedium);
        const float chip_w = 8.f + 13.f + 6.f + label_w + 8.f + 11.f + 7.f;
        if (x + chip_w > max_x) {
            if (x + more_w <= max_x) {
                Rect chip{x, pill_y, more_w, pill_h};
                r.push_quad(chip, tk.card_bg, pill_h * 0.5f, 1.f, tk.border_light);
                draw_text(r, more, x + 8.f, pill_y + (pill_h - nat) * 0.5f, size,
                          tk.text_secondary, FontStyle::UiMedium);
            }
            return;
        }
        Rect chip{x, pill_y, chip_w, pill_h};
        r.push_quad(chip, tk.card_bg, pill_h * 0.5f, 1.f, tk.border_light);
        r.draw_icon(IconId::Image, Rect{x + 8.f, pill_y + (pill_h - 13.f) * 0.5f, 13.f, 13.f},
                    tk.text_secondary);
        draw_text(r, label, x + 8.f + 13.f + 6.f, pill_y + (pill_h - nat) * 0.5f, size,
                  tk.text_secondary, FontStyle::UiMedium);
        ctx.add_hit(chip, HitKind::ComposerImagePreview, static_cast<uint32_t>(i));
        Rect remove{x + chip_w - 7.f - 11.f, pill_y + (pill_h - 11.f) * 0.5f, 11.f, 11.f};
        r.draw_icon(IconId::Close, remove, tk.text_tertiary);
        ctx.add_hit(Rect{remove.x - 4.f, remove.y - 4.f, remove.w + 8.f, remove.h + 8.f},
                    HitKind::ComposerImageRemove, static_cast<uint32_t>(i));
        x += chip_w + 6.f;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Session-state accessors (shared with model_picker.cpp)
// ---------------------------------------------------------------------------

PermissionMode current_mode(const ChatCtx& ctx) {
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().mode;
    return ctx.state.cfg.mode;
}

// A backend picked outside a thread waits for the thread the next prompt creates.
static std::optional<std::pair<std::string, std::string>> pending_backend(const ChatCtx& ctx) {
    if (ctx.state.route == RouteKind::Thread) return std::nullopt;
    const std::string& pending = ctx.model_picker.pending;
    return ctx.state.cfg.backend_spec(pending.empty() ? ctx.state.cfg.thread_model() : pending);
}

std::string current_model_spec(const ChatCtx& ctx) {
    if (auto p = pending_backend(ctx)) return p->second.empty() ? p->first : p->second;
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().model;
    return ctx.state.cfg.model;
}

std::string current_backend(const ChatCtx& ctx) {
    if (auto p = pending_backend(ctx)) return p->first;
    auto rt = ctx.state.active_runtime();
    if (rt && rt->agent) return rt->agent->meta().backend;
    return ctx.state.active_backend.empty() ? "native" : ctx.state.active_backend;
}

bool orchestrating(const ChatCtx& ctx) {
    return ctx.state.cfg.orchestration && ctx.state.cfg.can_orchestrate(current_backend(ctx));
}

std::optional<std::string> current_effort(const ChatCtx& ctx) {
    if (!pending_backend(ctx)) {
        // A live thread shows the effort its next turn really uses.
        if (auto rt = ctx.state.active_runtime(); rt && rt->agent) return rt->agent->effective_effort();
    }
    std::string active_h = current_backend(ctx);
    if (active_h.empty() || active_h == "native") {
        std::string prov = model_provider(current_model_spec(ctx));
        if (!prov.empty()) active_h = prov;
    }
    return ctx.state.cfg.effective_effort(active_h);
}

// ---------------------------------------------------------------------------
// Layout: measures the bottom block and fills the composer cache
// ---------------------------------------------------------------------------

void layout_composer(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ComposerState& c = ctx.composer;
    ctx.minimal_draft_chrome = ctx.state.uses_minimal_draft_chrome();
    auto rt = ctx.state.active_runtime();

    // Tray width: centered, max 760px, minimum 24px side margins.
    float tray_w = std::min(kComposerMaxW, bounds.w - 2.f * kMinSideMargin);
    if (tray_w < 240.f) tray_w = std::max(140.f, bounds.w - 16.f);
    const float tray_x = bounds.x + (bounds.w - tray_w) * 0.5f;

    // Inner surface width = tray width minus tray padding on both sides.
    const float inner_w = tray_w - 2.f * kTrayPad;
    const float inner_x = tray_x + kTrayPad;

    const WorkLogEntry* plan = rt ? latest_plan_entry(*rt) : nullptr;
    ctx.has_plan = plan != nullptr;
    const float lead_w = kLeadW + (ctx.has_plan ? kPanelsW : 0.f);

    // Text layout cache (also used by handle_event, which has no renderer).
    const float new_text_w = std::max(40.f, inner_w - 2.f * kInnerPadX - lead_w - kTrailW);
    const float new_line_h = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui) + 4.f;
    static std::string s_last_layout_text;
    static std::string s_last_layout_marked;
    static size_t s_last_layout_cursor = 0;
    static float s_last_layout_w = -1.f;
    static float s_last_layout_lh = -1.f;
    const std::string cur_marked = c.ime_active ? c.marked : std::string{};
    const bool layout_dirty = (c.text != s_last_layout_text) ||
                              (cur_marked != s_last_layout_marked) ||
                              (c.ime_active && c.cursor != s_last_layout_cursor) ||
                              (std::fabs(new_text_w - s_last_layout_w) > 0.5f) ||
                              (std::fabs(new_line_h - s_last_layout_lh) > 0.5f) ||
                              c.visual_lines.empty();
    c.text_w = new_text_w;
    c.line_h = new_line_h;
    size_t caret_line = 0;
    if (layout_dirty) {
        s_last_layout_text = c.text;
        s_last_layout_marked = cur_marked;
        s_last_layout_cursor = c.cursor;
        s_last_layout_w = new_text_w;
        s_last_layout_lh = new_line_h;
        c.visual_lines.clear();
        c.line_cp_off.clear();
        c.line_cp_x.clear();
        wrap_text_block(r, c.text, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                        c.visual_lines);
        if (!cur_marked.empty()) {
            std::string disp;
            disp.reserve(c.text.size() + cur_marked.size());
            const size_t split = std::min(c.cursor, c.text.size());
            disp.append(c.text, 0, split);
            disp.append(cur_marked);
            const size_t marked_end = disp.size();
            disp.append(c.text, split, std::string::npos);
            std::vector<LineGeom> disp_lines;
            wrap_text_block(r, disp, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                            disp_lines);
            c.content_h = disp_lines.empty() ? c.line_h : disp_lines.back().y + c.line_h;
            for (size_t i = 0; i < disp_lines.size(); ++i) {
                const LineGeom& ln = disp_lines[i];
                if (marked_end >= ln.start && marked_end < ln.end) {
                    caret_line = i;
                    break;
                }
                if (marked_end >= ln.start) caret_line = i;
            }
        } else {
            c.content_h = c.visual_lines.empty() ? c.line_h : c.visual_lines.back().y + c.line_h;
            caret_line = line_index_for_offset(c, c.cursor);
        }
        c.view_h = std::min(c.content_h, kMaxVisualLines * c.line_h);
        if (c.view_h < c.line_h) c.view_h = c.line_h;

        // Codepoint boundary x tables for vertical navigation and click positioning.
        size_t cp_budget = 4000;
        for (size_t li = 0; li < c.visual_lines.size() && cp_budget > 0; ++li) {
            const LineGeom& ln = c.visual_lines[li];
            std::vector<size_t> offs;
            std::vector<float> xs;
            offs.push_back(ln.start);
            xs.push_back(0.f);
            float x = 0.f;
            size_t i = ln.start;
            while (i < ln.end && cp_budget > 0) {
                size_t nx = utf8_next(c.text, i);
                if (nx > ln.end) nx = ln.end;
                x += text_width(r, std::string_view(c.text.data() + i, nx - i), metrics::TEXT_CHAT,
                                FontStyle::Ui);
                i = nx;
                offs.push_back(i);
                xs.push_back(x);
                --cp_budget;
            }
            c.line_cp_off.push_back(std::move(offs));
            c.line_cp_x.push_back(std::move(xs));
        }
    } else if (!cur_marked.empty()) {
        std::string disp;
        disp.reserve(c.text.size() + cur_marked.size());
        const size_t split = std::min(c.cursor, c.text.size());
        disp.append(c.text, 0, split);
        disp.append(cur_marked);
        const size_t marked_end = disp.size();
        disp.append(c.text, split, std::string::npos);
        std::vector<LineGeom> disp_lines;
        wrap_text_block(r, disp, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                        disp_lines);
        for (size_t i = 0; i < disp_lines.size(); ++i) {
            const LineGeom& ln = disp_lines[i];
            if (marked_end >= ln.start && marked_end < ln.end) {
                caret_line = i;
                break;
            }
            if (marked_end >= ln.start) caret_line = i;
        }
    } else {
        caret_line = line_index_for_offset(c, c.cursor);
    }

    // Keep the caret visible when the draft overflows the max height.
    const float caret_top = static_cast<float>(caret_line) * c.line_h;
    const float max_scroll = std::max(0.f, c.content_h - c.view_h);
    c.scroll = clampf(c.scroll, 0.f, max_scroll);
    if (caret_top < c.scroll) c.scroll = caret_top;
    else if (caret_top + c.line_h > c.scroll + c.view_h) c.scroll = caret_top + c.line_h - c.view_h;
    c.scroll = clampf(c.scroll, 0.f, max_scroll);

    // Attached-image chips row sits between the text area and the bottom row.
    c.chips_h = c.images.empty() ? 0.f : kImageChipH;
    const float chips_block = c.chips_h > 0.f ? kImageChipGap + c.chips_h : 0.f;

    // Inner composer surface height: pad + max(text, button row) + chips + pad.
    const float row_block = std::max(c.view_h, kBottomRowH);
    const float inner_h = kInnerPadY + row_block + chips_block + kInnerPadY;

    // Minimal drafts gain a Synara computer/project/branch row above the
    // input. The tray grows upward; the input/control geometry stays exactly
    // where it was, so existing hit-testing and AX bottom-row math remain valid.
    const bool show_project_context = ctx.minimal_draft_chrome ||
                                      ctx.state.route == RouteKind::Home;
    const float context_block = show_project_context
                                    ? kProjectContextH + kProjectContextGap
                                    : 0.f;
    const float tray_h = kTrayPad + context_block + inner_h + kControlH + kTrayPad;

    // Keep the existing horizontally centered, bottom-anchored tray on the
    // minimal draft landing too. Local commands and independent picker trays
    // compose with this geometry; neither is a promotion signal.
    const float tray_y = bounds.y + bounds.h - kBottomMargin - tray_h;
    ctx.tray_rect = Rect{tray_x, tray_y, tray_w, tray_h};
    ctx.project_context_rect = show_project_context
                                   ? Rect{inner_x, tray_y + kTrayPad, inner_w, kProjectContextH}
                                   : Rect{};

    // Inner surface sits below the optional context row (after tray padding).
    Rect inner{inner_x, tray_y + kTrayPad + context_block, inner_w, inner_h};
    ctx.composer_rect = inner;
    c.text_x = inner.x + kInnerPadX + lead_w;
    c.text_y = inner.y + kInnerPadY + (row_block - c.view_h) * 0.5f;
    c.chips_y = inner.y + kInnerPadY + row_block + kImageChipGap;

    // Control bar sits below the inner surface, inside the tray.
    Rect control{inner_x, inner.y + inner_h, inner_w, kControlH};
    ctx.control_rect = control;

    // Goal bar docks directly above the tray when Goal mode is armed for the
    // next send or the active persisted thread carries a GoalState.
    ctx.goal_bar_rect = Rect{};
    ctx.composer_block_top = tray_y;
    bool show_goal_bar = c.pending_goal_mode;
    if (!show_goal_bar && ctx.state.route == RouteKind::Thread &&
        !ctx.state.active_session_id.empty() &&
        !ctx.state.is_ephemeral_draft(ctx.state.active_session_id)) {
        for (const auto& m : ctx.state.sessions) {
            if (m.id == ctx.state.active_session_id && m.goal.has_value()) {
                show_goal_bar = true;
                break;
            }
        }
    }
    if (show_goal_bar) {
        ctx.goal_bar_rect = Rect{tray_x, ctx.composer_block_top - kGap - kGoalBarH, tray_w, kGoalBarH};
        ctx.composer_block_top = ctx.goal_bar_rect.y;
    }

    // Edit-message bar docks above the goal bar / tray while editing an earlier user turn.
    if (ctx.editing_user_turn != std::string::npos) {
        constexpr float kEditBarH = 28.f;
        ctx.edit_bar_rect = Rect{tray_x, ctx.composer_block_top - kGap - kEditBarH, tray_w, kEditBarH};
        ctx.composer_block_top = ctx.edit_bar_rect.y;
    } else {
        ctx.edit_bar_rect = Rect{};
    }

    // Question card (ask_user) docks above the goal bar / tray.
    if (rt && rt->pending_question.has_value()) {
        const float qh = measure_question_card_h(r, *rt->pending_question, tray_w);
        ctx.question_rect = Rect{tray_x, ctx.composer_block_top - kGap - qh, tray_w, qh};
        ctx.composer_block_top = ctx.question_rect.y;
    } else {
        ctx.question_rect = Rect{};
    }

    // Permission banner docks above the question card / goal bar / tray.
    if (rt && rt->pending_permission.has_value()) {
        Rect banner{tray_x, ctx.composer_block_top - kGap - kBannerH, tray_w, kBannerH};
        ctx.banner_rect = banner;
        ctx.composer_block_top = banner.y;
    } else {
        ctx.banner_rect = Rect{};
    }

    // Queued follow-up strip: poll the live queue every frame (all queue
    // mutations happen on the UI thread) and dock the strip above the
    // permission banner, or directly above the tray when no banner shows.
    ctx.queued_preview.clear();
    ctx.queued_strip_rect = Rect{};
    if (rt && rt->agent && ctx.state.route == RouteKind::Thread) {
        ctx.queued_preview = rt->agent->queued_turns();
    }
    if (!ctx.queued_preview.empty()) {
        const size_t total = ctx.queued_preview.size();
        const size_t rows = std::min(total, kQueuedMaxRows);
        float strip_h = kQueuedPadY + kQueuedHeaderH + kQueuedHeaderGap + kQueuedPadY +
                        static_cast<float>(rows) * kQueuedRowH;
        if (rows > 1) strip_h += static_cast<float>(rows - 1) * kQueuedRowGap;
        if (total > rows) strip_h += kQueuedMoreH;
        Rect strip{tray_x, ctx.composer_block_top - kGap - strip_h, tray_w, strip_h};
        ctx.queued_strip_rect = strip;
        ctx.composer_block_top = strip.y;
    }

    // Synara "⟳ 0/3 tasks" chip while the agent works through a plan.
    ctx.tasks_chip_rect = Rect{};
    if (plan && rt->running && !status_pane_open(ctx.state)) {
        const std::vector<PlanStep> steps = plan_steps(*plan);
        size_t done = 0;
        for (const PlanStep& s : steps) done += s.state == PlanStep::State::Done ? 1 : 0;
        if (done < steps.size()) {
            ctx.tasks_chip_label = std::to_string(done) + "/" + std::to_string(steps.size()) + tr(ctx.state, " tasks", " 完了");
            const float w = 10.f + 12.f + 7.f + text_width(r, ctx.tasks_chip_label, metrics::TEXT_UI_SM, FontStyle::Ui) + 12.f;
            ctx.tasks_chip_rect = Rect{tray_x + 2.f, ctx.composer_block_top - kGap - kTasksChipH, w, kTasksChipH};
            ctx.composer_block_top = ctx.tasks_chip_rect.y;
        }
    }
}

// ---------------------------------------------------------------------------
// Render: queued follow-up strip (per-message Steer/Edit/Delete)
// ---------------------------------------------------------------------------

namespace {

// Collapses whitespace runs to single spaces and trims (synara's
// split_whitespace().join(" ") preview treatment).
std::string collapse_ws(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool pending_space = false;
    for (const char ch : s) {
        if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') {
            pending_space = !out.empty();
        } else {
            if (pending_space) out.push_back(' ');
            pending_space = false;
            out.push_back(ch);
        }
    }
    return out;
}

}  // namespace

void render_queued_strip(IRenderer& r, ChatCtx& ctx) {
    const Rect strip = ctx.queued_strip_rect;
    if (strip.empty() || ctx.queued_preview.empty()) return;
    const Theme& tk = r.theme();
    const ChatTokens ct = ChatTokens::from(tk);

    r.push_quad(strip, ct.composer_tray_bg, metrics::RADIUS_XL, 1.f,
                ct.composer_tray_border);

    const float x = strip.x + kQueuedPadX;
    const float w = strip.w - 2.f * kQueuedPadX;
    float y = strip.y + kQueuedPadY;

    // Header: "Queued (N)".
    const float header_size = metrics::TEXT_UI_XS;
    const std::string header = is_ja(ctx.state)
        ? "キュー (" + std::to_string(ctx.queued_preview.size()) + ")"
        : "Queued (" + std::to_string(ctx.queued_preview.size()) + ")";
    draw_text(r, header, x,
              y + (kQueuedHeaderH - nat_line_h(r, header_size, FontStyle::UiSemiBold)) * 0.5f,
              header_size, tk.text_tertiary, FontStyle::UiSemiBold);

    // Paused queue (stopped turn / app restart, nothing running): t3code's
    // "Resume" affordance — a header button that starts the oldest queued
    // message now, the same action as the Ctrl+Enter shortcut. While a turn
    // is running, the per-row Steer on item 0 plus the shortcut cover
    // "send now", so the button only appears when the queue is paused.
    bool queue_paused = false;
    if (auto art = ctx.state.active_runtime()) queue_paused = art->agent && !art->running;
    if (queue_paused) {
        const char* resume_lbl = tr(ctx.state, "Resume", "再開");
        const float resume_pad_x = 7.f;
        const float resume_w =
            text_width(r, resume_lbl, header_size, FontStyle::UiMedium) + 2.f * resume_pad_x;
        const Rect resume{x + w - resume_w, y + (kQueuedHeaderH - kQueuedBtnH) * 0.5f,
                          resume_w, kQueuedBtnH};
        const float resume_ht = r.animate_value(
            0x51DEAE01ull, ctx.hovered_queue_action == kQueueHoverResume ? 1.f : 0.f, 24.f);
        if (resume_ht > 0.01f) {
            r.push_quad(resume, tk.list_hover.mul_alpha(resume_ht), metrics::RADIUS_SM);
        }
        const float resume_tw = text_width(r, resume_lbl, header_size, FontStyle::UiMedium);
        draw_text(r, resume_lbl, resume.x + (resume.w - resume_tw) * 0.5f,
                  resume.y + (resume.h - nat_line_h(r, header_size, FontStyle::UiMedium)) * 0.5f,
                  header_size, tk.blue, FontStyle::UiMedium);
        // a = 0 (oldest item), payload = its text (stale-frame guard).
        ctx.add_hit(resume, HitKind::QueuedResume, 0, ctx.queued_preview.front());
    }
    y += kQueuedHeaderH + kQueuedHeaderGap;

    const size_t total = ctx.queued_preview.size();
    const size_t rows = std::min(total, kQueuedMaxRows);
    const float btn_size = metrics::TEXT_UI_XS;
    const float btn_pad_x = 7.f;
    const char* steer_lbl = tr(ctx.state, "Steer", "ステア");
    const char* edit_lbl = tr(ctx.state, "Edit", "編集");
    const float steer_w = text_width(r, steer_lbl, btn_size, FontStyle::UiMedium) + 2.f * btn_pad_x;
    const float edit_w = text_width(r, edit_lbl, btn_size, FontStyle::UiMedium) + 2.f * btn_pad_x;
    const float del_w = kQueuedBtnH;  // square icon button
    const float btn_gap = 4.f;
    const float row_pad_x = 8.f;

    for (size_t i = 0; i < rows; ++i) {
        const Rect row{x, y, w, kQueuedRowH};
        r.push_quad(row, ct.composer_inner_bg, metrics::RADIUS_MD);

        // Buttons, right-aligned: [Steer] [Edit] [x].
        const float btn_y = row.y + (kQueuedRowH - kQueuedBtnH) * 0.5f;
        Rect del{row.x + row.w - row_pad_x - del_w, btn_y, del_w, kQueuedBtnH};
        Rect edit{del.x - btn_gap - edit_w, btn_y, edit_w, kQueuedBtnH};
        Rect steer{edit.x - btn_gap - steer_w, btn_y, steer_w, kQueuedBtnH};

        // Preview text, ellipsized to fit left of the Steer button.
        const float text_x = row.x + row_pad_x;
        const float text_w = steer.x - 6.f - text_x;
        const std::string preview = truncate_to_width(
            r, collapse_ws(ctx.queued_preview[i]), metrics::TEXT_UI_SM, FontStyle::Ui, text_w);
        draw_text(r, preview, text_x,
                  row.y + (kQueuedRowH - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui)) * 0.5f,
                  metrics::TEXT_UI_SM, tk.text_secondary, FontStyle::Ui);

        const int base = static_cast<int>(i) * 3;
        auto draw_text_btn = [&](Rect rc, const char* label, Color fg, int action,
                                 HitKind kind) {
            const float ht = r.animate_value(
                0x51DE0000ull + static_cast<uint64_t>(base + action),
                ctx.hovered_queue_action == base + action ? 1.f : 0.f, 24.f);
            if (ht > 0.01f) {
                r.push_quad(rc, tk.list_hover.mul_alpha(ht), metrics::RADIUS_SM);
            }
            const float tw = text_width(r, label, btn_size, FontStyle::UiMedium);
            draw_text(r, label, rc.x + (rc.w - tw) * 0.5f,
                      rc.y + (rc.h - nat_line_h(r, btn_size, FontStyle::UiMedium)) * 0.5f,
                      btn_size, fg, FontStyle::UiMedium);
            ctx.add_hit(rc, kind, static_cast<uint32_t>(i), ctx.queued_preview[i]);
        };
        draw_text_btn(steer, steer_lbl, tk.blue, 0, HitKind::QueuedSteer);
        draw_text_btn(edit, edit_lbl, tk.text_secondary, 1, HitKind::QueuedEdit);
        const float del_ht = r.animate_value(
            0x51DE0000ull + static_cast<uint64_t>(base + 2),
            ctx.hovered_queue_action == base + 2 ? 1.f : 0.f, 24.f);
        if (del_ht > 0.01f) r.push_quad(del, tk.list_hover.mul_alpha(del_ht), metrics::RADIUS_SM);
        r.draw_icon(IconId::Close, del.inset(5.f),
                    Color::mix(tk.text_tertiary, tk.destructive, del_ht));
        ctx.add_hit(del, HitKind::QueuedDelete, static_cast<uint32_t>(i), ctx.queued_preview[i]);

        y += kQueuedRowH + kQueuedRowGap;
    }

    if (total > rows) {
        const std::string more = is_ja(ctx.state)
            ? "他 " + std::to_string(total - rows) + " 件"
            : "+" + std::to_string(total - rows) + " more";
        draw_text(r, more, x + 2.f, y - kQueuedRowGap,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
    }
}

// ---------------------------------------------------------------------------
// Render: permission banner + composer card + control strip
// ---------------------------------------------------------------------------

void render_project_context(IRenderer& r, ChatCtx& ctx) {
    const Rect bounds = ctx.project_context_rect;
    const bool show_project_context = ctx.minimal_draft_chrome ||
                                      ctx.state.route == RouteKind::Home;
    if (bounds.empty() || !show_project_context) return;
    const Theme& tk = r.theme();
    const float chip_h = 26.f;
    const float y = bounds.y + (bounds.h - chip_h) * 0.5f;
    const float cy = y + chip_h * 0.5f;
    const float gap = 6.f;

    // The computer label yields first at narrow widths; the project trigger is
    // always preserved. Right-side Temporary + Worktree controls yield before branch/project.
    const bool narrow = bounds.w < 430.f;
    const char* computer_lbl = tr(ctx.state, "This computer", "このコンピュータ");
    float computer_w = narrow ? 28.f : text_width(r, computer_lbl, metrics::TEXT_UI_XS,
                                                  FontStyle::UiMedium) + 34.f;
    const std::string branch = current_branch_chip_text(ctx.state);
    if (branch.empty()) ctx.composer.draft_use_worktree = false;
    float branch_w = branch.empty() ? 0.f
                                    : std::min(150.f, text_width(r, branch, metrics::TEXT_UI_XS,
                                                                 FontStyle::Ui) + 32.f);
    const bool can_toggle_temp = ctx.state.route == RouteKind::Home ||
                                 ctx.state.is_ephemeral_draft(ctx.state.active_session_id);
    const bool temp_on = ctx.state.is_temporary_draft(ctx.state.active_session_id);
    const char* temp_lbl = tr(ctx.state, "Temporary", "一時チャット");
    float temp_w = can_toggle_temp
                       ? text_width(r, temp_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 28.f
                       : 0.f;
    const char* wt_lbl = tr(ctx.state, "Worktree", "Worktree");
    float wt_w = branch.empty() ? 0.f
                                : text_width(r, wt_lbl, metrics::TEXT_UI_XS,
                                             FontStyle::UiMedium) + 35.f;
    auto project_width = [&]() {
        const float left_gaps = gap * (1.f + (branch_w > 0.f ? 1.f : 0.f));
        const float right_gaps = (temp_w > 0.f && wt_w > 0.f) ? gap : 0.f;
        const float sep = (temp_w > 0.f || wt_w > 0.f) ? 10.f : 0.f;
        return bounds.w - computer_w - branch_w - temp_w - wt_w - left_gaps - right_gaps - sep;
    };
    if (temp_w > 0.f && project_width() < 76.f) temp_w = 0.f;
    if (wt_w > 0.f && project_width() < 76.f) wt_w = 0.f;
    if (branch_w > 0.f && project_width() < 76.f) branch_w = 0.f;
    if (project_width() < 76.f) computer_w = 28.f;
    std::string name = ctx.state.active_cwd.filename().string();
    if (name.empty()) name = ctx.state.active_cwd.string();
    if (name.empty()) name = "workspace";
    const float natural_proj_w = 25.f + text_width(r, name, metrics::TEXT_UI_XS,
                                                   FontStyle::UiMedium) + 22.f;
    const float project_w = std::clamp(natural_proj_w, 40.f, std::max(40.f, project_width()));

    const Rect computer{bounds.x, y, computer_w, chip_h};
    const bool comp_hov = computer.contains(ctx.mouse);
    const bool comp_on = ctx.state.cfg.computer_use;
    const bool comp_paused = comp_on && computer::is_input_paused();
    if (comp_hov) r.push_quad(computer, tk.list_hover, chip_h * 0.5f);
    r.draw_icon(IconId::Terminal,
                {computer.x + 8.f, cy - 6.5f, 13.f, 13.f},
                comp_hov ? tk.foreground : tk.text_secondary);
    if (comp_on) {
        r.push_quad({computer.x + 17.f, cy - 7.f, 5.f, 5.f},
                    comp_paused ? tk.warning : tk.success, 2.5f);
    }
    if (!narrow && computer_w > 40.f) {
        r.push_clipped_text(computer_lbl,
                            {computer.x + 25.f, computer.y, computer.w - 29.f, computer.h},
                            metrics::TEXT_UI_XS,
                            comp_hov ? tk.foreground : tk.text_secondary,
                            FontStyle::UiMedium, true);
    }
    ctx.add_hit(computer, HitKind::OpenComputerScreen);

    const Rect project{computer.right() + gap, y, project_w, chip_h};
    const bool open = project_picker_is_open(ctx.state);
    if (open) {
        r.push_quad(project, tk.list_active, chip_h * 0.5f, 0.5f, tk.border_focus);
    }
    r.draw_icon(IconId::Folder, {project.x + 8.f, cy - 6.5f, 13.f, 13.f},
                open ? tk.foreground : tk.text_secondary);
    const float text_x = project.x + 25.f;
    const float text_w = std::max(0.f, project.right() - 22.f - text_x);
    if (text_w > 4.f) {
        const std::string shown = truncate_to_width(r, name, metrics::TEXT_UI_XS,
                                                    FontStyle::UiMedium, text_w);
        r.push_clipped_text(shown, {text_x, project.y, text_w, project.h},
                            metrics::TEXT_UI_XS, open ? tk.foreground : tk.text_secondary,
                            FontStyle::UiMedium, true);
        // Synara's dotted-underline project heading affordance (tightly under text).
        const float underline_w = std::min(text_w, text_width(r, shown, metrics::TEXT_UI_XS,
                                                              FontStyle::UiMedium));
        const float line_y = project.bottom() - 3.f;
        for (float x = text_x; x < text_x + underline_w - 1.f; x += 5.f) {
            r.push_line({x, line_y}, {std::min(x + 2.f, text_x + underline_w), line_y},
                        0.7f, tk.text_tertiary.with_alpha(0.65f));
        }
    }
    r.draw_icon(IconId::ChevronDown,
                {project.right() - 16.f, cy - 5.f, 10.f, 10.f}, tk.text_tertiary);
    ctx.add_hit(project, HitKind::ProjectButton, 1);

    if (branch_w > 0.f) {
        const Rect branch_chip{project.right() + gap, y, branch_w, chip_h};
        r.draw_icon(IconId::GitBranch,
                    {branch_chip.x + 8.f, cy - 6.5f, 13.f, 13.f}, tk.text_tertiary);
        r.push_clipped_text(
            truncate_to_width(r, branch, metrics::TEXT_UI_XS, FontStyle::Ui,
                              branch_chip.w - 29.f),
            {branch_chip.x + 25.f, branch_chip.y, branch_chip.w - 29.f, branch_chip.h},
            metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::Ui, true);
        ctx.add_hit(branch_chip, HitKind::BranchMenuToggle);
    }

    // Right-aligned Temporary toggle chip + Worktree [ ] checkbox.
    float rx = bounds.right();
    if (wt_w > 0.f) {
        const bool wt_on = ctx.composer.draft_use_worktree && !temp_on;
        const Rect wt_chip{rx - wt_w, y, wt_w, chip_h};
        if (wt_on) {
            r.push_quad(wt_chip, tk.accent.with_alpha(0.14f), chip_h * 0.5f, 1.f, tk.accent);
        }
        const Rect cb{wt_chip.x + 9.f, cy - 6.f, 12.f, 12.f};
        r.push_quad(cb, wt_on ? tk.accent : Color{}, 3.f, 1.f,
                    wt_on ? tk.accent : tk.text_tertiary);
        if (wt_on) {
            r.draw_icon(IconId::Check, cb.inset(1.5f), Color::hex(0xffffff));
        }
        r.push_clipped_text(
            wt_lbl,
            {cb.right() + 6.f, wt_chip.y, wt_chip.right() - (cb.right() + 6.f) - 4.f, wt_chip.h},
            metrics::TEXT_UI_XS, wt_on ? tk.accent : tk.text_secondary,
            FontStyle::UiMedium, true);
        ctx.add_hit(wt_chip, HitKind::DraftWorktreeToggle);
        rx = wt_chip.x - gap;
    }
    if (temp_w > 0.f) {
        const Rect temp_chip{rx - temp_w, y, temp_w, chip_h};
        if (temp_on) {
            r.push_quad(temp_chip, tk.purple.with_alpha(0.16f), chip_h * 0.5f, 1.f, tk.purple);
        }
        r.draw_icon(IconId::MessageSquare,
                    {temp_chip.x + 8.f, cy - 6.f, 12.f, 12.f},
                    temp_on ? tk.purple : tk.text_tertiary);
        r.push_clipped_text(
            temp_lbl,
            {temp_chip.x + 24.f, temp_chip.y, temp_chip.w - 28.f, temp_chip.h},
            metrics::TEXT_UI_XS, temp_on ? tk.purple : tk.text_secondary,
            FontStyle::UiMedium, true);
        ctx.add_hit(temp_chip, HitKind::DraftTemporaryToggle);
    }
}

void render_composer(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ctx.hovered_image_rect = Rect{};
    ctx.hovered_image_tooltip.clear();
    ComposerState& c = ctx.composer;
    const Theme& tk = r.theme();
    const ChatTokens ct = ChatTokens::from(tk);
    auto rt = ctx.state.active_runtime();
    Rect tray = ctx.tray_rect;
    Rect card = ctx.composer_rect;
    if (tray.empty() || card.empty()) return;
    (void)bounds;
    const bool running = rt && rt->running;
    const bool steer_default = ctx.state.cfg.follow_up != "queue";
    const bool question_open =
        !ctx.question_rect.empty() && rt && rt->pending_question.has_value();
    const bool permission_open =
        !ctx.banner_rect.empty() && rt && rt->pending_permission.has_value();
    ctx.question_appear.sync(question_open);
    ctx.permission_appear.sync(permission_open);

    // Display text: IME marked text renders inline at the caret.
    std::string disp_storage;
    std::string_view disp(c.text);
    size_t marked_begin = c.cursor;
    size_t marked_end = c.cursor;
    const bool composing = c.ime_active && !c.marked.empty();
    if (composing) {
        disp_storage.reserve(c.text.size() + c.marked.size());
        disp_storage.append(c.text, 0, c.cursor);
        marked_begin = disp_storage.size();
        disp_storage.append(c.marked);
        marked_end = disp_storage.size();
        disp_storage.append(c.text, c.cursor, std::string::npos);
        disp = disp_storage;
    }

    const bool dark = tk.variant == ThemeVariant::Dark;
    const bool full_access = (current_mode(ctx) == PermissionMode::Full);
    // --- Outer tray: crisp matte shell wrapping inner surface + control bar ---
    const Color tray_border = full_access
                                  ? Color::mix(ct.composer_tray_border, tk.full_access, 0.30f)
                                  : ct.composer_tray_border;
    // One pane of glass over the transcript; the text field has no box of its own.
    const float focus_t = r.animate_value(0xC04905E1ull, c.focused ? 1.f : 0.f, 16.f);
    r.push_glass(tray, ct.composer_inner_bg.with_alpha(tk.popover_glass - (dark ? 0.10f : 0.12f)), 15.f,
                 Color::mix(tray_border, tk.foreground.with_alpha(dark ? 0.20f : 0.17f), focus_t),
                 16.f);
    ctx.add_hit(tray, HitKind::ComposerArea);  // clicks must not reach the transcript below

    // --- Minimal-draft computer / project / branch context row ---
    render_project_context(r, ctx);

    ctx.add_hit(card, HitKind::ComposerArea);  // lowest priority: added first

    // --- Text area ---
    Rect text_area{c.text_x - 2.f, c.text_y, c.text_w + 4.f, c.view_h};
    ctx.add_hit(text_area, HitKind::ComposerArea);
    r.push_clip(text_area);

    std::vector<LineGeom> disp_lines_storage;
    const std::vector<LineGeom>* lines = &c.visual_lines;
    if (composing) {
        wrap_text_block(r, disp, c.text_w, metrics::TEXT_CHAT, FontStyle::Ui, c.line_h, 0.f,
                        disp_lines_storage);
        lines = &disp_lines_storage;
    }
    const float nat = nat_line_h(r, metrics::TEXT_CHAT, FontStyle::Ui);

    // Selection highlight.
    if (c.has_selection && !composing) {
        const auto sel = c.selection();
        for (const LineGeom& ln : *lines) {
            size_t a = std::max(ln.start, sel.first);
            size_t b = std::min(ln.end, sel.second);
            if (a >= b) continue;
            float x0 = c.text_x + text_width(r, disp.substr(ln.start, a - ln.start), metrics::TEXT_CHAT,
                                             FontStyle::Ui);
            float x1 = c.text_x + text_width(r, disp.substr(ln.start, b - ln.start), metrics::TEXT_CHAT,
                                             FontStyle::Ui);
            float sy = c.text_y + ln.y - c.scroll;
            r.push_quad(Rect{x0, sy + 1.f, x1 - x0, ln.h - 2.f}, tk.accent.with_alpha(0.25f), 3.f);
        }
    }

    // Text lines (+ IME marked-text underline).
    for (const LineGeom& ln : *lines) {
        float sy = c.text_y + ln.y - c.scroll;
        if (sy + ln.h < text_area.y || sy > text_area.y + text_area.h) continue;
        draw_text(r, disp.substr(ln.start, ln.end - ln.start), c.text_x, sy + (ln.h - nat) * 0.5f,
                  metrics::TEXT_CHAT, tk.foreground, FontStyle::Ui);
        if (composing) {
            size_t a = std::max(ln.start, marked_begin);
            size_t b = std::min(ln.end, marked_end);
            if (a < b) {
                float x0 = c.text_x + text_width(r, disp.substr(ln.start, a - ln.start),
                                                 metrics::TEXT_CHAT, FontStyle::Ui);
                float x1 = c.text_x + text_width(r, disp.substr(ln.start, b - ln.start),
                                                 metrics::TEXT_CHAT, FontStyle::Ui);
                float uy = sy + ln.h - 3.f;
                r.push_line(Point{x0, uy}, Point{x1, uy}, 1.5f, tk.accent);
            }
        }
    }
    r.pop_clip();

    // Caret + IME candidate-window anchor.
    if (c.focused && !lines->empty()) {
        const size_t caret_off = composing ? marked_end : c.cursor;
        size_t li = 0;
        for (size_t i = 0; i < lines->size(); ++i) {
            const LineGeom& ln = (*lines)[i];
            if (caret_off >= ln.start && caret_off < ln.end) {
                li = i;
                break;
            }
            if (caret_off >= ln.start) li = i;
        }
        const LineGeom& ln = (*lines)[li];
        const float caret_x =
            c.text_x + text_width(r, disp.substr(ln.start, caret_off - ln.start), metrics::TEXT_CHAT,
                                  FontStyle::Ui);
        const float caret_y = c.text_y + ln.y - c.scroll + (ln.h - nat) * 0.5f;
        const float caret_a = composing ? 1.f : caret_blink(r, ctx.anim_t);
        if (caret_y + nat >= text_area.y && caret_y <= text_area.y + text_area.h) {
            r.push_quad(Rect{caret_x, caret_y, 2.f, nat}, tk.foreground.mul_alpha(caret_a), 1.f);
        }
        if (ctx.state.window) {
            // macOS Japanese/Chinese candidate popup follows this rect.
            ctx.state.window->set_ime_rect(Rect{caret_x, caret_y - 2.f, 2.f, c.line_h + 4.f});
        }
    }

    // Where the text sharing the button row ends, so the key hint can stay clear.
    float row_text_right = c.text_x;
    if (!lines->empty()) {
        const LineGeom& last = lines->back();
        row_text_right += text_width(r, disp.substr(last.start, last.end - last.start),
                                     metrics::TEXT_CHAT, FontStyle::Ui);
    }

    // Ghost placeholder (+ Tab pill on a fresh thread).
    if (c.text.empty() && !c.ime_active) {
        // Synara: a started thread asks for follow-ups; a fresh one explains @ and /.
        const bool started = rt && !rt->turns.empty();
        const bool answering_question = rt && rt->pending_question &&
                                        rt->pending_question->allow_custom;
        const char* kPlaceholder =
            answering_question
                ? tr(ctx.state, "Type a custom answer...", "自由に入力して回答...")
                : (running
                       ? (steer_default
                              ? tr(ctx.state, "Steer the running turn...", "実行中のターンをステア...")
                              : tr(ctx.state, "Queue a follow-up...", "フォローアップをキュー..."))
                       : (started ? tr(ctx.state, "Ask for follow-up changes", "追加の変更を依頼...")
                                  : tr(ctx.state, "Do anything in GreenCode", "GreenCode で何でも依頼...")));
        draw_text(r, kPlaceholder, c.text_x, c.text_y + (c.line_h - nat) * 0.5f, metrics::TEXT_CHAT,
                  tk.text_tertiary, FontStyle::Ui);
        row_text_right = c.text_x + text_width(r, kPlaceholder, metrics::TEXT_CHAT, FontStyle::Ui);
    }

    // --- Attached-image chips row (between text area and bottom row) ---
    if (c.chips_h > 0.f) {
        render_image_chips(r, ctx);
    }

    // --- Same row as the text: attach (left), mic + send/stop (right), bottom-aligned ---
    const float row_y = card.y + kInnerPadY + std::max(c.view_h, kBottomRowH) - kBottomRowH;
    Rect attach_btn{card.x + kInnerPadX - 4.f, row_y, kBottomRowH, kBottomRowH};
    ctx.plus_btn_rect = attach_btn;
    const float attach_ht = r.animate_value(0xC0490501ull, attach_btn.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
    r.push_quad(attach_btn,
                ctx.state.plus_menu_open
                    ? tk.list_active
                    : tk.foreground.with_alpha(0.06f + 0.05f * attach_ht),
                kBottomRowH * 0.5f);
    r.draw_icon(IconId::Plus, attach_btn.inset(8.5f),
                ctx.state.plus_menu_open ? tk.foreground
                                         : tk.foreground.with_alpha(0.80f + 0.20f * attach_ht));
    ctx.plus_button_rect = attach_btn;
    ctx.add_hit(attach_btn, HitKind::ComposerAttach);
    if (ctx.has_plan) {
        Rect panels_btn{attach_btn.right() + 2.f, row_y, kBottomRowH, kBottomRowH};
        const bool plan_open = ctx.state.right_dock_open && ctx.state.right_tab == RightTab::Plan;
        r.draw_icon(IconId::Layout, panels_btn.inset(8.f), plan_open ? tk.foreground : tk.text_secondary);
        ctx.add_hit(panels_btn, HitKind::ComposerPanels);
    }

    Rect send_btn{card.x + card.w - kInnerPadX - kBottomRowH, row_y, kBottomRowH, kBottomRowH};
    const bool recording = ctx.state.window && ctx.state.window->voice_recording_active();
    Rect mic_btn{send_btn.x - 4.f - kBottomRowH, row_y, kBottomRowH, kBottomRowH};
    const bool has_text = !trim_copy(c.text).empty() || !c.images.empty();

    ctx.state.composer_has_text = has_text;

    // Mid-turn submit pill: one click sends the draft the same way Enter
    // would (Steer by default, Queue when that setting is chosen).
    const std::string submit_pill_label =
        steer_default ? tr(ctx.state, "Steer", "ステア") : tr(ctx.state, "Queue", "キュー");
    const float pill_w =
        text_width(r, submit_pill_label, metrics::TEXT_UI_SM, FontStyle::UiMedium) + 24.f;
    const float pill_h = 28.f;
    const Rect submit_pill{mic_btn.x - 8.f - pill_w, row_y + (kBottomRowH - pill_h) * 0.5f,
                           pill_w, pill_h};
    const bool show_submit_pill = running && has_text;

    const float hint_right = show_submit_pill ? submit_pill.x - 10.f : mic_btn.x - 6.f;
    if (running) {
        const std::string hint =
            steer_default ? tr(ctx.state, "Enter steers · ⌘⇧↵ queues", "Enter でステア · ⌘⇧↵ でキュー")
                          : tr(ctx.state, "Enter queues · ⌘⇧↵ steers", "Enter でキュー · ⌘⇧↵ でステア");
        const float hx = hint_right - text_width(r, hint, metrics::TEXT_UI_XS, FontStyle::Ui);
        if (hx >= row_text_right + 12.f) {
            const float hy =
                row_y + (kBottomRowH - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui)) * 0.5f;
            draw_text(r, hint, hx, hy, metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
        }
    }

    const float mic_ht = r.animate_value(0xC0490502ull, mic_btn.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
    if (recording) {
        r.push_quad(mic_btn, tk.destructive.with_alpha(0.20f), kBottomRowH * 0.5f, 1.f,
                    tk.destructive.with_alpha(0.7f));
    } else if (mic_ht > 0.01f) {
        r.push_quad(mic_btn, tk.list_hover.mul_alpha(mic_ht), kBottomRowH * 0.5f);
    }
    r.draw_icon(IconId::Mic, mic_btn.inset(7.5f),
                recording ? tk.destructive
                          : (ctx.voice_transcribing ? tk.accent
                                                    : Color::mix(tk.text_tertiary, tk.foreground, mic_ht)));
    ctx.add_hit(mic_btn, HitKind::ComposerMic);

    if (show_submit_pill) {
        const float pill_ht =
            r.animate_value(0xC04905A1ull, submit_pill.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
        r.push_quad(submit_pill, tk.foreground.with_alpha(0.06f + 0.06f * pill_ht), pill_h * 0.5f,
                    1.f, Color::mix(tk.border_light, tk.foreground.with_alpha(0.35f), pill_ht));
        const float lh = nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium);
        const float lw = text_width(r, submit_pill_label, metrics::TEXT_UI_SM, FontStyle::UiMedium);
        draw_text(r, submit_pill_label, submit_pill.x + (submit_pill.w - lw) * 0.5f,
                  submit_pill.y + (submit_pill.h - lh) * 0.5f, metrics::TEXT_UI_SM,
                  Color::mix(tk.text_secondary, tk.foreground, pill_ht), FontStyle::UiMedium);
        ctx.add_hit(submit_pill, HitKind::ComposerSend);
    }

    const float send_ht = r.animate_value(0xC0490503ull, send_btn.contains(ctx.mouse) ? 1.f : 0.f, 20.f);
    if (running) {
        // Stop button: plain Synara-style primary circle with a dark stop
        // square. No accent fill, no glow.
        r.push_quad(send_btn, Color::mix(tk.btn_primary_bg, tk.btn_primary_fg, 0.10f * send_ht),
                    kBottomRowH * 0.5f);
        r.draw_icon(IconId::StopSquare, send_btn.inset(9.f), tk.btn_primary_fg);
        ctx.add_hit(send_btn, HitKind::ComposerStop);
    } else {
        if (has_text) {
            r.push_quad(send_btn, Color::mix(tk.accent, tk.on_accent(), 0.10f * send_ht),
                        kBottomRowH * 0.5f);
            r.draw_icon(IconId::SendUp, send_btn.inset(8.f), tk.on_accent());
        } else {
            // Empty: muted disabled fill matching the active theme.
            const Color empty_bg = tk.foreground.with_alpha(0.09f);
            r.push_quad(send_btn, Color::mix(empty_bg, tk.foreground, 0.04f * send_ht), kBottomRowH * 0.5f);
            r.draw_icon(IconId::SendUp, send_btn.inset(8.f), tk.text_tertiary);
        }
        ctx.add_hit(send_btn, HitKind::ComposerSend);
    }

    // --- Queued follow-up strip (docked above the banner / tray) ---
    render_queued_strip(r, ctx);
    if (!ctx.tasks_chip_rect.empty()) {
        const Rect chip = ctx.tasks_chip_rect;
        r.push_quad(chip, tk.foreground.with_alpha(0.05f), chip.h * 0.5f);
        r.draw_icon(IconId::Spinner, Rect{chip.x + 10.f, chip.y + (chip.h - 12.f) * 0.5f, 12.f, 12.f},
                    tk.text_secondary, ctx.anim_t * 1.15f);
        draw_text(r, ctx.tasks_chip_label, chip.x + 29.f,
                  chip.y + (chip.h - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::Ui)) * 0.5f,
                  metrics::TEXT_UI_SM, tk.foreground, FontStyle::Ui);
        ctx.add_hit(chip, HitKind::ComposerTasks);
    }

    // --- Goal bar (docked above the tray) ---
    render_goal_bar(r, ctx);

    // --- Editing message bar ---
    if (!ctx.edit_bar_rect.empty() && ctx.editing_user_turn != std::string::npos) {
        const Rect eb = ctx.edit_bar_rect;
        r.push_quad(eb, tk.foreground.with_alpha(0.05f), 8.f, 1.f, tk.border_light);
        const float ecy = eb.y + eb.h * 0.5f;
        const float esz = metrics::TEXT_UI_XS;
        const float enat = nat_line_h(r, esz, FontStyle::UiMedium);
        draw_text(r, tr(ctx.state, "Editing message · Enter to resend", "メッセージを編集中 · Enterで再送"),
                  eb.x + 12.f, ecy - enat * 0.5f, esz, tk.text_secondary, FontStyle::UiMedium);
        const char* clbl = tr(ctx.state, "Cancel (Esc)", "キャンセル (Esc)");
        const float cw = text_width(r, clbl, esz, FontStyle::UiMedium) + 14.f;
        const Rect cbtn{eb.right() - cw - 6.f, ecy - 10.f, cw, 20.f};
        const bool chov = cbtn.contains(ctx.mouse);
        if (chov) r.push_quad(cbtn, tk.list_hover, 5.f);
        draw_text(r, clbl, cbtn.x + 7.f, ecy - enat * 0.5f, esz,
                  chov ? tk.foreground : tk.text_tertiary, FontStyle::UiMedium);
        ctx.add_hit(cbtn, HitKind::CancelEditUserMessage);
    }

    // --- Interactive question card (ask_user, docked above the goal bar / tray) ---
    if (question_open && rt) {
        render_question_card(r, ctx, *rt->pending_question);
    }

    // --- Permission banner (docked above the question card / goal bar / tray) ---
    if (permission_open && rt) {
        render_permission_banner(r, ctx, *rt->pending_permission);
    }

    // --- Integrated control bar (inside tray, below inner surface) ---
    render_control_strip(r, ctx);
}

static std::string format_tokens_compact(uint64_t tokens) {
    char buf[32] = {};
    if (tokens >= 950000) {
        const double m = static_cast<double>(tokens) / 1000000.0;
        if (std::fabs(m - std::round(m)) < 0.05) {
            std::snprintf(buf, sizeof(buf), "%.0fM", std::round(m));
        } else {
            std::snprintf(buf, sizeof(buf), "%.1fM", m);
        }
        return buf;
    }
    if (tokens >= 32768 && (tokens % 1024 == 0)) {
        return std::to_string(tokens / 1024) + "K";
    }
    if (tokens >= 1000) {
        const double k = static_cast<double>(tokens) / 1000.0;
        if (tokens >= 10000 || std::fabs(k - std::round(k)) < 0.05) {
            std::snprintf(buf, sizeof(buf), "%.0fK", std::round(k));
        } else {
            std::snprintf(buf, sizeof(buf), "%.1fK", k);
        }
        return buf;
    }
    return std::to_string(tokens);
}

static void render_composer_tooltip(IRenderer& r, Rect anchor, Rect bounds, std::string_view text) {
    if (anchor.empty() || text.empty()) return;
    const Theme& tk = r.theme();
    const float sz = metrics::TEXT_UI_XS;
    const float tw = text_width(r, text, sz, FontStyle::Ui);
    const float pad_x = 9.f;
    const float th = 24.f;
    const float w = tw + 2.f * pad_x;
    float x = anchor.x + (anchor.w - w) * 0.5f;
    x = clampf(x, bounds.x + 8.f, std::max(bounds.x + 8.f, bounds.right() - w - 8.f));
    float y = anchor.y - 6.f - th;
    if (y < bounds.y + 8.f) y = anchor.bottom() + 6.f;
    const Rect tip{x, y, w, th};
    r.push_popover(tip, 7.f, 10.f);
    draw_text(r, text, tip.x + pad_x,
              tip.y + (tip.h - nat_line_h(r, sz, FontStyle::Ui)) * 0.5f,
              sz, tk.foreground, FontStyle::Ui);
}

void render_composer_overlays(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ComposerState& c = ctx.composer;
    const bool plus_open = ctx.state.plus_menu_open;
    const bool at_open = c.at_open && !c.at_candidates.empty();
    const bool slash_open = !at_open && c.slash_open && !c.slash_matches.empty();
    ctx.plus_appear.sync(plus_open);
    ctx.at_appear.sync(at_open);
    ctx.slash_appear.sync(slash_open);
    if (plus_open) {
        render_plus_menu(r, ctx, bounds);
    }
    if (at_open) {
        render_at_popup(r, ctx);
    } else if (slash_open) {
        render_slash_popup(r, ctx);
    }
    // Control-bar hover tooltips when no popup/menu covers the composer.
    const bool any_overlay = plus_open || at_open || slash_open ||
                             ctx.state.model_picker_open || ctx.state.access_picker_open;
    if (!any_overlay) {
        const bool hov_ring = !ctx.context_ring_rect.empty() && ctx.context_ring_rect.contains(ctx.mouse);
        const bool hov_lbl = !ctx.context_label_rect.empty() && ctx.context_label_rect.contains(ctx.mouse);
        if (hov_ring || hov_lbl) {
            const std::string spec = current_model_spec(ctx);
            std::string ctx_harness = current_backend(ctx);
            if (ctx_harness.empty() || ctx_harness == "native") {
                const std::string prov = model_provider(spec);
                if (!prov.empty()) ctx_harness = prov;
            }
            const uint64_t win_tok = ctx.state.cfg.effective_context_window(ctx_harness, spec);
            auto rt = ctx.state.active_runtime();
            const uint64_t used_tok = rt ? rt->usage.context() : 0;
            const int pct = win_tok > 0 ? static_cast<int>(std::min<uint64_t>(100, std::llround(
                                              static_cast<double>(used_tok) * 100.0 /
                                              static_cast<double>(win_tok))))
                                        : 0;
            const std::string tip = format_tokens_compact(used_tok) + " / " +
                                    format_tokens_compact(win_tok) + " (" + std::to_string(pct) +
                                    "%) \u00b7 " +
                                    tr(ctx.state, "Click to compact", "クリックで圧縮");
            render_composer_tooltip(r, hov_ring ? ctx.context_ring_rect : ctx.context_label_rect,
                                    bounds, tip);
        } else if (ctx.hovered_effort_bar >= 0 && ctx.hovered_effort_bar < kEffortLevelCount &&
                   !ctx.effort_bars_rect.empty()) {
            const std::string tip = std::string(tr(ctx.state, "Effort: ", "推論強度: ")) +
                                    effort_label(kEffortLevels[ctx.hovered_effort_bar]);
            render_composer_tooltip(r, ctx.effort_bars_rect, bounds, tip);
        } else if (!ctx.image_preview.open && !ctx.hovered_image_rect.empty() &&
                   !ctx.hovered_image_tooltip.empty()) {
            render_composer_tooltip(r, ctx.hovered_image_rect, bounds, ctx.hovered_image_tooltip);
        } else if (!ctx.image_preview.open && !ctx.hovered_work_rect.empty() &&
                   !ctx.hovered_work_tooltip.empty()) {
            render_composer_tooltip(r, ctx.hovered_work_rect, bounds, ctx.hovered_work_tooltip);
        }
    }
}

void render_image_preview_overlay(IRenderer& r, ChatCtx& ctx, Rect bounds) {
    ctx.image_preview_card_rect = Rect{};
    if (!ctx.image_preview.open || ctx.image_preview.gallery.empty()) return;
    if (ctx.image_preview.index >= ctx.image_preview.gallery.size()) {
        ctx.image_preview.index = ctx.image_preview.gallery.size() - 1;
    }

    const Theme& tk = r.theme();
    const ImageAttachment& img = ctx.image_preview.gallery[ctx.image_preview.index];
    const size_t total = ctx.image_preview.gallery.size();

    r.push_quad(bounds, Color::rgba(0.f, 0.f, 0.f, 0.72f));

    const float card_w = std::max(280.f, std::min(bounds.w - 48.f, 880.f));
    const float card_h = std::max(220.f, std::min(bounds.h - 48.f, 680.f));
    const Rect card{
        bounds.x + (bounds.w - card_w) * 0.5f,
        bounds.y + (bounds.h - card_h) * 0.5f,
        card_w,
        card_h,
    };
    ctx.image_preview_card_rect = card;
    r.push_popover(card, 14.f, 24.f);

    constexpr float kHeaderH = 40.f;
    const Rect header{card.x, card.y, card.w, kHeaderH};
    r.push_quad({card.x, header.bottom(), card.w, 1.f}, tk.surface_divider);

    const Rect close_btn{card.right() - 34.f, card.y + (kHeaderH - 28.f) * 0.5f, 28.f, 28.f};
    const bool close_hov = close_btn.contains(ctx.mouse);
    if (close_hov) r.push_quad(close_btn, tk.list_hover, 7.f);
    r.draw_icon(IconId::Close, close_btn.inset(7.f),
                close_hov ? tk.foreground : tk.text_secondary);
    ctx.add_hit(close_btn, HitKind::ImagePreviewClose);

    const Rect stage = Rect{
        card.x + 16.f,
        header.bottom() + 12.f,
        std::max(1.f, card.w - 32.f),
        std::max(1.f, card.h - kHeaderH - 28.f),
    };
    ImageMetrics metrics{};
    const bool drawn = r.draw_image(
        image_content_key(img.data_base64), img.data_base64, stage,
        8.f, /*cover=*/false, /*max_decode_px=*/1600, &metrics);
    if (!drawn) {
        const float ic = 36.f;
        r.draw_icon(IconId::Image,
                    {stage.x + (stage.w - ic) * 0.5f, stage.y + (stage.h - ic) * 0.5f - 10.f, ic, ic},
                    tk.text_tertiary);
        const std::string msg = tr(ctx.state, "Preview unavailable", "プレビューを表示できません");
        const float mw = text_width(r, msg, metrics::TEXT_UI_SM, FontStyle::Ui);
        draw_text(r, msg, stage.x + (stage.w - mw) * 0.5f,
                  stage.y + (stage.h + ic) * 0.5f, metrics::TEXT_UI_SM,
                  tk.text_tertiary, FontStyle::Ui);
    }

    const std::string title = img.name.empty() ? std::string("Pasted image") : img.name;
    std::string meta;
    if (metrics.width > 0 && metrics.height > 0) {
        meta = std::to_string(metrics.width) + " \u00d7 " + std::to_string(metrics.height);
    }
    if (total > 1) {
        if (!meta.empty()) meta += "  \u00b7  ";
        meta += std::to_string(ctx.image_preview.index + 1) + " / " + std::to_string(total);
    }
    const float meta_w = meta.empty() ? 0.f : text_width(r, meta, metrics::TEXT_UI_XS, FontStyle::Ui);
    const float meta_x = close_btn.x - 12.f - meta_w;
    if (!meta.empty()) {
        draw_text(r, meta, meta_x,
                  header.y + (kHeaderH - nat_line_h(r, metrics::TEXT_UI_XS, FontStyle::Ui)) * 0.5f,
                  metrics::TEXT_UI_XS, tk.text_tertiary, FontStyle::Ui);
    }
    const float title_max_w = std::max(40.f, (meta.empty() ? close_btn.x - 12.f : meta_x - 12.f) - (header.x + 16.f));
    const std::string title_trunc = truncate_to_width(r, title, metrics::TEXT_UI_SM, FontStyle::UiMedium, title_max_w);
    draw_text(r, title_trunc, header.x + 16.f,
              header.y + (kHeaderH - nat_line_h(r, metrics::TEXT_UI_SM, FontStyle::UiMedium)) * 0.5f,
              metrics::TEXT_UI_SM, tk.foreground, FontStyle::UiMedium);

    if (total > 1) {
        constexpr float kNavSz = 32.f;
        const float nav_y = stage.y + (stage.h - kNavSz) * 0.5f;
        const Rect prev_btn{card.x + 12.f, nav_y, kNavSz, kNavSz};
        const Rect next_btn{card.right() - 12.f - kNavSz, nav_y, kNavSz, kNavSz};
        const bool prev_hov = prev_btn.contains(ctx.mouse);
        const bool next_hov = next_btn.contains(ctx.mouse);
        r.push_quad(prev_btn, Color::rgba(0.08f, 0.08f, 0.10f, prev_hov ? 0.90f : 0.70f),
                    kNavSz * 0.5f, 1.f, Color::rgba(1.f, 1.f, 1.f, 0.20f));
        r.draw_icon(IconId::ChevronLeft, prev_btn.inset(8.f), Color::rgba(1.f, 1.f, 1.f, 0.95f));
        ctx.add_hit(prev_btn, HitKind::ImagePreviewPrev);

        r.push_quad(next_btn, Color::rgba(0.08f, 0.08f, 0.10f, next_hov ? 0.90f : 0.70f),
                    kNavSz * 0.5f, 1.f, Color::rgba(1.f, 1.f, 1.f, 0.20f));
        r.draw_icon(IconId::ChevronRight, next_btn.inset(8.f), Color::rgba(1.f, 1.f, 1.f, 0.95f));
        ctx.add_hit(next_btn, HitKind::ImagePreviewNext);
    }
}

// ---------------------------------------------------------------------------
// Text input / IME
// ---------------------------------------------------------------------------

void composer_insert_text(ChatCtx& ctx, std::string_view text) {
    ComposerState& c = ctx.composer;
    if (text.empty()) return;
    preserve_live_draft_for_edit(ctx);
    const auto sel = c.selection();
    if (c.has_selection && sel.first < sel.second) {
        c.text.replace(sel.first, sel.second - sel.first, text);
        c.cursor = sel.first + text.size();
        c.clear_selection();
    } else {
        c.text.insert(c.cursor, text);
        c.cursor += text.size();
    }
    c.clear_history_recall();
    update_popups(ctx);
}

void composer_apply_queued_edit(ChatCtx& ctx, const std::string& text) {
    ComposerState& c = ctx.composer;
    preserve_live_draft_for_edit(ctx);
    if (trim_copy(c.text).empty()) {
        c.text = text;
    } else {
        // Append on a new line (synara's edit_queued_turn) so an in-progress
        // draft is never clobbered.
        std::string base = c.text;
        while (!base.empty() &&
               (base.back() == '\n' || base.back() == '\r' || base.back() == ' ' ||
                base.back() == '\t')) {
            base.pop_back();
        }
        c.text = base + "\n" + text;
    }
    c.cursor = c.text.size();
    c.clear_selection();
    c.clear_history_recall();
    c.focused = true;
    update_popups(ctx);
}

void composer_apply_queued_edit(ChatCtx& ctx, const QueuedTurn& turn) {
    if (!turn.text.empty()) composer_apply_queued_edit(ctx, turn.text);
    for (const auto& image : turn.images) composer_add_image(ctx, image);
    ctx.composer.clear_selection();
    ctx.composer.focused = true;
    update_popups(ctx);
}

void composer_add_image(ChatCtx& ctx, ImageAttachment image) {
    ComposerState& c = ctx.composer;
    if (c.images.size() >= kMaxAttachments) {
        ctx.state.push_toast("Attachment limit",
                             "Up to " + std::to_string(kMaxAttachments) + " images per message", true);
        return;
    }
    preserve_live_draft_for_edit(ctx);
    c.images.push_back(std::move(image));
    c.focused = true;
}

void composer_remove_image(ChatCtx& ctx, size_t index) {
    ComposerState& c = ctx.composer;
    if (index >= c.images.size()) return;
    preserve_live_draft_for_edit(ctx);
    c.images.erase(c.images.begin() + static_cast<std::ptrdiff_t>(index));
    if (ctx.image_preview.open) {
        ctx.image_preview = {};
    }
}

static bool is_image_file_path(const std::filesystem::path& path) {
    std::string ext = lower_copy(path.extension().string());
    if (!ext.empty() && ext[0] == '.') ext.erase(ext.begin());
    static const char* kExts[] = {"png", "jpg", "jpeg", "gif", "webp",
                                  "tif", "tiff", "bmp", "heic", "heif"};
    for (const char* e : kExts) {
        if (ext == e) return true;
    }
    return false;
}

void composer_attach_file(ChatCtx& ctx, const std::string& path) {
    ComposerState& c = ctx.composer;
    c.focused = true;
    if (path.empty()) return;
    const std::filesystem::path p(path);
    if (is_image_file_path(p)) {
        if (ctx.state.window) {
            if (auto image = ctx.state.window->load_image_file(p)) {
                composer_add_image(ctx, std::move(*image));
                return;
            }
        }
        ctx.state.push_toast("Unable to load image", path, true);
        return;
    }
    // Non-image file: prefer a cwd-relative path for the @ mention.
    std::string mention = path;
    std::filesystem::path rel = p.lexically_relative(ctx.state.active_cwd);
    if (!rel.empty()) {
        std::string rs = rel.string();
        if (rs.rfind("..", 0) != 0) mention = rs;
    }
    composer_insert_text(ctx, "@" + mention + " ");
}

bool composer_handle_text(ChatCtx& ctx, const InputEvent& ev) {
    ComposerState& c = ctx.composer;
    if (!c.focused) return false;
    switch (ev.type) {
        case InputEvent::Type::TextInput:
            // Committed text; any marked string was never part of `text`.
            c.marked.clear();
            c.ime_active = false;
            composer_insert_text(ctx, ev.text);
            return true;
        case InputEvent::Type::ImeMarkedText:
            c.marked = ev.text;
            c.ime_active = !ev.text.empty();
            return true;
        case InputEvent::Type::ImeUnmark:
            if (c.ime_active && !c.marked.empty()) {
                preserve_live_draft_for_edit(ctx);
                const size_t at = c.cursor;
                c.text.insert(at, c.marked);
                c.cursor = at + c.marked.size();
            }
            c.marked.clear();
            c.ime_active = false;
            update_popups(ctx);
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Key handling
// ---------------------------------------------------------------------------

bool composer_handle_key(ChatCtx& ctx, const InputEvent& ev) {
    ComposerState& c = ctx.composer;
    const Modifiers& m = ev.mods;
    // Load lazily for the gesture that needs it. A failed load stays retryable
    // on the next vertical key instead of retrying on every rendered frame.
    if (ev.key == KeyCode::Up || ev.key == KeyCode::Down) ensure_prompt_history(ctx);

    // /side and /btw are deliberately absent from the ordinary slash-command
    // registry. Without this route, an open popup with zero matches consumes
    // Enter before composer_send() and the native side-chat gesture is dead.
    // Keep popup/IME/modifier behavior unchanged for every other command.
    if (!c.ime_active && ev.key == KeyCode::Enter && !m.shift && !m.alt && !m.cmd && !m.ctrl &&
        side_chat_command_prompt(trim_copy(c.text)).has_value()) {
        composer_send(ctx);
        return true;
    }

    // Popup navigation first.
    if (c.at_open || c.slash_open) {
        switch (ev.key) {
            case KeyCode::Up:
                if (c.at_open) {
                    if (!c.at_candidates.empty())
                        c.at_index = (c.at_index + c.at_candidates.size() - 1) % c.at_candidates.size();
                } else if (!c.slash_matches.empty()) {
                    c.slash_index = (c.slash_index + c.slash_matches.size() - 1) % c.slash_matches.size();
                }
                return true;
            case KeyCode::Down:
                if (c.at_open) {
                    if (!c.at_candidates.empty())
                        c.at_index = (c.at_index + 1) % c.at_candidates.size();
                } else if (!c.slash_matches.empty()) {
                    c.slash_index = (c.slash_index + 1) % c.slash_matches.size();
                }
                return true;
            case KeyCode::Tab:
                if (c.at_open && !c.at_candidates.empty())
                    accept_at_candidate(ctx, c.at_candidates[c.at_index]);
                else if (c.slash_open && !c.slash_matches.empty())
                    accept_slash(ctx, c.slash_index);
                return true;
            case KeyCode::Enter:
                if (m.shift || m.alt) break;  // newline, fall through to editing
                if (c.at_open && !c.at_candidates.empty())
                    accept_at_candidate(ctx, c.at_candidates[c.at_index]);
                else if (c.slash_open && !c.slash_matches.empty())
                    accept_slash(ctx, c.slash_index);
                return true;
            case KeyCode::Escape:
                c.at_open = false;
                c.slash_open = false;
                return true;
            default:
                break;
        }
    }

    // While composing, the IME owns every key (Escape cancels the composition).
    if (c.ime_active) {
        if (ev.key == KeyCode::Escape) {
            c.marked.clear();
            c.ime_active = false;
        }
        return true;
    }

    // Cmd+S on macOS, Ctrl+S elsewhere: stash a nonempty draft, or restore
    // the newest stash when the composer is empty. Handle it before the
    // platform modifier fallthrough so the non-platform modifier stays free.
    if (is_prompt_stash_shortcut(ev)) return stash_or_restore_prompt(ctx);

    if (m.cmd) {
        switch (ev.key) {
            case KeyCode::Char:
                switch (ev.codepoint) {
                    case 'a':
                        exit_history_recall(c);
                        c.sel_anchor = 0;
                        c.cursor = c.text.size();
                        c.has_selection = !c.text.empty();
                        return true;
                    case 'c': {
                        const auto sel = c.selection();
                        if (sel.first < sel.second && ctx.state.window)
                            ctx.state.window->clipboard_set(c.text.substr(sel.first, sel.second - sel.first));
                        return true;
                    }
                    case 'x': {
                        const auto sel = c.selection();
                        if (sel.first < sel.second) {
                            if (ctx.state.window)
                                ctx.state.window->clipboard_set(
                                    c.text.substr(sel.first, sel.second - sel.first));
                            delete_range(ctx, sel.first, sel.second);
                        }
                        return true;
                    }
                    case 'v': {
                        if (ctx.state.window) {
                            // Image-first paste: an image on the clipboard becomes
                            // an attachment chip; otherwise fall back to text.
                            if (auto image = ctx.state.window->clipboard_image_get()) {
                                composer_add_image(ctx, std::move(*image));
                                return true;
                            }
                            std::string clip = ctx.state.window->clipboard_get();
                            if (!clip.empty()) composer_insert_text(ctx, clip);
                        }
                        return true;
                    }
                    default:
                        return false;  // leave other Cmd shortcuts to the shell
                }
            case KeyCode::Backspace:
                delete_range(ctx, logical_line_start(c.text, c.cursor), c.cursor);
                return true;
            case KeyCode::Left:
                exit_history_recall(c);
                c.cursor = logical_line_start(c.text, c.cursor);
                c.clear_selection();
                return true;
            case KeyCode::Right:
                exit_history_recall(c);
                c.cursor = logical_line_end(c.text, c.cursor);
                c.clear_selection();
                return true;
            case KeyCode::Up:
                exit_history_recall(c);
                c.cursor = 0;
                c.clear_selection();
                return true;
            case KeyCode::Down:
                exit_history_recall(c);
                c.cursor = c.text.size();
                c.clear_selection();
                return true;
            case KeyCode::Enter:
                // ⌘⏎ sends (follow_up setting decides queue vs steer while
                // running); ⌘⇧⏎ always steers; ⌘⌥⏎ always queues.
                composer_send(ctx, m.shift ? FollowUp::Steer
                                           : (m.alt ? FollowUp::Queue : FollowUp::Default));
                return true;
            default:
                return false;
        }
    }
    // Ctrl+Enter: "send oldest queued message now" (t3code's
    // thread.steerQueuedMessage) — fires while typing without disturbing the
    // draft. Binding choice: t3code's macOS "from anywhere" binding is
    // Cmd+Shift+Enter, but GreenCode already uses that to steer the DRAFT, so
    // this takes t3code's primary Ctrl+Enter binding instead (unused everywhere
    // else in the app). Sits after the popup/IME/Cmd blocks so those keep their
    // existing priority (Cmd+Ctrl+Enter still sends the draft; a slash/at popup
    // still accepts on Ctrl+Enter; an active IME still owns the key), and
    // before the generic "ctrl falls through to the shell" line.
    if (m.ctrl && !m.cmd && !m.alt && !m.shift && ev.key == KeyCode::Enter) {
        // Consumed even when the queue is empty: a silent no-op matches
        // t3code, and the key must not leak to other handlers.
        (void)send_oldest_queued(ctx.state);
        return true;
    }
    if (m.ctrl) return false;

    switch (ev.key) {
        case KeyCode::Enter:
            if (m.shift || m.alt) composer_insert_text(ctx, "\n");
            else composer_send(ctx);
            return true;
        case KeyCode::Backspace: {
            const auto sel = c.selection();
            if (c.has_selection && sel.first < sel.second) {
                delete_range(ctx, sel.first, sel.second);
            } else if (c.cursor > 0) {
                delete_range(ctx, utf8_prev(c.text, c.cursor), c.cursor);
            } else if (!c.images.empty()) {
                composer_remove_image(ctx, c.images.size() - 1);
            }
            return true;
        }
        case KeyCode::Delete: {
            const auto sel = c.selection();
            if (c.has_selection && sel.first < sel.second) {
                delete_range(ctx, sel.first, sel.second);
            } else if (c.cursor < c.text.size()) {
                delete_range(ctx, c.cursor, utf8_next(c.text, c.cursor));
            }
            return true;
        }
        case KeyCode::Left:
            move_horizontal(ctx, -1, m.shift);
            return true;
        case KeyCode::Right:
            move_horizontal(ctx, 1, m.shift);
            return true;
        case KeyCode::Up:
            // ⌥↑ recalls the last queued follow-up into the draft for editing
            // (t3code's edit-last-queued); with an empty queue it falls back
            // to normal cursor movement.
            if (m.alt && !m.shift) {
                if (!trim_copy(c.text).empty() || !c.images.empty() ||
                    c.has_live_draft_recall()) {
                    ctx.state.push_toast("Draft in progress",
                                         "Clear the draft before recalling a queued message", true);
                    return true;
                }
                if (auto recalled = ctx.state.recall_last_queued()) {
                    c.text = std::move(recalled->text);
                    c.images = std::move(recalled->images);
                    c.cursor = c.text.size();
                    c.clear_selection();
                    c.clear_history_recall();
                    ctx.state.push_toast("Recalled queued message", "Edit and press Enter to resend", false);
                    return true;
                }
            }
            move_vertical(ctx, -1, m.shift);
            return true;
        case KeyCode::Down:
            move_vertical(ctx, 1, m.shift);
            return true;
        case KeyCode::Home:
            exit_history_recall(c);
            if (m.shift && !c.has_selection) {
                c.sel_anchor = c.cursor;
                c.has_selection = true;
            }
            c.cursor = c.visual_lines.empty() ? logical_line_start(c.text, c.cursor)
                                              : c.visual_lines[line_index_for_offset(c, c.cursor)].start;
            if (!m.shift) c.clear_selection();
            return true;
        case KeyCode::End:
            exit_history_recall(c);
            if (m.shift && !c.has_selection) {
                c.sel_anchor = c.cursor;
                c.has_selection = true;
            }
            c.cursor = c.visual_lines.empty() ? logical_line_end(c.text, c.cursor)
                                              : c.visual_lines[line_index_for_offset(c, c.cursor)].end;
            if (!m.shift) c.clear_selection();
            return true;
        case KeyCode::Tab:
            return true;  // popups handled above; otherwise a no-op
        case KeyCode::Escape:
            if (c.has_selection) {
                c.clear_selection();
                return true;
            }
            return false;
        case KeyCode::Char:
        case KeyCode::Space:
            // Printable input arrives via TextInput; consume the key so the
            // shell does not treat it as a shortcut while composing.
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Send / slash commands
// ---------------------------------------------------------------------------

// "/mode full", "/thinking xhigh" and "/model codex/..." typed in full. False = not one of these.
static bool apply_setting_command(ChatCtx& ctx, const std::string& cmd, const std::string& value) {
    AppState& st = ctx.state;
    if (cmd == "mode") {
        static const std::map<std::string, PermissionMode> kModes = {
            {"ask", PermissionMode::Ask}, {"auto", PermissionMode::AutoApprove},
            {"approve-for-me", PermissionMode::AutoApprove}, {"full", PermissionMode::Full},
            {"plan", PermissionMode::Plan}, {"readonly", PermissionMode::ReadOnly},
            {"read-only", PermissionMode::ReadOnly}};
        const auto it = kModes.find(lower_copy(value));
        if (it == kModes.end()) return false;  // the core command explains the usage
        st.set_active_mode(it->second);
        return true;
    }
    if (cmd == "thinking") {
        const std::string level = lower_copy(value);
        const bool reset = level == "default" || level == "off" || level == "none";
        if (!reset && std::find(std::begin(kEffortLevels), std::end(kEffortLevels), level) == std::end(kEffortLevels))
            return false;
        st.set_active_effort(reset ? std::nullopt : std::optional<std::string>(level));
        (void)st.save_config();
        return true;
    }
    if (cmd == "model" && st.cfg.backend_spec(value)) {
        st.set_active_model(value);
        if (st.route != RouteKind::Thread) ctx.model_picker.pending = value;
        return true;
    }
    return false;
}

void composer_send(ChatCtx& ctx, FollowUp follow_up) {
    ComposerState& c = ctx.composer;
    const RecallDraftSnapshot saved_recall = snapshot_live_draft_recall(c);
    std::string text = trim_copy(c.text);
    if (text.empty() && c.images.empty()) return;
    if (ctx.editing_user_turn != std::string::npos) {
        auto rt = ctx.state.active_runtime();
        size_t user_ord = 0;
        if (rt && ctx.editing_user_turn < rt->turns.size()) {
            for (size_t i = 0; i < ctx.editing_user_turn; ++i) {
                if (rt->turns[i].kind == TranscriptTurn::Kind::User) ++user_ord;
            }
        }
        const bool ok = edit_and_resend_user_turn(
            ctx.state, ctx.state.active_session_id, user_ord, text, c.images);
        if (!ok) return;
        ctx.editing_user_turn = std::string::npos;
        ctx.editing_backup_text.clear();
        ctx.editing_backup_images.clear();
        c.images.clear();
        c.text.clear();
        ctx.drafts_by_session.erase(ctx.state.active_session_id);
        c.cursor = 0;
        c.clear_selection();
        c.marked.clear();
        c.ime_active = false;
        if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
        c.clear_history_recall();
        c.at_open = false;
        c.slash_open = false;
        ctx.stick_bottom = true;
        return;
    }
    // If an interactive ask_user prompt allowing custom text is active, route
    // submitted text straight to the waiting tool call instead of queueing a turn.
    if (auto qrt = ctx.state.active_runtime();
        qrt && qrt->pending_question && qrt->pending_question->allow_custom && !text.empty()) {
        ctx.state.answer_question(text);
        c.text.clear();
        c.cursor = 0;
        c.clear_selection();
        c.marked.clear();
        c.ime_active = false;
        if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
        c.at_open = false;
        c.slash_open = false;
        return;
    }
    const bool side_chat_command = side_chat_command_prompt(text).has_value();
    const std::string active_backend = current_backend(ctx);
    const bool is_native_backend = active_backend.empty() || active_backend == "native";
    std::string send_text = text;
    bool goal_start_request = false;
    std::string goal_criteria;
    // The snapshot above owns the pre-recall draft. History hydration is
    // deliberately deferred until after every rejection guard below, so an
    // early return cannot clear the only in-memory copy of that draft.

    // Goal mode selected from the '+' menu turns the next normal message into
    // a persistent Goal turn (promoting drafts first via start_goal_turn).
    if (c.pending_goal_mode && !side_chat_command && !text.empty() && text.front() != '/') {
        goal_start_request = true;
        goal_criteria = text;
    }

    // Slash-command guard: text starting with '/' is a command invocation
    // attempt and must never be silently sent as a chat message on native.
    if (!goal_start_request && !side_chat_command && !text.empty() && text.front() == '/') {
        const size_t tok_end = text.find_first_of(" \t\n");
        const std::string cmd =
            lower_copy(text.substr(1, tok_end == std::string::npos ? std::string::npos : tok_end - 1));
        const std::string trailing =
            tok_end == std::string::npos ? std::string() : trim_copy(text.substr(tok_end + 1));
        auto clear_draft = [&] {
            c.text.clear();
            c.cursor = 0;
            c.clear_selection();
            c.clear_history_recall();
            c.at_open = false;
            c.slash_open = false;
            c.marked.clear();
            c.ime_active = false;
            if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
        };

        // Settings the composer shows too: change them here so both stay in step.
        if (!trailing.empty() && apply_setting_command(ctx, cmd, trailing)) {
            clear_draft();
            update_popups(ctx);
            restore_live_draft_after_submit(ctx, saved_recall);
            return;
        }
        if (cmd == "goal") {
            if (trailing.empty()) {
                send_text = "/goal show";
            } else {
                const bool is_sub = trailing == "show" || trailing == "pause" ||
                                    trailing == "resume" || trailing == "clear";
                const bool on_draft = ctx.state.route != RouteKind::Thread ||
                                      ctx.state.active_session_id.empty() ||
                                      ctx.state.is_ephemeral_draft(ctx.state.active_session_id);
                if (!is_sub && on_draft) {
                    goal_start_request = true;
                    goal_criteria = trailing;
                }
            }
        } else if (slash_command_recognized(cmd)) {
            if (tok_end == std::string::npos) {
                // The entire trimmed text is exactly one "/cmd" token: execute
                // it instead of sending, mirroring accept_slash() (popup pick).
                clear_draft();
                run_slash_command(ctx, cmd);
                update_popups(ctx);
                restore_live_draft_after_submit(ctx, saved_recall);
                return;
            }
            // "/plan fix the tests" switches first and then sends the rest.
            if (cmd == "plan" || cmd == "auto" || cmd == "ask" || cmd == "full" || cmd == "readonly" ||
                cmd == "new" || cmd == "clear") {
                run_slash_command(ctx, cmd);
                send_text = trailing;
            }
        } else if (!AgentSession::is_slash_command(text)) {
            if (auto skill = find_local_skill(ctx.state.active_cwd, cmd)) {
                if (is_native_backend) {
                    send_text = expand_local_skill_prompt(*skill, trailing);
                }
                // External backends receive "/<skill> ..." verbatim.
            } else if (is_native_backend) {
                // Unknown to UI, core, and local skills on native: do not send
                // (it would burn a turn). Draft and attachments stay untouched.
                ctx.state.push_toast("Unknown command '/" + cmd + "'",
                                     "Pick a command from the slash popup, or type /help", true);
                return;
            }
            // Non-native (ACP / external CLI): pass slash commands through verbatim.
        }
        // Core-local commands (AgentSession::is_slash_command — /usage, /models,
        // /mode, /thinking, /export, /resume, ...) fall through: send_user_prompt
        // routes them to the agent, which runs them locally with no model call
        // and no persisted user message, so they must not be blocked here.
    }
    AppState& st = ctx.state;
    const bool on_draft_send = st.route != RouteKind::Thread ||
                               st.active_session_id.empty() ||
                               st.is_ephemeral_draft(st.active_session_id);
    if (c.draft_use_worktree && on_draft_send && !st.is_temporary_draft(st.active_session_id) &&
        !side_chat_command &&
        (goal_start_request || !AgentSession::is_slash_command(send_text)) &&
        !current_branch_chip_text(st).empty()) {
        const std::string wt_id = st.create_worktree_thread(st.active_cwd);
        if (wt_id.empty()) {
            update_popups(ctx);
            return;
        }
        c.draft_use_worktree = false;
        if (!ctx.model_picker.pending.empty()) {
            st.set_active_model(ctx.model_picker.pending);
        }
    }
    if (!side_chat_command && !ctx.model_picker.pending.empty() &&
        st.route != RouteKind::Thread) {
        // Model selection must be applied before the first-send promotion.
        // If that promotion fails, this new draft remains active and the
        // composer below remains untouched so the user can retry.
        (void)st.create_new_thread(st.active_cwd);
        st.set_active_model(ctx.model_picker.pending);
    }
    if (c.pending_debug_mode && !side_chat_command && !send_text.empty() && send_text.front() != '/') {
        send_text = "[Debug mode: diagnose the root cause with minimal assumptions, inspect logs/state, and verify fixes.]\n\n" + send_text;
    }
    // Pass a copy: c.text, c.images, selection and history-recall state stay
    // intact unless the submission is actually accepted.
    const bool accepted = goal_start_request
                              ? st.start_goal_turn(goal_criteria)
                              : st.send_user_prompt(send_text, c.images, follow_up);
    if (!accepted) {
        update_popups(ctx);
        return;
    }
    if (goal_start_request) c.pending_goal_mode = false;

    ctx.model_picker.pending.clear();
    ensure_prompt_history(ctx, false);
    c.images.clear();
    c.text.clear();
    ctx.drafts_by_session.erase(ctx.state.active_session_id);
    c.cursor = 0;
    c.clear_selection();
    c.marked.clear();
    c.ime_active = false;
    if (ctx.state.window) ctx.state.window->discard_ime_marked_text();
    c.clear_history_recall();
    c.at_open = false;
    c.slash_open = false;
    ctx.stick_bottom = true;
    if (!side_chat_command && !text.empty() && !AgentSession::is_slash_command(text)) {
        // send_user_prompt() may have created and switched to a fresh thread;
        // hydrate against that destination before appending the new prompt.
        ensure_prompt_history(ctx);
        append_prompt_history(c, text);
    }
    restore_live_draft_after_submit(ctx, saved_recall);
}

void run_slash_command(ChatCtx& ctx, const std::string& cmd) {
    AppState& st = ctx.state;
    if (cmd == "help") {
        st.shortcuts_modal_open = true;
        return;
    }
    if (cmd == "new" || cmd == "clear") {
        std::string id = st.create_new_thread(st.active_cwd);
        if (!id.empty()) st.open_thread(id);
        return;
    }
    if (cmd == "fork") {
        // Explicit persistent operation. On a draft this promotes the SAME
        // source ID through the lifecycle-checked path, then uses the existing
        // persistent fork implementation; on saved threads it is unchanged.
        (void)st.fork_active_thread();
        return;
    }
    if (cmd == "plan") {
        st.set_active_mode(PermissionMode::Plan);
        return;
    }
    if (cmd == "auto") {
        st.set_active_mode(PermissionMode::AutoApprove);
        return;
    }
    if (cmd == "full") {
        st.set_active_mode(PermissionMode::Full);
        return;
    }
    if (cmd == "ask") {
        st.set_active_mode(PermissionMode::Ask);
        return;
    }
    if (cmd == "readonly") {
        st.set_active_mode(PermissionMode::ReadOnly);
        return;
    }
    if (cmd == "model") {
        st.model_picker_open = true;
        return;
    }
    if (cmd == "compact") {
        run_compact(ctx);
        return;
    }
}

// ---------------------------------------------------------------------------
// Hit-region dispatch wrappers (used by chat_view.cpp)
// ---------------------------------------------------------------------------

void composer_focus_click(ChatCtx& ctx, Point pos) {
    ComposerState& c = ctx.composer;
    exit_history_recall(c);
    c.focused = true;
    if (c.visual_lines.empty()) return;
    if (pos.y < c.text_y - 6.f || pos.y > c.text_y + c.view_h + 6.f) return;  // focus only
    float ly = pos.y - c.text_y + c.scroll;
    if (ly < 0.f) ly = 0.f;
    size_t li = static_cast<size_t>(ly / c.line_h);
    if (li >= c.visual_lines.size()) li = c.visual_lines.size() - 1;
    c.cursor = closest_offset_in_line(c, li, pos.x - c.text_x);
    c.clear_selection();
    c.drag_selecting = true;
    update_popups(ctx);
}

void composer_drag_to(ChatCtx& ctx, Point pos) {
    ComposerState& c = ctx.composer;
    if (c.visual_lines.empty()) return;
    float ly = pos.y - c.text_y + c.scroll;
    if (ly < 0.f) ly = 0.f;
    size_t li = static_cast<size_t>(ly / c.line_h);
    if (li >= c.visual_lines.size()) li = c.visual_lines.size() - 1;
    c.cursor = closest_offset_in_line(c, li, pos.x - c.text_x);
    c.has_selection = (c.cursor != c.sel_anchor);
}

void composer_drag_end(ChatCtx& ctx) {
    ctx.composer.drag_selecting = false;
}

void composer_select_word(ChatCtx& ctx, Point pos, bool whole_line) {
    composer_focus_click(ctx, pos);
    ComposerState& c = ctx.composer;
    c.drag_selecting = false;
    if (c.visual_lines.empty()) return;
    float ly = pos.y - c.text_y + c.scroll;
    if (ly < 0.f) ly = 0.f;
    size_t li = static_cast<size_t>(ly / c.line_h);
    if (li >= c.visual_lines.size()) li = c.visual_lines.size() - 1;
    if (whole_line) {
        const LineGeom& ln = c.visual_lines[li];
        c.sel_anchor = ln.start;
        c.cursor = ln.end;
        c.has_selection = (c.cursor != c.sel_anchor);
        return;
    }
    const std::string& text = c.text;
    size_t a = c.cursor, b = c.cursor;
    while (a > 0) {
        const size_t prev = utf8_prev(text, a);
        if (word_break_char(text[prev])) break;
        a = prev;
    }
    while (b < text.size()) {
        if (word_break_char(text[b])) break;
        b = utf8_next(text, b);
    }
    c.sel_anchor = a;
    c.cursor = b;
    c.has_selection = (a != b);
}

void composer_accept_at(ChatCtx& ctx, const std::string& path) {
    accept_at_candidate(ctx, path);
}

void composer_accept_slash(ChatCtx& ctx, size_t match_pos) {
    accept_slash(ctx, match_pos);
}

}  // namespace greencode::ui::chat
