#pragma once

// Shared internals for the Synara-style ChatView (markdown, work log,
// transcript, composer, model picker). Only used inside src/ui/chat/.
//
// Rendering convention: immediate-mode. Every frame render() rebuilds
// `ChatCtx::hits`; handle_event() dispatches mouse clicks against the regions
// recorded by the most recent frame (reverse order = topmost first).
//
// Text convention: IRenderer::push_text pos is treated as the TOP-LEFT of the
// line box (y = top). All vertical centering goes through the helpers below so
// the assumption lives in exactly one place.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "greencode/ui/app.hpp"
#include "../engine/motion.hpp"

namespace greencode::ui {

// Queued follow-up strip actions on the active thread (defined in
// shell/app_state.cpp; canonical declarations live in shell/internal.hpp).
// Each removes the queue item and drops its optimistic transcript bubble.
bool steer_queued(AppState& st, size_t index);
std::optional<QueuedTurn> edit_queued(AppState& st, size_t index);
bool delete_queued(AppState& st, size_t index);
// "Send oldest queued message now" (t3code's thread.steerQueuedMessage):
// steers item 0 into a running turn, or starts it as the next turn when the
// queue is paused. Behind the Ctrl+Enter shortcut and the strip's Resume
// button. Silent no-op (false) when the queue is empty / no active thread.
bool send_oldest_queued(AppState& st);

// Model-picker fan-out launch (defined in shell/app_state.cpp; canonical
// declaration in shell/internal.hpp). Launches an orchestration fan-out run
// with one candidate task per (backend, model) pair — the t3code shift-click
// multi-model fan-out — and shows the launch toast with the run id.
std::string launch_model_fanout(
    AppState& st, const std::string& goal,
    const std::vector<std::pair<std::string, std::string>>& backend_models);

// Failed-turn TRUE RETRY (defined in shell/app_state.cpp; canonical
// declaration in shell/internal.hpp). Rewind + resend behind the "Retry"
// button on the last error annotation's hover strip: truncates the
// persisted transcript back to the failed prompt and resends it through
// the existing send path. Returns true when a new turn started.
bool retry_failed_turn(AppState& st, const std::string& sid);
bool edit_and_resend_user_turn(AppState& st, const std::string& sid, size_t user_turn_ordinal,
                               const std::string& new_text, std::vector<ImageAttachment> images);

// Last pointer-event modifiers (defined in shell/top_strip.cpp; canonical
// declaration in shell/internal.hpp). The model picker's shift-click fan-out
// falls back to these when the live window-server modifier poll cannot see
// synthetic input mods.
Modifiers last_pointer_mods(uint64_t* out_ms);

}  // namespace greencode::ui

namespace greencode::ui::chat {

// ---------------------------------------------------------------------------
// Small numeric / text helpers (inline so every TU shares them warning-free)
// ---------------------------------------------------------------------------

inline float clampf(float v, float lo, float hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

inline uint64_t fnv1a(std::string_view s) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

inline void fnv1a_mix(uint64_t& h, std::string_view s) noexcept {
    h ^= fnv1a(s);
    h *= 1099511628211ull;
}

// UTF-8 codepoint boundary navigation. Byte offsets always land on boundaries.
inline size_t utf8_cp_size(unsigned char c) noexcept {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;  // invalid byte: treat as single
}

inline size_t utf8_next(const std::string& s, size_t pos) noexcept {
    if (pos >= s.size()) return s.size();
    size_t n = pos + utf8_cp_size(static_cast<unsigned char>(s[pos]));
    return n > s.size() ? s.size() : n;
}

inline size_t utf8_prev(const std::string& s, size_t pos) noexcept {
    if (pos == 0) return 0;
    size_t p = pos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) --p;
    return p;
}

inline bool word_break_char(char ch) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x80) return std::isspace(u) || std::ispunct(u);
    return false;  // non-ASCII (e.g. CJK) stays inside the word
}

