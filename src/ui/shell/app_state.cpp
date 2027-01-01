// AppState implementation: session/tab/runtime lifecycle, agent event pump,
// navigation history, toasts, deep links, and theme/model/mode mutators.
//
// Ephemeral draft metadata is explicitly owned by AppState. The small amount
// of remaining per-instance bookkeeping needed by the eviction policy (runtime
// LRU order, turn start times, optimistic user-turn commit tracking) lives in
// the file-local registry below, keyed by AppState instance and torn down in
// ~AppState.

#include "internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greencode/core/auth.hpp"
#include "greencode/core/workflow.hpp"
#include "greencode/ui/pr_watch_desktop.hpp"

namespace greencode::ui {
namespace {

// ---------------------------------------------------------------------------
// Per-instance runtime bookkeeping (LRU order, turn timing, commit tracking)
// ---------------------------------------------------------------------------

struct RuntimeBook {
    std::vector<std::string> lru_oldest_first;
    std::map<std::string, uint64_t> turn_started_ms;
    std::map<std::string, size_t> pending_user_commits;
    std::map<std::string, std::map<std::string, std::vector<TurnFileEdit>>> pending_tool_edits;
    std::map<std::string, std::map<std::string, std::pair<int, int>>> pre_turn_git_stats;
};

std::mutex g_book_mu;
std::map<const AppState*, RuntimeBook> g_books;

void book_touch(AppState* st, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto& v = g_books[st].lru_oldest_first;
    v.erase(std::remove(v.begin(), v.end(), id), v.end());
    v.push_back(id);
}

void book_forget(AppState* st, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto it = g_books.find(st);
    if (it == g_books.end()) return;
    auto& b = it->second;
    auto& v = b.lru_oldest_first;
    v.erase(std::remove(v.begin(), v.end(), id), v.end());
    b.turn_started_ms.erase(id);
    b.pending_user_commits.erase(id);
    b.pending_tool_edits.erase(id);
    b.pre_turn_git_stats.erase(id);
}

void book_stash_tool_edits(AppState* st, const std::string& sid, const std::string& tool_id,
                           std::vector<TurnFileEdit> edits) {
    if (tool_id.empty() || edits.empty()) return;
    std::lock_guard<std::mutex> lk(g_book_mu);
    g_books[st].pending_tool_edits[sid][tool_id] = std::move(edits);
}

std::vector<TurnFileEdit> book_take_tool_edits(AppState* st, const std::string& sid,
                                               const std::string& tool_id) {
    if (tool_id.empty()) return {};
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto it = g_books.find(st);
    if (it == g_books.end()) return {};
    auto sit = it->second.pending_tool_edits.find(sid);
    if (sit == it->second.pending_tool_edits.end()) return {};
    auto tit = sit->second.find(tool_id);
    if (tit == sit->second.end()) return {};
    std::vector<TurnFileEdit> out = std::move(tit->second);
    sit->second.erase(tit);
    return out;
}

void book_set_pre_turn_git(AppState* st, const std::string& sid,
                           std::map<std::string, std::pair<int, int>> snap) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    g_books[st].pre_turn_git_stats[sid] = std::move(snap);
}

std::optional<std::map<std::string, std::pair<int, int>>> book_take_pre_turn_git(
    AppState* st, const std::string& sid) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto it = g_books.find(st);
    if (it == g_books.end()) return std::nullopt;
    auto& m = it->second.pre_turn_git_stats;
    auto fit = m.find(sid);
    if (fit == m.end()) return std::nullopt;
    auto out = std::move(fit->second);
    m.erase(fit);
    return out;
}

void book_snapshot_turn_git(AppState* st, const std::string& sid,
                            const std::filesystem::path& cwd) {
    if (cwd.empty() || !git::is_repo(cwd)) return;
    auto res = git::status(cwd);
    if (!res) return;
    std::map<std::string, std::pair<int, int>> snap;
    for (const auto& f : res.value().files) {
        snap[f.path] = {f.additions, f.deletions};
    }
    book_set_pre_turn_git(st, sid, std::move(snap));
}

void book_set_turn_start(AppState* st, const std::string& id, uint64_t ms) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    g_books[st].turn_started_ms[id] = ms;
}

uint64_t book_take_turn_start(AppState* st, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto it = g_books.find(st);
    if (it == g_books.end()) return 0;
    auto& m = it->second.turn_started_ms;
    auto fit = m.find(id);
    if (fit == m.end()) return 0;
    const uint64_t v = fit->second;
    m.erase(fit);
    return v;
}

void book_note_optimistic_turn(AppState* st, const std::string& id, bool added) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto& m = g_books[st].pending_user_commits;
    auto it = m.find(id);
    const size_t cur = it != m.end() ? it->second : 0;
    if (added) {
        m[id] = cur + 1;
    } else if (cur > 1) {
        m[id] = cur - 1;
    } else if (cur == 1) {
        m.erase(it);
    }
}

// Returns true when an optimistic user turn is already on screen for this commit.
bool book_consume_commit(AppState* st, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    auto it = g_books.find(st);
    if (it == g_books.end()) return false;
    auto& m = it->second.pending_user_commits;
    auto fit = m.find(id);
    if (fit == m.end() || fit->second == 0) return false;
    if (fit->second == 1) {
        m.erase(fit);
    } else {
        --fit->second;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Per-instance "Needs you" approval book (workflow runs awaiting an answer)
//
// Same frozen-header constraint as g_books: the state lives in a file-local
// registry keyed by AppState*. Detached answer workers hold a shared_ptr to
// the book, so a worker can never touch a destroyed AppState; ~AppState flags
// destroyed and erases the registry entry.
// ---------------------------------------------------------------------------

struct ApprovalBook {
    std::mutex mu;
    std::vector<PendingApprovalRow> rows;
    uint64_t last_refresh_ms = 0;
    bool loaded = false;
    std::set<std::string> in_flight;               // run ids with a worker out
    std::vector<ApprovalAnswerResult> completed;   // drained on the UI tick
    std::atomic<bool> destroyed{false};
};

std::mutex g_approval_mu;
std::map<const AppState*, std::shared_ptr<ApprovalBook>> g_approvals;

std::shared_ptr<ApprovalBook> approval_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_approval_mu);
    auto& p = g_approvals[st];
    if (!p) p = std::make_shared<ApprovalBook>();
    return p;
}

std::shared_ptr<ApprovalBook> find_approval_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_approval_mu);
    auto it = g_approvals.find(st);
    return it != g_approvals.end() ? it->second : nullptr;
}

// ---------------------------------------------------------------------------
// Per-instance hub book (Synara-style project hubs)
//
// Same file-local-registry pattern as g_books/g_approvals: the cached
// list_hubs() rows live here, keyed by AppState* and torn down in ~AppState,
// so the public AppState header needs no new field. This book is a
// READ-THROUGH UI CACHE ONLY — every mutation goes through the real core API
// (create_hub/bind_hub/remove_hub_by_id), which owns validation, locking,
// persistence, and quarantine; no second store exists. All core calls are
// synchronous on the UI thread: they are small local file reads/writes
// (hubs.json, one SessionMeta per hub, workflow-runs/*.json), throttled to
// shell::kHubRefreshMs on the tick exactly like the approval list; no worker
// threads are involved.
// ---------------------------------------------------------------------------

struct HubBook {
    std::mutex mu;
    std::vector<HubSummary> rows;
    uint64_t last_refresh_ms = 0;
    bool loaded = false;
    std::string last_error;  // last list_hubs() failure; "" when healthy
    // Read-only count of artifacts preserved under hubs/quarantine by the
    // core. The core's list API does not report quarantines in its result, so
    // the UI inspects the quarantine directory (read-only; the core remains
    // the sole writer) to surface a visible notice instead of silently
    // dropping rows. Known core low: a transient EACCES/chmod during
    // quarantine deactivates records without auto-restore; when that makes
    // list_hubs() fail, last_error above carries the visible notice instead.
    size_t quarantined = 0;
    std::atomic<bool> destroyed{false};
};

std::mutex g_hub_mu;
std::map<const AppState*, std::shared_ptr<HubBook>> g_hub_books;

std::shared_ptr<HubBook> hub_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_hub_mu);
    auto& p = g_hub_books[st];
    if (!p) p = std::make_shared<HubBook>();
    return p;
}

std::shared_ptr<HubBook> find_hub_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_hub_mu);
    auto it = g_hub_books.find(st);
    return it != g_hub_books.end() ? it->second : nullptr;
}

// Read-only count of the artifacts the core preserved under
// hubs/quarantine (record-*.json and store-*.json(+reason) files). Never
// writes, never mutates: the core owns that directory exclusively.
size_t count_quarantine_artifacts() {
    std::error_code ec;
    const std::filesystem::path dir = hubs_quarantine_dir();
    if (!std::filesystem::is_directory(dir, ec) || ec) return 0;
    size_t count = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        ++count;
    }
    return count;
}

// Display-relevant comparison for change detection (HubSummary declares no
// operator== and the core header is frozen for this feature).
bool hub_summary_equal(const HubSummary& a, const HubSummary& b) {
    return a.hub.id == b.hub.id && a.hub.project_path == b.hub.project_path &&
           a.hub.coordinator_thread_id == b.hub.coordinator_thread_id &&
           a.hub.coordinator_name == b.hub.coordinator_name &&
           a.hub.coordinator_icon == b.hub.coordinator_icon &&
           a.hub.coordinator_color == b.hub.coordinator_color &&
           a.hub.updated_at_ms == b.hub.updated_at_ms &&
           a.project_exists == b.project_exists &&
           a.pending_approval_count == b.pending_approval_count &&
           a.coordinator_error == b.coordinator_error &&
           a.coordinator.has_value() == b.coordinator.has_value();
}

// ---------------------------------------------------------------------------
// Per-instance toast-action registry (L15: snooze-toast Undo)
//
// Same frozen-header constraint as g_books/g_approvals: ToastItem (app.hpp)
// cannot grow an action field, so the optional action attached to a toast
// lives in a file-local registry keyed by AppState* + toast id. ~AppState
// tears the entry down; toast_prune_actions drops entries whose toast expired
// or was trimmed by the push_toast cap.
// ---------------------------------------------------------------------------

struct ToastBook {
    std::map<uint64_t, ToastAction> actions;  // keyed by toast id
};

std::mutex g_toast_mu;
std::map<const AppState*, ToastBook> g_toast_books;

// ---------------------------------------------------------------------------
// Session / tab / runtime helpers
// ---------------------------------------------------------------------------

const SessionMeta* find_session(const AppState& st, const std::string& id) {
    for (const auto& m : st.sessions) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

SessionMeta* find_session_mut(AppState& st, const std::string& id) {
    for (auto& m : st.sessions) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void upsert_session_meta(AppState& st, const SessionMeta& meta) {
    if (SessionMeta* existing = find_session_mut(st, meta.id)) {
        *existing = meta;
        return;
    }
    st.sessions.push_back(meta);
}

void sync_ephemeral_meta(AppState& st, const SessionMeta& meta) {
    auto draft = st.ephemeral_drafts.find(meta.id);
    if (draft == st.ephemeral_drafts.end()) return;
    draft->second = meta;
    if (SessionMeta* visible = find_session_mut(st, meta.id)) *visible = meta;
}

SessionMeta load_meta(AppState& st, const std::string& id) {
    if (const SessionMeta* m = find_session(st, id)) return *m;
    // Even if a caller removed the merged visible entry, a known draft must
    // never fall through to SessionStore::load_meta (which takes a file lock).
    if (auto draft = st.ephemeral_drafts.find(id); draft != st.ephemeral_drafts.end())
        return draft->second;
    if (st.store) {
        auto loaded = st.store->load_meta(id);
        if (loaded) return std::move(loaded).value();
    }
    SessionMeta meta = SessionMeta::create_new(st.active_cwd, st.cfg.model, "native");
    meta.id = id;
    return meta;
}

SessionMeta new_thread_meta(const AppState& st, const std::filesystem::path& cwd) {
    SessionMeta meta = SessionMeta::create_new(cwd, st.cfg.thread_model(), "native");
    AgentSession::route_to_agent(st.cfg, meta);
    return meta;
}

void ensure_tab(AppState& st, const std::string& session_id) {
    for (const auto& t : st.tabs) {
        if (t.session_id == session_id) return;
    }
    TabItem tab;
    tab.session_id = session_id;
    if (const SessionMeta* m = find_session(st, session_id)) {
        tab.title = m->title;  // empty: the strip names it
        tab.provider_hint = shell::provider_of_thread(*m);
        tab.unread = m->unread;
    }
    auto rit = st.runtimes.find(session_id);
    if (rit != st.runtimes.end() && rit->second) tab.running = rit->second->running;
    st.tabs.push_back(std::move(tab));
}

void answer_pending_permission(ThreadRuntime& rt, Decision d) {
    if (!rt.pending_permission) return;
    if (rt.pending_permission->reply) {
        try {
            rt.pending_permission->reply->set_value(d);
        } catch (const std::future_error&) {
            // Already answered; nothing to do.
        }
    }
    rt.pending_permission.reset();
}

void answer_pending_question(ThreadRuntime& rt, std::string answer) {
    if (!rt.pending_question) return;
    if (rt.pending_question->reply) {
        try {
            rt.pending_question->reply->set_value(std::move(answer));
        } catch (const std::future_error&) {
            // Already answered; nothing to do.
        }
    }
    rt.pending_question.reset();
}

void evict_runtime(AppState& st, const std::string& id) {
    auto it = st.runtimes.find(id);
    if (it == st.runtimes.end()) return;
    if (it->second && it->second->agent) it->second->agent->events().set_notify_callback(nullptr);
    if (it->second && it->second->pending_question) {
        answer_pending_question(*it->second, "");
    }
    st.runtimes.erase(it);
    if (st.store) st.store->evict_from_cache(id);
    greencode::release_unused_memory();
    if (st.window) st.window->release_unused_memory();
    book_forget(&st, id);
}

TranscriptTurn& active_assistant_turn(ThreadRuntime& rt) {
    if (!rt.turns.empty() && rt.turns.back().kind == TranscriptTurn::Kind::Assistant) {
        return rt.turns.back();
    }
    TranscriptTurn turn;
    turn.kind = TranscriptTurn::Kind::Assistant;
    rt.turns.push_back(std::move(turn));
    return rt.turns.back();
}

void push_note(TranscriptTurn& t, std::string& text, bool thinking) {
    const size_t b = text.find_first_not_of(" \t\r\n");
    if (b != std::string::npos) {
        WorkLogEntry note;
        note.note = true;
        note.thinking = thinking;
        note.running = false;
        note.summary = text.substr(b, text.find_last_not_of(" \t\r\n") + 1 - b);
        t.work_logs.push_back(std::move(note));
    }
    text.clear();
}

// Text written before a tool call is narration, not the answer: move it into the
// work log so only the text after the last tool shows as the reply (Synara/Codex).
// Reasoning goes there too, in the order it happened.
void fold_narration(TranscriptTurn& t) {
    push_note(t, t.thinking, true);
    push_note(t, t.text, false);
}

void append_text(TranscriptTurn& t, std::string_view text) {
    push_note(t, t.thinking, true);
    t.text += text;
}

void append_thinking(TranscriptTurn& t, std::string_view text) {
    push_note(t, t.text, false);
    t.thinking += text;
}

// A finished turn whose last text came before a trailing tool (an ACP plan, a final todo
// update) still answers with that text: the last narration becomes the reply.
void settle_answer(TranscriptTurn& t) {
    push_note(t, t.thinking, true);
    if (!t.text.empty()) return;
    for (auto e = t.work_logs.rbegin(); e != t.work_logs.rend(); ++e) {
        if (!e->note || e->thinking) continue;
        t.text = std::move(e->summary);
        t.work_logs.erase(std::next(e).base());
        return;
    }
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string normalize_edit_path(const std::filesystem::path& cwd, std::string_view raw) {
    if (raw.empty()) return {};
    std::string s(raw);
    std::filesystem::path p(s);
    if (!cwd.empty() && p.is_absolute()) {
        std::error_code ec;
        std::filesystem::path rel = std::filesystem::relative(p.lexically_normal(), cwd.lexically_normal(), ec);
        if (!ec && !rel.empty()) {
            const std::string rs = rel.generic_string();
            if (rs.rfind("..", 0) != 0) s = rs;
        }
    } else {
        s = p.lexically_normal().generic_string();
    }
    while (s.rfind("./", 0) == 0) s.erase(0, 2);
    return s;
}

std::vector<std::string_view> split_diff_lines(std::string_view s) {
    std::vector<std::string_view> lines;
    if (s.empty()) return lines;
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t nl = s.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.push_back(s.substr(pos));
            break;
        }
        lines.push_back(s.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

void compute_string_edit_stats(std::string_view old_s, std::string_view new_s,
                               int& out_add, int& out_del, std::string& out_diff) {
    const auto old_lines = split_diff_lines(old_s);
    const auto new_lines = split_diff_lines(new_s);
    const size_t min_n = std::min(old_lines.size(), new_lines.size());
    size_t prefix = 0;
    while (prefix < min_n && old_lines[prefix] == new_lines[prefix]) ++prefix;
    size_t suffix = 0;
    while (suffix < min_n - prefix &&
           old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix]) {
        ++suffix;
    }
    const size_t old_end = old_lines.size() - suffix;
    const size_t new_end = new_lines.size() - suffix;
    out_del = static_cast<int>(old_end - prefix);
    out_add = static_cast<int>(new_end - prefix);

    if (out_add == 0 && out_del == 0) {
        out_diff.clear();
        return;
    }
    const size_t ctx_before = prefix > 0 ? 1 : 0;
    const size_t ctx_after = suffix > 0 ? 1 : 0;
    const size_t hunk_old_len = (old_end - prefix) + ctx_before + ctx_after;
    const size_t hunk_new_len = (new_end - prefix) + ctx_before + ctx_after;
    const size_t start_line = prefix + 1 - ctx_before;
    std::string d = "@@ -" + std::to_string(start_line) + "," + std::to_string(hunk_old_len) +
                    " +" + std::to_string(start_line) + "," + std::to_string(hunk_new_len) + " @@\n";
    size_t emitted = 1;
    constexpr size_t kMaxDiffLines = 60;
    if (ctx_before > 0 && emitted < kMaxDiffLines) {
        d += " ";
        d += old_lines[prefix - 1];
        d += "\n";
        ++emitted;
    }
    for (size_t i = prefix; i < old_end && emitted < kMaxDiffLines; ++i, ++emitted) {
        d += "-";
        d += old_lines[i];
        d += "\n";
    }
    for (size_t i = prefix; i < new_end && emitted < kMaxDiffLines; ++i, ++emitted) {
        d += "+";
        d += new_lines[i];
        d += "\n";
    }
    if (ctx_after > 0 && emitted < kMaxDiffLines) {
        d += " ";
        d += old_lines[old_end];
        d += "\n";
    }
    if (!d.empty() && d.back() == '\n') d.pop_back();
    out_diff = std::move(d);
}

std::string first_json_str(const Json& obj, std::initializer_list<const char*> keys) {
    if (!obj.is_object()) return {};
    for (const char* k : keys) {
        const std::string v = obj.get_str(k);
        if (!v.empty()) return v;
    }
    return {};
}

std::string format_update_steps_plan(const Json& input) {
    if (!input.is_object() || !input["steps"].is_array()) return {};
    std::string out;
    for (const Json& s : input["steps"].as_array()) {
        if (!s.is_object()) continue;
        std::string title = s.get_str("title");
        if (title.empty()) title = s.get_str("content");
        if (title.empty()) continue;
        const std::string status = s.get_str("status");
        out += (status == "done" || status == "completed") ? "[x] "
             : (status == "in_progress")                  ? "[~] "
                                                          : "[ ] ";
        out += title;
        out += "\n";
    }
    if (!out.empty()) out.pop_back();
    return out;
}

void normalize_persisted_tool_block(const std::string& raw_name, const Json& raw_input,
                                    std::string& out_name, std::string& out_plan_output) {
    out_name = raw_name;
    out_plan_output.clear();
    if ((raw_name == "Run update_steps" || raw_name == "update_steps") &&
        raw_input.is_object() && raw_input["steps"].is_array()) {
        out_plan_output = format_update_steps_plan(raw_input);
        if (!out_plan_output.empty()) {
            out_name = "Plan";
            return;
        }
    }
    if (raw_input.is_object() && raw_input.contains("CommandLine")) {
        out_name = "bash";
        return;
    }
    if (raw_name.rfind("File ", 0) == 0) {
        if (raw_input.is_object() &&
            (raw_input.contains("Target") || raw_input.contains("Replacement") ||
             raw_input.contains("Edits") || raw_input.contains("old_string") ||
             raw_input.contains("old_str"))) {
            out_name = "edit_file";
        } else if (raw_input.is_object() &&
                   (raw_input.contains("Content") || raw_input.contains("content"))) {
            out_name = "write_file";
        } else {
            out_name = "read";
        }
        return;
    }
    if (raw_input.is_object() && raw_input.contains("query") &&
        !raw_name.empty() && raw_name.front() == '"') {
        out_name = "web_search";
        return;
    }
    if (raw_name.rfind("Run ", 0) == 0) {
        const std::string stripped = raw_name.substr(4);
        if (stripped == "call_mcp_tool" && raw_input.is_object()) {
            const std::string srv = raw_input.get_str("ServerName");
            const std::string tool = raw_input.get_str("ToolName");
            if (!srv.empty() && !tool.empty()) {
                out_name = "mcp__" + srv + "__" + tool;
                return;
            }
        }
        if (stripped == "exit_plan_mode" || stripped == "call_mcp_tool" ||
            stripped == "invoke_subagent" || stripped.rfind("mcp_", 0) == 0) {
            out_name = stripped;
        }
    }
}

std::vector<TurnFileEdit> extract_tool_edits(const std::string& tool_name, const Json& input,
                                             const std::filesystem::path& cwd) {
    std::vector<TurnFileEdit> out;
    if (!input.is_object()) return out;
    const std::string name = to_lower_ascii(tool_name);

    if (name == "write" || name == "write_file" || name == "create_file") {
        const std::string raw = first_json_str(input, {"path", "Path", "file_path", "file", "TargetFile"});
        if (raw.empty()) return out;
        TurnFileEdit e;
        e.path = normalize_edit_path(cwd, raw);
        const std::string content = first_json_str(input, {"content", "Content"});
        const auto lines = split_diff_lines(content);
        e.additions = static_cast<int>(lines.size());
        e.deletions = 0;
        if (!lines.empty()) {
            std::string d = "@@ -0,0 +1," + std::to_string(lines.size()) + " @@\n";
            const size_t cap = std::min<size_t>(lines.size(), 59);
            for (size_t i = 0; i < cap; ++i) {
                d += "+";
                d += lines[i];
                d += "\n";
            }
            if (!d.empty() && d.back() == '\n') d.pop_back();
            e.diff = std::move(d);
        }
        out.push_back(std::move(e));
        return out;
    }
    if (name == "edit" || name == "edit_file" || name == "str_replace_editor") {
        const std::string raw = first_json_str(input, {"path", "Path", "file_path", "file", "TargetFile"});
        if (input["Edits"].is_array()) {
            for (const auto& item : input["Edits"].as_array()) {
                if (!item.is_object()) continue;
                std::string p = first_json_str(item, {"path", "Path", "file_path", "file"});
                if (p.empty()) p = raw;
                if (p.empty()) continue;
                if (!item["Target"].is_string() || !item["Replacement"].is_string()) continue;
                TurnFileEdit e;
                e.path = normalize_edit_path(cwd, p);
                compute_string_edit_stats(item["Target"].as_string(),
                                          item["Replacement"].as_string(),
                                          e.additions, e.deletions, e.diff);
                out.push_back(std::move(e));
            }
            if (!out.empty()) return out;
        }
        if (raw.empty()) return out;
        const bool has_old_new = (input["old_string"].is_string() && input["new_string"].is_string()) ||
                                 (input["old_str"].is_string() && input["new_str"].is_string());
        const bool has_target_repl = input["Target"].is_string() && input["Replacement"].is_string();
        if (has_old_new || has_target_repl) {
            const std::string& old_s = input["old_string"].is_string()
                                           ? input["old_string"].as_string()
                                           : input["old_str"].is_string()
                                                 ? input["old_str"].as_string()
                                                 : input["Target"].as_string();
            const std::string& new_s = input["new_string"].is_string()
                                           ? input["new_string"].as_string()
                                           : input["new_str"].is_string()
                                                 ? input["new_str"].as_string()
                                                 : input["Replacement"].as_string();
            TurnFileEdit e;
            e.path = normalize_edit_path(cwd, raw);
            compute_string_edit_stats(old_s, new_s, e.additions, e.deletions, e.diff);
            out.push_back(std::move(e));
            return out;
        }
    }
    if (name == "multi_edit" || name == "multiedit") {
        const std::string def_path = first_json_str(input, {"path", "Path", "file_path", "file"});
        const Json& arr = input["edits"];
        if (!arr.is_array()) return out;
        for (const auto& item : arr.as_array()) {
            if (!item.is_object()) continue;
            std::string raw = first_json_str(item, {"path", "Path", "file_path", "file"});
            if (raw.empty()) raw = def_path;
            if (raw.empty()) continue;
            if (!item["old_string"].is_string() || !item["new_string"].is_string()) continue;
            TurnFileEdit e;
            e.path = normalize_edit_path(cwd, raw);
            compute_string_edit_stats(item["old_string"].as_string(),
                                      item["new_string"].as_string(),
                                      e.additions, e.deletions, e.diff);
            out.push_back(std::move(e));
        }
        return out;
    }
    if (name == "replace_file_content") {
        const std::string raw = first_json_str(input, {"TargetFile", "path", "Path", "file_path"});
        if (raw.empty()) return out;
        if (!input["TargetContent"].is_string() || !input["ReplacementContent"].is_string()) return out;
        TurnFileEdit e;
        e.path = normalize_edit_path(cwd, raw);
        compute_string_edit_stats(input["TargetContent"].as_string(),
                                  input["ReplacementContent"].as_string(),
                                  e.additions, e.deletions, e.diff);
        out.push_back(std::move(e));
        return out;
    }
    if (name == "multi_replace_file_content") {
        const std::string raw = first_json_str(input, {"TargetFile", "path", "Path", "file_path"});
        if (raw.empty()) return out;
        const Json& chunks = input["ReplacementChunks"];
        if (!chunks.is_array()) return out;
        for (const auto& ch : chunks.as_array()) {
            if (!ch.is_object()) continue;
            if (!ch["TargetContent"].is_string() || !ch["ReplacementContent"].is_string()) continue;
            TurnFileEdit e;
            e.path = normalize_edit_path(cwd, raw);
            compute_string_edit_stats(ch["TargetContent"].as_string(),
                                      ch["ReplacementContent"].as_string(),
                                      e.additions, e.deletions, e.diff);
            out.push_back(std::move(e));
        }
        return out;
    }
    if (out.empty() && input["_acp_diffs"].is_array()) {
        for (const auto& d : input["_acp_diffs"].as_array()) {
            if (!d.is_object()) continue;
            const std::string raw = d.get_str("path");
            if (raw.empty()) continue;
            TurnFileEdit e;
            e.path = normalize_edit_path(cwd, raw);
            compute_string_edit_stats(d.get_str("oldText"), d.get_str("newText"),
                                      e.additions, e.deletions, e.diff);
            out.push_back(std::move(e));
        }
    }
    return out;
}

void merge_turn_file_edit(std::vector<TurnFileEdit>& list, TurnFileEdit edit) {
    if (edit.path.empty()) return;
    for (auto& cur : list) {
        if (cur.path != edit.path) continue;
        cur.additions += edit.additions;
        cur.deletions += edit.deletions;
        if (!edit.diff.empty() && cur.diff.size() < 4096) {
            if (!cur.diff.empty()) cur.diff += "\n";
            const size_t room = 4096 - cur.diff.size();
            if (edit.diff.size() <= room) cur.diff += edit.diff;
            else cur.diff.append(edit.diff, 0, room);
        }
        return;
    }
    list.push_back(std::move(edit));
}

bool is_subagent_tool_name(std::string_view name) {
    return name == "spawn_subagent" || name == "delegate_task" ||
           name == "Agent" || name == "Task" ||
           name == "invoke_subagent" || name == "subagent";
}

void populate_subagent_from_input(WorkLogEntry& e, const Json& input, const std::string& tool_name) {
    if (!is_subagent_tool_name(tool_name)) return;
    e.is_subagent = true;
    if (!input.is_object()) return;
    if (e.subagent_role.empty()) {
        std::string r = first_json_str(input, {"role", "Role", "description", "title", "TypeName"});
        e.subagent_role = std::move(r);
    }
    if (e.subagent_backend.empty()) {
        std::string b = first_json_str(input, {"backend", "harness"});
        if (b.empty()) b = "native";
        e.subagent_backend = std::move(b);
    }
    if (e.subagent_model.empty()) {
        e.subagent_model = first_json_str(input, {"model", "Model"});
    }
    if (e.summary.empty()) {
        std::string p = first_json_str(input, {"prompt", "Prompt", "task"});
        if (!p.empty()) e.summary = shell::one_line(p);
    }
}

// A helper may end after the user steered, so its card can sit in an earlier turn.
WorkLogEntry* find_running_log(ThreadRuntime& rt, const std::string& id) {
    for (auto turn = rt.turns.rbegin(); turn != rt.turns.rend(); ++turn) {
        for (auto w = turn->work_logs.rbegin(); w != turn->work_logs.rend(); ++w) {
            if (w->id == id && w->running) return &*w;
        }
    }
    return nullptr;
}

void parse_subagent_output_header(WorkLogEntry& e) {
    if (!e.is_subagent || e.output.rfind("[subagent ", 0) != 0) return;
    const size_t close_br = e.output.find(']');
    if (close_br == std::string::npos || close_br > 320) return;
    const std::string_view hdr(e.output.data() + 10, close_br - 10);
    size_t pos = 0;
    while (pos < hdr.size()) {
        while (pos < hdr.size() && hdr[pos] == ' ') ++pos;
        if (pos >= hdr.size()) break;
        const size_t end = hdr.find(' ', pos);
        const std::string_view tok = (end == std::string_view::npos)
                                         ? hdr.substr(pos)
                                         : hdr.substr(pos, end - pos);
        const size_t eq = tok.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view k = tok.substr(0, eq);
            const std::string_view v = tok.substr(eq + 1);
            if (k == "session" && !v.empty()) e.subagent_session_id = std::string(v);
            else if (k == "harness" && !v.empty()) e.subagent_backend = std::string(v);
            else if (k == "branch" && !v.empty()) e.subagent_branch = std::string(v);
            else if (k == "role" && !v.empty() && e.subagent_role.empty()) {
                std::string r(v);
                std::replace(r.begin(), r.end(), '_', ' ');
                e.subagent_role = std::move(r);
            } else if (k == "steps" && !v.empty()) {
                e.subagent_steps = static_cast<uint32_t>(std::max(0, std::atoi(std::string(v).c_str())));
            }
        }
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    size_t body = close_br + 1;
    if (body < e.output.size() && e.output[body] == '\n') ++body;
    e.output.erase(0, body);
}

bool is_plan_tool(std::string_view tool_name) noexcept {
    return tool_name == "Plan" || tool_name == "todo_write";
}

bool is_subagent_entry(const WorkLogEntry& e) noexcept {
    return e.is_subagent || !e.subagent_role.empty() || !e.subagent_session_id.empty() ||
           e.tool_name == "spawn_subagent" || e.tool_name == "spawn_subagents" ||
           e.tool_name == "Agent" || e.tool_name == "Task";
}

// Keep enough bytes for work_log's 1600-char / 12-line preview (and 16-line subagent cards)
// while dropping megabytes of raw tool output from UI RAM. Never touches disk JSONL.
void truncate_worklog_output(WorkLogEntry& e) {
    if (is_plan_tool(e.tool_name)) return;
    const size_t limit = is_subagent_entry(e) ? 4096 : 2048;
    if (e.output.size() <= limit) return;
    size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(e.output[cut]) & 0xC0) == 0x80) --cut;
    e.output.resize(cut);
    e.output += "\n...";
    e.output.shrink_to_fit();
}

void sort_turn_file_edits(std::vector<TurnFileEdit>& list) {
    std::sort(list.begin(), list.end(),
              [](const TurnFileEdit& a, const TurnFileEdit& b) { return a.path < b.path; });
}

// Convert a persisted transcript into display turns. Tool-result messages are
// folded into the originating assistant turn's work logs, and consecutive
// assistant messages merge into one turn (matching live streaming behavior).
std::vector<TranscriptTurn> turns_from_messages(const std::vector<Message>& messages,
                                                const std::filesystem::path& cwd = {}) {
    std::map<std::string, const Block*> tool_results;
    for (const auto& m : messages) {
        if (m.role != Role::User) continue;
        for (const auto& b : m.content) {
            if (b.kind == Block::Kind::ToolResult) tool_results[b.tool_use_id] = &b;
        }
    }

    std::vector<TranscriptTurn> turns;
    uint64_t asked_ms = 0;  // when the user turn the current reply answers was sent
    for (const auto& m : messages) {
        if (m.role == Role::User) {
            std::string text;
            uint32_t image_count = 0;
            std::vector<ImageAttachment> turn_images;
            for (const auto& b : m.content) {
                if (b.kind == Block::Kind::Text) {
                    if (!text.empty()) text += "\n";
                    text += b.text;
                } else if (b.kind == Block::Kind::Image) {
                    ++image_count;
                    ImageAttachment img;
                    img.mime_type = b.mime_type;
                    img.data_base64 = b.data_base64;
                    img.name = image_count == 1 ? "image" : ("image " + std::to_string(image_count));
                    turn_images.push_back(std::move(img));
                }
            }
            if (text.empty() && image_count == 0) continue;  // pure tool-result message
            asked_ms = m.timestamp_ms;
            if (!turns.empty()) settle_answer(turns.back());
            TranscriptTurn turn;
            turn.kind = TranscriptTurn::Kind::User;
            turn.text = std::move(text);
            turn.image_count = image_count;
            turn.images = std::move(turn_images);
            turn.timestamp_ms = m.timestamp_ms;
            turns.push_back(std::move(turn));
            continue;
        }

        TranscriptTurn* target = nullptr;
        if (!turns.empty() && turns.back().kind == TranscriptTurn::Kind::Assistant) {
            target = &turns.back();
        } else {
            TranscriptTurn turn;
            turn.kind = TranscriptTurn::Kind::Assistant;
            turn.timestamp_ms = m.timestamp_ms;
            turns.push_back(std::move(turn));
            target = &turns.back();
        }
        if (m.timestamp_ms > 0) target->timestamp_ms = m.timestamp_ms;
        if (asked_ms > 0 && m.timestamp_ms > asked_ms) target->duration_ms = m.timestamp_ms - asked_ms;
        // Persisted failed-turn annotation: an assistant message with empty content
        // whose error string says why the turn failed. Attach it to the target turn,
        // merging into the last assistant turn like any other assistant message; when
        // it follows a user message the fresh turn created above carries just the
        // error, which puts the error bubble right after the user bubble. The turn is
        // kept by the empty-turn drop below because its error is non-empty.
        if (!m.error.empty()) {
            if (!target->error.empty()) target->error += "\n";
            target->error += m.error;
        }
        for (const auto& b : m.content) {
            switch (b.kind) {
                case Block::Kind::Text:
                    append_text(*target, target->text.empty() ? "" : "\n");
                    target->text += b.text;
                    break;
                case Block::Kind::Thinking:
                    append_thinking(*target, target->thinking.empty() ? "" : "\n");
                    target->thinking += b.text;
                    break;
                case Block::Kind::ToolUse: {
                    fold_narration(*target);
                    WorkLogEntry entry;
                    entry.id = b.id;
                    std::string norm_name;
                    std::string plan_output;
                    normalize_persisted_tool_block(b.name, b.input, norm_name, plan_output);
                    entry.tool_name = norm_name;
                    entry.summary = shell::relative_to(shell::summarize_tool_input(b.input), cwd);
                    entry.running = false;
                    entry.started_ms = m.timestamp_ms;
                    entry.finished_ms = m.timestamp_ms;
                    populate_subagent_from_input(entry, b.input, norm_name);
                    auto it = tool_results.find(b.id);
                    if (it != tool_results.end()) {
                        entry.output = it->second->text;
                        entry.is_error = it->second->is_error;
                        parse_subagent_output_header(entry);
                        truncate_worklog_output(entry);
                    }
                    if (!plan_output.empty()) {
                        entry.output = std::move(plan_output);
                        entry.is_error = false;
                    }
                    if (!entry.is_error) {
                        for (auto& fe : extract_tool_edits(norm_name, b.input, cwd)) {
                            merge_turn_file_edit(target->edited_files, std::move(fe));
                        }
                    }
                    target->work_logs.push_back(std::move(entry));
                    break;
                }
                default:
                    break;
            }
        }
    }
    if (!turns.empty()) settle_answer(turns.back());
    for (auto& t : turns) {
        if (!t.edited_files.empty()) sort_turn_file_edits(t.edited_files);
    }
    // Drop assistant turns that ended up completely empty. A turn carrying only a
    // persisted error annotation is kept: it is the error bubble of a failed turn.
    turns.erase(std::remove_if(turns.begin(), turns.end(),
                               [](const TranscriptTurn& t) {
                                   return t.kind == TranscriptTurn::Kind::Assistant &&
                                          t.text.empty() && t.work_logs.empty() && t.error.empty();
                               }),
                turns.end());
    return turns;
}

// ---------------------------------------------------------------------------
// Durable monitor book (minimal desktop slice)
//
// Workers own only a shared_ptr to this book and its EventQueue. They never
// capture AppState, SessionStore, or PlatformWindow, so ~AppState can erase the
// registry entry immediately after the PR-watch join without racing a window or
// store teardown. All visible state transitions are drained on the UI thread.
// ---------------------------------------------------------------------------

struct MonitorSweepCompletion {
    bool ok = false;
    bool skipped = false;  // typed frontend-lock contention, never string inference
    std::string error;
    std::vector<MonitorRunOutcome> outcomes;
};

struct MonitorBook {
    MonitorBook() : home(home_dir()), events(std::make_shared<EventQueue>()) {}

    std::mutex mu;
    uint64_t last_sweep_ms = 0;
    bool sweep_in_flight = false;
    std::string last_sweep_error;
    std::vector<MonitorStatusRow> rows;
    std::vector<MonitorSweepCompletion> completed;
    std::filesystem::path home;
    std::shared_ptr<EventQueue> events;
    std::atomic<bool> destroyed{false};
};

std::mutex g_monitor_mu;
std::map<const AppState*, std::shared_ptr<MonitorBook>> g_monitor_books;
constexpr const char* kMonitorSweepContentionMessage = "monitor sweep already in progress";

std::shared_ptr<MonitorBook> monitor_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_monitor_mu);
    auto& book = g_monitor_books[st];
    if (!book) book = std::make_shared<MonitorBook>();
    return book;
}

