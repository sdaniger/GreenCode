#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "greencode/core/agent.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/git.hpp"
#include "greencode/core/orchestrator.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/workspace_meta.hpp"
#include "greencode/ui/engine.hpp"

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
// `follow_up` config setting ("queue" unless set to "steer"); Steer and
// Queue are the explicit modifier choices (⌘⇧⏎ / ⌘⌥⏎).
enum class FollowUp : uint8_t { Default, Steer, Queue };

enum class RightTab : uint8_t {
    Explorer,
    Diff,
    Terminal,
    Preview,
};

enum class SettingsTab : uint8_t {
    General,
    Providers,
    Models,
    Permissions,
    Appearance,
};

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
    uint64_t expires_at_ms = 0;
};

struct PendingPermission {
    std::string tool;
    std::string summary;
    std::shared_ptr<std::promise<Decision>> reply;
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
};

struct TranscriptTurn {
    enum class Kind : uint8_t {
        User,
        Assistant,
    };
    Kind kind = Kind::User;
    std::string text;
    std::string thinking;
    std::vector<WorkLogEntry> work_logs;
    bool work_logs_expanded = false;
    uint64_t duration_ms = 0;
    std::string error;  // why the turn failed, shown inline under the reply
    uint32_t image_count = 0;  // user turn: attached images (display chip)
};

struct ThreadRuntime {
    std::string session_id;
    std::shared_ptr<AgentSession> agent;
    std::vector<TranscriptTurn> turns;
    std::optional<PendingPermission> pending_permission;
    Usage usage;
    bool running = false;
};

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

    // Panes
    bool sidebar_open = true;
    float sidebar_width = metrics::SIDEBAR_DEFAULT_WIDTH;
    bool right_dock_open = true;
    float right_dock_width = metrics::INSPECTOR_DEFAULT_WIDTH;
    RightTab right_tab = RightTab::Explorer;

    // Overlays
    bool command_palette_open = false;
    bool shortcuts_modal_open = false;
    bool model_picker_open = false;
    bool access_picker_open = false;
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

    // Live Thread Runtimes (bounded; evicts inactive transcripts)
    std::map<std::string, std::shared_ptr<ThreadRuntime>> runtimes;
    std::shared_ptr<Orchestrator> orchestrator;
    std::vector<ToastItem> toasts;
    uint64_t next_toast_id = 1;

    // Right-dock file tabs (one per opened file); preview_file is the active one.
    std::vector<std::filesystem::path> open_files;
    std::optional<std::filesystem::path> preview_file;

    void reload_sessions();
    void add_project(const std::filesystem::path& dir);
    bool is_ephemeral_draft(const std::string& session_id) const;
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
    // optimistic transcript bubble) and returns the text for the composer
    // draft; nullopt when there is no active thread or the queue is empty.
    std::optional<std::string> recall_last_queued();
    void cancel_active_turn();
    void answer_permission(Decision d);

    void set_active_model(const std::string& model_spec);
    void set_active_mode(PermissionMode mode);
    void set_active_effort(const std::optional<std::string>& effort);
    void toggle_theme();

    void push_toast(std::string title, std::string detail = "", bool is_error = false);
    void open_link(std::string_view url);
    void open_preview_file(const std::filesystem::path& p);
    void close_preview_file(const std::filesystem::path& p);

    // Called on UI tick / event wakeup to drain events from active AgentSessions.
    // Returns true if UI state changed and needs redraw.
    bool poll_agent_events();
    bool any_running() const noexcept;
};

// Synara-style project selector shared by shell chrome, chat landing/composer,
// command palette and accessibility snapshots. Implemented in shell/top_strip.cpp;
// declarations live here so main.cpp needs no private ShellView/ChatView access.
bool project_picker_is_open(const AppState& st);
void project_picker_set_open(AppState& st, bool open);
void open_project_picker(AppState& st);
void open_project_picker_at(AppState& st, Rect anchor, bool above, bool center);
std::string current_branch_chip_text(AppState& st);
std::vector<AccessibilityNode> project_picker_accessibility(AppState& st);

// Component interfaces implemented across shell/, chat/, inspector/, routes/
class ShellView {
public:
    ShellView(AppState& state);
    ~ShellView();

    // Renders TopStrip, Left Rail, Sidebar, overlays (Palette, Shortcuts, Toasts),
    // and computes inner main_rect + inspector_rect for Chat/Routes and InspectorDock.
    void render_frame(
        IRenderer& r,
        Size viewport,
        Rect& out_main_rect,
        Rect& out_inspector_rect);

    void render_overlays(IRenderer& r, Size viewport);
    bool handle_event(const InputEvent& ev, Size viewport);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class ChatView {
public:
    explicit ChatView(AppState& state);
    ~ChatView();

    void render(IRenderer& r, Rect bounds);
    void render_overlays(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);
    void focus_composer();
    void insert_text_into_composer(std::string_view text);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class InspectorDock {
public:
    explicit InspectorDock(AppState& state);
    ~InspectorDock();

    void set_cwd(const std::filesystem::path& cwd);
    void open_file_preview(const std::filesystem::path& file);
    void refresh();

    void render(IRenderer& r, Rect bounds);
    bool handle_event(const InputEvent& ev, Rect bounds);
    bool poll_terminal();

    // Image/video shown in the last rendered frame (empty path = none); the
    // platform layer overlays a native view on `rect`.
    struct MediaView {
        std::string path;
        Rect rect{};
        bool video = false;
    };
    MediaView media_view() const;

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