inline size_t utf8_count(std::string_view s) noexcept {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

// Text drawing wrappers (top-left convention, see file header).
inline void draw_text(IRenderer& r, std::string_view s, float x, float y, float size, Color c,
                      FontStyle st = FontStyle::Ui) {
    if (!s.empty()) r.push_text(s, Point{x, y}, size, c, st);
}

inline float text_width(IRenderer& r, std::string_view s, float size, FontStyle st = FontStyle::Ui) {
    if (s.empty()) return 0.f;
    return r.measure_text(s, size, st).w;
}

inline float nat_line_h(IRenderer& r, float size, FontStyle st = FontStyle::Ui) {
    return r.line_height(size, st);
}

// ---------------------------------------------------------------------------
// Formatting helpers (defined in markdown.cpp)
// ---------------------------------------------------------------------------

std::string format_duration_ms(uint64_t ms);         // "1m 24s", "51s", "2h 3m"
std::string format_count(uint64_t n);                // "999", "12.4K", "250K", "1.2M"
std::string humanize_model(std::string_view spec);   // "anthropic/claude-sonnet-5-5" -> "Claude Sonnet 5.5"
std::string model_provider(std::string_view spec);   // -> "anthropic"
std::string effort_label(const std::optional<std::string>& effort);  // "high" -> "High"
std::string trim_copy(std::string_view s);

// Truncates to fit max_w pixels (codepoint-safe, adds "..." when cut).
std::string truncate_to_width(IRenderer& r, std::string_view s, float size, FontStyle st, float max_w);

// ---------------------------------------------------------------------------
// Markdown model (defined in markdown.cpp)
// ---------------------------------------------------------------------------

enum class MdBlockKind : uint8_t {
    Paragraph,
    Heading,
    BulletItem,
    NumberedItem,
    CodeBlock,
    BlockQuote,
    HorizontalRule,
    Table,
};

enum class MdSpanKind : uint8_t {
    Plain,
    Bold,
    Italic,
    InlineCode,
    Link,
};

struct MdSpan {
    MdSpanKind kind = MdSpanKind::Plain;
    std::string text;
    std::string url;  // Link only
};

struct MdBlock {
    MdBlockKind kind = MdBlockKind::Paragraph;
    int level = 0;    // Heading: 1..6; Bullet/Numbered: indent level (2 spaces each)
    int number = 0;   // NumberedItem
    std::string lang;        // CodeBlock (lowercased)
    std::string code;        // CodeBlock raw source; Table: its own Markdown, for copying
    bool is_diff = false;    // CodeBlock with lang == "diff"
    bool fence_unclosed = false;  // live stream: closing fence has not arrived yet
    std::vector<MdSpan> spans;    // text-ish blocks (Paragraph/Heading/Bullet/Numbered/Quote)
    bool table_head = false;      // cell of a table's header row
    std::optional<bool> task;     // Bullet/Numbered "- [ ]" / "- [x]": checked state
    std::vector<std::vector<MdBlock>> rows;  // Table: header row first, one Paragraph per cell
};

// hard_breaks keeps single newlines, as typed in a sent message.
std::vector<MdBlock> parse_markdown(std::string_view text, bool hard_breaks = false);

struct MdParseCache {
    uint64_t hash = 0;
    std::vector<MdBlock> blocks;
};

// Re-parses only when the source hash changed (incremental streaming friendly).
const std::vector<MdBlock>& parse_markdown_cached(MdParseCache& cache, const std::string& text,
                                                  bool hard_breaks = false);

// ---------------------------------------------------------------------------
// Block geometry: layout cache enabling line-level viewport culling
// ---------------------------------------------------------------------------

struct LineGeom {
    float y = 0.f;    // relative to block top
    float h = 0.f;
    size_t start = 0;  // byte range within the block's plain text (or code)
    size_t end = 0;
};

enum class SynKind : uint8_t {
    Keyword,
    String,
    Comment,
    Number,
    Type,
};

struct SynSpan {
    size_t start = 0;
    size_t end = 0;
    SynKind kind = SynKind::Keyword;
};

struct BlockGeom {
    float y = 0.f;       // relative to turn content top
    float h = 0.f;
    float text_x = 0.f;  // text origin x relative to block left (indent + gutter)
    float card_w = 0.f;  // code blocks: card width
    // text-ish blocks:
    std::string plain;                       // concatenation of span texts
    std::vector<std::pair<size_t, size_t>> span_ranges;  // aligned with MdBlock::spans
    std::vector<LineGeom> lines;             // wrapped visual lines (ranges into `plain`)
    float line_h = 0.f;
    float font_size = 0.f;
    // code blocks:
    float header_h = 0.f;
    float content_w = 0.f;                   // widest line when not wrapped
    bool soft_wrap = false;
    std::vector<LineGeom> code_lines;        // ranges into MdBlock::code
    std::vector<std::vector<SynSpan>> code_syn;  // per code line
    // tables: one geometry per cell, plus column x and row y (last = total)
    std::vector<std::vector<BlockGeom>> cells;
    std::vector<std::vector<size_t>> cell_plain_off;
    std::vector<float> col_x;
    std::vector<float> row_y;
};

// Layouts one block for the given column width. Height/width measurement only;
// no draw commands are emitted here.
// soft_wrap applies to code blocks.
BlockGeom layout_block(IRenderer& r, const MdBlock& b, float col_w, bool soft_wrap = false);

// Draws a block with line-level culling against `view` (screen coords).
// `origin` is the screen position of the block's top-left corner.
// Registers hit regions (code copy button, links) into ctx.
struct ChatCtx;
void render_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                  Rect view);

// ---------------------------------------------------------------------------
// Hit regions (immediate-mode input)
// ---------------------------------------------------------------------------