std::shared_ptr<MonitorBook> find_monitor_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_monitor_mu);
    const auto it = g_monitor_books.find(st);
    return it != g_monitor_books.end() ? it->second : nullptr;
}

std::string monitor_bounded_text(std::string text, size_t limit = 2000) {
    if (text.size() <= limit) return text;
    shell::utf8_cut_to(text, limit);
    text += "...";
    return text;
}

std::string monitor_display_name(const Monitor& monitor) {
    return monitor.name.empty() ? monitor.id : monitor.name;
}

MonitorStatusRow& monitor_row_locked(MonitorBook& book, const std::string& id,
                                     const std::string& name) {
    auto it = std::find_if(book.rows.begin(), book.rows.end(), [&](const MonitorStatusRow& row) {
        return row.id == id;
    });
    if (it == book.rows.end()) {
        book.rows.push_back(MonitorStatusRow{});
        it = std::prev(book.rows.end());
        it->id = id;
        it->name = name.empty() ? id : name;
        it->status = "scheduled";
    } else if (!name.empty()) {
        it->name = name;
    }
    return *it;
}

std::string monitor_status_for(const Monitor& monitor) {
    if (monitor.last_status == "running") return "Working";
    if (monitor.last_status == "success") return "success";
    if (monitor.last_status == "failed") return "failed";
    if (!monitor.stop_reason.empty()) return "stopped";
    return monitor.enabled ? "scheduled" : "stopped";
}

void monitor_apply_locked(MonitorBook& book, const Monitor& monitor) {
    auto& row = monitor_row_locked(book, monitor.id, monitor_display_name(monitor));
    row.status = monitor_status_for(monitor);
    row.running = monitor.last_status == "running";
    row.stop_reason = monitor.stop_reason;
    row.file_issue = false;
    row.detail = monitor_bounded_text(!monitor.last_error.empty() ? monitor.last_error
                                                                  : monitor.last_output);
}

bool monitor_handle_event(AppState& st, const Event& event,
                          const std::shared_ptr<MonitorBook>& book) {
    if (event.kind != Event::Kind::Notify || event.id.empty() ||
        (event.name != kMonitorWakeEvent && event.name != kMonitorNotificationEvent)) {
        return false;
    }

    const bool wake = event.name == kMonitorWakeEvent;
    bool error = event.is_error;
    std::string toast_title;
    std::string toast_detail;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        auto& row = monitor_row_locked(*book, event.id, event.input.get_str("monitor_name"));
        if (wake) {
            row.running = true;
            row.status = "Working";
            row.detail = monitor_bounded_text(event.text);
            row.stop_reason.clear();
            row.file_issue = false;
            return true;
        }

        const auto parsed = Monitor::from_json_strict(event.input["monitor"]);
        if (parsed.ok) {
            monitor_apply_locked(*book, parsed.value());
        } else {
            row.running = false;
            row.status = event.is_error ? "failed" : "stopped";
            row.detail = monitor_bounded_text(event.text);
        }
        const std::string outcome_error = event.input.get_str("error");
        const bool file_issue = event.input.get_bool("file_issue", false);
        if (event.is_error || !outcome_error.empty() || file_issue) error = true;
        if (!outcome_error.empty()) row.detail = monitor_bounded_text(outcome_error);
        if (file_issue) {
            row.status = "file error";
            row.file_issue = true;
        } else if (error) {
            row.status = "failed";
        }
        row.running = false;
        row.unread = true;
        row.stop_reason = event.input.get_str("stop_reason");
        if (row.detail.empty()) row.detail = monitor_bounded_text(event.text);

        const bool stopped = event.input.get_bool("stopped", false);
        const bool fired = event.input.get_bool("fired", false);
        toast_title = file_issue ? "Monitor file error"
                      : error   ? "Monitor failed"
                      : fired   ? "Monitor succeeded"
                      : stopped ? "Monitor stopped"
                                : "Monitor notification";
        toast_detail = monitor_bounded_text(event.text.empty() ? row.detail : event.text);
    }

    // No native banner and no implicit session/tab unread fallback in this
    // slice. The monitor row itself carries the unread bit explicitly.
    st.push_toast(std::move(toast_title), std::move(toast_detail), error);
    return true;
}

// Nonblocking desktop companion to the core's blocking monitors/.sweep.lock.
// Only flock contention sets skipped=true. Open/chmod/fcntl/filesystem errors
// remain ordinary visible failures rather than being misreported as a skip.
class MonitorFrontendSweepLock {
public:
    ~MonitorFrontendSweepLock() {
        if (fd_ >= 0) {
            (void)::flock(fd_, LOCK_UN);
            (void)::close(fd_);
        }
    }

    bool acquire(const std::filesystem::path& home, std::string& error, bool& skipped) {
        std::error_code ec;
        std::filesystem::create_directories(home, ec);
        if (ec) {
            error = "cannot create monitor sweep lock directory: " + ec.message();
            return false;
        }
        const std::filesystem::path path = home / "monitors-frontend-sweep.lock";
        int flags = O_RDWR | O_CREAT;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        do {
            fd_ = ::open(path.c_str(), flags, 0600);
        } while (fd_ < 0 && errno == EINTR);
        if (fd_ < 0) {
            error = "cannot open monitor frontend sweep lock: " +
                    std::string(std::strerror(errno));
            return false;
        }
        if (::fchmod(fd_, 0600) != 0) {
            error = "cannot chmod monitor frontend sweep lock: " +
                    std::string(std::strerror(errno));
            (void)::close(fd_);
            fd_ = -1;
            return false;
        }
        if (::fcntl(fd_, F_SETFD, FD_CLOEXEC) != 0) {
            error = "cannot set close-on-exec on monitor frontend sweep lock: " +
                    std::string(std::strerror(errno));
            (void)::close(fd_);
            fd_ = -1;
            return false;
        }
        while (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EINTR) continue;
            const int lock_errno = errno;
            if (lock_errno == EWOULDBLOCK || lock_errno == EAGAIN) {
                error = kMonitorSweepContentionMessage;
                skipped = true;
            } else {
                error = "cannot lock monitor frontend sweep: " +
                        std::string(std::strerror(lock_errno));
            }
            (void)::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    MonitorFrontendSweepLock(const MonitorFrontendSweepLock&) = delete;
    MonitorFrontendSweepLock& operator=(const MonitorFrontendSweepLock&) = delete;
    MonitorFrontendSweepLock() = default;

private:
    int fd_ = -1;
};

void monitor_sweep_worker(std::shared_ptr<MonitorBook> book, uint64_t now_ms,
                          std::shared_ptr<EventQueue> events) {
    MonitorSweepCompletion completion;
    if (home_dir() != book->home) {
        completion.error = "monitor home changed before sweep";
    } else {
        MonitorFrontendSweepLock frontend_lock;
        std::string lock_error;
        bool lock_skipped = false;
        if (!frontend_lock.acquire(book->home, lock_error, lock_skipped)) {
            completion.error = std::move(lock_error);
            completion.skipped = lock_skipped;
        } else if (home_dir() != book->home) {
            completion.error = "monitor home changed before sweep";
        } else {
            try {
                auto swept = run_due_monitors(now_ms, MonitorRunner{}, events.get());
                completion.ok = swept.ok;
                completion.error = swept.err;
                if (swept.ok) {
                    completion.outcomes = std::move(swept.value());
                } else if (completion.error.empty()) {
                    completion.error = "monitor sweep failed";
                }
            } catch (const std::exception& error) {
                completion.error = std::string("monitor sweep threw: ") + error.what();
            } catch (...) {
                completion.error = "monitor sweep threw an unknown exception";
            }
        }
    }
    std::lock_guard<std::mutex> lk(book->mu);
    if (!book->destroyed.load(std::memory_order_acquire)) {
        book->completed.push_back(std::move(completion));
    }
    book->sweep_in_flight = false;
}

std::vector<MonitorStatusRow> monitor_status_rows_impl(const AppState& st) {
    const auto book = find_monitor_book(&st);
    if (!book) return {};
    std::lock_guard<std::mutex> lk(book->mu);
    return book->rows;
}

bool monitor_sweep_in_flight_impl(const AppState& st) {
    const auto book = find_monitor_book(&st);
    if (!book) return false;
    std::lock_guard<std::mutex> lk(book->mu);
    return book->sweep_in_flight;
}

bool mark_monitor_read_impl(AppState& st, const std::string& id) {
    const auto book = find_monitor_book(&st);
    if (!book) return false;
    MonitorStatusRow row;
    bool was_unread = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        auto it = std::find_if(book->rows.begin(), book->rows.end(),
                               [&](const MonitorStatusRow& candidate) {
                                   return candidate.id == id;
                               });
        if (it == book->rows.end()) return false;
        was_unread = it->unread;
        it->unread = false;
        row = *it;
    }
    st.push_toast(row.name, row.detail.empty() ? row.status : row.detail,
                  row.status == "failed" || row.status == "file error");
    return was_unread;
}

