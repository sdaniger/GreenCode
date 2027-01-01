#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "greencode/core/agent.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/git.hpp"
#include "greencode/core/orchestrator.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/workspace_meta.hpp"
#include "greencode/ui/engine.hpp"
#include "greencode/ui/i18n.hpp"

namespace greencode::ui {

enum class RouteKind : uint8_t {
    Home,
    Thread,
    Inbox,
    Projects,
    Tasks,
    Workflows,
    PullRequests,
    Plugins,
    Settings,
};

// How a submit behaves while a turn is in flight: Default follows the
// `follow_up` config setting ("steer" unless set to "queue"); Steer and
// Queue are the explicit modifier choices (⌘⇧⏎ / ⌘⌥⏎).
enum class FollowUp : uint8_t { Default, Steer, Queue };

enum class RightTab : uint8_t {
    Explorer,
    Diff,
    Terminal,
    Preview,
    Plan,
    SideChat,
    Launcher,
    Browser,
    Screen,
    SourceControl,
};

enum class SettingsTab : uint8_t {
    General,
    Providers,
    Models,
    Permissions,
    Appearance,
};

// What a thread asks of the user, in the order the sidebar lists it. Every
// place that shows a thread (sidebar, tabs, toasts) uses this and
// draw_thread_state, so a mark always means the same thing.
enum class ThreadState : uint8_t { NeedsYou, Failed, Running, Review, Done };

struct TabItem {
    std::string session_id;
    std::string title;
    std::string provider_hint;
    bool running = false;
    bool unread = false;
};

struct ToastItem {
    uint64_t id = 0;
    std::string title;
    std::string detail;
    bool is_error = false;
    std::optional<ThreadState> state;  // set when the toast is about a thread
    uint64_t expires_at_ms = 0;
};

struct PendingPermission {
    std::string tool;
    std::string summary;
    std::shared_ptr<std::promise<Decision>> reply;
};

struct QuestionChoice {
    std::string label;
    std::string description;
};

struct PendingQuestion {
    std::string question;
    std::vector<QuestionChoice> choices;
    bool allow_custom = true;
    std::shared_ptr<std::promise<std::string>> reply;
};

struct WorkLogEntry {
    std::string id;
    std::string tool_name;
    std::string summary;
    std::string output;
    bool running = true;
    bool is_error = false;
    uint64_t started_ms = 0;
    uint64_t finished_ms = 0;
    bool note = false;  // assistant narration between tool calls; the text is in `summary`
    bool thinking = false;  // a note that is the model's reasoning, never the answer
    bool is_subagent = false;
    std::string subagent_role;
    std::string subagent_backend;
    std::string subagent_model;
    std::string subagent_session_id;
    std::string subagent_branch;
    std::string subagent_status_line;  // live current action while running
    uint32_t subagent_steps = 0;
};

struct TurnFileEdit {
    std::string path;   // display path (relative to cwd when inside workspace)
    int additions = 0;
    int deletions = 0;
    std::string diff;   // optional inline unified diff snippet (fallback outside git)
};

struct TranscriptTurn {
    enum class Kind : uint8_t {
        User,
        Assistant,
    };
    Kind kind = Kind::User;
    std::string text;
    std::string thinking;  // still streaming; moves into work_logs once the next item starts
    std::vector<WorkLogEntry> work_logs;
    bool work_logs_expanded = false;
    uint64_t duration_ms = 0;
    std::string error;  // why the turn failed, shown inline under the reply
    uint32_t image_count = 0;  // user turn: attached images (display chip)
    std::vector<ImageAttachment> images;  // user turn: inline image payloads for previews
    uint64_t timestamp_ms = 0;  // unix ms when the turn started / completed
    std::vector<TurnFileEdit> edited_files;
    bool edited_files_expanded = true;
};

struct ThreadRuntime {
    std::string session_id;
    std::shared_ptr<AgentSession> agent;
    std::vector<TranscriptTurn> turns;
    std::optional<PendingPermission> pending_permission;
    std::optional<PendingQuestion> pending_question;
    Usage usage;  // latest request: how full the context is, not a total
    bool running = false;
};

// One step of an agent plan (ACP `plan` updates or the native todo_write tool).
struct PlanStep {
    enum class State : uint8_t { Pending, Active, Done };
    std::string text;
    State state = State::Pending;
};
// Steps recorded by a plan work-log entry; empty when the entry is not a plan.
std::vector<PlanStep> plan_steps(const WorkLogEntry& entry);
// Unix ms when the thread's running turn began; 0 when unknown.
uint64_t turn_started_ms(AppState& st, const std::string& session_id);
// Newest plan entry in the thread, or nullptr.
const WorkLogEntry* latest_plan_entry(const ThreadRuntime& rt);

// A completed, core-validated side-chat answer waiting for one explicit
// delivery into the parent composer. The request is consumed at most once.
struct SideChatComposerRequest {
    std::string operation_id;
    std::string parent_id;
    std::string side_chat_id;
    std::string quote;
    std::string composer_text;
};

class AppState;
ThreadState thread_state(const AppState& st, const SessionMeta& meta);
ThreadState thread_state(const AppState& st, const std::string& session_id);
const char* thread_state_label(const AppState& st, ThreadState state);
// Marks differ by shape, not only by colour; colour is kept for the two states
// that need the user (NeedsYou, Failed).
void draw_thread_state(IRenderer& r, ThreadState state, Rect box);

// Developer capture only (scripts/ui_capture.sh); see capture_scene.cpp.
void load_capture_scene(AppState& st, std::string_view scene);

class AppState {
public:
    AppState(Config cfg, std::shared_ptr<SessionStore> store, PlatformWindow* window);
    ~AppState();