enum class HitKind : uint8_t {
    None,
    ToggleWorkLog,     // a = turn index
    ToggleToolOutput,  // payload = WorkLogEntry.id
    CopyCode,          // payload = code text
    CodeWrap,          // payload = code text; toggles soft wrap
    ToggleUserMessage, // a = turn index; show more / show less
    EditUserMessage,   // a = turn index; load into composer for edit & resend
    CancelEditUserMessage,
    WorkLogOpenFile,   // payload = file path
    FindPrev,
    FindNext,
    FindClose,
    FindField,
    TrailJump,         // a = turn index of the user message
    OpenLink,          // payload = url
    ScrollToBottom,
    HeroChip,          // payload = suggestion text
    ComposerArea,      // focus composer / position caret from click
    ComposerSend,
    ComposerStop,
    ComposerAttach,
    ComposerImageRemove,    // a = index into ComposerState::images
    ComposerImagePreview,   // a = index into ComposerState::images
    TranscriptImagePreview, // a = turn index, b = image index inside turn.images
    ImagePreviewClose,
    ImagePreviewPrev,
    ImagePreviewNext,
    ComposerMic,
    PermAllow,
    PermAlways,
    PermDeny,
    ModeButton,
    ModeSelect,        // a = 0 Full, 1 Ask, 2 Plan, 3 ReadOnly
    ModelButton,
    ModelSelect,       // a = row index, payload = spec for AppState::set_active_model
    PickerTab,         // payload = model picker tab id (provider or backend name)
    PickerTabScroll,   // a = 0 left, 1 right (scrollable tab bar arrows)
    EffortSelect,      // payload = one of kEffortLevels (model picker popover)
    EffortBarClick,    // a = kEffortLevels index (control-bar meter, direct set)
    AtSelect,          // payload = relative file path
    SlashSelect,       // payload = command name (no leading '/')
    QueuedSteer,       // a = queue index, payload = queued text (stale-frame guard)
    QueuedEdit,        // a = queue index, payload = queued text
    QueuedDelete,      // a = queue index, payload = queued text
    QueuedResume,      // strip-header "Resume" (paused queue): send oldest now
    // Failed-turn recovery affordances (last error annotation only):
    ErrorBoxHover,     // probe over the whole error box; hover-reveal only, never consumes clicks
    ErrorRecall,       // "Edit & resend": a = error turn index, payload = failed prompt (stale guard)
    ErrorCopy,         // "Copy error": a = error turn index, payload = error text (stale guard)
    ErrorRetry,        // "Retry": a = error turn index, payload = failed prompt (stale guard)
    ProjectButton,     // hero/composer project chip: opens the shared project picker
    ComposerPanels,    // open/close the Plan side panel (Synara)
    ComposerTasks,     // "0/3 tasks" chip above the composer: opens the Plan panel
    PlusMenuFiles,
    PlusMenuAttachWindow,
    PlusMenuWindowSelect,
    PlusMenuGoal,
    PlusMenuPlan,
    PlusMenuDebug,
    PlusMenuFast,
    PlusMenuFullAccess,
    PlusMenuSideChat,
    PlusMenuWorktree,
    BranchMenuToggle,
    BranchSelect,
    GoalPause,
    GoalResume,
    GoalClear,
    DraftWorktreeToggle,
    DraftTemporaryToggle,
    PickerAddProvider,
    ModelFavoriteToggle,
    EffortSliderTrack,
    AutoCompactToggle,
    OrchestrationToggle,
    OrchestrationRole,   // payload = SubagentRole id the list picks for, "" = the main model
    OrchestrationClear,  // payload = SubagentRole id
    ContextCompact,
    ErrorContinue,
    ErrorChangeModel,
    ErrorToggleDetails,
    TurnFork,
    TurnPin,
    MissingImageRetry,
    MissingImageDownload,
    QuestionOption,
    QuestionDismiss,
    SelMenuCopy,      // floating selection menu: copy the selected text
    SelMenuQuote,     // floating selection menu: quote it into the composer
    EditedFilesToggle,     // a = turn index
    EditedFilesUndo,       // a = turn index
    EditedFilesReview,     // a = turn index
    EditedFileOpen,        // a = turn index, payload = relative path
    EditedFileReveal,      // a = turn index, payload = relative path
    EditedFileToggleDiff,  // a = turn index, payload = relative path
    OpenSubagentThread,    // payload = subagent session_id
    OpenComputerScreen,    // open RightTab::Screen live viewer
};

struct HitRegion {
    Rect rect;
    HitKind kind = HitKind::None;
    uint32_t a = 0;
    uint32_t b = 0;
    std::string payload;
};

inline uint64_t image_content_key(std::string_view b64) {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](std::string_view s) {
        for (unsigned char c : s) {
            h ^= static_cast<uint64_t>(c);
            h *= 1099511628211ull;
        }
    };
    const uint64_t len = static_cast<uint64_t>(b64.size());
    mix(std::string_view(reinterpret_cast<const char*>(&len), sizeof(len)));
    if (b64.size() <= 1024) {
        mix(b64);
    } else {
        mix(b64.substr(0, 384));
        mix(b64.substr((b64.size() - 384) / 2, 384));
        mix(b64.substr(b64.size() - 384, 384));
    }
    return h;
}

// ---------------------------------------------------------------------------
// Composer state
// ---------------------------------------------------------------------------

struct ComposerState {
    std::string text;
    size_t cursor = 0;        // byte offset, always on a codepoint boundary
    size_t sel_anchor = 0;    // selection anchor byte offset
    bool has_selection = false;
    bool focused = false;
    bool drag_selecting = false;  // left button held after a caret-positioning click

    // Images attached to the outgoing prompt (clipboard paste / attach
    // button). Rendered as removable chips above the bottom button row.
    std::vector<ImageAttachment> images;
    float chips_y = 0.f;      // chips row top (screen coords, set by layout)
    float chips_h = 0.f;      // chips row height (0 when no images)

    // IME composition (marked text lives outside `text` until committed)
    std::string marked;
    bool ime_active = false;

    // Prompt history for the active thread, oldest first. The transcript is
    // the persistence source, so sent prompts remain recallable after restart.
    std::vector<std::string> history;
    size_t hist_pos = std::string::npos;  // npos = editing live text
    std::string live_saved;
    // Distinguish an empty-composer recall from the legacy fallback entered
    // with a real in-progress draft (including an attachments-only draft).
    // Caret movement may keep the latter modal so ArrowDown can restore it.
    bool history_live_draft = false;
    std::string history_session;
    bool history_loaded = false;

    bool has_live_draft_recall() const {
        return hist_pos != std::string::npos &&
               (history_live_draft || !live_saved.empty() || !images.empty());
    }
    void clear_history_recall() {
        hist_pos = std::string::npos;
        live_saved.clear();
        history_live_draft = false;
    }