bool poll_monitors_impl(AppState& st, uint64_t now_ms) {
    const auto book = monitor_book(&st);
    bool changed = false;
    std::shared_ptr<EventQueue> events;
    std::vector<MonitorSweepCompletion> completions;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        events = book->events;
        completions.swap(book->completed);
    }

    // Notifications precede completions so even a fast command presents
    // Working -> final status in order when both arrive between two UI ticks.
    for (const auto& event : events->drain()) {
        if (monitor_handle_event(st, event, book)) changed = true;
    }

    struct ToastRequest {
        std::string title;
        std::string detail;
        bool error = false;
    };
    std::vector<ToastRequest> toast_requests;
    for (const auto& completion : completions) {
        if (!completion.ok) {
            bool new_error = false;
            {
                std::lock_guard<std::mutex> lk(book->mu);
                if (completion.error != book->last_sweep_error) {
                    book->last_sweep_error = completion.error;
                    new_error = !completion.error.empty() && !completion.skipped;
                }
            }
            if (new_error) {
                toast_requests.push_back(
                    {"Monitor sweep failed", monitor_bounded_text(completion.error), true});
            }
            continue;
        }

        std::set<std::string> seen;
        for (const auto& outcome : completion.outcomes) {
            if (outcome.monitor_id.empty()) continue;
            seen.insert(outcome.monitor_id);
            bool file_toast = false;
            bool error_toast = false;
            std::string file_error;
            std::string outcome_error_text;
            {
                std::lock_guard<std::mutex> lk(book->mu);
                auto& row = monitor_row_locked(*book, outcome.monitor_id, outcome.monitor_name);
                const std::string bounded_error = monitor_bounded_text(outcome.error);
                if (outcome.file_issue) {
                    file_toast = !row.file_issue || row.detail != bounded_error;
                    row.file_issue = true;
                    row.running = false;
                    row.status = "file error";
                    row.detail = bounded_error;
                    row.unread = true;
                    file_error = row.detail;
                } else {
                    const bool already_presented = !bounded_error.empty() &&
                                                   row.status == "failed" &&
                                                   row.detail == bounded_error;
                    monitor_apply_locked(*book, outcome.monitor);
                    if (!outcome.error.empty()) {
                        row.status = "failed";
                        row.detail = bounded_error;
                        row.unread = true;
                        error_toast = !already_presented;
                        outcome_error_text = row.detail;
                    }
                }
            }
            if (file_toast) {
                toast_requests.push_back({"Monitor file error", file_error, true});
            } else if (error_toast) {
                toast_requests.push_back({"Monitor sweep error", outcome_error_text, true});
            }
        }
        // A successful sweep is a complete snapshot. Never drop the last good
        // rows after a failed sweep or a typed contention skip.
        std::lock_guard<std::mutex> lk(book->mu);
        book->last_sweep_error.clear();
        book->rows.erase(std::remove_if(book->rows.begin(), book->rows.end(),
                                        [&](const MonitorStatusRow& row) {
                                            return seen.find(row.id) == seen.end();
                                        }),
                         book->rows.end());
    }
    for (auto& request : toast_requests) {
        st.push_toast(std::move(request.title), std::move(request.detail), request.error);
    }
    if (!completions.empty() || !toast_requests.empty()) changed = true;

    bool launch = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        const bool due = !book->sweep_in_flight &&
                         (book->last_sweep_ms == 0 || now_ms < book->last_sweep_ms ||
                          now_ms - book->last_sweep_ms >= shell::kMonitorSweepIntervalMs);
        if (due && !book->destroyed.load(std::memory_order_acquire)) {
            // Metadata-only probe avoids workers in the common no-monitors
            // case. Any probe error goes through the real core on the worker.
            std::error_code ec;
            bool present = home_dir() != book->home;
            if (!present) present = std::filesystem::exists(monitors_dir(), ec);
            if (present || ec) {
                book->sweep_in_flight = true;
                book->last_sweep_ms = now_ms;
                launch = true;
            } else {
                book->last_sweep_ms = now_ms;
            }
        }
    }
    if (launch) {
        changed = true;
        try {
            std::thread([book, now_ms, events]() {
                monitor_sweep_worker(book, now_ms, events);
            }).detach();
        } catch (const std::exception& error) {
            {
                std::lock_guard<std::mutex> lk(book->mu);
                book->sweep_in_flight = false;
                book->last_sweep_error = error.what();
            }
            st.push_toast("Monitor sweep failed", error.what(), true);
        }
    }
    return changed;
}

// ---------------------------------------------------------------------------
// Forked one-prompt side chats (minimal desktop slice)
// ---------------------------------------------------------------------------

enum class SideChatWorkerKind : uint8_t { None, Run, BringBack };

struct SideChatCompletion {
    SideChatWorkerKind kind = SideChatWorkerKind::None;
    std::string operation_id;
    bool ok = false;
    std::string error;
    std::optional<SideChatResult> run_result;
    std::optional<SideChatBringBack> bring_back_result;
    std::vector<SideChatRecord> records;  // failure-path correlation only
};

struct SideChatLocation {
    RouteKind route = RouteKind::Home;
    std::string session_id;
    size_t nav_cursor = 0;
    size_t nav_history_size = 0;
    uint64_t generation = 0;
};

SideChatLocation side_chat_location_snapshot(const AppState& st) {
    return SideChatLocation{st.route, st.active_session_id, st.nav_cursor,
                            st.nav_history.size(), st.location_generation};
}

bool side_chat_location_matches(const AppState& st, const SideChatLocation& expected) {
    return st.route == expected.route && st.active_session_id == expected.session_id &&
           st.nav_cursor == expected.nav_cursor &&
           st.nav_history.size() == expected.nav_history_size &&
           st.location_generation == expected.generation;
}

struct SideChatBook {
    std::mutex mu;
    uint64_t next_operation_id = 0;
    SideChatWorkerKind worker_kind = SideChatWorkerKind::None;
    bool worker_active = false;  // physical worker lifetime, for teardown tests
    SideChatStatusRow row;
    SideChatLocation bring_back_location;
    std::vector<SideChatCompletion> completed;
    std::optional<SideChatComposerRequest> pending_composer;
    std::atomic<bool> cancel{false};
    std::atomic<bool> destroyed{false};
};

std::mutex g_side_chat_mu;
std::map<const AppState*, std::shared_ptr<SideChatBook>> g_side_chat_books;
constexpr uint64_t kSideChatUiTimeoutMs = 60000;

std::shared_ptr<SideChatBook> side_chat_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_side_chat_mu);
    auto& book = g_side_chat_books[st];
    if (!book) book = std::make_shared<SideChatBook>();
    return book;
}

std::shared_ptr<SideChatBook> find_side_chat_book(const AppState* st) {
    std::lock_guard<std::mutex> lk(g_side_chat_mu);
    const auto it = g_side_chat_books.find(st);
    return it != g_side_chat_books.end() ? it->second : nullptr;
}

std::optional<std::string> side_chat_command_prompt_impl(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    if (begin >= text.size() || text[begin] != '/') return std::nullopt;
    size_t token_end = begin + 1;
    while (token_end < text.size() &&
           !std::isspace(static_cast<unsigned char>(text[token_end]))) {
        ++token_end;
    }
    std::string command = text.substr(begin + 1, token_end - begin - 1);
    for (char& c : command) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (command != "side" && command != "btw") return std::nullopt;
    size_t prompt_begin = token_end;
    while (prompt_begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[prompt_begin]))) {
        ++prompt_begin;
    }
    size_t prompt_end = text.size();
    while (prompt_end > prompt_begin &&
           std::isspace(static_cast<unsigned char>(text[prompt_end - 1]))) {
        --prompt_end;
    }
    // Engaged even for an empty or slash-prefixed prompt: AppState must reject
    // it visibly rather than letting it fall through to an ordinary parent send.
    return text.substr(prompt_begin, prompt_end - prompt_begin);
}

std::string side_chat_bounded_text(std::string text, size_t limit = 2000) {
    if (text.size() <= limit) return text;
    shell::utf8_cut_to(text, limit);
    text += "...";
    return text;
}

void side_chat_queue_completion(const std::shared_ptr<SideChatBook>& book,
                                SideChatCompletion completion) {
    std::lock_guard<std::mutex> lk(book->mu);
    book->worker_active = false;
    if (!book->destroyed.load(std::memory_order_acquire)) {
        book->completed.push_back(std::move(completion));
    }
}

void side_chat_run_worker(std::shared_ptr<SideChatBook> book,
                          std::shared_ptr<SessionStore> store, Config cfg,
                          std::string parent_id, std::string prompt,
                          std::string operation_id) {
    SideChatCompletion completion;
    completion.kind = SideChatWorkerKind::Run;
    completion.operation_id = operation_id;
    try {
        SideChatRunOptions options;
        options.timeout_ms = kSideChatUiTimeoutMs;
        options.cancel_flag = &book->cancel;
        options.permission_policy = SideChatPermissionPolicy::Deny;
        // No callback crosses state_mu_/MutationGuard/registry lock order.
        options.permission_handler = {};
        options.inherit_parent_model = true;
        // One literal prompt means no compaction request and no tool loop.
        options.compaction_enabled = false;
        auto result = run_side_chat_with_options(store, cfg, parent_id, prompt, options);
        completion.ok = result.ok;
        if (result.ok) {
            completion.run_result = std::move(result.value());
        } else {
            completion.error = result.err;
            auto records = list_side_chats();
            if (records.ok) {
                completion.records = std::move(records.value());
            } else {
                completion.error += "; registry refresh failed: " + records.err;
            }
        }
    } catch (const std::exception& error) {
        completion.ok = false;
        completion.error = std::string("side chat worker threw: ") + error.what();
    } catch (...) {
        completion.ok = false;
        completion.error = "side chat worker threw an unknown exception";
    }
    side_chat_queue_completion(book, std::move(completion));
}

void side_chat_bring_back_worker(std::shared_ptr<SideChatBook> book,
                                 std::shared_ptr<SessionStore> store,
                                 std::string parent_id, std::string side_chat_id,
                                 std::string operation_id) {
    SideChatCompletion completion;
    completion.kind = SideChatWorkerKind::BringBack;
    completion.operation_id = operation_id;
    try {
        auto result = bring_back_side_chat(store, parent_id, side_chat_id);
        completion.ok = result.ok;
        if (result.ok) {
            completion.bring_back_result = std::move(result.value());
        } else {
            completion.error = result.err;
        }
    } catch (const std::exception& error) {
        completion.ok = false;
        completion.error = std::string("side chat bring-back threw: ") + error.what();
    } catch (...) {
        completion.ok = false;
        completion.error = "side chat bring-back threw an unknown exception";
    }
    side_chat_queue_completion(book, std::move(completion));
}

bool start_side_chat_ui(AppState& st, const std::string& prompt,
                        const std::vector<ImageAttachment>& images) {
    if (!images.empty()) {
        st.push_toast("Side chat is text only", "Remove attachments before using /side or /btw", true);
        return false;
    }
    if (prompt.empty() || prompt.front() == '/') {
        st.push_toast("Side chat prompt required",
                      "Use /side <one literal non-slash prompt> or /btw <prompt>", true);
        return false;
    }
    if (st.route != RouteKind::Thread || st.active_session_id.empty() || !st.store ||
        st.is_ephemeral_draft(st.active_session_id) ||
        !find_session(st, st.active_session_id)) {
        st.push_toast("Saved parent thread required",
                      "Open a persisted parent before starting a side chat; drafts are not promoted",
                      true);
        return false;
    }
    if (auto runtime = st.active_runtime();
        runtime && (runtime->running || (runtime->agent && runtime->agent->is_running()))) {
        st.push_toast("Side chat unavailable during parent turn",
                      "Wait for the parent turn to finish; in-progress turns are not included in side-chat forks",
                      true);
        return false;
    }

    const std::string parent_id = st.active_session_id;
    const auto book = side_chat_book(&st);
    std::string operation_id;
    bool already_in_progress = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        already_in_progress = book->worker_kind != SideChatWorkerKind::None ||
                              book->pending_composer.has_value();
        if (!already_in_progress) {
            operation_id = "side-chat-ui-" + std::to_string(++book->next_operation_id);
            book->row = SideChatStatusRow{};
            book->bring_back_location = SideChatLocation{};
            book->row.operation_id = operation_id;
            book->row.parent_id = parent_id;
            book->row.prompt = prompt;
            book->row.started_at = unix_time_ms();
            book->row.worker_in_flight = true;
            book->worker_kind = SideChatWorkerKind::Run;
            book->worker_active = true;
            book->cancel.store(false, std::memory_order_release);
        }
    }
    if (already_in_progress) {
        st.push_toast("Side chat already in progress",
                      "Wait for the current operation and composer delivery before retrying", true);
        return false;
    }

    try {
        std::thread([book, store = st.store, cfg = st.cfg, parent_id, prompt, operation_id]() {
            side_chat_run_worker(book, store, cfg, parent_id, prompt, operation_id);
        }).detach();
    } catch (const std::exception& error) {
        {
            std::lock_guard<std::mutex> lk(book->mu);
            book->worker_kind = SideChatWorkerKind::None;
            book->worker_active = false;
            book->row.worker_in_flight = false;
            book->row.status = "failed";
            book->row.error = error.what();
        }
        st.push_toast("Side chat failed", error.what(), true);
        return false;
    }
    st.push_toast("Side chat working",
                  "Tools and compaction off · parent transcript, meta and goal unchanged", false);
    return true;
}

bool side_chat_bring_back_impl(AppState& st, const std::string& operation_id) {
    const auto book = find_side_chat_book(&st);
    if (!book) return false;
    std::string parent_id;
    std::string side_chat_id;
    bool valid = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        valid = !book->destroyed.load(std::memory_order_acquire) &&
                book->worker_kind == SideChatWorkerKind::None &&
                !book->pending_composer && !book->row.delivered &&
                book->row.operation_id == operation_id &&
                book->row.status == "completed" && book->row.answer_complete &&
                !book->row.side_chat_id.empty();
        if (valid) {
            parent_id = book->row.parent_id;
            side_chat_id = book->row.side_chat_id;
            book->bring_back_location = side_chat_location_snapshot(st);
            book->worker_kind = SideChatWorkerKind::BringBack;
            book->worker_active = true;
            book->row.worker_in_flight = true;
            book->row.bring_back_in_flight = true;
            book->row.error.clear();
        }
    }
    if (!valid) {
        st.push_toast("Bring back unavailable",
                      "Only the current completed, not-yet-delivered side-chat answer can be returned", true);
        return false;
    }

    try {
        std::thread([book, store = st.store, parent_id, side_chat_id, operation_id]() {
            side_chat_bring_back_worker(book, store, parent_id, side_chat_id, operation_id);
        }).detach();
    } catch (const std::exception& error) {
        {
            std::lock_guard<std::mutex> lk(book->mu);
            book->worker_kind = SideChatWorkerKind::None;
            book->worker_active = false;
            book->row.worker_in_flight = false;
            book->row.bring_back_in_flight = false;
            book->row.error = error.what();
        }
        st.push_toast("Bring back failed", error.what(), true);
        return false;
    }
    st.push_toast("Bring back working", "Validating the completed answer off the UI thread", false);
    return true;
}

std::optional<SideChatStatusRow> side_chat_status_impl(const AppState& st) {
    const auto book = find_side_chat_book(&st);
    if (!book) return std::nullopt;
    std::lock_guard<std::mutex> lk(book->mu);
    if (book->row.operation_id.empty()) return std::nullopt;
    return book->row;
}

std::optional<SideChatRecord> side_chat_unique_failure_record(
    const std::vector<SideChatRecord>& records, const SideChatStatusRow& row) {
    std::optional<SideChatRecord> matched;
    bool ambiguous = false;
    for (const auto& record : records) {
        if (record.parent_id != row.parent_id || record.prompt != row.prompt) continue;
        if (record.created_at < row.started_at &&
            row.started_at - record.created_at > 1) {
            continue;
        }
        if (matched) {
            ambiguous = true;
            break;
        }
        matched = record;
    }
    return ambiguous ? std::nullopt : matched;
}

void side_chat_apply_record_locked(SideChatStatusRow& row, const SideChatRecord& record) {
    row.side_chat_id = record.id;
    row.parent_id = record.parent_id;
    row.status = record.status;
    row.error = record.error;
    row.answer = record.answer;
    row.quote = record.quote;
    row.answer_complete = record.status == "completed" && record.answer_complete;
}

bool side_chat_apply_run_completion(AppState& st,
                                    const std::shared_ptr<SideChatBook>& book,
                                    const SideChatCompletion& completion) {
    // Registration can succeed before a later run/finalization error, so every
    // attempted run reloads sessions; failure correlation never hides a fork.
    bool reload = true;
    std::string toast_title;
    std::string toast_detail;
    bool toast_error = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire) ||
            book->row.operation_id != completion.operation_id) {
            return false;
        }
        book->worker_kind = SideChatWorkerKind::None;
        book->row.worker_in_flight = false;
        book->row.bring_back_in_flight = false;
        book->row.composer_pending = false;
        book->pending_composer.reset();

        if (completion.run_result) {
            const SideChatRecord& record = completion.run_result->record;
            side_chat_apply_record_locked(book->row, record);
            book->row.composer_text.clear();
            reload = true;
            if (book->row.status == "completed" && book->row.answer_complete) {
                toast_title = "Side chat completed";
                toast_detail = side_chat_bounded_text(record.answer, 500);
            } else if (book->row.status == "completed") {
                // Only an explicitly incomplete "completed" record needs a
                // synthetic UI error. Timeout/cancelled/other core outcomes
                // keep their own status and diagnostic text.
                book->row.status = "failed";
                book->row.answer_complete = false;
                book->row.error = "core returned an incomplete side-chat answer";
                toast_title = "Side chat failed";
                toast_detail = book->row.error;
                toast_error = true;
            } else {
                toast_title = "Side chat " + book->row.status;
                toast_detail = side_chat_bounded_text(book->row.error);
                toast_error = true;
            }
        } else {
            book->row.status = "failed";
            book->row.error = side_chat_bounded_text(completion.error);
            book->row.answer.clear();
            book->row.quote.clear();
            book->row.composer_text.clear();
            book->row.answer_complete = false;
            if (auto record = side_chat_unique_failure_record(completion.records, book->row)) {
                book->row.side_chat_id = record->id;
                book->row.status = record->status;
                reload = true;
            }
            if (book->row.error.empty()) book->row.error = "side chat failed";
            toast_title = "Side chat failed";
            toast_detail = book->row.error;
            toast_error = true;
        }
    }
    if (reload) {
        // The fork becomes an ordinary flat sidebar/thread row. No parent-link
        // renderer exists in this base, and no automatic navigation occurs.
        st.reload_sessions();
    }
    st.push_toast(std::move(toast_title), std::move(toast_detail), toast_error);
    return true;
}

bool side_chat_apply_bring_back_completion(AppState& st,
                                           const std::shared_ptr<SideChatBook>& book,
                                           const SideChatCompletion& completion) {
    std::optional<SideChatComposerRequest> request;
    SideChatLocation expected_location;
    std::string toast_title;
    std::string toast_detail;
    bool toast_error = false;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire) ||
            book->row.operation_id != completion.operation_id || book->row.delivered) {
            return false;
        }
        book->worker_kind = SideChatWorkerKind::None;
        book->row.worker_in_flight = false;
        book->row.bring_back_in_flight = false;

        const auto& result = completion.bring_back_result;
        const bool valid = completion.ok && result &&
                           book->row.status == "completed" && book->row.answer_complete &&
                           result->parent_id == book->row.parent_id &&
                           result->side_chat_id == book->row.side_chat_id &&
                           !result->composer_text.empty();
        if (!valid) {
            book->row.error = side_chat_bounded_text(
                completion.error.empty() ? "core refused the completed answer" : completion.error);
            book->row.composer_pending = false;
            toast_title = "Bring back refused";
            toast_detail = book->row.error;
            toast_error = true;
        } else {
            book->row.answer = result->answer;
            book->row.quote = result->quote;
            book->row.composer_text = result->composer_text;
            book->row.error.clear();
            expected_location = book->bring_back_location;
            request = SideChatComposerRequest{book->row.operation_id, book->row.parent_id,
                                              book->row.side_chat_id, result->quote,
                                              result->composer_text};
        }
    }

    if (request) {
        // Never yank the user back to the parent if they changed location after
        // clicking. Generation also detects away/back and back/forward round
        // trips rather than comparing only the final session id.
        const bool location_changed = !side_chat_location_matches(st, expected_location);
        if (location_changed) {
            request.reset();
        } else if (!find_session(st, request->parent_id)) {
            request.reset();
        } else {
            // navigate() applies the ordinary tab/runtime location path but unlike
            // open_thread() does not clear unread or save parent metadata.
            st.navigate(RouteKind::Thread, request->parent_id);
            if (st.route != RouteKind::Thread || st.active_session_id != request->parent_id) {
                request.reset();
            }
        }
        std::lock_guard<std::mutex> lk(book->mu);
        if (request && !book->row.delivered &&
            book->row.operation_id == request->operation_id &&
            book->row.status == "completed" && book->row.answer_complete &&
            !book->row.worker_in_flight) {
            book->pending_composer = *request;
            book->row.composer_pending = true;
            toast_title = "Bring back ready";
            toast_detail = "Edit the parent composer; nothing was sent";
        } else {
            book->row.composer_pending = false;
            book->row.error = location_changed
                ? "Active thread changed since Bring back was clicked; nothing was delivered"
                : "parent thread changed before composer delivery";
            toast_title = "Bring back refused";
            toast_detail = book->row.error;
            toast_error = true;
        }
    }
    st.push_toast(std::move(toast_title), std::move(toast_detail), toast_error);
    return true;
}

bool poll_side_chats_impl(AppState& st, uint64_t now_ms) {
    (void)now_ms;
    const auto book = find_side_chat_book(&st);
    if (!book) return false;
    std::vector<SideChatCompletion> completions;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        completions.swap(book->completed);
    }
    bool changed = false;
    for (const auto& completion : completions) {
        if (completion.kind == SideChatWorkerKind::Run) {
            changed = side_chat_apply_run_completion(st, book, completion) || changed;
        } else if (completion.kind == SideChatWorkerKind::BringBack) {
            changed = side_chat_apply_bring_back_completion(st, book, completion) || changed;
        }
    }
    return changed;
}

std::optional<SideChatComposerRequest> side_chat_take_composer_request_impl(AppState& st) {
    const auto book = find_side_chat_book(&st);
    if (!book) return std::nullopt;
    std::lock_guard<std::mutex> lk(book->mu);
    if (!book->pending_composer) return std::nullopt;
    if (book->row.delivered) {
        book->pending_composer.reset();
        book->row.composer_pending = false;
        return std::nullopt;
    }
    auto request = std::move(book->pending_composer);
    book->pending_composer.reset();
    book->row.composer_pending = false;
    return request;
}

bool side_chat_composer_request_valid_impl(const AppState& st,
                                           const SideChatComposerRequest& request) {
    if (st.route != RouteKind::Thread || st.active_session_id != request.parent_id ||
        request.operation_id.empty() || request.side_chat_id.empty() ||
        request.composer_text.empty()) {
        return false;
    }
    const auto book = find_side_chat_book(&st);
    if (!book) return false;
    std::lock_guard<std::mutex> lk(book->mu);
    return book->row.operation_id == request.operation_id &&
           book->row.parent_id == request.parent_id &&
           book->row.side_chat_id == request.side_chat_id &&
           book->row.status == "completed" && book->row.answer_complete &&
           !book->row.delivered && !book->row.worker_in_flight &&
           !book->row.bring_back_in_flight &&
           book->row.composer_text == request.composer_text &&
           book->row.quote == request.quote;
}

bool side_chat_mark_composer_delivered_impl(AppState& st,
                                            const SideChatComposerRequest& request) {
    if (st.route != RouteKind::Thread || st.active_session_id != request.parent_id) {
        return false;
    }
    const auto book = find_side_chat_book(&st);
    if (!book) return false;
    std::lock_guard<std::mutex> lk(book->mu);
    const bool matches = book->row.operation_id == request.operation_id &&
                         book->row.parent_id == request.parent_id &&
                         book->row.side_chat_id == request.side_chat_id &&
                         book->row.status == "completed" && book->row.answer_complete &&
                         !book->row.delivered && !book->row.worker_in_flight &&
                         !book->row.bring_back_in_flight &&
                         book->row.composer_text == request.composer_text &&
                         book->row.quote == request.quote && !request.composer_text.empty();
    if (!matches) return false;
    book->row.delivered = true;
    book->row.composer_pending = false;
    book->row.error.clear();
    return true;
}

// ---------------------------------------------------------------------------
// Navigation helpers
// ---------------------------------------------------------------------------

std::string nav_key(RouteKind r, const std::string& session_id) {
    std::string key = std::to_string(static_cast<int>(r));
    key.push_back(':');
    if (r == RouteKind::Thread) key += session_id;
    return key;
}

bool parse_nav_key(const std::string& key, RouteKind& out_route, std::string& out_session) {
    const auto colon = key.find(':');
    if (colon == std::string::npos) return false;
    const int v = std::atoi(key.substr(0, colon).c_str());
    if (v < 0 || v > static_cast<int>(RouteKind::Settings)) return false;
    out_route = static_cast<RouteKind>(v);
    out_session = key.substr(colon + 1);
    return true;
}

void apply_location(AppState& st, RouteKind r, const std::string& session_id) {
    const bool changed = st.route != r ||
        (r == RouteKind::Thread && !session_id.empty() && st.active_session_id != session_id);
    st.route = r;
    if (r == RouteKind::Thread && !session_id.empty()) {
        st.active_session_id = session_id;
        ensure_tab(st, session_id);
        (void)st.ensure_runtime(session_id);
    }
    if (changed) ++st.location_generation;
}

void sync_active_cwd_for_thread(AppState& st, const std::string& session_id) {
    if (session_id.empty()) return;
    const SessionMeta* meta = find_session(st, session_id);
    if (!meta || meta->cwd.empty()) return;
    std::error_code ec;
    if (std::filesystem::is_directory(meta->cwd, ec) &&
        shell::path_key(st.active_cwd) != shell::path_key(meta->cwd)) {
        st.active_cwd = meta->cwd;
        rebuild_projects(st);
    }
}

}  // namespace

std::vector<MonitorStatusRow> monitor_status_rows(const AppState& st) {
    return monitor_status_rows_impl(st);
}

bool monitor_sweep_in_flight(const AppState& st) {
    return monitor_sweep_in_flight_impl(st);
}

bool mark_monitor_read(AppState& st, const std::string& id) {
    return mark_monitor_read_impl(st, id);
}

bool poll_monitors(AppState& st, uint64_t now_ms) {
    return poll_monitors_impl(st, now_ms);
}

std::optional<std::string> side_chat_command_prompt(const std::string& text) {
    return side_chat_command_prompt_impl(text);
}