    Config cfg;
    std::shared_ptr<SessionStore> store;
    std::unique_ptr<WorkspaceDb> db;
    PlatformWindow* window = nullptr;

    // Navigation & Chrome
    RouteKind route = RouteKind::Home;
    SettingsTab settings_tab = SettingsTab::General;
    std::string active_session_id;
    std::string active_backend = "native";
    std::vector<TabItem> tabs;
    std::vector<std::string> nav_history;
    size_t nav_cursor = 0;
    uint64_t location_generation = 0;  // every applied route/thread change, including back/forward
    uint64_t providers_revision = 0;   // bumped when keys, URLs, custom providers/harnesses change

    // Panes
    bool sidebar_open = true;
    float sidebar_width = metrics::SIDEBAR_DEFAULT_WIDTH;
    bool right_dock_open = true;
    float right_dock_width = metrics::INSPECTOR_DEFAULT_WIDTH;
    bool review_wide = false;  // Review takes the window and the chat narrows beside it
    RightTab right_tab = RightTab::Plan;  // the Status pane
    bool composer_has_text = false;       // then Send is the next action, not Review

    // Overlays
    bool command_palette_open = false;
    bool shortcuts_modal_open = false;
    bool model_picker_open = false;
    bool access_picker_open = false;
    bool plus_menu_open = false;
    bool search_focused = false;
    std::string sidebar_filter;

    // Theme
    ThemeVariant theme_variant = ThemeVariant::Dark;

    // Cached Workspace State. `sessions` is the merged visible view: persisted
    // metas plus the AppState-owned ephemeral drafts below. Drafts never have a
    // session-store record until persist_ephemeral_draft succeeds.
    std::vector<SessionMeta> sessions;
    std::map<std::string, SessionMeta> ephemeral_drafts;
    std::vector<std::filesystem::path> projects;
    std::filesystem::path active_cwd;
    std::map<std::string, bool> collapsed_projects;
    std::map<std::string, bool> expanded_projects;
    std::set<std::string> pinned_projects;  // normalized path_key() strings
    bool desktop_state_loaded = false;

    // Live Thread Runtimes (bounded; evicts inactive transcripts)
    std::map<std::string, std::shared_ptr<ThreadRuntime>> runtimes;
    std::shared_ptr<Orchestrator> orchestrator;
    std::vector<ToastItem> toasts;
    uint64_t next_toast_id = 1;

    // Right-dock tabs and file tabs (one per opened file); preview_file is the active one.
    std::vector<RightTab> open_right_tabs = {RightTab::Plan};
    std::vector<std::filesystem::path> open_files;
    std::optional<std::filesystem::path> preview_file;
    int preview_line = 0;                           // 1-based line to show next, 0 = leave
    std::set<std::filesystem::path> unsaved_files;  // edited in the dock, not yet on disk
    uint64_t files_revision = 0;                    // bumped when a turn or a save changed files
    std::optional<std::string> pending_diff_file;
    // Cross-pane handoffs into ChatView composer (drained in ChatView::render).
    std::optional<std::string> pending_composer_insert;
    std::vector<ImageAttachment> pending_composer_images;