    // Prompt stash is global across threads and persisted under home_dir().
    // Entries are oldest-first; restore pops the newest entry.
    std::vector<PromptStashEntry> stashes;
    bool stash_loaded = false;      // true only after a successful load
    bool stash_load_failed = false; // last attempt failed; saves stay refused

    // "@file" autocomplete popup
    bool at_open = false;
    size_t at_token_start = 0;  // byte offset of the '@'
    std::string at_query;
    std::vector<std::string> at_candidates;  // paths relative to active_cwd
    size_t at_index = 0;
    uint64_t at_scan_ms = 0;
    std::string at_scan_dir;
    std::string at_scan_query;

    // "/slash" command popup
    struct SlashPopupItem {
        std::string name;
        std::string desc;
        std::string badge;
        bool insert_only = false;
        bool is_skill = false;
        std::filesystem::path skill_path;
    };
    bool slash_open = false;
    size_t slash_token_start = 0;
    std::string slash_query;
    std::vector<SlashPopupItem> slash_items;
    std::vector<size_t> slash_matches;  // indices into slash_items
    size_t slash_index = 0;
    bool pending_goal_mode = false;
    bool pending_debug_mode = false;
    bool pending_fast_mode = false;
    bool window_submenu_open = false;
    std::vector<PlatformWindow::CapturableWindow> window_menu_items;
    std::vector<std::string> branch_menu;  // non-empty: the plus popover lists these branches
    bool draft_use_worktree = false;

    // Cached visual layout, rebuilt every frame by layout_composer(). Byte
    // ranges reference `text`. Used by handle_event (which has no IRenderer).
    std::vector<LineGeom> visual_lines;
    std::vector<std::vector<size_t>> line_cp_off;  // per line: codepoint boundary offsets
    std::vector<std::vector<float>> line_cp_x;     // per line: x of each boundary (rel. text_x)
    float line_h = 0.f;
    float text_x = 0.f;
    float text_y = 0.f;
    float text_w = 0.f;
    float view_h = 0.f;
    float content_h = 0.f;
    float scroll = 0.f;

    std::pair<size_t, size_t> selection() const {
        if (!has_selection) return {cursor, cursor};
        return {std::min(sel_anchor, cursor), std::max(sel_anchor, cursor)};
    }
    void clear_selection() { has_selection = false; sel_anchor = cursor; }
};

// ---------------------------------------------------------------------------
// Synara chat surface tokens
// The Theme struct declares composer_tray_bg / composer_inner_bg / etc. but
// theme.cpp does not populate them, so we derive the Synara graphite palette
// here from the theme variant (same pattern as ChromeTokens in shell/).
// ---------------------------------------------------------------------------

struct ChatTokens {
    Color chat_surface_bg;      // unified main chat card surface
    Color composer_tray_bg;     // outer tray fill (--composer-tray-tone)
    Color composer_tray_border; // outer tray 1px border (--composer-tray-border)
    Color composer_inner_bg;    // inner composer surface (--composer-surface)
    Color inline_code_bg;       // inline code pill fill
    Color tab_pill_bg;          // ghost "Tab" hint pill fill

    static ChatTokens from(const Theme& tk) noexcept {
        ChatTokens c;
        c.chat_surface_bg = tk.chat_surface_bg;
        c.composer_tray_bg = tk.composer_tray_bg;
        c.composer_tray_border = tk.composer_tray_border;
        c.composer_inner_bg = tk.composer_inner_bg;
        if (tk.variant == ThemeVariant::Dark) {
            c.inline_code_bg = Color::hex(0x272729);
            c.tab_pill_bg = Color::hex(0x252526);
        } else {
            c.inline_code_bg = Color::hex(0xeaeaec);
            c.tab_pill_bg = Color::hex(0xe8e8ea);
        }
        return c;
    }
};

// ---------------------------------------------------------------------------
// Model picker state
// ---------------------------------------------------------------------------

// Shared with background model probes, which may outlive the view.
struct BackendModelsSync {
    std::atomic<bool> dirty{true};  // reload backend-models.json on next picker render
    std::atomic<bool> destroyed{false};
    std::mutex mu;
    std::map<std::string, std::vector<std::string>> api_models;  // guarded by mu
};

struct ModelPickerState {
    float scroll = 0.f;  // model list scroll
    std::string tab;     // provider/backend id; empty = the active model's tab
    std::string query;
    std::string marked;
    size_t active = 0;   // keyboard-highlighted row
    std::string pending;  // choice made outside a thread; composer_send applies it to the new one
    bool reveal_active = false;
    std::string picking_role;  // orchestration: SubagentRole the list and effort set, "" = main model
    bool handoff_on_select = false;  // opened from error-card "Change model"
    // t3code "same prompt, multiple models": picker payloads toggled into the
    // fan-out selection by shift-click (or Shift+Enter). A plain click still
    // switches the active model; the selection never does. Cleared on launch.
    std::set<std::string> fanout_selected;
    // Filled by render for key handling.
    std::vector<std::string> tab_ids;
    std::vector<std::string> row_payloads;
    std::map<std::string, std::vector<std::string>> backend_models;
    std::map<std::string, std::vector<std::string>> api_models;  // native provider -> /models ids
    std::set<std::string> connected;  // native providers with credentials
    bool claude_cli_only = false;     // Anthropic access comes from the Claude CLI sign-in, not an API key
    std::set<std::string> probed;     // ACP backends already asked for models this run
    bool api_listed = false;          // /models fetch started this run
    uint64_t last_providers_revision = 0;
    float tab_scroll = 0.f;
    float tab_max_scroll = 0.f;
    Rect tab_bar_rect{};
    std::shared_ptr<BackendModelsSync> sync = std::make_shared<BackendModelsSync>();
    ~ModelPickerState() { sync->destroyed = true; }
};