std::optional<SideChatStatusRow> side_chat_status(const AppState& st) {
    return side_chat_status_impl(st);
}

bool poll_side_chats(AppState& st, uint64_t now_ms) {
    return poll_side_chats_impl(st, now_ms);
}

bool side_chat_bring_back(AppState& st, const std::string& operation_id) {
    return side_chat_bring_back_impl(st, operation_id);
}

std::optional<SideChatComposerRequest> side_chat_take_composer_request(AppState& st) {
    return side_chat_take_composer_request_impl(st);
}

bool side_chat_composer_request_valid(const AppState& st,
                                      const SideChatComposerRequest& request) {
    return side_chat_composer_request_valid_impl(st, request);
}

bool side_chat_mark_composer_delivered(AppState& st,
                                       const SideChatComposerRequest& request) {
    return side_chat_mark_composer_delivered_impl(st, request);
}

namespace pr_watch_detail {

void note_optimistic_turn(AppState& state, const std::string& thread_id, bool added) {
    book_note_optimistic_turn(&state, thread_id, added);
}

void set_turn_start(AppState& state, const std::string& thread_id, uint64_t now_ms) {
    book_set_turn_start(&state, thread_id, now_ms);
}

void clear_turn_start(AppState& state, const std::string& thread_id) {
    (void)book_take_turn_start(&state, thread_id);
}

}  // namespace pr_watch_detail

// Exposed via shell/internal.hpp so project selection (top_strip.cpp) can
// reorder st.projects WITHOUT a full reload_sessions() (which reloads metas
// and must stay free to merge other in-memory state). Keep the logic here,
// next to reload_sessions, as the single source of truth.
namespace {

bool is_ephemeral_worktree_path(const std::filesystem::path& p) {
    const std::string norm = p.lexically_normal().generic_string();
    if (norm.find("/.greencode/worktrees/") != std::string::npos) return true;
    const std::string base = shell::path_basename(p);
    return base.rfind("gc-fanout-", 0) == 0 || base.rfind("gc-orch-", 0) == 0 ||
           base.rfind("gc-wt-", 0) == 0;
}

std::filesystem::path parent_repo_of_worktree(const std::filesystem::path& p) {
    const std::string norm = p.lexically_normal().generic_string();
    static constexpr std::string_view kMarker = "/.greencode/worktrees/";
    const size_t pos = norm.find(kMarker);
    if (pos == std::string::npos || pos == 0) return {};
    return std::filesystem::path(norm.substr(0, pos));
}

}  // namespace

void rebuild_projects(AppState& st) {
    std::vector<std::filesystem::path> out;
    std::set<std::string> seen;
    auto add = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        const std::string key = shell::path_key(p);
        if (key.empty() || !seen.insert(key).second) return;
        out.push_back(p);
    };
    std::error_code ec;
    if (!st.active_cwd.empty()) {
        if (is_ephemeral_worktree_path(st.active_cwd)) {
            const auto parent = parent_repo_of_worktree(st.active_cwd);
            if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
                add(parent);
            } else {
                add(st.active_cwd);
            }
        } else {
            add(st.active_cwd);  // the current working directory always stays first
        }
    }
    for (const auto& p : st.cfg.projects) add(p);
    for (const auto& m : st.sessions) {
        if (m.cwd.empty()) continue;
        if (is_ephemeral_worktree_path(m.cwd)) {
            const auto parent = parent_repo_of_worktree(m.cwd);
            ec.clear();
            if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
                add(parent);
            }
            continue;
        }
        ec.clear();
        if (std::filesystem::is_directory(m.cwd, ec)) {
            add(m.cwd);
        }
    }
    st.projects = std::move(out);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

AppState::AppState(Config cfg_, std::shared_ptr<SessionStore> store_, PlatformWindow* window_)
    : cfg(std::move(cfg_)), store(std::move(store_)), db(nullptr), window(window_) {
    if (!store) store = std::make_shared<SessionStore>();
    try {
        db = std::make_unique<WorkspaceDb>();
    } catch (const std::exception&) {
        db.reset();
    }

    std::error_code ec;
    std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (ec || cwd.empty()) cwd = home_dir();
    active_cwd = std::move(cwd);

    if (cfg.theme == "light") {
        theme_variant = ThemeVariant::Light;
    } else if (cfg.theme == "system") {
        theme_variant =
            (window && !window->system_is_dark()) ? ThemeVariant::Light : ThemeVariant::Dark;
    } else {
        theme_variant = ThemeVariant::Dark;
    }

    reload_sessions();

    nav_history.push_back(nav_key(route, active_session_id));
    nav_cursor = 0;
}

AppState::~AppState() {
    // Join the PR-watch worker before any runtime/store/window teardown. The
    // worker owns only shared bookkeeping, never this AppState or the window.
    stop_pr_watch_desktop(*this);
    // Monitor workers likewise retain only their shared book/EventQueue. Flag
    // and erase immediately after the PR join; every existing cleanup step
    // below keeps its previous relative order.
    if (auto book = find_monitor_book(this)) {
        book->destroyed.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(g_monitor_mu);
        g_monitor_books.erase(this);
    }
    // Side-chat workers retain only their book, Config and SessionStore. Mark
    // cancellation/destruction and erase the registry before runtime teardown;
    // late completions are dropped and never dereference this AppState/window.
    if (auto book = find_side_chat_book(this)) {
        book->cancel.store(true, std::memory_order_release);
        book->destroyed.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(g_side_chat_mu);
        g_side_chat_books.erase(this);
    }
    // Answer outstanding permission requests and cancel live turns so worker
    // threads never hang; AgentSession destructors then join the workers.
    for (auto& [id, rt] : runtimes) {
        if (!rt) continue;
        if (rt->agent) rt->agent->events().set_notify_callback(nullptr);
        if (rt->pending_permission) answer_pending_permission(*rt, Decision::Deny);
        if (rt->pending_question) answer_pending_question(*rt, "");
        if (rt->running && rt->agent) rt->agent->cancel();
    }
    runtimes.clear();
    // Unsaved drafts die with the AppState. Never call delete_session here:
    // close/app-exit discards memory only and must not remove old disk records.
    ephemeral_drafts.clear();
    // In-flight approval workers hold a shared_ptr to their book, so teardown
    // only has to flag it: they must never touch the window or this state
    // afterwards (the book itself dies with the last worker).
    if (auto book = find_approval_book(this)) {
        book->destroyed.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(g_approval_mu);
        g_approvals.erase(this);
    }
    {
        std::lock_guard<std::mutex> lk(g_hub_mu);
        auto it = g_hub_books.find(this);
        if (it != g_hub_books.end()) {
            // No workers hold the hub book (all core calls are synchronous on
            // the UI thread); flag + erase for consistency with the other books.
            it->second->destroyed.store(true, std::memory_order_release);
            g_hub_books.erase(it);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_book_mu);
        g_books.erase(this);
    }
    {
        std::lock_guard<std::mutex> lk(g_toast_mu);
        g_toast_books.erase(this);
    }
    // Project picker registry (top_strip.cpp): UI-thread state keyed by AppState*.
    if (desktop_state_loaded) save_desktop_state();
    project_picker_forget(*this);
}

// ---------------------------------------------------------------------------
// Sessions & projects
// ---------------------------------------------------------------------------

void AppState::reload_sessions() {
    // The vector is a merged view, so preserve any visible draft edits in the
    // owning map before replacing it with the store's persisted generation.
    for (const auto& meta : sessions) {
        auto draft = ephemeral_drafts.find(meta.id);
        if (draft != ephemeral_drafts.end()) draft->second = meta;
    }

    bool loaded_persisted = false;
    if (store) {
        auto metas = store->list_metas();
        if (metas) {
            sessions = std::move(metas).value();
            loaded_persisted = true;
        }
    }

    if (loaded_persisted) {
        // A record that appeared externally is a conflict, not permission to
        // overwrite it with the in-memory draft. Keep the draft marker so the
        // user can explicitly discard or resolve it; first promotion is
        // create-only and will fail closed while that record exists. A marker
        // whose agent already completed promotion is merely stale and drops.
        for (auto it = ephemeral_drafts.begin(); it != ephemeral_drafts.end();) {
            if (!find_session(*this, it->first)) {
                ++it;
                continue;
            }
            auto rit = runtimes.find(it->first);
            if (rit != runtimes.end() && rit->second && rit->second->agent &&
                rit->second->agent->is_ephemeral()) {
                ++it;
                continue;
            }
            it = ephemeral_drafts.erase(it);
        }
    }

    // Merge every still-ephemeral draft back after reload. Navigation and
    // reload therefore cannot make tabs/palette entries disappear or duplicate
    // them when a persisted meta with the same ID exists.
    for (const auto& [id, meta] : ephemeral_drafts) {
        if (SessionMeta* visible = find_session_mut(*this, id)) {
            *visible = meta;
        } else {
            sessions.push_back(meta);
        }
    }
    std::sort(sessions.begin(), sessions.end(),
              [](const SessionMeta& a, const SessionMeta& b) {
                  if (a.updated != b.updated) return a.updated > b.updated;
                  return a.created > b.created;
              });
    // Wake any thread whose snooze time passed while the list was away.
    (void)sweep_expired_snoozes(*this, unix_time_ms());
    // Refresh the "Needs you" approval list (covers window focus / manual
    // reload paths that call reload_sessions).
    (void)refresh_pending_approvals(*this, true);
    // Refresh the cached hub list + pending-approval badges on every reload.
    (void)refresh_hubs(*this, true);
    rebuild_projects(*this);
}

void AppState::add_project(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    const std::string key = shell::path_key(dir);
    // `projects` is a derived union of active_cwd, cfg.projects and session
    // cwds. Membership there must not suppress an explicit registration: an
    // unregistered current/old-thread folder is exactly what Open folder needs
    // to add to cfg. Check the two collections independently.
    bool in_cfg = false;
    for (const auto& p : cfg.projects) {
        if (shell::path_key(p) == key) {
            in_cfg = true;
            break;
        }
    }
    if (!in_cfg) {
        cfg.projects.push_back(dir);
        if (auto saved = cfg.save(); !saved) {
            push_toast(tr(*this, "Could not save project", "プロジェクトを保存できませんでした"),
                       saved.err, true);
        }
    }
    const bool in_projects = std::any_of(projects.begin(), projects.end(), [&](const auto& p) {
        return shell::path_key(p) == key;
    });
    if (!in_projects) projects.push_back(dir);
}

bool AppState::is_ephemeral_draft(const std::string& session_id) const {
    return ephemeral_drafts.find(session_id) != ephemeral_drafts.end();
}

bool AppState::is_temporary_draft(const std::string& session_id) const {
    auto it = ephemeral_drafts.find(session_id);
    return it != ephemeral_drafts.end() && it->second.temporary;
}

void AppState::set_draft_temporary(const std::string& session_id, bool temporary) {
    auto it = ephemeral_drafts.find(session_id);
    if (it == ephemeral_drafts.end()) return;
    it->second.temporary = temporary;
    if (SessionMeta* visible = find_session_mut(*this, session_id)) {
        visible->temporary = temporary;
    }
    if (auto rit = runtimes.find(session_id); rit != runtimes.end() && rit->second && rit->second->agent) {
        rit->second->agent->set_temporary(temporary);
    }
}

bool AppState::is_project_pinned(const std::filesystem::path& dir) const {
    return !dir.empty() && pinned_projects.count(shell::path_key(dir)) != 0;
}

void AppState::toggle_pin_project(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    const std::string key = shell::path_key(dir);
    if (pinned_projects.count(key) != 0) pinned_projects.erase(key);
    else pinned_projects.insert(key);
    save_desktop_state();
}

void AppState::load_desktop_state(bool restore_session) {
    desktop_state_loaded = true;
    const std::filesystem::path path = home_dir() / "desktop-state.json";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return;
    std::ifstream in(path);
    if (!in) return;
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto parsed = Json::parse(raw);
    if (!parsed || !parsed->is_object()) return;
    const Json& j = *parsed;
    if (j.contains("sidebar_open") && j["sidebar_open"].is_bool()) {
        sidebar_open = j["sidebar_open"].as_bool();
    }
    if (j.contains("sidebar_width") && j["sidebar_width"].is_number()) {
        sidebar_width = std::clamp(static_cast<float>(j["sidebar_width"].as_double()),
                                   metrics::SIDEBAR_MIN_WIDTH, metrics::SIDEBAR_MAX_WIDTH);
    }
    if (j.contains("right_dock_open") && j["right_dock_open"].is_bool()) {
        right_dock_open = j["right_dock_open"].as_bool();
    }
    if (j.contains("right_dock_width") && j["right_dock_width"].is_number()) {
        right_dock_width = std::clamp(static_cast<float>(j["right_dock_width"].as_double()),
                                      metrics::INSPECTOR_MIN_WIDTH, metrics::INSPECTOR_MAX_WIDTH);
    }
    pinned_projects.clear();
    if (j.contains("pinned_projects") && j["pinned_projects"].is_array()) {
        for (const auto& item : j["pinned_projects"].as_array()) {
            if (item.is_string() && !item.as_string().empty()) {
                pinned_projects.insert(shell::path_key(item.as_string()));
            }
        }
    }
    if (!restore_session) return;
    if (j.contains("active_cwd") && j["active_cwd"].is_string()) {
        const std::filesystem::path saved_cwd = j["active_cwd"].as_string();
        if (!saved_cwd.empty() && std::filesystem::is_directory(saved_cwd, ec)) {
            active_cwd = saved_cwd;
        }
    }
    auto is_restorable = [&](const std::string& sid) -> bool {
        if (sid.empty() || is_ephemeral_draft(sid)) return false;
        const SessionMeta* m = find_session(*this, sid);
        return m != nullptr && !m->archived;
    };
    if (j.contains("open_tabs") && j["open_tabs"].is_array()) {
        for (const auto& item : j["open_tabs"].as_array()) {
            if (!item.is_string()) continue;
            const std::string& sid = item.as_string();
            if (is_restorable(sid)) ensure_tab(*this, sid);
        }
    }
    if (j.contains("active_session_id") && j["active_session_id"].is_string()) {
        const std::string sid = j["active_session_id"].as_string();
        if (is_restorable(sid)) open_thread(sid);
    }
}

void AppState::save_desktop_state() const {
    if (!store) return;
    const std::filesystem::path dir = home_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;
    Json j = Json::object();
    Json open_tabs = Json::array();
    for (const auto& tab : tabs) {
        if (tab.session_id.empty() || is_ephemeral_draft(tab.session_id)) continue;
        open_tabs.push_back(Json(tab.session_id));
    }
    j["open_tabs"] = std::move(open_tabs);
    const std::string saved_active =
        (!active_session_id.empty() && !is_ephemeral_draft(active_session_id))
            ? active_session_id
            : std::string();
    j["active_session_id"] = saved_active;
    j["active_cwd"] = active_cwd.string();
    j["sidebar_open"] = sidebar_open;
    j["sidebar_width"] = static_cast<double>(sidebar_width);
    j["right_dock_open"] = right_dock_open;
    j["right_dock_width"] = static_cast<double>(right_dock_width);
    Json pins = Json::array();
    for (const auto& p : pinned_projects) pins.push_back(Json(p));
    j["pinned_projects"] = std::move(pins);
    const std::filesystem::path target = dir / "desktop-state.json";
    const std::filesystem::path tmp = dir / "desktop-state.json.tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        const std::string body = j.dump(2);
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        out.flush();
        if (!out) return;
    }
    ::chmod(tmp.c_str(), 0600);
    std::filesystem::rename(tmp, target, ec);
}

bool AppState::uses_minimal_draft_chrome() const {
    // Deliberately keyed to promotion state, not transcript emptiness: local
    // command output must not make an unsaved landing look like a saved thread.
    // Exception: once a temporary chat has sent a turn, hide the draft context bar.
    if (route != RouteKind::Thread || active_session_id.empty() ||
        !is_ephemeral_draft(active_session_id)) {
        return false;
    }
    if (is_temporary_draft(active_session_id)) {
        if (auto rit = runtimes.find(active_session_id);
            rit != runtimes.end() && rit->second && !rit->second->turns.empty()) {
            return false;
        }
    }
    return true;
}

Result<void> AppState::save_session_meta(const SessionMeta& meta) {
    if (is_ephemeral_draft(meta.id)) {
        sync_ephemeral_meta(*this, meta);
        return Result<void>::success();
    }
    if (!store) return Result<void>::failure("no session store");
    return store->save_meta(meta);
}

bool AppState::save_config() {
    auto res = cfg.save();
    if (!res.ok) {
        push_toast(tr(*this, "Save settings failed", "設定を保存できませんでした"), res.err, true);
        return false;
    }
    return true;
}

void AppState::save_and_apply_config() {
    if (!save_config()) return;
    for (auto& [id, rt] : runtimes)
        if (rt && rt->agent) rt->agent->update_config(cfg);
}

Result<void> AppState::persist_ephemeral_draft(const std::string& session_id) {
    auto draft = ephemeral_drafts.find(session_id);
    if (draft == ephemeral_drafts.end())
        return Result<void>::failure("not an ephemeral draft: " + session_id);
    if (!store) return Result<void>::failure("no session store");

    // Start with the latest visible UI metadata, then adopt live agent fields
    // changed by model/mode commands while the draft was in memory.
    SessionMeta meta = draft->second;
    if (const SessionMeta* visible = find_session(*this, session_id)) meta = *visible;
    auto rit = runtimes.find(session_id);
    std::shared_ptr<AgentSession> agent;
    if (rit != runtimes.end() && rit->second && rit->second->agent) {
        agent = rit->second->agent;
        // The core promotion repeats this check under worker_mu_ and also
        // covers handoff_active_; this UI-level check covers its running mirror.
        if (rit->second->running || agent->is_running())
            return Result<void>::failure("cannot promote a draft while a turn or command is active");
        const SessionMeta live = agent->meta();
        meta.cwd = live.cwd.empty() ? meta.cwd : live.cwd;
        meta.model = live.model;
        meta.backend = live.backend;
        meta.backend_session = live.backend_session;
        meta.mode = live.mode;
        meta.queue = live.queue;
        meta.total_usage = live.total_usage;
        // A user-assigned visible title wins over an empty agent title.
        if (!live.title.empty() || meta.title.empty()) meta.title = live.title;
    }
    // Match AgentSession::promote_ephemeral even when no runtime exists:
    // durable autonomy must never be crafted into an ephemeral generation.
    if (meta.temporary)
        return Result<void>::failure("temporary chat cannot be persisted");
    if (meta.goal)
        return Result<void>::failure("a goal requires an already persisted thread");
    meta.updated = unix_time_ms();

    // With a runtime, the agent serializes this save with send/handoff and
    // clears ephemeral mode only after success. Without one there is no worker
    // to race, so the AppState store can perform the same initial save directly.
    Result<void> saved = [&]() -> Result<void> {
        if (agent) return agent->promote_ephemeral(meta);
        return store->create_meta(meta);
    }();
    if (!saved) return Result<void>::failure(saved.err);

    ephemeral_drafts.erase(draft);
    upsert_session_meta(*this, meta);
    rebuild_projects(*this);
    return Result<void>::success();
}

void AppState::discard_ephemeral_draft(const std::string& session_id) {
    auto draft = ephemeral_drafts.find(session_id);
    if (draft == ephemeral_drafts.end()) return;
    ephemeral_drafts.erase(draft);
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(),
                                  [&](const SessionMeta& meta) {
                                      return meta.id == session_id;
                                  }),
                   sessions.end());
    rebuild_projects(*this);
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

void AppState::navigate(RouteKind r, const std::string& session_id) {
    const std::string target = nav_key(r, session_id);
    const std::string current = nav_key(route, active_session_id);
    if (target == current) {
        apply_location(*this, r, session_id);
        return;
    }
    if (nav_history.empty()) {
        nav_history.push_back(current);
        nav_cursor = 0;
    }
    if (nav_cursor + 1 < nav_history.size()) nav_history.resize(nav_cursor + 1);
    nav_history.push_back(target);
    nav_cursor = nav_history.size() - 1;
    apply_location(*this, r, session_id);
}

bool AppState::can_go_back() const noexcept {
    return !nav_history.empty() && nav_cursor > 0;
}

bool AppState::can_go_forward() const noexcept {
    return !nav_history.empty() && nav_cursor + 1 < nav_history.size();
}

void AppState::go_back() {
    if (!can_go_back()) return;
    --nav_cursor;
    RouteKind r = RouteKind::Home;
    std::string sid;
    if (parse_nav_key(nav_history[nav_cursor], r, sid)) {
        apply_location(*this, r, sid);
        if (r == RouteKind::Thread && !sid.empty() && !is_ephemeral_draft(sid)) {
            sync_active_cwd_for_thread(*this, sid);
        }
    }
}

void AppState::go_forward() {
    if (!can_go_forward()) return;
    ++nav_cursor;
    RouteKind r = RouteKind::Home;
    std::string sid;
    if (parse_nav_key(nav_history[nav_cursor], r, sid)) {
        apply_location(*this, r, sid);
        if (r == RouteKind::Thread && !sid.empty() && !is_ephemeral_draft(sid)) {
            sync_active_cwd_for_thread(*this, sid);
        }
    }
}

// ---------------------------------------------------------------------------
// Threads, tabs & runtimes
// ---------------------------------------------------------------------------

std::string AppState::create_new_thread(const std::filesystem::path& cwd) {
    std::filesystem::path dir = cwd.empty() ? active_cwd : cwd;
    if (dir.empty()) {
        std::error_code ec;
        dir = std::filesystem::current_path(ec);
        if (ec) dir = home_dir();
    }

    SessionMeta meta = new_thread_meta(*this, dir);
    meta.mode = cfg.mode;
    // Creation is memory-only. In particular, do not call save_meta,
    // add_project (which may save cfg), or load_full here. Repeated New thread
    // presses retain the existing one-new-tab-per-press semantics.
    ephemeral_drafts.emplace(meta.id, meta);
    sessions.insert(sessions.begin(), meta);

    TabItem tab;
    tab.session_id = meta.id;
    tab.title = meta.title;
    tab.provider_hint = shell::provider_of_thread(meta);
    tabs.push_back(std::move(tab));

    rebuild_projects(*this);  // in-memory project grouping only; no cfg.save
    (void)ensure_runtime(meta.id);
    navigate(RouteKind::Thread, meta.id);
    return meta.id;
}

std::string AppState::create_worktree_thread(const std::filesystem::path& repo_cwd,
                                             const std::string& branch) {
    std::filesystem::path dir = repo_cwd.empty() ? active_cwd : repo_cwd;
    auto root = git::repo_root(dir);
    if (!root) {
        push_toast("Not a Git repository", "Open a Git project to create an isolated worktree thread", true);
        return {};
    }
    git::WorktreeCreateOptions opts;
    opts.branch = branch.empty() ? ("gc/wt-" + std::to_string(unix_time_ms() % 1000000)) : branch;
    opts.base_ref = "HEAD";
    std::string base_branch = git::current_branch(*root);
    auto wt = git::create_worktree_ex(*root, opts);
    if (!wt) {
        push_toast("Worktree creation failed", wt.err, true);
        return {};
    }

    SessionMeta meta = new_thread_meta(*this, wt.value().path);
    meta.title = "Worktree: " + wt.value().branch;
    meta.mode = cfg.mode;
    meta.repo = *root;
    WorktreeBinding wb;
    wb.repo_root = *root;
    wb.worktree_path = wt.value().path;
    wb.branch = wt.value().branch;
    wb.base_branch = base_branch;
    wb.auto_cleanup = false;
    meta.worktree = std::move(wb);

    if (store) (void)store->save_meta(meta);
    sessions.insert(sessions.begin(), meta);

    TabItem tab;
    tab.session_id = meta.id;
    tab.title = meta.title;
    tab.provider_hint = shell::provider_of_thread(meta);
    tabs.push_back(std::move(tab));

    (void)ensure_runtime(meta.id);
    navigate(RouteKind::Thread, meta.id);
    push_toast("Worktree thread created", wt.value().branch);
    return meta.id;
}

std::string AppState::fork_active_thread() {
    if (active_session_id.empty() || !store) {
        push_toast("No active thread to fork", "", true);
        return {};
    }
    // Fork is an explicit persistent operation. Older versions had already
    // saved the source on New thread; promote an unsaved source now so fork
    // semantics stay intact without making ordinary draft creation persistent.
    if (is_ephemeral_draft(active_session_id)) {
        auto saved = persist_ephemeral_draft(active_session_id);
        if (!saved) {
            push_toast("Fork failed", saved.err, true);
            return {};
        }
    }
    auto forked = store->fork_session(active_session_id);
    if (!forked) {
        push_toast("Fork failed", forked.err, true);
        return {};
    }
    SessionMeta meta = std::move(forked.value());
    sessions.insert(sessions.begin(), meta);
    open_thread(meta.id);
    push_toast("Thread forked", meta.title.empty() ? meta.id : meta.title);
    return meta.id;
}