    void open_right_tab(RightTab tab);
    void open_review(const std::string& file = "");  // wide, on `file` when given
    void close_right_tab(RightTab tab);

    void reload_sessions();
    void add_project(const std::filesystem::path& dir);
    void toggle_pin_project(const std::filesystem::path& dir);
    bool is_project_pinned(const std::filesystem::path& dir) const;
    void load_desktop_state(bool restore_session = true);
    void save_desktop_state() const;
    bool is_ephemeral_draft(const std::string& session_id) const;
    bool is_temporary_draft(const std::string& session_id) const;
    void set_draft_temporary(const std::string& session_id, bool temporary);
    // Synara-style empty-draft landing: thread tabs, sidebar/environment and
    // right-panel controls plus the centered composer remain, while active
    // thread-scoped title/handoff/project/git/open-in chrome is suppressed.
    // Local slash commands do not clear this state; only promotion does.
    bool uses_minimal_draft_chrome() const;
    // Saves the same draft ID and meta, then atomically (from the UI thread's
    // perspective) promotes it to a persisted session. Failure leaves the
    // draft and its runtime untouched. No project config is written here.
    Result<void> persist_ephemeral_draft(const std::string& session_id);
    // Draft-aware metadata write used by all desktop UI mutators. For a draft
    // it updates only AppState-owned memory; persisted sessions use the store.
    Result<void> save_session_meta(const SessionMeta& meta);
    // Saves cfg to disk and surfaces a toast on failure so settings changes
    // never vanish silently.
    bool save_config();
    // Saves, and open threads use the settings from their next turn on.
    void save_and_apply_config();
    // Memory-only discard; never calls SessionStore::delete_session.
    void discard_ephemeral_draft(const std::string& session_id);
    void navigate(RouteKind r, const std::string& session_id = "");
    void go_back();
    void go_forward();
    bool can_go_back() const noexcept;
    bool can_go_forward() const noexcept;

    std::string create_new_thread(const std::filesystem::path& cwd);
    std::string create_worktree_thread(const std::filesystem::path& repo_cwd, const std::string& branch = "");
    std::string fork_active_thread();
    std::shared_ptr<Orchestrator> ensure_orchestrator();
    std::string launch_pipeline_orchestration(const std::string& goal);
    std::string launch_fanout_orchestration(const std::string& goal);
    std::string launch_orchestration_plan(const OrchestrationPlan& plan);
    void open_thread(const std::string& session_id);
    void close_tab(const std::string& session_id);
    std::shared_ptr<ThreadRuntime> active_runtime();
    std::shared_ptr<ThreadRuntime> ensure_runtime(const std::string& session_id);

    // While a turn runs, `follow_up` picks the action: Default follows the
    // `follow_up` config setting, Steer injects into the running turn and
    // Queue appends to the follow-up queue (t3code behavior).
    // Returns true when the prompt/command was accepted for asynchronous
    // execution or queueing, and false when it was rejected before handoff
    // (including an ephemeral draft's initial metadata-save failure).
    bool send_user_prompt(const std::string& text, std::vector<ImageAttachment> images = {},
                          FollowUp follow_up = FollowUp::Default);
    // Pops the last queued follow-up off the active thread (removing its
    // optimistic transcript bubble) and returns the text + images for the
    // composer draft; nullopt when there is no active thread or the queue is empty.
    std::optional<QueuedTurn> recall_last_queued();
    void cancel_active_turn();
    bool undo_turn_edits(size_t turn_idx);
    void answer_permission(Decision d);
    void answer_question(std::string answer);
    bool start_goal_turn(const std::string& criteria);
    bool control_active_goal(std::string_view action);

    void set_active_model(const std::string& model_spec);
    void set_default_model(const std::string& model_spec);  // for new threads only
    void set_active_mode(PermissionMode mode);
    void set_active_effort(const std::optional<std::string>& effort);
    void toggle_theme();

    void push_toast(std::string title, std::string detail = "", bool is_error = false);
    void open_link(std::string_view url);
    void open_preview_file(const std::filesystem::path& p, int line = 0);
    void close_preview_file(const std::filesystem::path& p);
    // False once per toast lifetime while edits are unsaved, so a second
    // request within that time discards them.
    bool confirm_quit();