// ---------------------------------------------------------------------------
// Per-turn layout cache (virtualization)
// ---------------------------------------------------------------------------

struct TurnLayout {
    uint64_t hash = 0;
    float width = 0.f;
    bool valid = false;
    bool dehydrated = false;
    float height = 0.f;

    // user turn (its text uses text_cache and geoms below)
    float user_card_w = 0.f;
    float user_card_h = 0.f;
    float user_text_h = 0.f;    // visible text height: clamped while collapsed
    bool user_overflows = false;
    float user_images_h = 0.f;  // attached-image chip row (0 when none)

    MdParseCache text_cache;
    std::vector<BlockGeom> geoms;      // aligned with text_cache.blocks
    float worklog_y = 0.f;
    float worklog_h = 0.f;
    float subagents_y = -1.f;   // Codex-style subagent cards; < 0 when absent
    float subagents_h = 0.f;
    bool worklog_live = false;  // turn still running: log shown open under "Working for 6s"
    size_t live_call = std::string::npos;  // work log entry the live tail line shows, if any
    float live_tail_y = 0.f;    // "Thinking" / current call line; only while worklog_live
    struct Note {
        MdParseCache cache;
        std::vector<BlockGeom> geoms;
        float h = 0.f;
    };
    std::vector<Note> notes;  // laid-out narration entries of an open work log, in order
    float edited_files_y = -1.f;  // Synara "Edited N files" card; < 0 when absent
    float edited_files_h = 0.f;
    float actions_y = -1.f;   // message action row (copy); < 0 when absent
    float error_y = -1.f;     // inline error callout; < 0 when absent
    float error_h = 0.f;
    std::vector<LineGeom> error_lines;  // over the turn's `error`
};

// ---------------------------------------------------------------------------
// Transcript text selection (content space)
// ---------------------------------------------------------------------------

// Geometry shared by render_transcript (transcript.cpp) and hit-testing
// (selection.cpp); kept here so the two never drift apart.
constexpr float kColumnMax = 760.f;
constexpr float kTurnGap = 16.f;
constexpr float kContentPadTop = 20.f;
constexpr float kUserPadX = 14.f;
constexpr float kUserPadY = 10.f;
constexpr float kUserFooterH = 23.f;  // time and actions under a sent message
constexpr float kLiveTailH = 24.f;
constexpr float kErrorPad = 10.f;

// Sections of a turn that can hold selected text, in visual order.
enum class SelSection : uint8_t { Block = 0, Error = 1 };

// A caret position in transcript content space. Lexicographic order matches
// visual order, so a selection is a range intersection over these points.
// Offsets are byte offsets into the section's plain text (BlockGeom::plain,
// MdBlock::code, or the turn error).
struct SelPoint {
    size_t turn = 0;
    SelSection section = SelSection::Block;
    size_t block = 0;  // block index within the turn (SelSection::Block only)
    size_t off = 0;
};

inline bool operator<(const SelPoint& a, const SelPoint& b) {
    if (a.turn != b.turn) return a.turn < b.turn;
    if (a.section != b.section) return a.section < b.section;
    if (a.block != b.block) return a.block < b.block;
    return a.off < b.off;
}
inline bool operator==(const SelPoint& a, const SelPoint& b) {
    return a.turn == b.turn && a.section == b.section && a.block == b.block && a.off == b.off;
}

// ---------------------------------------------------------------------------
// Shared layout helpers (need the types above)
// ---------------------------------------------------------------------------

// Vertical gap between two neighbouring markdown blocks; compact inside a user bubble.
float block_gap(const MdBlock& prev, const MdBlock& next, bool compact = false);

// Wraps text into visual lines, splitting on explicit newlines first (never
// passes '\n' to IRenderer::wrap_text). Ranges reference `text`.
inline void wrap_text_block(IRenderer& r, std::string_view text, float max_w, float size, FontStyle style,
                            float line_h, float y0, std::vector<LineGeom>& out) {
    float y = y0;
    size_t i = 0;
    const size_t n = text.size();
    while (true) {
        size_t j = text.find('\n', i);
        if (j == std::string_view::npos) j = n;
        std::string_view seg = text.substr(i, j - i);
        if (seg.empty()) {
            out.push_back(LineGeom{y, line_h, i, i});
            y += line_h;
        } else {
            std::vector<ByteSpan> spans = r.wrap_text(seg, max_w, size, style);
            if (spans.empty()) {
                out.push_back(LineGeom{y, line_h, i, j});
                y += line_h;
            } else {
                for (const ByteSpan& sp : spans) {
                    out.push_back(LineGeom{y, line_h, i + sp.start, i + sp.end});
                    y += line_h;
                }
            }
        }
        if (j >= n) break;
        i = j + 1;
    }
}