std::shared_ptr<Orchestrator> AppState::ensure_orchestrator() {
    if (!orchestrator) {
        orchestrator = std::make_shared<Orchestrator>(cfg, store);
        orchestrator->load_persisted_runs();
        auto* win = window;
        orchestrator->set_progress_callback([win](const OrchestrationRun&) {
            if (win) win->request_redraw();
        });
    } else {
        orchestrator->update_config(cfg);
    }
    return orchestrator;
}

std::string AppState::launch_pipeline_orchestration(const std::string& goal) {
    auto orch = ensure_orchestrator();
    std::string g = goal.empty() ? "Analyze the repository, implement improvements, and review the diff" : goal;
    auto plan = OrchestrationPlan::make_pipeline(active_cwd, g, cfg.thread_model(), cfg.thread_model(), cfg.thread_model());
    std::string run_id = orch->start_async(plan);
    push_toast("Pipeline launched", "Planner → Worker → Reviewer (" + run_id + ")");
    return run_id;
}

std::string AppState::launch_fanout_orchestration(const std::string& goal) {
    auto orch = ensure_orchestrator();
    std::string g = goal.empty() ? "Explore two independent solutions and synthesize the best approach" : goal;
    std::vector<std::pair<std::string, std::string>> pairs;
    for (const auto& b : cfg.backends) {
        if (b.available && b.enabled && pairs.size() < 3) {
            pairs.push_back({b.name, ""});  // its own default model
        }
    }
    if (pairs.size() < 2) {
        pairs.clear();
        pairs.push_back({"native", cfg.thread_model()});
        pairs.push_back({"native", cfg.subagent_model.value_or(cfg.thread_model())});
    }
    auto plan = OrchestrationPlan::make_fanout(active_cwd, g, pairs);
    std::string run_id = orch->start_async(plan);
    push_toast("Fan-out launched", std::to_string(pairs.size()) + " parallel agents (" + run_id + ")");
    return run_id;
}

std::string AppState::launch_orchestration_plan(const OrchestrationPlan& plan) {
    auto orch = ensure_orchestrator();
    std::string run_id = orch->start_async(plan);
    push_toast(tr(*this, "Orchestration launched", "オーケストレーションを開始しました"),
               plan.name + " (" + run_id + ")");
    return run_id;
}

std::string launch_model_fanout(
    AppState& st, const std::string& goal,
    const std::vector<std::pair<std::string, std::string>>& backend_models) {
    if (backend_models.empty()) {
        st.push_toast("Fan-out needs models", "Shift-click models in the model picker first", true);
        return {};
    }
    auto orch = st.ensure_orchestrator();
    // Same default goal as the palette's fan-out action.
    std::string g = goal.empty() ? "Explore two independent solutions and synthesize the best approach"
                                 : goal;
    // make_fanout already accepts per-model (backend, model) pairs; the
    // orchestrator only creates worktrees when active_cwd is a git repo and
    // otherwise runs every task in the shared cwd (verified in run_sync).
    auto plan = OrchestrationPlan::make_fanout(st.active_cwd, g, backend_models);
    std::string run_id = orch->start_async(plan);
    st.push_toast("Fan-out launched",
                  std::to_string(backend_models.size()) + " models (" + run_id + ")");
    return run_id;
}

// ---------------------------------------------------------------------------
// Thread snooze (t3code / Synara parity)
// ---------------------------------------------------------------------------

namespace {

// Local wall-clock hh:mm on the day `day_offset` days from now_ms (0 = today),
// as unix ms; 0 when mktime fails. tm_isdst = -1 lets mktime resolve DST for
// the target day so a snooze crossing a DST boundary stays wall-clock exact.
uint64_t local_wallclock_ms(uint64_t now_ms, int hour, int minute, int day_offset) {
    const std::time_t t = static_cast<std::time_t>(now_ms / 1000);
    std::tm tmv {};
    localtime_r(&t, &tmv);
    tmv.tm_hour = hour;
    tmv.tm_min = minute;
    tmv.tm_sec = 0;
    tmv.tm_mday += day_offset;
    tmv.tm_isdst = -1;
    const std::time_t out = std::mktime(&tmv);
    if (out == static_cast<std::time_t>(-1)) return 0;
    return static_cast<uint64_t>(out) * 1000;
}

}  // namespace

uint64_t snooze_preset_until_ms(SnoozePreset preset, uint64_t now_ms) {
    constexpr uint64_t kHourMs = 3600000;
    constexpr uint64_t kDayMs = 86400000;
    switch (preset) {
        case SnoozePreset::OneHour:
            return now_ms + kHourMs;
        case SnoozePreset::ThreeHours:
            return now_ms + 3 * kHourMs;
        case SnoozePreset::NextWeek:
            return now_ms + 7 * kDayMs;
        case SnoozePreset::Tonight: {
            // Today 21:00 local; once that has passed, degrade to the nearest
            // sensible wake (one hour out) rather than yesterday's 21:00.
            uint64_t until = local_wallclock_ms(now_ms, 21, 0, 0);
            if (until == 0 || until <= now_ms) until = now_ms + kHourMs;
            return until;
        }
        case SnoozePreset::TomorrowMorning: {
            uint64_t until = local_wallclock_ms(now_ms, 9, 0, 1);
            if (until == 0) until = now_ms + kDayMs;
            return until;
        }
    }
    return now_ms + kHourMs;
}

bool parse_snooze_duration(std::string_view text, uint64_t now_ms, uint64_t& out_until_ms) {
    // Compact durations: "90m", "3h", "2d", "45s", "1h30m", or a bare number
    // meaning minutes ("45" = 45m). Rejects empty / zero / junk / overlong.
    size_t i = 0;
    const size_t n = text.size();
    auto skip_ws = [&] {
        while (i < n && (text[i] == ' ' || text[i] == '\t')) ++i;
    };
    skip_ws();
    if (i >= n) return false;
    uint64_t total_ms = 0;
    bool any = false;
    while (i < n) {
        skip_ws();
        if (i >= n) break;
        if (!std::isdigit(static_cast<unsigned char>(text[i]))) return false;
        uint64_t value = 0;
        while (i < n && std::isdigit(static_cast<unsigned char>(text[i]))) {
            const unsigned d = static_cast<unsigned>(text[i] - '0');
            if (value > (UINT64_MAX - d) / 10) return false;  // overflow
            value = value * 10 + d;
            ++i;
        }
        uint64_t unit_ms = 60000;  // a bare trailing number means minutes
        if (i < n && std::isalpha(static_cast<unsigned char>(text[i]))) {
            switch (std::tolower(static_cast<unsigned char>(text[i]))) {
                case 's': unit_ms = 1000; break;
                case 'm': unit_ms = 60000; break;
                case 'h': unit_ms = 3600000; break;
                case 'd': unit_ms = 86400000; break;
                default: return false;
            }
            ++i;
        }
        if (value > UINT64_MAX / unit_ms) return false;
        total_ms += value * unit_ms;
        any = true;
    }
    constexpr uint64_t kMaxMs = 365ULL * 86400000ULL;  // cap at one year
    if (!any || total_ms == 0 || total_ms > kMaxMs) return false;
    if (now_ms > UINT64_MAX - total_ms) return false;
    out_until_ms = now_ms + total_ms;
    return true;
}

bool snooze_thread(AppState& st, const std::string& id, uint64_t until_ms) {
    if (until_ms == 0) return false;
    SessionMeta* m = find_session_mut(st, id);
    if (!m) return false;
    m->snoozed_until = until_ms;
    (void)st.save_session_meta(*m);
    const std::string when = format_snooze_until(until_ms, unix_time_ms());
    st.push_toast("Thread snoozed", m->title.empty() ? when : m->title + " · " + when);
    // L15: attach an Undo action to the toast just pushed (push_toast appends,
    // so the new toast is at the back of the list). The toast's action button
    // wakes the thread again via unsnooze_thread (dispatched in event_toasts).
    if (!st.toasts.empty()) {
        toast_set_action(st, st.toasts.back().id,
                         ToastAction{ToastActionKind::UnsnoozeThread, "Undo", id});
    }
    return true;
}

bool unsnooze_thread(AppState& st, const std::string& id) {
    SessionMeta* m = find_session_mut(st, id);
    if (!m || m->snoozed_until == 0) return false;
    m->snoozed_until = 0;
    (void)st.save_session_meta(*m);
    st.push_toast("Thread awake", m->title);
    return true;
}

size_t sweep_expired_snoozes(AppState& st, uint64_t now_ms) {
    size_t woken = 0;
    std::string first_title;
    for (auto& m : st.sessions) {
        if (m.snoozed_until == 0 || m.snoozed_until > now_ms) continue;
        m.snoozed_until = 0;
        m.unread = true;  // Synara: a snooze return stays "unseen" until visited.
        (void)st.save_session_meta(m);
        if (woken == 0) first_title = m.title;
        ++woken;
    }
    if (woken == 1) {
        st.push_toast("Thread awake", first_title);
    } else if (woken > 1) {
        st.push_toast(std::to_string(woken) + " threads awake",
                      "Snooze times passed while you were away");
    }
    return woken;
}

bool snooze_action_apply(AppState& st, const std::string& id, const std::string& action) {
    if (action == "unsnooze") return unsnooze_thread(st, id);
    if (action.rfind("snooze:", 0) != 0) return false;
    const std::string which = action.substr(std::string("snooze:").size());
    const uint64_t now = unix_time_ms();
    uint64_t until = 0;
    if (which == "1h") {
        until = snooze_preset_until_ms(SnoozePreset::OneHour, now);
    } else if (which == "3h") {
        until = snooze_preset_until_ms(SnoozePreset::ThreeHours, now);
    } else if (which == "tonight") {
        until = snooze_preset_until_ms(SnoozePreset::Tonight, now);
    } else if (which == "tomorrow") {
        until = snooze_preset_until_ms(SnoozePreset::TomorrowMorning, now);
    } else if (which == "week") {
        until = snooze_preset_until_ms(SnoozePreset::NextWeek, now);
    } else {
        return false;
    }
    return snooze_thread(st, id, until);
}

// ---------------------------------------------------------------------------
// "Needs you" — workflow runs waiting on human approval (t3code parity)
// ---------------------------------------------------------------------------

namespace {

// Worker entry for all four dispatch kinds. answer_workflow_approval() /
// answer_workflow_approval_choice() resume the run synchronously (provider
// calls, potentially long), so they never run on the UI thread; the outcome
// is posted to the book and toasted by the UI tick in poll_pending_approvals.
void approval_worker(std::shared_ptr<ApprovalBook> book, const Config& cfg,
                     PlatformWindow* win, const std::string& run_id, ApprovalAction action,
                     const std::string& choice_value, const std::string& reason) {
    ApprovalAnswerResult result;
    result.run_id = run_id;
    result.action = action;
    result.choice_value = choice_value;
    result.reason = reason;
    // The CLI/TUI/serve/MCP callers all pass a null EventQueue and the desktop
    // app has no app-global queue, so nullptr matches existing usage.
    Result<WorkflowRunRecord> res =
        action == ApprovalAction::Cancel
            ? cancel_workflow_run(run_id, "cancelled from the desktop app")
            : action == ApprovalAction::Choice
                  ? answer_workflow_approval_choice(run_id, choice_value, reason, cfg, nullptr)
                  : answer_workflow_approval(run_id, action == ApprovalAction::Approve, "", cfg,
                                             nullptr);
    if (res.ok) {
        result.ok = true;
        result.workflow_name = res.value().workflow_name;
        result.status = workflow_run_status_to_str(res.value().status);
        result.error = res.value().error;
    } else {
        result.error = res.err;
    }
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->completed.push_back(std::move(result));
        book->in_flight.erase(run_id);
    }
    // Wake the UI so the toast + row update appear without waiting for the
    // next 50 ms tick; never touch a torn-down app.
    if (!book->destroyed.load(std::memory_order_acquire) && win) win->request_redraw();
}

bool dispatch_approval_action(AppState& st, const std::string& run_id, ApprovalAction action,
                              const std::string& choice_value = "",
                              const std::string& reason = "") {
    if (run_id.empty()) return false;
    if (action == ApprovalAction::Choice && choice_value.empty()) return false;
    auto book = approval_book(&st);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (book->destroyed.load(std::memory_order_acquire)) return false;
        if (!book->in_flight.insert(run_id).second) return false;  // already in flight
    }
    // Same Config source as every other app operation (st.cfg), copied for
    // the worker so the UI thread keeps sole ownership of the live config.
    Config cfg = st.cfg;
    PlatformWindow* win = st.window;
    std::thread([book = std::move(book), cfg = std::move(cfg), win, run_id, action, choice_value,
                 reason]() mutable {
        approval_worker(std::move(book), cfg, win, run_id, action, choice_value, reason);
    }).detach();
    return true;
}

}  // namespace

bool refresh_pending_approvals(AppState& st, bool force) {
    auto book = approval_book(&st);
    const uint64_t now = unix_time_ms();
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (!force && book->loaded && now - book->last_refresh_ms < shell::kApprovalRefreshMs) {
            return false;  // throttled: the 50 ms tick is too hot for disk reads
        }
        book->last_refresh_ms = now;
        book->loaded = true;
    }
    auto res = list_pending_approvals();
    if (!res.ok) return false;  // keep showing the last good list
    std::vector<PendingApprovalRow> rows;
    rows.reserve(res.value().size());
    for (const auto& rec : res.value()) {
        PendingApprovalRow row;
        row.run_id = rec.run_id;
        row.workflow_name = rec.workflow_name;
        row.question = rec.pending_approval_question;
        row.step = rec.pending_approval_step;
        row.approval_requested_at = rec.approval_requested_at;
        row.choices = rec.pending_approval_choices;
        row.approval_timeout_ms = rec.pending_approval_timeout_ms;
        rows.push_back(std::move(row));
    }
    std::lock_guard<std::mutex> lk(book->mu);
    const bool changed = rows != book->rows;
    book->rows = std::move(rows);
    return changed;
}

std::vector<PendingApprovalRow> pending_approval_rows(const AppState& st) {
    auto book = find_approval_book(&st);
    if (!book) return {};
    std::lock_guard<std::mutex> lk(book->mu);
    return book->rows;
}

bool approval_answer_in_flight(const AppState& st, const std::string& run_id) {
    auto book = find_approval_book(&st);
    if (!book) return false;
    std::lock_guard<std::mutex> lk(book->mu);
    return book->in_flight.count(run_id) != 0;
}

bool answer_approval_async(AppState& st, const std::string& run_id, bool approve) {
    return dispatch_approval_action(st, run_id,
                                    approve ? ApprovalAction::Approve : ApprovalAction::Reject);
}

bool cancel_approval_async(AppState& st, const std::string& run_id) {
    return dispatch_approval_action(st, run_id, ApprovalAction::Cancel);
}

bool answer_approval_choice_async(AppState& st, const std::string& run_id,
                                  const std::string& choice_value, const std::string& reason) {
    return dispatch_approval_action(st, run_id, ApprovalAction::Choice, choice_value, reason);
}

bool poll_pending_approvals(AppState& st) {
    auto book = approval_book(&st);
    bool changed = false;

    // Drain finished worker outcomes into toasts (UI thread only).
    std::vector<ApprovalAnswerResult> done;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        done.swap(book->completed);
    }
    for (const auto& res : done) {
        changed = true;
        const std::string name = res.workflow_name.empty() ? res.run_id : res.workflow_name;
        std::string title;
        switch (res.action) {
            case ApprovalAction::Approve: title = "Approved " + name; break;
            case ApprovalAction::Reject:  title = "Rejected " + name; break;
            case ApprovalAction::Cancel:  title = "Cancelled " + name; break;
            case ApprovalAction::Choice:  title = "Answered " + name; break;
        }
        bool is_error = !res.ok;
        std::string detail;
        if (!res.ok) {
            title = res.action == ApprovalAction::Approve   ? "Approval failed"
                    : res.action == ApprovalAction::Reject  ? "Reject failed"
                    : res.action == ApprovalAction::Cancel  ? "Cancel failed"
                                                            : "Answer failed";
            detail = res.error;
        } else if (res.status == "failed") {
            // The answer landed but the resumed run itself failed.
            is_error = true;
            detail = res.error.empty() ? "Run failed" : res.error;
        } else if (res.status == "waiting_for_approval") {
            detail = "Run paused on the next approval gate";
        } else {
            detail = "Run " + res.status;
        }
        if (res.action == ApprovalAction::Choice && !res.choice_value.empty()) {
            // Surface the picked value (and reason) in the toast detail.
            detail = "Choice '" + res.choice_value + "'" +
                     (res.reason.empty() ? "" : " — \"" + res.reason + "\"") +
                     (detail.empty() ? "" : " · " + detail);
        }
        st.push_toast(std::move(title), std::move(detail), is_error);
    }
    if (!done.empty()) {
        // An answer changed run states on disk; refresh right away.
        (void)refresh_pending_approvals(st, true);
    }

    // Throttled periodic refresh so runs answered from CLI/serve/MCP in
    // another process appear without restarting the GUI.
    if (refresh_pending_approvals(st, false)) changed = true;
    return changed;
}

// ---------------------------------------------------------------------------
// Synara-style project hubs (core-backed; see internal.hpp for the contract)
// ---------------------------------------------------------------------------

// Pending-approval badges come straight from the core's computed
// HubSummary::pending_approval_count (never persisted, never recomputed here).
// Known core low (parent's core patch owns the fix; NOT fixed in this UI
// patch): the core's approval-to-hub path matching lacks path_key
// normalization, so a HAND-EDITED stored record whose project_path keeps a
// trailing slash can undercount badges after the directory is deleted.
// API-written records (the only kind this UI creates, via create_hub/bind_hub)
// store canonical paths and are unaffected; a regression test pins that
// UI-relevant guarantee.
bool refresh_hubs(AppState& st, bool force) {
    auto book = hub_book(&st);
    const uint64_t now = unix_time_ms();
    {
        std::lock_guard<std::mutex> lk(book->mu);
        if (!force && book->loaded && now - book->last_refresh_ms < shell::kHubRefreshMs) {
            return false;  // throttled: the 50 ms tick is too hot for disk reads
        }
        book->last_refresh_ms = now;
        book->loaded = true;
    }
    auto res = list_hubs();
    // Count quarantine artifacts outside the book lock (read-only I/O); the
    // core may have just preserved new records during this very list_hubs().
    const size_t quarantined = count_quarantine_artifacts();
    std::lock_guard<std::mutex> lk(book->mu);
    if (!res.ok) {
        // Keep showing the last good rows; surface the error inline so valid
        // rows are never bricked by a transient or corrupt-store failure.
        book->last_error = res.err;
        book->quarantined = quarantined;
        return false;
    }
    book->last_error.clear();
    const std::vector<HubSummary>& fresh = res.value();
    bool changed = fresh.size() != book->rows.size() || quarantined != book->quarantined;
    if (!changed) {
        for (size_t i = 0; i < fresh.size(); ++i) {
            if (!hub_summary_equal(fresh[i], book->rows[i])) {
                changed = true;
                break;
            }
        }
    }
    book->rows = fresh;
    book->quarantined = quarantined;
    return changed;
}

std::vector<HubSummary> hub_rows(const AppState& st) {
    auto book = find_hub_book(&st);
    if (!book) return {};
    std::lock_guard<std::mutex> lk(book->mu);
    return book->rows;
}

std::string hub_last_error(const AppState& st) {
    auto book = find_hub_book(&st);
    if (!book) return {};
    std::lock_guard<std::mutex> lk(book->mu);
    return book->last_error;
}

size_t hub_quarantined_count(const AppState& st) {
    auto book = find_hub_book(&st);
    if (!book) return 0;
    std::lock_guard<std::mutex> lk(book->mu);
    return book->quarantined;
}

bool poll_hubs(AppState& st) {
    return refresh_hubs(st, false);
}

std::filesystem::path hub_context_project(const AppState& st) {
    // The active thread's cwd when a thread is active, else active_cwd. The
    // sessions vector is the merged visible view (persisted + ephemeral
    // drafts), so draft threads resolve here too.
    std::filesystem::path cwd = st.active_cwd;
    if (st.route == RouteKind::Thread && !st.active_session_id.empty()) {
        for (const auto& m : st.sessions) {
            if (m.id == st.active_session_id) {
                cwd = m.cwd;
                break;
            }
        }
    }
    if (cwd.empty()) return cwd;
    // Prefer the enclosing known project root (longest match) so create/bind
    // target the project rather than a subdirectory of it.
    std::filesystem::path best;
    size_t best_len = 0;
    for (const auto& p : st.projects) {
        const std::string key = p.generic_string();
        if (shell::path_within(cwd, p) && key.size() > best_len) {
            best = p;
            best_len = key.size();
        }
    }
    return best.empty() ? cwd : best;
}

std::optional<HubSummary> hub_create_for_project(AppState& st,
                                                 const std::filesystem::path& project,
                                                 const HubAppearance& appearance) {
    HubCreateOptions options;
    options.appearance = appearance;
    const SessionMeta start = new_thread_meta(st, project);
    options.model = start.model;  // empty falls back to Config::defaults() in the core
    options.backend = start.backend;
    options.mode = st.cfg.mode;
    auto res = create_hub(project, options);
    if (!res.ok) {
        // Known core low: only create_hub disambiguates a post-rename
        // failure, and even there the write may have committed. Never assume
        // nothing was persisted: reload so the UI shows the true state before
        // any retry, and say so in the toast.
        st.reload_sessions();
        st.push_toast("Couldn't create hub",
                      res.err + " — state reloaded; verify the hub list before retrying", true);
        return std::nullopt;
    }
    HubSummary summary = std::move(res.value());
    st.push_toast("Hub created", summary.hub.coordinator_name);
    // The create persisted a new coordinator SessionMeta; reload so the thread
    // list, projects, and the hub cache all pick it up (reload_sessions also
    // force-refreshes the hub book and re-merges any ephemeral drafts).
    st.reload_sessions();
    return summary;
}

std::optional<HubSummary> hub_bind_thread(AppState& st, const std::filesystem::path& project,
                                          const std::string& thread_id,
                                          const HubAppearance& appearance) {
    // Coexistence with the ephemeral-draft system: the core resolves the
    // coordinator through the SessionStore, so an un-promoted draft cannot be
    // bound as-is. Persist it first through the draft system's OWN promotion
    // path (never by writing the store directly); promotion is create-only,
    // fails closed, and leaves the draft + runtime untouched on failure.
    if (st.is_ephemeral_draft(thread_id)) {
        auto promoted = st.persist_ephemeral_draft(thread_id);
        if (!promoted.ok) {
            st.push_toast("Couldn't bind hub",
                          "The thread is an unsaved draft and could not be persisted first: " +
                              promoted.err,
                          true);
            return std::nullopt;
        }
    }
    auto res = bind_hub(project, thread_id, appearance);
    if (!res.ok) {
        // Known core low: bind's store rewrite can report failure after a
        // committed rename (no post-rename disambiguation outside create_hub).
        // Refresh so the UI reflects the possibly-committed state, and never
        // tell the user it is safe to retry blindly.
        (void)refresh_hubs(st, true);
        st.push_toast("Couldn't bind hub",
                      res.err + " — hub list refreshed; verify state before retrying", true);
        return std::nullopt;
    }
    HubSummary summary = std::move(res.value());
    st.push_toast("Hub bound", summary.hub.coordinator_name);
    (void)refresh_hubs(st, true);
    return summary;
}

bool hub_remove_by_id(AppState& st, const std::string& hub_id) {
    auto res = remove_hub_by_id(hub_id);
    if (!res.ok) {
        // Same post-rename ambiguity as bind (known core low): refresh first,
        // then report; the list shows whether the removal actually committed.
        (void)refresh_hubs(st, true);
        st.push_toast("Couldn't remove hub",
                      res.err + " — hub list refreshed; verify state before retrying", true);
        return false;
    }
    if (!res.value()) {
        st.push_toast("Hub not found", "It may have been removed already", true);
        (void)refresh_hubs(st, true);
        return false;
    }
    // Non-destructive by core contract: only the hub designation is removed;
    // the coordinator SessionMeta and its transcript stay in the SessionStore.
    st.push_toast("Hub removed", "Coordinator thread and transcript kept");
    (void)refresh_hubs(st, true);
    return true;
}

bool hub_open_coordinator(AppState& st, const std::string& hub_id) {
    auto res = find_hub_by_id(hub_id);
    if (!res.ok) {
        st.push_toast("Couldn't open hub", res.err, true);
        return false;
    }
    if (!res.value().has_value()) {
        st.push_toast("Hub not found", "It may have been removed already", true);
        (void)refresh_hubs(st, true);
        return false;
    }
    const HubSummary summary = std::move(res.value()).value();
    if (!summary.coordinator.has_value()) {
        // Stale/quarantined record: the designated thread cannot be loaded.
        // Refuse with a visible error instead of navigating nowhere; the row
        // stays removable from the sidebar.
        st.push_toast("Coordinator thread unavailable",
                      summary.coordinator_error.empty()
                          ? "The designated thread could not be loaded"
                          : summary.coordinator_error,
                      true);
        return false;
    }
    st.open_thread(summary.hub.coordinator_thread_id);
    return true;
}