    // Called on UI tick / event wakeup to drain events from active AgentSessions.
    // Returns true if UI state changed and needs redraw.
    bool poll_agent_events();
    bool any_running() const noexcept;

private:
    bool confirm_discard(const std::filesystem::path& p);
    std::filesystem::path discard_asked_;
    uint64_t discard_asked_until_ms_ = 0;
};

// A task thread of a parallel run. It is opened from the run itself, so thread
// lists leave it out unless the user pins it.
inline bool is_run_task(const SessionMeta& meta) {
    return meta.orchestration_run_id.has_value() && !meta.pinned;
}

// The Status pane already lists the plan, so the composer drops its tasks chip.
inline bool status_pane_open(const AppState& st) {
    return st.right_dock_open && st.right_tab == RightTab::Plan;
}

inline bool is_ja(const AppState& st) noexcept { return is_ja(st.cfg); }
inline const char* tr(const AppState& st, const char* en, const char* ja_s) noexcept {
    return tr(st.cfg, en, ja_s);
}

// Native /side and /btw parsing and the single-consumer composer handoff used
// by the desktop shell and ChatView. Invalid commands return an engaged optional
// with an empty/invalid prompt so AppState can reject them without a parent send.
// Successful delivery is one-shot per operation; refused delivery is retryable.
std::optional<std::string> side_chat_command_prompt(const std::string& text);
std::optional<SideChatComposerRequest> side_chat_take_composer_request(AppState& st);
bool side_chat_composer_request_valid(const AppState& st,
                                      const SideChatComposerRequest& request);
bool side_chat_mark_composer_delivered(AppState& st,
                                       const SideChatComposerRequest& request);

// Synara-style project selector shared by shell chrome, chat landing/composer,
// command palette and accessibility snapshots. Implemented in shell/top_strip.cpp;
// declarations live here so main.cpp needs no private ShellView/ChatView access.
bool project_picker_is_open(const AppState& st);
void project_picker_set_open(AppState& st, bool open);
void open_project_picker(AppState& st);
void open_project_picker_at(AppState& st, Rect anchor, bool above, bool center);
std::string current_branch_chip_text(AppState& st);
void branch_chip_refresh(AppState& st);  // after a checkout: re-read HEAD on the next frame
std::vector<AccessibilityNode> project_picker_accessibility(AppState& st);

// Component interfaces implemented across shell/, chat/, inspector/, routes/
class ShellView {
public:
    // Value-only view of the last rendered frame for the accessibility
    // publisher. These types deliberately contain no Impl pointers or mutable
    // references; the owning view remains the sole authority for layout/hits.
    struct AccessibilityHit {
        Rect rect{};
        std::string key;
    };

    struct AccessibilityLayout {
        Size viewport{};
        Rect main{};
        Rect inspector{};
        Rect sidebar{};
    };

    struct AccessibilityHits {
        Rect sidebar_panel{};
        Rect sidebar_new_thread{};
        Rect sidebar_toggle{};
        Rect theme_toggle{};
        Rect toolbar_split_pane{};
        Rect sidebar_seam{};
        std::vector<AccessibilityHit> sidebar_threads{};
        std::vector<AccessibilityHit> sidebar_thread_pin{};
        std::vector<AccessibilityHit> sidebar_thread_archive{};
        std::vector<AccessibilityHit> sidebar_thread_unsnooze{};
        Rect sidebar_monitors_header{};
        std::vector<AccessibilityHit> sidebar_monitors{};
        Rect sidebar_side_chat_header{};
        std::vector<AccessibilityHit> sidebar_side_chat_rows{};
        std::vector<AccessibilityHit> sidebar_side_chat_bring_back{};
        // Other current-frame sidebar regions used to fail monitor activation
        // closed on any overlap; monitor rows themselves are not included.
        std::vector<Rect> sidebar_blockers{};
    };

    struct AccessibilitySnapshot {
        const AppState* state = nullptr;
        AccessibilityLayout layout{};
        AccessibilityHits hits{};
        float sidebar_scroll = 0.f;
        bool dragging_sidebar = false;
        bool dragging_inspector = false;
        std::string menu_thread_id;
        std::string open_usage_provider;
        std::string renaming_id;
        std::string approval_reason_run_id;
        // Hubs confirmation is private ShellView modal state. Capture its identity
        // so the publisher can fail closed without duplicating the implementation.
        std::string hub_confirm_remove_id;
        // Project-picker state also lives in the shell's current-frame registry,
        // not in AppState. Capture its public AX nodes here so the publisher does
        // not read that registry behind the snapshot boundary.
        bool project_picker_open = false;
        std::vector<AccessibilityNode> project_picker_nodes{};
    };