inline bool turn_any_running(const TranscriptTurn& t) {
    for (const WorkLogEntry& e : t.work_logs) {
        if (e.running) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Shared chat context
// ---------------------------------------------------------------------------

// Sentinel ChatCtx::hovered_queue_action value for the queued strip header's
// "Resume" button (paused queue only); -1 stays "nothing hovered".
constexpr int kQueueHoverResume = -2;

struct VoiceTranscribeSync {
    std::mutex mu;
    std::atomic<bool> ready{false};
    std::atomic<bool> destroyed{false};
    std::string text;
    std::string error;
};

struct FindMatch {
    size_t turn = 0;
    size_t block = 0;
    size_t cell = 0;  // tables: row * columns + column + 1; 0 elsewhere
    size_t start = 0;
    size_t end = 0;
};

// Find in thread (Cmd+F).
struct FindState {
    bool open = false;
    bool focused = false;
    std::string query;
    std::string marked;  // IME text not committed yet
    std::vector<FindMatch> matches;  // in reading order
    size_t active = 0;
    uint64_t key = 0;    // query + content the matches were computed for
    bool jump = false;   // bring the active match into view on the next frame
    Rect rect;
    AppearTransition appear;
    const FindMatch* current() const { return active < matches.size() ? &matches[active] : nullptr; }
};

struct CodeView {
    Rect rect;
    uint64_t key = 0;  // hash of the code
    float max_scroll = 0.f;
};

struct ChatCtx {
    explicit ChatCtx(AppState& s) : state(s) {}
    ~ChatCtx() { voice_sync->destroyed.store(true, std::memory_order_release); }

    AppState& state;

    // Hit regions, rebuilt every frame (render + render_overlays append).
    std::vector<HitRegion> hits;
    void add_hit(Rect rect, HitKind kind, uint32_t a = 0, std::string payload = {}, uint32_t b = 0) {
        if (rect.empty()) return;
        hits.push_back(HitRegion{rect, kind, a, b, std::move(payload)});
    }
    // For content rendered inside a scrolled/clipped viewport: clamps the hit
    // rect to the visible area so scrolled-out elements cannot intercept clicks.
    void add_hit_clipped(Rect rect, Rect clip, HitKind kind, uint32_t a = 0, std::string payload = {}, uint32_t b = 0) {
        Rect r = rect.intersect(clip);
        if (r.empty()) return;
        hits.push_back(HitRegion{r, kind, a, b, std::move(payload)});
    }

    // Transcript scroll & virtualization
    std::string layout_session;
    std::vector<TurnLayout> turn_layouts;
    float scroll_y = 0.f;      // pixels from content top
    bool stick_bottom = true;  // auto-scroll while streaming
    float content_h = 0.f;
    // Smooth scroll from `from` to `to`; `to` < 0 follows the end of the thread.
    struct { bool active = false; float from = 0.f, to = 0.f, t0 = 0.f; } glide;
    std::vector<float> turn_tops;  // y of each turn inside the content
    size_t last_user_turn = std::string::npos;
    // The message just sent: space is kept below it so that it can sit at the top.
    size_t anchor_turn = std::string::npos;
    float select_scroll_t = -1.f;  // last frame of a drag selection that scrolls the thread

    FindState find;
    std::set<size_t> expanded_user;           // turn indexes shown in full
    std::set<uint64_t> wrapped_code;          // hash of the code
    std::map<uint64_t, float> code_scroll;    // hash of the code -> x
    std::vector<CodeView> code_views;         // sideways-scrolling code on screen, rebuilt every frame

    // Transcript text selection (content space; stable across scroll and
    // append-only streaming). Cleared on click, session switch, or Escape.
    bool transcript_selecting = false;
    bool transcript_has_selection = false;
    SelPoint transcript_sel_anchor{};
    SelPoint transcript_sel_focus{};
    std::string transcript_sel_session;
    Rect transcript_sel_focus_rect;  // screen rect of the focus line (menu anchor)
    Rect sel_menu_rect;              // floating menu bounds (click-through guard)
    // Set by render_turn while drawing markdown blocks so markdown.cpp can
    // attribute highlight quads to the right (turn, block); npos elsewhere.
    size_t sel_render_turn = std::string::npos;
    size_t sel_render_block = std::string::npos;
    size_t render_cell = 0;         // table cell being drawn, numbered as in FindMatch
    size_t sel_render_offset = 0;   // byte offset of current table cell inside table's plain text
    bool render_in_bubble = false;  // code sits on the bubble's own tint
    // Set by ChatView::render; event handlers hit-test text through it.
    IRenderer* renderer = nullptr;

    // Frame geometry (filled by layout_composer / render_transcript)
    Rect transcript_rect;
    Rect tray_rect;          // outer composer tray (wraps inner surface + control bar)
    Rect project_context_rect;  // minimal-draft computer/project/branch chips above input
    Rect composer_rect;      // inner composer surface (text editor card)
    Rect control_rect;       // integrated control bar (inside tray, below inner surface)
    Rect banner_rect;
    Rect model_button_rect;
    Rect mode_button_rect;
    Rect model_picker_rect;
    Rect mode_menu_rect;
    float composer_block_top = 0.f;
    // Updated by layout_composer from AppState::uses_minimal_draft_chrome.
    // Independent composer trays (including a project picker) can remain
    // visible/anchored without inferring promotion from transcript contents.
    bool minimal_draft_chrome = false;
    bool has_plan = false;      // the thread has a plan: show the Plan panel button
    Rect tasks_chip_rect;       // "N/M tasks" chip while a plan is in progress
    std::string tasks_chip_label;
    Rect plus_btn_rect;         // composer '+' trigger rect for anchoring the menu
    Rect plus_menu_rect;        // open '+' menu popover bounds
    Rect plus_button_rect;      // '+' button that toggles it
    Rect goal_bar_rect;         // persistent goal / pending goal mode strip above tray
    Rect question_rect;         // ask_user interactive question card above tray

    // Queued follow-up strip (synara-style per-message Steer/Edit/Delete),
    // docked above the permission banner / composer tray. The queue is polled
    // live every frame by layout_composer into queued_preview.
    Rect queued_strip_rect;
    std::vector<std::string> queued_preview;
    int hovered_queue_action = -1;  // row hover: index*3 + {0 steer, 1 edit, 2 delete};
                                    // kQueueHoverResume = header Resume button

    // Last-error-annotation recovery buttons (always visible on the last error):
    // turn whose error box the pointer is over (-1 = none) and hot button
    // (turn*5 + {0 recall, 1 copy, 2 retry, 3 continue, 4 change_model}).
    int hovered_error_turn = -1;
    int hovered_error_action = -1;

    // Expansion state (stable keys)
    std::set<std::string> expanded_outputs;  // WorkLogEntry.id
    std::set<size_t> expanded_error_details; // turn index whose raw error is expanded
    std::set<std::string> expanded_file_diffs;           // "<turn_idx>:<path>"
    std::map<std::string, std::string> file_diff_cache;  // "<turn_idx>:<path>" -> unified diff text
    uint64_t copied_hash = 0;
    float copied_until_t = -1.f;
    AppearTransition scroll_pill_appear;
    std::shared_ptr<VoiceTranscribeSync> voice_sync = std::make_shared<VoiceTranscribeSync>();
    bool voice_transcribing = false;

    ComposerState composer;
    ModelPickerState model_picker;

    // Control-bar effort meter hover preview (kEffortLevels index, -1 = none).
    int hovered_effort_bar = -1;
    Point mouse{};
    int hovered_hit_index = -1;
    // Per-session composer drafts (synced with SessionMeta::draft on switch).
    std::map<std::string, std::string> drafts_by_session;
    // Model-picker stepped effort slider drag state + control-bar context ring rect.
    bool dragging_effort_slider = false;
    Rect effort_slider_rect;
    Rect effort_bars_rect;
    Rect context_label_rect;
    Rect context_ring_rect;

    // Entrance transitions for transient overlays/cards (epoch bumps per open).
    AppearTransition plus_appear;
    AppearTransition at_appear;
    AppearTransition slash_appear;
    AppearTransition model_picker_appear;
    AppearTransition mode_menu_appear;
    AppearTransition selection_appear;
    AppearTransition question_appear;
    AppearTransition permission_appear;

    struct ImagePreviewState {
        bool open = false;
        std::vector<ImageAttachment> gallery;
        size_t index = 0;
    };
    ImagePreviewState image_preview;
    Rect image_preview_card_rect{};
    Rect hovered_image_rect{};
    std::string hovered_image_tooltip;
    Rect hovered_work_rect{};
    std::string hovered_work_tooltip;
    Rect edit_bar_rect{};
    size_t editing_user_turn = std::string::npos;
    std::string editing_backup_text;
    std::vector<ImageAttachment> editing_backup_images;

    float anim_t = 0.f;  // seconds, from IRenderer::animation_time()
};

// ---------------------------------------------------------------------------
// Module entry points
// ---------------------------------------------------------------------------

// work_log.cpp
float measure_work_log(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, float col_w, TurnLayout& L);
void render_work_log(IRenderer& r, ChatCtx& ctx, TranscriptTurn& t, const TurnLayout& L, size_t turn_idx, Point origin,
                     float col_w, Rect view);
// Last line of a running turn: shimmering "Thinking", or the call of the moment.
void render_live_tail(IRenderer& r, ChatCtx& ctx, const TranscriptTurn& t, const TurnLayout& L, Point origin,
                      float col_w, Rect view);
inline bool waiting_on_user(AppState& st) {
    const auto rt = st.active_runtime();
    return rt && (rt->pending_permission || rt->pending_question);
}

// selection.cpp
void transcript_clear_selection(ChatCtx& ctx);
// False (and clears the selection) when it references a stale session or turn.
bool transcript_selection_valid(ChatCtx& ctx);
// When focus_line_rect is non-null, receives the screen rect of the hit line.
std::optional<SelPoint> transcript_hit_test(ChatCtx& ctx, Point pos,
                                            Rect* focus_line_rect = nullptr);
// Selected sub-range [s,e) of the piece [ps,pe) within the given container.
bool sel_subrange(const ChatCtx& ctx, size_t turn, SelSection section, size_t block,
                  size_t ps, size_t pe, size_t& s, size_t& e);
std::string transcript_selected_text(ChatCtx& ctx);
// Inserts the selected text into the composer as a "> " blockquote block,
// focuses the composer, and leaves the cursor on a fresh line for a comment.
bool quote_selection_into_composer(ChatCtx& ctx);
// Floating Copy/Quote menu anchored to the selection's focus line.
void render_selection_menu(IRenderer& r, ChatCtx& ctx, Rect area);

// Selects the word (or the whole line) under `pos`.
void transcript_select_word(ChatCtx& ctx, Point pos, bool whole_line);

// find.cpp
std::span<const FindMatch> find_matches_in(const ChatCtx& ctx, size_t turn, size_t block, size_t cell);
void find_open(ChatCtx& ctx);
void find_close(ChatCtx& ctx);
void find_step(ChatCtx& ctx, int dir);
bool find_handle_key(ChatCtx& ctx, const InputEvent& ev);
void find_handle_text(ChatCtx& ctx, const InputEvent& ev);
// Recomputes the matches when the query or the thread changed.
void find_update(ChatCtx& ctx);
void render_find_bar(IRenderer& r, ChatCtx& ctx, Rect area);

// transcript.cpp
void ensure_turn_hydrated(ChatCtx& ctx, size_t idx);
void render_transcript(IRenderer& r, ChatCtx& ctx, Rect area);
// Smooth scroll; a negative target goes to the end and keeps following it.
void transcript_glide_to(ChatCtx& ctx, float target);

// markdown.cpp
// Lays out `blocks` downwards from y0 and returns where they end.
float layout_blocks(IRenderer& r, const ChatCtx& ctx, const std::vector<MdBlock>& blocks, float col_w, float y0,
                    std::vector<BlockGeom>& out, bool compact = false);
// Width a block needs, so that a bubble can hug it.
float block_drawn_width(IRenderer& r, const MdBlock& b, const BlockGeom& g);
float code_scroll_x(const ChatCtx& ctx, const std::string& code, float max_scroll);
float code_max_scroll(const BlockGeom& g);

// markdown.cpp: byte offset within g.plain closest to x_rel (relative to the
// line's text origin), mirroring render_text_block's per-span font choices.
size_t text_block_hit_offset(IRenderer& r, const MdBlock& b, const BlockGeom& g,
                             const LineGeom& ln, float x_rel);

// Recovery target for failed-turn error annotations (defined in
// transcript.cpp): the LAST turn of the active thread with a non-empty error
// plus the nearest User turn at or before it — the prompt that failed, which
// "Edit & resend" recalls into the composer. Fields are npos when the active
// thread has no error annotation (or no user prompt before it). anchor_valid
// is false for a missing anchor and for the synthetic summary anchor created
// by compaction; Retry and Edit & resend are hidden in either case, while Copy
// error remains available whenever error_turn is set.
struct ErrorRecoveryTarget {
    size_t error_turn = std::string::npos;
    size_t user_turn = std::string::npos;
    bool anchor_valid = false;
};
ErrorRecoveryTarget find_last_error_recovery(AppState& st);

// composer.cpp
// Measures the bottom block (permission banner + composer card + control
// strip), fills ctx.*_rect and the composer layout cache.
void layout_composer(IRenderer& r, ChatCtx& ctx, Rect bounds);
void render_composer(IRenderer& r, ChatCtx& ctx, Rect bounds);
void render_composer_overlays(IRenderer& r, ChatCtx& ctx, Rect bounds);  // @ and / popups
void render_image_preview_overlay(IRenderer& r, ChatCtx& ctx, Rect bounds);
bool composer_handle_key(ChatCtx& ctx, const InputEvent& ev);
bool composer_handle_text(ChatCtx& ctx, const InputEvent& ev);
void composer_insert_text(ChatCtx& ctx, std::string_view text);
void composer_send(ChatCtx& ctx, FollowUp follow_up = FollowUp::Default);
void run_slash_command(ChatCtx& ctx, const std::string& cmd);
// Adds an image to the outgoing prompt (no-op when the cap is reached).
void composer_add_image(ChatCtx& ctx, ImageAttachment image);
// Removes an image chip without discarding any saved in-progress recall draft.
void composer_remove_image(ChatCtx& ctx, size_t index);
// Attach-button file pick: images become chips, other files insert an @mention.
void composer_attach_file(ChatCtx& ctx, const std::string& path);
// Click inside the composer: focuses and positions the caret from `pos`.
void composer_focus_click(ChatCtx& ctx, Point pos);
// Extends the selection while the left button is held (mouse drag).
void composer_drag_to(ChatCtx& ctx, Point pos);
// Ends a drag selection (mouse up).
void composer_drag_end(ChatCtx& ctx);
// Double-click word selection; whole_line selects the visual line (triple-click).
void composer_select_word(ChatCtx& ctx, Point pos, bool whole_line);
// Moves a recalled/edited queued message into the draft: replaces an empty
// draft, appends on a new line otherwise (synara's edit_queued_turn), and
// focuses the composer.
void composer_apply_queued_edit(ChatCtx& ctx, const std::string& text);
void composer_apply_queued_edit(ChatCtx& ctx, const QueuedTurn& turn);
// Popup acceptance (dispatched from hit regions).
void composer_accept_at(ChatCtx& ctx, const std::string& path);
void composer_accept_slash(ChatCtx& ctx, size_t match_pos);

// model_picker.cpp
void render_model_picker(IRenderer& r, ChatCtx& ctx, Rect bounds);
void model_picker_choose(ChatCtx& ctx, const std::string& payload);
bool model_picker_handle_key(ChatCtx& ctx, const InputEvent& ev);
void model_picker_handle_text(ChatCtx& ctx, const InputEvent& ev);
void model_picker_select_tab(ChatCtx& ctx, const std::string& id);
void render_mode_menu(IRenderer& r, ChatCtx& ctx, Rect bounds);

// Shared session-state accessors (defined in composer.cpp).
PermissionMode current_mode(const ChatCtx& ctx);
std::string current_model_spec(const ChatCtx& ctx);
std::string current_backend(const ChatCtx& ctx);
std::optional<std::string> current_effort(const ChatCtx& ctx);
// Orchestration is on and the current agent supports it.
bool orchestrating(const ChatCtx& ctx);
void model_picker_toggle_orchestration(ChatCtx& ctx);
// "Claude Haiku 5.5" for a picker spec; a bare agent shows its name.
std::string spec_label(const std::string& spec);
// The picker's effort control: the role being picked, else the thread.
void model_picker_set_effort(ChatCtx& ctx, const std::optional<std::string>& effort);

}  // namespace greencode::ui::chat