IconId hub_icon_for_key(std::string_view key) {
    // Frontend-local mapping of the core's Synara coordinator icon keys onto
    // the existing IconId glyphs. Unknown keys fall back to the "hub" glyph,
    // matching the core's forward-compatible read tolerance.
    if (key == "bot") return IconId::Account;
    if (key == "brain") return IconId::Sparkles;
    if (key == "lightbulb") return IconId::Sun;
    if (key == "flask") return IconId::Commit;
    if (key == "target") return IconId::Tasks;
    if (key == "agents") return IconId::Plugins;
    if (key == "zap" || key == "fast") return IconId::SendUp;
    if (key == "star") return IconId::Sparkles;
    if (key == "globe") return IconId::Globe;
    if (key == "puzzle" || key == "blocks") return IconId::Grid;
    if (key == "gift") return IconId::Plus;
    if (key == "book") return IconId::File;
    if (key == "bug") return IconId::CodeReview;
    if (key == "flag") return IconId::Pin;
    return IconId::Workflows;  // "hub" and unknown keys
}

std::optional<uint32_t> hub_color_for_key(std::string_view key) {
    // "default" and unknown keys return nullopt -> theme default tint.
    return hub_coordinator_color_rgb(key);
}


void AppState::open_thread(const std::string& session_id) {
    if (session_id.empty()) return;
    ensure_tab(*this, session_id);
    (void)ensure_runtime(session_id);
    for (auto& tab : tabs) {
        if (tab.session_id == session_id) tab.unread = false;
    }
    for (auto& m : sessions) {
        if (m.id == session_id && m.unread) {
            m.unread = false;
            (void)save_session_meta(m);
        }
    }
    sync_active_cwd_for_thread(*this, session_id);
    navigate(RouteKind::Thread, session_id);
    if (desktop_state_loaded) save_desktop_state();
}

void AppState::close_tab(const std::string& session_id) {
    auto it = std::find_if(tabs.begin(), tabs.end(), [&](const TabItem& t) {
        return t.session_id == session_id;
    });
    if (it == tabs.end()) return;
    const size_t index = static_cast<size_t>(std::distance(tabs.begin(), it));
    const bool was_active = (route == RouteKind::Thread && active_session_id == session_id);

    auto rit = runtimes.find(session_id);
    if (rit != runtimes.end() && rit->second) {
        auto& rt = rit->second;
        if (rt->running && rt->agent) {
            // Cancel the live turn; the runtime stays until Done arrives and is
            // then evicted by poll_agent_events (no tab references it anymore).
            if (rt->pending_permission) answer_pending_permission(*rt, Decision::Deny);
            if (rt->pending_question) answer_pending_question(*rt, "");
            rt->agent->cancel();
        } else {
            // Idle: detach the runtime and its cached transcript from memory.
            if (rt->pending_permission) answer_pending_permission(*rt, Decision::Deny);
            if (rt->pending_question) answer_pending_question(*rt, "");
            evict_runtime(*this, session_id);
        }
    }
    tabs.erase(it);
    // No-op for persisted sessions. For a draft this removes only AppState
    // memory; there is no disk record to delete and none is created here.
    discard_ephemeral_draft(session_id);

    if (was_active) {
        if (!tabs.empty()) {
            const size_t next = std::min(index, tabs.size() - 1);
            open_thread(tabs[next].session_id);
        } else {
            active_session_id.clear();
            navigate(RouteKind::Home);
        }
    }
    if (desktop_state_loaded) save_desktop_state();
    if (window) window->release_unused_memory();
    greencode::release_unused_memory();
}

std::vector<PlanStep> plan_steps(const WorkLogEntry& e) {
    std::vector<PlanStep> steps;
    const bool acp = e.tool_name == "Plan";
    if (e.note || e.is_error || (!acp && e.tool_name != "todo_write")) return steps;
    size_t pos = 0;
    while (pos < e.output.size()) {
        size_t nl = e.output.find('\n', pos);
        if (nl == std::string::npos) nl = e.output.size();
        const std::string_view line(e.output.data() + pos, nl - pos);
        pos = nl + 1;
        PlanStep step;
        std::string_view status;
        if (acp) {
            // "[x] text" / "[~] text" / "[ ] text"
            if (line.size() < 4 || line[0] != '[' || line[2] != ']') continue;
            status = line.substr(1, 1);
            step.text = std::string(line.substr(4));
        } else {
            // todo_write: "<id> [<status>] <content>" after a "Saved N todo items" header.
            const size_t open = line.find(" [");
            const size_t close = open == std::string_view::npos ? open : line.find("] ", open);
            if (close == std::string_view::npos) continue;
            status = line.substr(open + 2, close - open - 2);
            step.text = std::string(line.substr(close + 2));
        }
        if (status == "x" || status == "completed" || status == "cancelled") {
            step.state = PlanStep::State::Done;
        } else if (status == "~" || status == "in_progress") {
            step.state = PlanStep::State::Active;
        }
        steps.push_back(std::move(step));
    }
    return steps;
}

uint64_t turn_started_ms(AppState& st, const std::string& session_id) {
    std::lock_guard<std::mutex> lk(g_book_mu);
    const auto it = g_books.find(&st);
    if (it == g_books.end()) return 0;
    const auto at = it->second.turn_started_ms.find(session_id);
    return at == it->second.turn_started_ms.end() ? 0 : at->second;
}

const WorkLogEntry* latest_plan_entry(const ThreadRuntime& rt) {
    for (auto t = rt.turns.rbegin(); t != rt.turns.rend(); ++t)
        for (auto w = t->work_logs.rbegin(); w != t->work_logs.rend(); ++w)
            if (!plan_steps(*w).empty()) return &*w;
    return nullptr;
}

std::shared_ptr<ThreadRuntime> AppState::active_runtime() {
    if (active_session_id.empty()) return nullptr;
    auto it = runtimes.find(active_session_id);
    return it != runtimes.end() ? it->second : nullptr;
}

std::shared_ptr<ThreadRuntime> AppState::ensure_runtime(const std::string& session_id) {
    if (session_id.empty()) return nullptr;
    auto it = runtimes.find(session_id);
    if (it != runtimes.end()) {
        book_touch(this, session_id);
        return it->second;
    }

    // Bound live runtimes: evict the oldest idle one before hydrating another.
    if (runtimes.size() >= shell::kMaxLiveRuntimes) {
        std::string victim;
        {
            std::lock_guard<std::mutex> lk(g_book_mu);
            auto bit = g_books.find(this);
            if (bit != g_books.end()) {
                for (const auto& id : bit->second.lru_oldest_first) {
                    if (id == session_id || id == active_session_id) continue;
                    auto rit = runtimes.find(id);
                    if (rit == runtimes.end() || !rit->second) continue;
                    if (rit->second->running) continue;
                    victim = id;
                    break;
                }
            }
        }
        if (victim.empty()) {
            for (const auto& [id, rt] : runtimes) {
                if (id == session_id || id == active_session_id) continue;
                if (rt && !rt->running) {
                    victim = id;
                    break;
                }
            }
        }
        if (!victim.empty()) evict_runtime(*this, victim);
    }

    auto rt = std::make_shared<ThreadRuntime>();
    rt->session_id = session_id;
    const SessionMeta meta = load_meta(*this, session_id);
    const bool ephemeral = is_ephemeral_draft(session_id);
    rt->agent = std::make_shared<AgentSession>(cfg, meta, store, ephemeral);
    if (window) {
        PlatformWindow* win = window;
        rt->agent->events().set_notify_callback([win]() { win->request_tick(); });
    }
    rt->agent->set_mode(meta.mode);  // the thread's own mode wins over the global one
    // MutationGuard creates a .mutation.lock even for a failed load. Known
    // drafts have an empty in-memory transcript and must never touch it.
    if (store && !ephemeral) {
        auto full = store->load_full_uncached(session_id);
        if (full) rt->turns = turns_from_messages(full.value().messages, meta.cwd.empty() ? active_cwd : meta.cwd);
    }
    auto inserted = runtimes.emplace(session_id, std::move(rt));
    book_touch(this, session_id);
    return inserted.first->second;
}

// ---------------------------------------------------------------------------
// Prompting & permissions
// ---------------------------------------------------------------------------

bool AppState::send_user_prompt(const std::string& text, std::vector<ImageAttachment> images, FollowUp follow_up) {
    const bool blank = std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });
    if ((text.empty() || blank) && images.empty()) return false;

    // Native side chats intercept before thread creation, runtime creation,
    // draft promotion, transcript/queue mutation, or an ordinary provider send.
    if (auto prompt = side_chat_command_prompt(text)) {
        return start_side_chat_ui(*this, *prompt, images);
    }

    std::string sid;
    if (route == RouteKind::Thread && !active_session_id.empty()) {
        sid = active_session_id;
    } else {
        sid = create_new_thread(active_cwd);
    }
    if (sid.empty()) return false;

    // ensure_runtime skips load_full for a known draft, so this is safe even
    // when the subsequent initial save fails.
    auto rt = ensure_runtime(sid);
    if (!rt || !rt->agent) return false;

    const bool steering = rt->running;
    // Core slash commands run locally in the agent (no model call, no persisted
    // user message), so they must not create an optimistic user bubble.
    const bool core_command = AgentSession::is_slash_command(text);
    if (steering && core_command) {
        push_toast("Turn in progress", "Wait for the current turn to finish before running a command", true);
        return false;
    }

    const bool ephemeral = is_ephemeral_draft(sid);
    const bool temporary = is_temporary_draft(sid);
    if (ephemeral && core_command) {
        const size_t space = text.find(' ');
        const std::string command = text.substr(1, space == std::string::npos
                                                        ? std::string::npos
                                                        : space - 1);
        // Fork is deliberately different from local commands: it is an
        // explicit persistent creation path and keeps its pre-existing meaning.
        if (command == "fork") return !fork_active_thread().empty();
    }

    if (ephemeral && !temporary && !core_command) {
        // A local command may be finishing on the worker. Do not mutate its
        // metadata or ephemeral flag underneath that worker; the user can
        // resubmit after Done. No provider turn exists for an untouched draft.
        if (steering || rt->agent->is_running()) {
            push_toast("Turn in progress", "Wait for the current command to finish", true);
            return false;
        }
        // Promotion is synchronous and precedes the optimistic bubble, queue
        // mutation, worker startup, and therefore every provider request.
        auto saved = persist_ephemeral_draft(sid);
        if (!saved) {
            push_toast("Unable to save thread", saved.err, true);
            return false;
        }
    }

    // Explicit choices win; Default follows the `follow_up` config setting.
    // An agent that takes no input mid-turn gets the prompt as the next turn instead.
    const bool steer_requested = follow_up == FollowUp::Steer ||
                                 (follow_up == FollowUp::Default && cfg.follow_up == "steer");
    const bool do_steer = steering && steer_requested && rt->agent->can_steer() &&
                          (images.empty() || rt->agent->can_steer_images());
    const bool image_steer_fallback = steering && steer_requested && !images.empty() && !do_steer;
    if (steering && !do_steer) {
        // t3code-style follow-up queue: the prompt runs as the next turn once
        // the current one finishes. The optimistic bubble shows it in the
        // transcript; the commit bookkeeping matches when the turn starts.
        if (!core_command) {
            TranscriptTurn user_turn;
            user_turn.kind = TranscriptTurn::Kind::User;
            user_turn.text = text;
            user_turn.image_count = static_cast<uint32_t>(images.size());
            user_turn.images = images;
            rt->turns.push_back(std::move(user_turn));
            book_note_optimistic_turn(this, sid, true);
        }
        rt->agent->enqueue_turn(text, std::move(images));
        push_toast("Queued",
                   image_steer_fallback
                       ? "Images wait for the current turn; this backend cannot steer images"
                       : std::to_string(rt->agent->queued_turns().size()) + " waiting",
                   false);
        for (auto& tab : tabs) {
            if (tab.session_id == sid) tab.unread = false;
        }
        for (auto& m : sessions) {
            if (m.id == sid) m.updated = unix_time_ms();
        }
        if (window) window->set_animating(true);
        return true;
    }

    if (!core_command) {
        // Optimistic user turn so the UI feels instant. For a former draft the
        // same ID/meta is already durable at this point.
        TranscriptTurn user_turn;
        user_turn.kind = TranscriptTurn::Kind::User;
        user_turn.text = text;
        user_turn.image_count = static_cast<uint32_t>(images.size());
        user_turn.images = images;
        user_turn.timestamp_ms = unix_time_ms();
        rt->turns.push_back(std::move(user_turn));
    }

    bool accepted = true;
    if (steering) {
        rt->agent->steer(text, std::move(images));
    } else {
        rt->running = true;
        book_set_turn_start(this, sid, unix_time_ms());
        book_snapshot_turn_git(this, sid, active_cwd);
        if (!core_command) book_note_optimistic_turn(this, sid, true);
        auto res = rt->agent->send_prompt(text, std::move(images));
        if (!res) {
            accepted = false;
            rt->running = false;
            (void)book_take_turn_start(this, sid);
            if (!core_command) {
                book_note_optimistic_turn(this, sid, false);
                if (!rt->turns.empty() && rt->turns.back().kind == TranscriptTurn::Kind::User) {
                    rt->turns.pop_back();
                }
            }
            push_toast("Unable to send message", res.err, true);
        }
    }

    for (auto& tab : tabs) {
        if (tab.session_id == sid) {
            tab.running = rt->running;
            tab.unread = false;
        }
    }
    for (auto& m : sessions) {
        if (m.id == sid) m.updated = unix_time_ms();
    }
    if (is_ephemeral_draft(sid)) {
        if (const SessionMeta* meta = find_session(*this, sid)) sync_ephemeral_meta(*this, *meta);
    }
    if (window) window->set_animating(true);
    return accepted;
}

std::optional<QueuedTurn> AppState::recall_last_queued() {
    if (route != RouteKind::Thread || active_session_id.empty()) return std::nullopt;
    auto rt = active_runtime();
    if (!rt || !rt->agent) return std::nullopt;
    const auto queued = rt->agent->queued_turn_entries();
    if (queued.empty()) return std::nullopt;
    if (pr_watch_desktop_wake_event_id(queued.back().text)) {
        push_toast("PR wake stays queued",
                   "Automatic PR markers cannot be recalled as ordinary drafts. "
                   "Delete the marker explicitly first.",
                   true);
        return std::nullopt;
    }
    QueuedTurn turn = queued.back();
    if (!rt->agent->remove_queued_turn(queued.size() - 1)) {
        push_toast("Unable to update queue", "The queued item changed before it could be recalled", true);
        return std::nullopt;
    }
    // Drop the matching optimistic bubble (queued turns append one User turn
    // each, in order, so the last queued prompt sits at the transcript tail
    // while a turn is in flight) and unwind its commit bookkeeping.
    if (!rt->turns.empty() && rt->turns.back().kind == TranscriptTurn::Kind::User &&
        rt->turns.back().text == turn.text &&
        rt->turns.back().image_count == turn.images.size()) {
        rt->turns.pop_back();
        book_note_optimistic_turn(this, active_session_id, false);
    }
    for (auto& m : sessions) {
        if (m.id == active_session_id) m.updated = unix_time_ms();
    }
    return turn;
}

// ---------------------------------------------------------------------------
// Queued follow-up strip actions (per-item steer / edit / delete)
//
// Free functions rather than AppState members: the AppState header is frozen,
// so the declarations live in shell/internal.hpp (and are redeclared for the
// chat TUs in chat/internal.hpp). They mirror recall_last_queued: each removes
// the item from the agent queue, drops its optimistic transcript bubble (when
// present) and unwinds the matching commit bookkeeping.
// ---------------------------------------------------------------------------

namespace {

// Resolves the active thread runtime and snapshots its queue for the strip
// actions. Returns nullptr when there is nothing to act on.
std::shared_ptr<ThreadRuntime> queued_action_runtime(AppState& st,
                                                     std::vector<QueuedTurn>& out_queued) {
    if (st.route != RouteKind::Thread || st.active_session_id.empty()) return nullptr;
    auto rt = st.active_runtime();
    if (!rt || !rt->agent) return nullptr;
    out_queued = rt->agent->queued_turn_entries();
    return rt;
}

void touch_session_updated(AppState& st) {
    for (auto& m : st.sessions) {
        if (m.id == st.active_session_id) m.updated = unix_time_ms();
    }
}

// Drops the optimistic transcript bubble belonging to queued item `index`
// (snapshot taken before the queue removal) and unwinds its commit
// bookkeeping. Queued items append one User turn each, in queue order, but a
// streaming reply can interleave fresh assistant turns, so match from the
// tail: walk turns and queue backwards together, pairing User turns whose
// text equals the queued text. No-op when no bubble exists (e.g. the queue
// was hydrated from disk after a restart) and stops at the first mismatched
// User turn so an unrelated bubble is never removed.
void remove_queued_bubble(AppState& st, ThreadRuntime& rt,
                          const std::vector<QueuedTurn>& queued, size_t index) {
    if (index >= queued.size()) return;
    size_t qi = queued.size();
    for (size_t ti = rt.turns.size(); ti-- > 0;) {
        if (qi == 0) break;
        TranscriptTurn& t = rt.turns[ti];
        if (t.kind != TranscriptTurn::Kind::User) continue;
        if (t.text != queued[qi - 1].text ||
            t.image_count != queued[qi - 1].images.size()) break;
        --qi;
        if (qi == index) {
            rt.turns.erase(rt.turns.begin() + static_cast<std::ptrdiff_t>(ti));
            book_note_optimistic_turn(&st, rt.session_id, false);
            return;
        }
    }
}

}  // namespace

bool steer_queued(AppState& st, size_t index) {
    std::vector<QueuedTurn> queued;
    auto rt = queued_action_runtime(st, queued);
    if (!rt || index >= queued.size()) return false;
    if (pr_watch_desktop_wake_event_id(queued[index].text)) {
        st.push_toast("PR wake stays queued",
                      "Automatic PR markers cannot be steered as ordinary prompts. "
                      "Wait for the turn boundary or Delete the marker explicitly.",
                      true);
        return false;
    }
    if (!rt->running) {
        st.push_toast("Steer needs a running turn",
                      "Start a turn first, or use Edit to move the message into the draft", true);
        return false;
    }
    QueuedTurn turn = queued[index];
    // Slash commands are local turn-boundary operations, never literal text to
    // inject into the running model turn. Leave the row queued exactly like
    // send_oldest_queued() does for the oldest row.
    if (AgentSession::is_slash_command(turn.text)) {
        st.push_toast("Command stays queued",
                      "Slash commands run when the current turn finishes", false);
        return false;
    }
    if (!rt->agent->can_steer() || (!turn.images.empty() && !rt->agent->can_steer_images())) {
        st.push_toast("Message stays queued",
                      turn.images.empty()
                          ? "This agent takes no input mid-turn; it is sent when the turn ends"
                          : "This agent cannot steer images; the message stays queued for the next turn",
                      false);
        return false;
    }
    if (!rt->agent->remove_queued_turn(index)) {
        st.push_toast("Unable to update queue", "The queued item changed before it could be steered", true);
        return false;
    }
    remove_queued_bubble(st, *rt, queued, index);
    // Mirror send_user_prompt's steer path: an optimistic bubble with no
    // commit bookkeeping (steers emit no UserMessageCommitted; the agent loop
    // persists the steered message itself).
    TranscriptTurn user_turn;
    user_turn.kind = TranscriptTurn::Kind::User;
    user_turn.text = turn.text;
    user_turn.image_count = static_cast<uint32_t>(turn.images.size());
    user_turn.images = turn.images;
    rt->turns.push_back(std::move(user_turn));
    rt->agent->steer(std::move(turn.text), std::move(turn.images));
    for (auto& tab : st.tabs) {
        if (tab.session_id == st.active_session_id) tab.unread = false;
    }
    touch_session_updated(st);
    if (st.window) st.window->set_animating(true);
    return true;
}

std::optional<QueuedTurn> edit_queued(AppState& st, size_t index) {
    std::vector<QueuedTurn> queued;
    auto rt = queued_action_runtime(st, queued);
    if (!rt || index >= queued.size()) return std::nullopt;
    if (pr_watch_desktop_wake_event_id(queued[index].text)) {
        st.push_toast("PR wake stays queued",
                      "Automatic PR markers cannot be edited into ordinary prompts. "
                      "Delete the marker explicitly if you do not want this wake.",
                      true);
        return std::nullopt;
    }
    QueuedTurn turn = queued[index];
    if (!rt->agent->remove_queued_turn(index)) {
        st.push_toast("Unable to update queue", "The queued item changed before it could be edited", true);
        return std::nullopt;
    }
    remove_queued_bubble(st, *rt, queued, index);
    touch_session_updated(st);
    return turn;
}

bool delete_queued(AppState& st, size_t index) {
    std::vector<QueuedTurn> queued;
    auto rt = queued_action_runtime(st, queued);
    if (!rt || index >= queued.size()) return false;
    const auto pr_marker = pr_watch_desktop_wake_event_id(queued[index].text);
    // Delete is the explicit escape hatch for a failed/stale PR wake. It never
    // pops/sends the marker through the ordinary user path and releases its
    // in-flight bookkeeping only after the durable removal succeeds.
    if (!rt->agent->remove_queued_turn(index)) {
        st.push_toast("Unable to update queue", "The queued item changed before it could be deleted", true);
        return false;
    }
    if (pr_marker) {
        pr_watch_desktop_queue_entry_removed(st, rt->session_id, *pr_marker);
    }
    remove_queued_bubble(st, *rt, queued, index);
    touch_session_updated(st);
    return true;
}

// ---------------------------------------------------------------------------
// Send-oldest-queued NOW (t3code's thread.steerQueuedMessage)
//
// One action behind both the Ctrl+Enter shortcut (chat/composer.cpp +
// chat/chat_view.cpp) and the strip header's "Resume" button: send the FIRST
// queued message immediately, even while typing in the composer.
//   - Running turn: inject the oldest queued message into it now — exactly the
//     strip's per-row Steer on item 0 (steer_queued). Slash commands are the
//     exception (t3code: they never steer into a running turn; "send now" only
//     moves them to the front of the queue, and item 0 already is), so they
//     stay queued and drain through the usual Done handler.
//   - Paused queue (stopped turn / app restart, no turn running): start the
//     oldest queued message as the next turn now; the rest of the queue keeps
//     draining through the usual Done handler. This is also the "Resume"
//     affordance t3 offers in an empty composer after a stop/restart.
// Bookkeeping mirrors the Done-drain exactly: the optimistic bubble + commit
// note already exist from enqueue time (a disk-hydrated queue has neither, and
// UserMessageCommitted then appends the bubble when the turn starts). Returns
// false (a silent no-op) when there is no active thread or the queue is empty.
// ---------------------------------------------------------------------------
bool send_oldest_queued(AppState& st) {
    std::vector<QueuedTurn> queued;
    auto rt = queued_action_runtime(st, queued);
    if (!rt || queued.empty()) return false;
    if (pr_watch_desktop_wake_event_id(queued.front().text)) {
        st.push_toast("PR wake stays queued",
                      "Automatic PR markers cannot be sent through the ordinary queue. "
                      "Wait for Done or Delete the marker explicitly.",
                      true);
        return false;
    }
    if (rt->running) {
        // t3code: slash commands wait for the current turn to finish rather
        // than steering into it; "send now" merely moves them to the front,
        // which item 0 already is. Leave the queue untouched.
        if (AgentSession::is_slash_command(queued.front().text)) {
            st.push_toast("Command stays queued",
                          "Slash commands run when the current turn finishes", false);
            return false;
        }
        return steer_queued(st, 0);
    }

    const std::string sid = st.active_session_id;
    // A real queued prompt is the first-send boundary too. Save before popping
    // so an initial-save failure leaves both the draft and its queue intact.
    if (st.is_ephemeral_draft(sid) && !st.is_temporary_draft(sid) &&
        !AgentSession::is_slash_command(queued.front().text)) {
        auto saved = st.persist_ephemeral_draft(sid);
        if (!saved) {
            st.push_toast("Unable to save thread", saved.err, true);
            return false;
        }
    }
    // Send-oldest-queued NOW/Ctrl+Enter/Resume is an explicit user action,
    // not a Done drain. Pop without the automatic cancel gate, then use the
    // fresh-generation send which acknowledges stale cancellation under its
    // mutation guard. The Done drain below keeps the automatic pop/send pair.
    auto next = rt->agent->pop_next_queued_turn_explicit();
    if (!next) return false;
    rt->running = true;
    book_set_turn_start(&st, sid, unix_time_ms());
    book_snapshot_turn_git(&st, sid, st.active_cwd);
    auto res = rt->agent->send_prompt(next->text, std::move(next->images));
    if (!res.ok) {
        rt->running = false;
        (void)book_take_turn_start(&st, sid);
        st.push_toast("Unable to send message", res.err, true);
        return false;
    }
    for (auto& tab : st.tabs) {
        if (tab.session_id == sid) {
            tab.running = true;
            tab.unread = false;
        }
    }
    touch_session_updated(st);
    if (st.window) st.window->set_animating(true);
    return true;
}