    ShellView(AppState& state);
    ~ShellView();

    // Returns a read-only copy of the current frame's AX-relevant state.
    AccessibilitySnapshot accessibility_snapshot() const;

    // Builds monitor-row:<id> nodes only from complete, current-frame sidebar
    // hits. Duplicate ids, stale/scrolled geometry, overlays and any overlap
    // fail closed; a later valid frame can recover without latched state.
    static std::vector<AccessibilityNode> monitor_accessibility_nodes(
        const AccessibilitySnapshot& snapshot,
        bool activation_allowed,
        bool publish_sidebar);

    // Side-chat status and explicit Bring back action use the same current-frame
    // geometry, overlay, duplicate and overlap fail-closed rules.
    static std::vector<AccessibilityNode> side_chat_accessibility_nodes(
        const AccessibilitySnapshot& snapshot,
        bool activation_allowed,
        bool publish_sidebar);

    // Renders TopStrip, Left Rail, Sidebar, overlays (Palette, Shortcuts, Toasts),
    // and computes inner main_rect + inspector_rect for Chat/Routes and InspectorDock.
    void render_frame(
        IRenderer& r,
        Size viewport,
        Rect& out_main_rect,
        Rect& out_inspector_rect);

    void render_overlays(IRenderer& r, Size viewport);
    bool handle_event(const InputEvent& ev, Size viewport);
    bool has_blocking_overlay() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class ChatView {
public:
    struct AccessibilityComposer {
        std::string text;
        bool focused = false;
        bool has_images = false;
        float chips_h = 0.f;
        bool ime_active = false;
        bool has_marked_text = false;
        bool at_open = false;
        bool slash_open = false;
        float line_h = 0.f;
        float text_x = 0.f;
        float text_y = 0.f;
        float text_w = 0.f;
        float view_h = 0.f;
        float content_h = 0.f;
        float scroll = 0.f;
    };

    struct AccessibilitySnapshot {
        const AppState* state = nullptr;
        Rect tray_rect{};
        Rect composer_rect{};
        float composer_block_top = 0.f;
        AccessibilityComposer composer{};
        Rect composer_text_frame{};
        bool composer_text_hit_current = false;
        std::optional<Rect> attach_hit{};
        std::optional<Rect> send_hit{};
        std::optional<Rect> stop_hit{};
        bool queued_preview_empty = true;
    };

    explicit ChatView(AppState& state);
    ~ChatView();

    // Returns a read-only copy of the current frame's AX-relevant state.
    AccessibilitySnapshot accessibility_snapshot() const;

    void render(IRenderer& r, Rect bounds);
    void render_overlays(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);
    void focus_composer();
    void blur_composer();
    void insert_text_into_composer(std::string_view text);
    // Appends without replacing a selection or an in-progress draft.
    void append_text_to_composer(std::string_view text);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class SideChatDeliveryResult : uint8_t { None, Delivered, Refused };
// Consumes at most one pending request and delivers it only while the requested
// parent is active. Refusal never falls back to another thread or auto-sends.
SideChatDeliveryResult side_chat_deliver_composer_request(AppState& st, ChatView& chat);

class InspectorDock {
public:
    explicit InspectorDock(AppState& state);
    ~InspectorDock();

    void set_cwd(const std::filesystem::path& cwd);
    void open_file_preview(const std::filesystem::path& file);
    void refresh();
    void release_unused_memory();

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);
    bool poll_terminal();
    bool editing() const;  // the file editor has the keyboard

    // Image/video shown in the last rendered frame (empty path = none); the
    // platform layer overlays a native view on `rect`.
    struct MediaView {
        std::string path;
        Rect rect{};
        bool video = false;
    };
    MediaView media_view() const;
    Rect browser_rect() const;
    PlatformWindow::ScreenOverlay screen_overlay() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class RoutesView {
public:
    explicit RoutesView(AppState& state);
    ~RoutesView();

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace greencode::ui