// ---------------------------------------------------------------------------
// Failed-turn TRUE RETRY (rewind + resend)
//
// Free function rather than an AppState member: the AppState header is
// frozen, so the declaration lives in shell/internal.hpp (redeclared for the
// chat TUs in chat/internal.hpp) — the same pattern as the queued strip
// actions above. Wired to the "Retry" button on the last error annotation's
// hover strip (chat/transcript.cpp + chat_view.cpp).
//
// TRUE RETRY = AgentSession::rewind_to(index of the persisted user message
// that produced the last failed turn) + resend the same prompt text through
// the existing send_user_prompt path. The rewind truncates the persisted
// transcript from that user message onward (the failed turn's error
// annotation included) and resets the backend so the next send restarts from
// the truncated transcript; because the old user message is gone, the resend
// duplicates nothing. The runtime's display-turn cache is then reloaded from
// the truncated store BEFORE the resend, so the next frame drops the
// truncated turns — no stale error box, no duplicated user bubble, no ghost
// messages (rewrite_messages keeps the store's LRU cache coherent, so the
// reload reads the truncated transcript straight back).
//
// The recovery target is resolved on the PERSISTED messages, not the display
// turns: turns_from_messages merges consecutive assistant messages and skips
// pure tool-result messages, so a display-turn index is not a message index.
// The scan mirrors find_last_error_recovery (last error annotation, nearest
// preceding user prompt) and turns_from_messages (what counts as a prompt).
//
// Refuses with a clear toast — never silently — when (a) the agent is
// running, (b) no failed turn / no preceding user message exists, or
// (c) queued or steering turns are pending (the rewind truncates EVERYTHING
// after the index; a pending queue must never be wiped from under the user),
// or (d) the nearest prompt is the synthetic summary anchor left by compaction.
// Image attachments are not resent: the retry resends the prompt TEXT, so an
// images-only failed prompt is refused rather than retried without its
// images. Returns true when a new turn started.
// ---------------------------------------------------------------------------
bool retry_failed_turn(AppState& st, const std::string& sid) {
    if (sid.empty() || st.route != RouteKind::Thread || sid != st.active_session_id) {
        st.push_toast("Nothing to retry", "Open the failed thread first", true);
        return false;
    }
    auto rt = st.active_runtime();
    if (!rt || !rt->agent) {
        st.push_toast("Nothing to retry", "The thread is not loaded", true);
        return false;
    }
    if (st.is_ephemeral_draft(sid) || rt->agent->is_ephemeral()) {
        st.push_toast("Nothing to retry", "An unsaved draft has no persisted turn", true);
        return false;
    }
    if (rt->running || rt->agent->is_running()) {
        st.push_toast("Turn in progress", "Wait for the current turn to finish before retrying", true);
        return false;
    }
    if (!rt->agent->queued_turns().empty() || !rt->agent->pending_steers().empty()) {
        st.push_toast("Queued turns pending",
                      "Retry rewinds the transcript; clear the waiting turns first", true);
        return false;
    }
    if (!st.store) {
        st.push_toast("Retry failed", "No session store available", true);
        return false;
    }
    auto full = st.store->load_full(sid);
    if (!full) {
        st.push_toast("Retry failed", full.err, true);
        return false;
    }
    const std::vector<Message>& messages = full.value().messages;

    // The failed turn: the last persisted error annotation (an assistant-role
    // message with empty content carrying the error text), scanning from the
    // tail — the same target find_last_error_recovery picks on the display
    // turns, resolved here on the persisted messages so the rewind index is
    // exact.
    size_t error_idx = std::string::npos;
    for (size_t i = messages.size(); i-- > 0;) {
        if (!messages[i].error.empty()) {
            error_idx = i;
            break;
        }
    }
    if (error_idx == std::string::npos) {
        st.push_toast("Nothing to retry", "This thread has no failed turn", true);
        return false;
    }

    // The prompt that failed: the nearest preceding user message with
    // displayable content. The extraction mirrors turns_from_messages exactly
    // (text blocks joined with newlines; pure tool-result messages are not
    // prompts and are skipped). Never scans past a displayable prompt: an
    // images-only prompt has no text to resend and is refused below rather
    // than silently retrying an older, different prompt.
    size_t user_idx = std::string::npos;
    std::string prompt;
    for (size_t j = error_idx; j-- > 0;) {
        const Message& m = messages[j];
        if (m.role != Role::User) continue;
        std::string text;
        uint32_t image_count = 0;
        for (const Block& b : m.content) {
            if (b.kind == Block::Kind::Text) {
                if (!text.empty()) text += "\n";
                text += b.text;
            } else if (b.kind == Block::Kind::Image) {
                ++image_count;
            }
        }
        if (text.empty() && image_count == 0) continue;  // pure tool-result message
        if (text.empty()) {
            st.push_toast("Nothing to retry",
                          "The failed prompt has no text to resend (images are not retried)", true);
            return false;
        }
        user_idx = j;
        prompt = std::move(text);
        break;
    }
    if (user_idx == std::string::npos) {
        st.push_toast("Nothing to retry", "No user message before the failed turn", true);
        return false;
    }
    // Summary compaction preserves old error annotations but replaces their
    // original prompt with a synthetic user message. Never rewind to that
    // anchor: doing so would delete the compacted transcript and resend the
    // summary as though it were the user's prompt.
    if (!is_retry_anchor_valid(messages[user_idx])) {
        st.push_toast("Retry unavailable",
                      "The failed turn is anchored to a synthetic conversation summary; "
                      "no messages were changed",
                      true);
        return false;
    }

    auto rewound = rt->agent->rewind_to(user_idx);
    if (!rewound) {
        st.push_toast("Retry failed", rewound.err, true);
        return false;
    }

    // Drop the truncated turns from the runtime's display cache: reload from
    // the (now truncated) store so the next frame renders no stale error box
    // and no duplicated user bubble before the resend appends its fresh
    // optimistic bubble.
    auto truncated = st.store->load_full(sid);
    if (truncated) {
        const SessionMeta* meta = find_session(st, sid);
        rt->turns = turns_from_messages(truncated.value().messages,
                                        meta && !meta->cwd.empty() ? meta->cwd : st.active_cwd);
    } else {
        rt->turns.clear();
    }

    st.push_toast("Retrying…", "Re-running the failed turn", false);
    // Resend through the existing send path: it appends the fresh optimistic
    // user bubble, sets the running state + commit bookkeeping and surfaces a
    // synchronous send failure as an error toast itself.
    const bool accepted = st.send_user_prompt(prompt);
    return accepted && rt->running;
}

bool edit_and_resend_user_turn(AppState& st, const std::string& sid, size_t user_turn_ordinal,
                               const std::string& new_text, std::vector<ImageAttachment> images) {
    if (sid.empty() || st.route != RouteKind::Thread || sid != st.active_session_id) {
        st.push_toast("Cannot edit message", "Open the thread first", true);
        return false;
    }
    auto rt = st.active_runtime();
    if (!rt || !rt->agent) {
        st.push_toast("Cannot edit message", "The thread is not loaded", true);
        return false;
    }
    if (st.is_ephemeral_draft(sid) || rt->agent->is_ephemeral()) {
        st.push_toast("Cannot edit message", "An unsaved draft has no persisted turn", true);
        return false;
    }
    if (rt->running || rt->agent->is_running()) {
        st.push_toast("Turn in progress", "Wait for the current turn to finish before editing", true);
        return false;
    }
    if (!rt->agent->queued_turns().empty() || !rt->agent->pending_steers().empty()) {
        st.push_toast("Queued turns pending",
                      "Editing rewinds later messages; clear waiting turns first", true);
        return false;
    }
    if (!st.store) {
        st.push_toast("Edit failed", "No session store available", true);
        return false;
    }
    auto full = st.store->load_full(sid);
    if (!full) {
        st.push_toast("Edit failed", full.err, true);
        return false;
    }
    const std::vector<Message>& messages = full.value().messages;
    size_t seen = 0;
    size_t target_idx = std::string::npos;
    for (size_t i = 0; i < messages.size(); ++i) {
        const Message& m = messages[i];
        if (m.role != Role::User) continue;
        bool has_text = false;
        bool has_image = false;
        for (const Block& b : m.content) {
            if (b.kind == Block::Kind::Text && !b.text.empty()) has_text = true;
            else if (b.kind == Block::Kind::Image) has_image = true;
        }
        if (!has_text && !has_image) continue;  // pure tool-result message
        if (seen == user_turn_ordinal) {
            target_idx = i;
            break;
        }
        ++seen;
    }
    if (target_idx == std::string::npos) {
        st.push_toast("Cannot edit message", "Message not found in saved history", true);
        return false;
    }
    if (!is_retry_anchor_valid(messages[target_idx])) {
        st.push_toast("Edit unavailable",
                      "Cannot rewind to a synthetic compaction summary message", true);
        return false;
    }
    auto rewound = rt->agent->rewind_to(target_idx);
    if (!rewound) {
        st.push_toast("Edit failed", rewound.err, true);
        return false;
    }
    auto truncated = st.store->load_full(sid);
    if (truncated) {
        const SessionMeta* meta = find_session(st, sid);
        rt->turns = turns_from_messages(truncated.value().messages,
                                        meta && !meta->cwd.empty() ? meta->cwd : st.active_cwd);
    } else {
        rt->turns.clear();
    }
    const bool accepted = st.send_user_prompt(new_text, std::move(images));
    return accepted;
}

void AppState::cancel_active_turn() {
    auto rt = active_runtime();
    if (!rt || !rt->agent) return;
    if (rt->pending_permission) answer_pending_permission(*rt, Decision::Deny);
    if (rt->pending_question) answer_pending_question(*rt, "");
    rt->agent->cancel();
}

bool AppState::undo_turn_edits(size_t turn_idx) {
    auto rt = active_runtime();
    if (!rt || turn_idx >= rt->turns.size()) return false;
    const auto& files = rt->turns[turn_idx].edited_files;
    if (files.empty()) return false;
    std::vector<std::string> paths;
    paths.reserve(files.size());
    for (const auto& f : files) {
        if (!f.path.empty()) paths.push_back(f.path);
    }
    auto res = git::restore_files(active_cwd, paths);
    if (!res) {
        push_toast(tr(*this, "Nothing to undo", "元に戻せる変更がありません"), res.err, true);
        return false;
    }
    const int restored = res.value();
    if (restored <= 0) {
        push_toast(tr(*this, "Nothing to undo", "元に戻せる変更がありません"),
                   tr(*this, "No tracked files from this turn could be reverted",
                      "このターンで元に戻せる追跡ファイルはありません"),
                   true);
        return false;
    }
    branch_chip_refresh(*this);
    if (is_ja(*this)) {
        push_toast(std::to_string(restored) + " 個のファイルを元に戻しました");
    } else {
        push_toast(restored == 1 ? "Reverted 1 file"
                                 : "Reverted " + std::to_string(restored) + " files");
    }
    return true;
}

bool AppState::start_goal_turn(const std::string& criteria) {
    const size_t first = criteria.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        push_toast("Goal needs criteria", "Describe what should be true when done", true);
        return false;
    }
    const size_t last = criteria.find_last_not_of(" \t\r\n");
    const std::string trimmed = criteria.substr(first, last - first + 1);
    if (route != RouteKind::Thread || active_session_id.empty()) {
        if (create_new_thread(active_cwd).empty()) return false;
    }
    const std::string sid = active_session_id;
    if (is_ephemeral_draft(sid)) {
        // Promotion must succeed with meta.goal still unset so draft-goal
        // creation invariants remain strict.
        auto saved = persist_ephemeral_draft(sid);
        if (!saved) {
            push_toast("Unable to save thread", saved.err, true);
            return false;
        }
    }
    return send_user_prompt("/goal " + trimmed);
}

bool AppState::control_active_goal(std::string_view action) {
    if (route != RouteKind::Thread || active_session_id.empty() ||
        is_ephemeral_draft(active_session_id)) {
        push_toast("No active goal", "Open a saved thread first", true);
        return false;
    }
    auto rt = active_runtime();
    if (!rt || !rt->agent) {
        push_toast("No active goal", "The thread is not loaded", true);
        return false;
    }
    if (action == "pause" && rt->running) {
        cancel_active_turn();
        return true;
    }
    if (action == "clear" && rt->running) {
        cancel_active_turn();
        push_toast("Stopping turn", "Click Clear again once stopped to remove the goal", false);
        return true;
    }
    return send_user_prompt("/goal " + std::string(action));
}

void AppState::answer_permission(Decision d) {
    if (auto rt = active_runtime(); rt && rt->pending_permission) {
        answer_pending_permission(*rt, d);
        return;
    }
    for (auto& [id, rt] : runtimes) {
        if (rt && rt->pending_permission) {
            answer_pending_permission(*rt, d);
            return;
        }
    }
}

void AppState::answer_question(std::string answer) {
    if (auto rt = active_runtime(); rt && rt->pending_question) {
        answer_pending_question(*rt, std::move(answer));
        return;
    }
    for (auto& [id, rt] : runtimes) {
        if (rt && rt->pending_question) {
            answer_pending_question(*rt, std::move(answer));
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Settings mutators
// ---------------------------------------------------------------------------

void AppState::set_default_model(const std::string& model_spec) {
    if (model_spec.empty()) return;
    if (cfg.backend_spec(model_spec)) {
        cfg.new_thread_model = model_spec;
        return;
    }
    cfg.new_thread_model.reset();
    if (model_spec != "native") cfg.model = model_spec;
}

void AppState::set_active_model(const std::string& model_spec) {
    if (model_spec.empty()) return;
    set_default_model(model_spec);
    // "native", "<backend>" or "<backend>/<model>" select an agent backend.
    std::string backend, backend_model;
    if (model_spec == "native") backend = model_spec;
    else if (auto bs = cfg.backend_spec(model_spec)) std::tie(backend, backend_model) = *bs;
    auto rt = active_runtime();
    if (!backend.empty()) {
        // A bare backend runs its own default model, not the native one selected before.
        const bool keep_model = backend == "native" && rt && rt->agent && !rt->agent->meta().model.empty();
        if (backend == "native") backend_model = cfg.model;
        if (rt && rt->agent) {
            rt->agent->set_backend(backend);
            if (!keep_model) rt->agent->set_model(backend_model);
        }
        for (auto& m : sessions) {
            if (m.id != active_session_id) continue;
            m.backend = backend;
            if (backend != "native" || m.model.empty()) m.model = backend_model;
            (void)save_session_meta(m);
            for (auto& tab : tabs) {
                if (tab.session_id == m.id) tab.provider_hint = backend;
            }
            break;
        }
        return;
    }

    if (rt && rt->agent) {
        rt->agent->set_backend("native");
        rt->agent->set_model(model_spec);
    }
    for (auto& m : sessions) {
        if (m.id != active_session_id) continue;
        m.backend = "native";
        m.model = model_spec;
        (void)save_session_meta(m);
        for (auto& tab : tabs) {
            if (tab.session_id == m.id) tab.provider_hint = shell::provider_of_model(model_spec);
        }
        break;
    }
}

void AppState::set_active_mode(PermissionMode mode) {
    cfg.mode = mode;
    if (auto rt = active_runtime(); rt && rt->agent) rt->agent->set_mode(mode);
    for (auto& m : sessions) {
        if (m.id != active_session_id) continue;
        m.mode = mode;
        (void)save_session_meta(m);
        break;
    }
}

void AppState::set_active_effort(const std::optional<std::string>& effort) {
    cfg.effort = effort;
    for (auto& [id, rt] : runtimes)
        if (rt && rt->agent) rt->agent->set_effort(effort);
}

void AppState::toggle_theme() {
    theme_variant =
        theme_variant == ThemeVariant::Dark ? ThemeVariant::Light : ThemeVariant::Dark;
    cfg.theme = theme_variant == ThemeVariant::Dark ? "dark" : "light";
    cfg.color_theme = std::string(Theme::counterpart_preset(cfg.color_theme, theme_variant));
    save_config();
    if (window) window->request_redraw();
}

// ---------------------------------------------------------------------------
// Toasts, links & previews
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Toast actions (L15) — registry backed, see the ToastBook above.
// ---------------------------------------------------------------------------

ThreadState thread_state(const AppState& st, const SessionMeta& meta) {
    const auto it = st.runtimes.find(meta.id);
    if (it != st.runtimes.end() && it->second) {
        const ThreadRuntime& rt = *it->second;
        if (rt.pending_permission || rt.pending_question) return ThreadState::NeedsYou;
        if (rt.running) return ThreadState::Running;
    }
    if (meta.failed) return ThreadState::Failed;
    return meta.unread ? ThreadState::Review : ThreadState::Done;
}

ThreadState thread_state(const AppState& st, const std::string& session_id) {
    if (const SessionMeta* meta = find_session(st, session_id)) return thread_state(st, *meta);
    return ThreadState::Done;
}

const char* thread_state_label(const AppState& st, ThreadState state) {
    switch (state) {
        case ThreadState::NeedsYou: return tr(st, "Needs you", "要確認");
        case ThreadState::Failed: return tr(st, "Failed", "失敗");
        case ThreadState::Running: return tr(st, "Running", "実行中");
        case ThreadState::Review: return tr(st, "Ready to review", "レビュー待ち");
        case ThreadState::Done: break;
    }
    return tr(st, "Done", "完了");
}

void draw_thread_state(IRenderer& r, ThreadState state, Rect box) {
    const Theme& tk = r.theme();
    switch (state) {
        case ThreadState::NeedsYou: r.draw_icon(IconId::AlertCircle, box, tk.warning); break;
        case ThreadState::Failed: r.draw_icon(IconId::Close, box, tk.destructive); break;
        case ThreadState::Running:
            r.draw_icon(IconId::Spinner, box, tk.text_secondary, r.animation_time() * 1.6f);
            break;
        case ThreadState::Review:
            r.push_quad(shell::centered_rect(box, 7.f, 7.f), tk.foreground, 3.5f);
            break;
        case ThreadState::Done: r.draw_icon(IconId::Check, box, tk.text_secondary); break;
    }
}

// Tells the user about a thread that is not on screen, with a way to open it.
static void push_thread_toast(AppState& st, const std::string& session_id, ThreadState state,
                              const std::string& detail = {}) {
    const SessionMeta* meta = find_session(st, session_id);
    std::string text = meta && !meta->title.empty() ? meta->title : tr(st, "New thread", "新しいスレッド");
    if (!detail.empty()) text += ": " + detail;
    st.push_toast(thread_state_label(st, state), std::move(text), state == ThreadState::Failed);
    st.toasts.back().state = state;
    toast_set_action(st, st.toasts.back().id,
                     ToastAction{ToastActionKind::OpenThread, tr(st, "Open", "開く"), session_id});
}

void toast_set_action(AppState& st, uint64_t toast_id, ToastAction action) {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    g_toast_books[&st].actions[toast_id] = std::move(action);
}

std::optional<ToastAction> toast_get_action(const AppState& st, uint64_t toast_id) {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    const auto bit = g_toast_books.find(&st);
    if (bit == g_toast_books.end()) return std::nullopt;
    const auto it = bit->second.actions.find(toast_id);
    if (it == bit->second.actions.end()) return std::nullopt;
    return it->second;
}

void toast_clear_action(AppState& st, uint64_t toast_id) {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    const auto bit = g_toast_books.find(&st);
    if (bit == g_toast_books.end()) return;
    bit->second.actions.erase(toast_id);
}

void toast_prune_actions(AppState& st) {
    std::lock_guard<std::mutex> lk(g_toast_mu);
    const auto bit = g_toast_books.find(&st);
    if (bit == g_toast_books.end()) return;
    auto& actions = bit->second.actions;
    for (auto it = actions.begin(); it != actions.end();) {
        const uint64_t id = it->first;
        const bool live = std::any_of(st.toasts.begin(), st.toasts.end(),
                                      [id](const ToastItem& t) { return t.id == id; });
        if (live) {
            ++it;
        } else {
            it = actions.erase(it);
        }
    }
}

void AppState::push_toast(std::string title, std::string detail, bool is_error) {
    ToastItem toast;
    toast.id = next_toast_id++;
    toast.title = std::move(title);
    toast.detail = std::move(detail);
    toast.is_error = is_error;
    toast.expires_at_ms = unix_time_ms() + shell::kToastLifetimeMs;
    toasts.push_back(std::move(toast));
    constexpr size_t kMaxStoredToasts = 8;
    if (toasts.size() > kMaxStoredToasts) {
        toasts.erase(toasts.begin(), toasts.end() - static_cast<std::ptrdiff_t>(kMaxStoredToasts));
        toast_prune_actions(*this);  // L15: trimmed toasts lose their actions
    }
}

void AppState::open_link(std::string_view url) {
    const std::string u(url);
    static const std::string kScheme = "greencode://";
    if (u.rfind(kScheme, 0) != 0) {
        if (u.rfind("file://", 0) == 0) {
            std::string raw = u.substr(7);
            if (raw.rfind("localhost/", 0) == 0) raw.erase(0, 9);
            const auto hash = raw.find('#');
            if (hash != std::string::npos) raw.resize(hash);
            raw = shell::url_decode(raw);
            std::error_code ec;
            const std::filesystem::path p(raw);
            if (!raw.empty() && std::filesystem::is_regular_file(p, ec)) {
                open_preview_file(p.lexically_normal());
            }
            return;
        }
        if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
            if (window) window->open_url_external(u);
            return;
        }
        // Local or repo-relative path link (optionally with #L... or :line[:col]).
        std::string raw = u;
        const auto hash = raw.find('#');
        if (hash != std::string::npos) raw.resize(hash);
        auto try_open = [&](const std::string& candidate) -> bool {
            if (candidate.empty()) return false;
            std::filesystem::path p(candidate);
            if (p.is_relative() && !active_cwd.empty()) p = active_cwd / p;
            std::error_code ec;
            if (std::filesystem::is_regular_file(p, ec)) {
                open_preview_file(p.lexically_normal());
                return true;
            }
            return false;
        };
        if (try_open(raw)) return;
        // Strip trailing :digits (up to twice for :line:col).
        for (int pass = 0; pass < 2; ++pass) {
            const auto colon = raw.rfind(':');
            if (colon == std::string::npos || colon == 0) break;
            bool all_digits = colon + 1 < raw.size();
            for (size_t i = colon + 1; i < raw.size() && all_digits; ++i) {
                all_digits = std::isdigit(static_cast<unsigned char>(raw[i])) != 0;
            }
            if (!all_digits) break;
            raw.resize(colon);
            if (try_open(raw)) return;
        }
        return;
    }

    std::string rest = u.substr(kScheme.size());
    std::string query;
    const auto qpos = rest.find('?');
    if (qpos != std::string::npos) {
        query = rest.substr(qpos + 1);
        rest = rest.substr(0, qpos);
    }
    std::string host = rest;
    std::string path;
    const auto slash = rest.find('/');
    if (slash != std::string::npos) {
        host = rest.substr(0, slash);
        path = rest.substr(slash + 1);
    }

    auto param = [&](std::string_view key) -> std::string {
        size_t start = 0;
        while (start <= query.size()) {
            const size_t amp = query.find('&', start);
            const std::string pair =
                query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
            const auto eq = pair.find('=');
            if (eq != std::string::npos && shell::url_decode(pair.substr(0, eq)) == key) {
                return shell::url_decode(pair.substr(eq + 1));
            }
            if (amp == std::string::npos) break;
            start = amp + 1;
        }
        return {};
    };

    if (host == "new") {
        const std::string prompt = param("prompt");
        (void)create_new_thread(active_cwd);
        if (!prompt.empty()) (void)send_user_prompt(prompt);
    } else if (host == "thread") {
        const std::string id = shell::url_decode(path);
        if (!id.empty()) open_thread(id);
    } else if (host == "open") {
        std::string p = param("path");
        if (p.empty()) p = shell::url_decode(path);
        if (p.empty()) return;
        // Same selection path as the project picker (validate, explicit
        // register, switch active_cwd, rebuild projects, Home/new-draft
        // context) so deep links and the picker never diverge.
        (void)select_project(*this, std::filesystem::path(p), /*persist_add=*/true);
    }
}

void AppState::open_right_tab(RightTab tab) {
    if (std::find(open_right_tabs.begin(), open_right_tabs.end(), tab) == open_right_tabs.end()) {
        open_right_tabs.push_back(tab);
    }
    right_tab = tab;
    right_dock_open = true;
}

void AppState::open_review(const std::string& file) {
    if (!file.empty()) pending_diff_file = file;
    review_wide = true;
    open_right_tab(RightTab::Diff);
}

void AppState::close_right_tab(RightTab tab) {
    auto it = std::find(open_right_tabs.begin(), open_right_tabs.end(), tab);
    if (it != open_right_tabs.end()) {
        const size_t idx = static_cast<size_t>(it - open_right_tabs.begin());
        open_right_tabs.erase(it);
        if (right_tab == tab) {
            if (!open_right_tabs.empty()) {
                right_tab = open_right_tabs[std::min(idx, open_right_tabs.size() - 1)];
            } else if (!open_files.empty()) {
                preview_file = open_files.back();
                right_tab = RightTab::Preview;
            } else {
                open_right_tabs.push_back(RightTab::Launcher);
                right_tab = RightTab::Launcher;
            }
        }
    } else if (right_tab == tab) {
        if (!open_right_tabs.empty()) right_tab = open_right_tabs.back();
        else {
            open_right_tabs.push_back(RightTab::Launcher);
            right_tab = RightTab::Launcher;
        }
    }
}

void AppState::open_preview_file(const std::filesystem::path& p, int line) {
    if (std::find(open_files.begin(), open_files.end(), p) == open_files.end()) {
        open_files.push_back(p);
    }
    preview_file = p;
    preview_line = line;
    right_dock_open = true;
    right_tab = RightTab::Preview;
}

bool AppState::confirm_discard(const std::filesystem::path& p) {
    const uint64_t now = unix_time_ms();
    if (discard_asked_ == p && now < discard_asked_until_ms_) return true;
    discard_asked_ = p;
    discard_asked_until_ms_ = now + shell::kToastLifetimeMs;
    return false;
}

bool AppState::confirm_quit() {
    if (unsaved_files.empty() || confirm_discard({})) return true;
    push_toast(tr(*this, "Unsaved changes", "未保存の変更があります"),
               tr(*this, "Quit again to discard them", "もう一度終了すると破棄します"));
    return false;
}

void AppState::close_preview_file(const std::filesystem::path& p) {
    auto it = std::find(open_files.begin(), open_files.end(), p);
    if (it == open_files.end()) return;
    if (unsaved_files.count(p) != 0) {
        if (!confirm_discard(p)) {
            push_toast(tr(*this, "Unsaved changes", "未保存の変更があります"),
                       tr(*this, "Close again to discard them", "もう一度閉じると破棄します"));
            return;
        }
        unsaved_files.erase(p);
    }
    const size_t idx = static_cast<size_t>(it - open_files.begin());
    open_files.erase(it);
    if (preview_file != p) return;
    if (open_files.empty()) {
        preview_file.reset();
        if (right_tab == RightTab::Preview) right_tab = RightTab::Explorer;
    } else {
        preview_file = open_files[std::min(idx, open_files.size() - 1)];
    }
}

// ---------------------------------------------------------------------------
// Agent event pump
// ---------------------------------------------------------------------------

bool AppState::any_running() const noexcept {
    for (const auto& [id, rt] : runtimes) {
        if (rt && rt->running) return true;
    }
    return false;
}

bool AppState::poll_agent_events() {
    bool changed = false;
    const auto on_screen = [this](const std::string& sid) {
        return route == RouteKind::Thread && sid == active_session_id;
    };
    const uint64_t now = unix_time_ms();

    // Auto-expire toasts.
    if (!toasts.empty()) {
        const size_t before = toasts.size();
        toasts.erase(std::remove_if(toasts.begin(), toasts.end(),
                                    [now](const ToastItem& t) {
                                        return t.expires_at_ms != 0 && now >= t.expires_at_ms;
                                    }),
                     toasts.end());
        if (toasts.size() != before) {
            toast_prune_actions(*this);  // L15: expired toasts lose their actions
            changed = true;
        }
    }

    // Auto-wake threads whose snooze time has arrived (50 ms UI tick).
    if (sweep_expired_snoozes(*this, now) > 0) changed = true;

    // "Needs you": drain finished approval answers into toasts + throttled
    // (3 s) refresh of the waiting-runs list — disk reads, not every tick.
    if (poll_pending_approvals(*this)) {
        changed = true;
        // An approval changed; refresh the hub list immediately so a hub's
        // pending-approval badge never lags an answer.
        (void)refresh_hubs(*this, true);
    }

    // Drain durable PR-watch receipts and route wakes on the UI thread. The
    // potentially 30 s gh sweep itself runs only on the component's worker.
    if (poll_pr_watch_desktop(*this)) changed = true;

    // Hubs: throttled refresh of the cached list (badges, stale state).
    if (poll_hubs(*this)) changed = true;

    // Durable monitors come after PR-watch and hubs. Command execution and
    // the core timeout stay on the monitor worker; this hook only drains
    // thread-safe events/completions and applies the existing sweep throttle.
    if (poll_monitors(*this, now)) changed = true;

    // Side-chat completions append after every existing poll hook. Workers own
    // provider/registry waits; this hook only applies completed UI state.
    if (poll_side_chats(*this, now)) changed = true;

    std::vector<std::string> evict_after;
    for (auto& [sid, rt] : runtimes) {
        if (!rt || !rt->agent) continue;
        auto events = rt->agent->events().drain();
        if (events.empty()) continue;
        changed = true;
        // The worker names a new thread after its first message; show that at once.
        if (auto m = std::find_if(sessions.begin(), sessions.end(), [&](const SessionMeta& s) { return s.id == sid; });
            m != sessions.end() && m->title.empty()) {
            m->title = rt->agent->meta().title;
            for (auto& tab : tabs) {
                if (tab.session_id == sid && !m->title.empty()) tab.title = m->title;
            }
        }

        for (auto& ev : events) {
            switch (ev.kind) {
                case Event::Kind::TextDelta: {
                    append_text(active_assistant_turn(*rt), ev.text);
                    break;
                }
                case Event::Kind::ThinkingDelta: {
                    append_thinking(active_assistant_turn(*rt), ev.text);
                    break;
                }
                case Event::Kind::PlanUpdate: {
                    auto& turn = active_assistant_turn(*rt);
                    auto it = std::find_if(turn.work_logs.begin(), turn.work_logs.end(),
                                           [&](const WorkLogEntry& w) { return w.id == ev.id; });
                    if (it == turn.work_logs.end()) {
                        fold_narration(turn);
                        WorkLogEntry entry;
                        entry.id = ev.id;
                        entry.tool_name = ev.name;
                        entry.started_ms = now;
                        turn.work_logs.push_back(std::move(entry));
                        it = std::prev(turn.work_logs.end());
                    }
                    it->output = ev.text;
                    break;
                }
                case Event::Kind::SubagentUpdate: {
                    WorkLogEntry* it = find_running_log(*rt, ev.id);
                    if (!it) {
                        auto& turn = active_assistant_turn(*rt);
                        fold_narration(turn);
                        WorkLogEntry entry;
                        entry.id = ev.id;
                        entry.tool_name = "spawn_subagent";
                        entry.is_subagent = true;
                        entry.running = true;
                        entry.started_ms = now;
                        turn.work_logs.push_back(std::move(entry));
                        it = &turn.work_logs.back();
                    }
                    it->is_subagent = true;
                    if (ev.input.is_object()) {
                        if (const std::string r = ev.input.get_str("role"); !r.empty())
                            it->subagent_role = r;
                        if (const std::string b = ev.input.get_str("backend"); !b.empty())
                            it->subagent_backend = b;
                        if (const std::string m = ev.input.get_str("model"); !m.empty())
                            it->subagent_model = m;
                        if (const std::string s = ev.input.get_str("session_id"); !s.empty())
                            it->subagent_session_id = s;
                        if (const std::string br = ev.input.get_str("branch"); !br.empty())
                            it->subagent_branch = br;
                        if (ev.input.contains("steps")) {
                            it->subagent_steps = static_cast<uint32_t>(
                                std::max<int64_t>(0, ev.input.get_int("steps", 0)));
                        }
                    }
                    if (!ev.name.empty() && it->subagent_session_id.empty()) {
                        it->subagent_session_id = ev.name;
                    }
                    it->subagent_status_line = ev.text;
                    break;
                }
                case Event::Kind::ToolStart: {
                    auto& turn = active_assistant_turn(*rt);
                    // The final ACP plan reuses the id its live PlanUpdate entry already has.
                    if (std::any_of(turn.work_logs.begin(), turn.work_logs.end(),
                                    [&](const WorkLogEntry& w) { return w.id == ev.id && w.running; }))
                        break;
                    fold_narration(turn);
                    WorkLogEntry entry;
                    entry.id = ev.id;
                    entry.tool_name = ev.name;
                    entry.summary = shell::summarize_tool_input(ev.input);
                    if (entry.summary.empty()) entry.summary = shell::one_line(ev.text);
                    if (const SessionMeta* m = find_session(*this, sid))
                        entry.summary = shell::relative_to(std::move(entry.summary), m->cwd);
                    entry.running = true;
                    entry.started_ms = now;
                    populate_subagent_from_input(entry, ev.input, ev.name);
                    turn.work_logs.push_back(std::move(entry));
                    const SessionMeta* meta = find_session(*this, sid);
                    const std::filesystem::path edit_cwd =
                        meta && !meta->cwd.empty() ? meta->cwd : active_cwd;
                    auto edits = extract_tool_edits(ev.name, ev.input, edit_cwd);
                    if (!edits.empty()) {
                        book_stash_tool_edits(this, sid, ev.id, std::move(edits));
                    }
                    if (ev.name == "computer" || ev.name.rfind("computer_", 0) == 0 ||
                        ev.name.find("greencode-computer") != std::string::npos) {
                        if (!right_dock_open || right_tab == RightTab::Launcher) {
                            open_right_tab(RightTab::Screen);
                        }
                    }
                    break;
                }
                case Event::Kind::ToolEnd: {
                    const SessionMeta* meta = find_session(*this, sid);
                    const std::filesystem::path edit_cwd =
                        meta && !meta->cwd.empty() ? meta->cwd : active_cwd;
                    std::string edit_tool_name = ev.name;
                    if (WorkLogEntry* w = find_running_log(*rt, ev.id)) {
                        if (!ev.name.empty()) w->tool_name = ev.name;
                        edit_tool_name = w->tool_name;
                        if (w->summary.empty() && ev.input.is_object()) {
                            w->summary = shell::relative_to(shell::summarize_tool_input(ev.input), edit_cwd);
                        }
                        w->running = false;
                        w->finished_ms = now;
                        w->output = ev.text;
                        w->is_error = ev.is_error;
                        w->subagent_status_line.clear();
                        parse_subagent_output_header(*w);
                        truncate_worklog_output(*w);
                    } else {
                        // Tolerate a missing ToolStart (e.g. hydrated mid-turn).
                        auto& turn = active_assistant_turn(*rt);
                        fold_narration(turn);
                        WorkLogEntry entry;
                        entry.id = ev.id;
                        entry.tool_name = ev.name;
                        if (ev.input.is_object()) {
                            entry.summary = shell::relative_to(shell::summarize_tool_input(ev.input), edit_cwd);
                        }
                        entry.running = false;
                        entry.is_error = ev.is_error;
                        entry.started_ms = now;
                        entry.finished_ms = now;
                        entry.output = ev.text;
                        populate_subagent_from_input(entry, ev.input, ev.name);
                        parse_subagent_output_header(entry);
                        truncate_worklog_output(entry);
                        turn.work_logs.push_back(std::move(entry));
                    }
                    auto pending_edits = book_take_tool_edits(this, sid, ev.id);
                    if (pending_edits.empty() && !ev.is_error && ev.input.is_object()) {
                        pending_edits = extract_tool_edits(edit_tool_name, ev.input, edit_cwd);
                    }
                    if (!ev.is_error && !pending_edits.empty() && !rt->turns.empty() &&
                        rt->turns.back().kind == TranscriptTurn::Kind::Assistant) {
                        auto& turn_edits = rt->turns.back().edited_files;
                        for (auto& fe : pending_edits) {
                            merge_turn_file_edit(turn_edits, std::move(fe));
                        }
                        sort_turn_file_edits(turn_edits);
                    }
                    break;
                }
                case Event::Kind::PermissionRequest: {
                    PendingPermission pending;
                    pending.tool = ev.name;
                    pending.summary = ev.text.empty() ? shell::summarize_tool_input(ev.input)
                                                      : ev.text;
                    if (const SessionMeta* m = find_session(*this, sid))
                        pending.summary = shell::relative_to(std::move(pending.summary), m->cwd);
                    pending.reply = ev.permission_reply;
                    rt->pending_permission = std::move(pending);
                    if (!on_screen(sid))
                        push_thread_toast(*this, sid, ThreadState::NeedsYou,
                                          rt->pending_permission->summary);
                    break;
                }
                case Event::Kind::QuestionRequest: {
                    PendingQuestion pq;
                    pq.question = ev.text;
                    pq.allow_custom = ev.input["allow_custom"].is_bool()
                                          ? ev.input["allow_custom"].as_bool()
                                          : true;
                    const Json& opts = ev.input["options"];
                    if (opts.is_array()) {
                        for (const auto& item : opts.as_array()) {
                            if (item.is_string()) {
                                if (!item.as_string().empty()) {
                                    pq.choices.push_back({item.as_string(), ""});
                                }
                            } else if (item.is_object()) {
                                const std::string label = item.get_str("label");
                                if (!label.empty()) {
                                    pq.choices.push_back({label, item.get_str("description")});
                                }
                            }
                        }
                    }
                    pq.reply = ev.question_reply;
                    rt->pending_question = std::move(pq);
                    if (!on_screen(sid))
                        push_thread_toast(*this, sid, ThreadState::NeedsYou,
                                          rt->pending_question->question);
                    break;
                }
                case Event::Kind::UsageUpdate: {
                    if (ev.id.empty() || ev.id == sid) {  // a helper has its own context
                        rt->usage = ev.usage;
                        if (ev.context_tokens > 0) {
                            rt->usage = {};
                            rt->usage.input = ev.context_tokens;
                        }
                    }
                    // Native turns already record usage inside the agent loop;
                    // external backends do not, so record those here.
                    const SessionMeta* meta = find_session(*this, sid);
                    const std::string backend = meta ? meta->backend : "native";
                    if (db && backend != "native") {
                        const std::string model = meta ? meta->model : cfg.model;
                        (void)db->record_usage(sid, model, ev.usage);
                    }
                    break;
                }
                case Event::Kind::UsageAux:
                    break;
                case Event::Kind::Notify:
                    if (ev.name == "goal" && rt->agent) {
                        const auto latest_goal = rt->agent->meta().goal;
                        for (auto& m : sessions) {
                            if (m.id == sid) {
                                m.goal = latest_goal;
                                break;
                            }
                        }
                    }
                    push_toast("Notice", ev.text, false);
                    break;
                case Event::Kind::CommandResult: {
                    if (ev.name == "goal" && rt->agent) {
                        const auto latest_goal = rt->agent->meta().goal;
                        for (auto& m : sessions) {
                            if (m.id == sid) {
                                m.goal = latest_goal;
                                break;
                            }
                        }
                    }
                    // Core slash-command output belongs in the transcript, not
                    // just a transient toast, so it stays readable afterwards.
                    TranscriptTurn turn;
                    turn.kind = TranscriptTurn::Kind::Assistant;
                    turn.text = ev.text;
                    rt->turns.push_back(std::move(turn));
                    if (sid != active_session_id) push_toast("Command", ev.text, false);
                    break;
                }
                case Event::Kind::Error: {
                    // Inline in the thread, where the reply would have been; a toast only
                    // when the failing thread is not on screen.
                    std::string& err = active_assistant_turn(*rt).error;
                    if (!err.empty()) err += "\n";
                    err += ev.text;
                    if (!on_screen(sid)) push_thread_toast(*this, sid, ThreadState::Failed, ev.text);
                    break;
                }
                case Event::Kind::UserMessageCommitted: {
                    // send_user_prompt already appended the user turn
                    // optimistically; only append when no optimistic turn is
                    // waiting for this commit.
                    if (!book_consume_commit(this, sid)) {
                        TranscriptTurn turn;
                        turn.kind = TranscriptTurn::Kind::User;
                        turn.text = ev.text;
                        rt->turns.push_back(std::move(turn));
                    }
                    // A PR wake stays in the durable queue until this commit;
                    // now remove only its matching marker, never user prompts.
                    (void)pr_watch_desktop_user_message_committed(*this, sid, ev.text);
                    break;
                }
                case Event::Kind::SessionSwitch: {
                    // Core /fork or /resume performed the store operation;
                    // switch the view to the target session. The emitting
                    // runtime goes idle and is evicted by the normal path.
                    if (ev.id != sid) navigate(RouteKind::Thread, ev.id);
                    if (!ev.text.empty()) {
                        if (auto nrt = active_runtime()) {
                            TranscriptTurn turn;
                            turn.kind = TranscriptTurn::Kind::Assistant;
                            turn.text = ev.text;
                            nrt->turns.push_back(std::move(turn));
                        }
                    }
                    break;
                }
                case Event::Kind::Done: {
                    rt->running = false;
                    ++files_revision;
                    if (!rt->turns.empty()) settle_answer(rt->turns.back());
                    if (rt->pending_permission) answer_pending_permission(*rt, Decision::Deny);
                    if (rt->pending_question) answer_pending_question(*rt, "");

                    const uint64_t started = book_take_turn_start(this, sid);
                    const auto pre_git = book_take_pre_turn_git(this, sid);
                    TranscriptTurn* done_asst = nullptr;
                    for (auto t = rt->turns.rbegin(); t != rt->turns.rend(); ++t) {
                        if (t->kind == TranscriptTurn::Kind::Assistant) {
                            done_asst = &(*t);
                            break;
                        }
                    }
                    if (done_asst) {
                        if (started != 0) {
                            done_asst->duration_ms = now > started ? now - started : 0;
                        }
                        if (pre_git.has_value()) {
                            const SessionMeta* meta = find_session(*this, sid);
                            const std::filesystem::path edit_cwd =
                                meta && !meta->cwd.empty() ? meta->cwd : active_cwd;
                            if (!edit_cwd.empty() && git::is_repo(edit_cwd)) {
                                auto st_res = git::status(edit_cwd);
                                if (st_res) {
                                    for (const auto& f : st_res.value().files) {
                                        auto pit = pre_git->find(f.path);
                                        const bool existed = (pit != pre_git->end());
                                        const int old_a = existed ? pit->second.first : 0;
                                        const int old_d = existed ? pit->second.second : 0;
                                        if (existed && f.additions == old_a && f.deletions == old_d) {
                                            continue;
                                        }
                                        int da = f.additions - old_a;
                                        int dd = f.deletions - old_d;
                                        if (da < 0 || dd < 0) {
                                            da = f.additions;
                                            dd = f.deletions;
                                        }
                                        auto eit = std::find_if(
                                            done_asst->edited_files.begin(),
                                            done_asst->edited_files.end(),
                                            [&](const TurnFileEdit& e) { return e.path == f.path; });
                                        if (eit != done_asst->edited_files.end()) {
                                            if (da > 0 || dd > 0) {
                                                eit->additions = da;
                                                eit->deletions = dd;
                                            }
                                        } else {
                                            done_asst->edited_files.push_back(
                                                TurnFileEdit{f.path, da, dd, ""});
                                        }
                                    }
                                    sort_turn_file_edits(done_asst->edited_files);
                                }
                            }
                        }
                    }

                    // The worker persists title/usage before emitting Done.
                    bool tab_open = false;
                    for (auto& tab : tabs) {
                        if (tab.session_id == sid) {
                            tab_open = true;
                            tab.running = false;
                        }
                    }
                    // Persisted workers refresh from disk as before. An
                    // ephemeral local-command worker instead returns its live
                    // meta directly: load_meta would create a lock sidecar.
                    std::optional<SessionMeta> fresh;
                    if (rt->agent && rt->agent->is_ephemeral()) {
                        fresh = rt->agent->meta();
                    } else if (store) {
                        auto loaded = store->load_meta(sid);
                        if (loaded) fresh = std::move(loaded).value();
                    }
                    if (fresh) {
                        const bool cancelled = ev.text == "cancelled";
                        const bool failed = !cancelled && done_asst && !done_asst->error.empty();
                        const bool unread = fresh->unread || (!cancelled && !on_screen(sid));
                        const bool changed = fresh->failed != failed || fresh->unread != unread;
                        fresh->failed = failed;
                        fresh->unread = unread;
                        for (auto& m : sessions) {
                            if (m.id != sid) continue;
                            m.failed = failed;
                            m.unread = unread;
                            m.title = fresh->title;
                            m.model = fresh->model;
                            m.backend = fresh->backend;
                            m.mode = fresh->mode;
                            m.cwd = fresh->cwd;
                            m.total_usage = fresh->total_usage;
                            m.updated = fresh->updated;
                            m.goal = fresh->goal;
                            break;
                        }
                        if (is_ephemeral_draft(sid)) {
                            if (const SessionMeta* visible = find_session(*this, sid))
                                sync_ephemeral_meta(*this, *visible);
                        } else if (changed) {
                            (void)save_session_meta(*fresh);
                        }
                        // A failure was already announced when the error arrived.
                        if (!cancelled && !failed && !on_screen(sid))
                            push_thread_toast(*this, sid, ThreadState::Review);
                        for (auto& tab : tabs) {
                            if (tab.session_id != sid) continue;
                            if (!fresh->title.empty()) tab.title = fresh->title;
                            tab.provider_hint = shell::provider_of_thread(*fresh);
                        }
                    }
                    // A durable PR marker is handled only on its addressed
                    // runtime, including in the background. It never falls
                    // through to the ordinary pop path or an active wrong thread.
                    const bool pr_wake_handled =
                        pr_watch_desktop_done(*this, sid, rt, ev.text, now);
                    // Otherwise a completed (not cancelled) turn drains the real
                    // user queue first, then an armed goal. Cancelled turns leave
                    // both queues intact for the user to review, and only the
                    // focused thread auto-sends ordinary work (a background
                    // switch must not fire queued user/Goal work on its own).
                    if (!pr_wake_handled && ev.text != "cancelled" && sid == active_session_id) {
                        // Defense in depth: even if a commit/cleanup hook exposes
                        // a new marker after pr_watch_desktop_done returned, the
                        // ordinary user/Goal drain must never pop that marker.
                        auto block_marker_front = [&]() {
                            const auto queued = rt->agent->queued_turns();
                            if (queued.empty() || !pr_watch_desktop_wake_event_id(queued.front()))
                                return false;
                            push_toast("PR wake stays queued",
                                       sid + ": the ordinary queue send was blocked; "
                                       "the marker remains on its addressed PR wake path",
                                       true);
                            return true;
                        };
                        bool queue_blocked = block_marker_front();
                        // A draft can drain local commands in memory, but the
                        // first real queued prompt must be promoted create-only
                        // before pop/send. Local slash commands never promote.
                        const bool draft_turn = is_ephemeral_draft(sid);
                        if (draft_turn && !is_temporary_draft(sid) && !queue_blocked) {
                            const auto queued = rt->agent->queued_turns();
                            if (!queued.empty() && !AgentSession::is_slash_command(queued.front())) {
                                auto saved = persist_ephemeral_draft(sid);
                                if (!saved) {
                                    // Leave the queue and draft untouched; no
                                    // provider request is made without meta.
                                    push_toast("Unable to save thread", saved.err, true);
                                    queue_blocked = true;
                                }
                            }
                        }
                        if (!queue_blocked) queue_blocked = block_marker_front();
                        if (!queue_blocked) {
                            // Order is intentional: real user work, create-only
                            // first-send promotion above, then armed Goal work.
                            auto next = rt->agent->pop_next_queued_turn();
                            const bool goal_next = !next.has_value();
                            // Even after a draft was promoted for a queued user
                            // prompt, this drain must never synthesize Goal work
                            // from the formerly ephemeral generation.
                            if (goal_next && !draft_turn) {
                                if (auto goal = rt->agent->pop_next_goal_continuation())
                                    next = QueuedTurn{std::move(*goal)};
                            }
                            if (next) {
                                rt->running = true;
                                book_set_turn_start(this, sid, now);
                                book_snapshot_turn_git(this, sid, active_cwd);
                                auto res = rt->agent->send_prompt_automatic(next->text, std::move(next->images));
                                if (!res.ok) {
                                    rt->running = false;
                                    (void)book_take_turn_start(this, sid);
                                    // A popped autonomous prompt must fail closed.
                                    // Mirror TUI/headless: cancel pauses the goal
                                    // instead of leaving goal_turn_active_ wedged.
                                    if (goal_next) rt->agent->cancel();
                                    push_toast(goal_next ? "Unable to continue goal" : "Unable to send message",
                                               res.err, true);
                                } else {
                                    for (auto& tab : tabs) {
                                        if (tab.session_id == sid) tab.running = true;
                                    }
                                }
                            }
                        }
                    }
                    if (!any_running() && window) window->set_animating(false);
                    if (!tab_open && !rt->running) evict_after.push_back(sid);
                    break;
                }
            }
        }
    }

    for (const auto& sid : evict_after) evict_runtime(*this, sid);
    return changed;
}

}  // namespace greencode::ui
