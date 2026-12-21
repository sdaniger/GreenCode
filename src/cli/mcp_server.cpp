#include "internal.hpp"

#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#include "greencode/core/workflow.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

// Workspace-scoped tools exposed over MCP, plus read-only GreenCode state
// tools (search_threads) and cross-process thread tools (wait_thread,
// stop_thread, queue_*). Names not present in the core ToolRegistry fall
// back to the native implementations below.
const char* kSafeTools[] = {"read", "write", "edit", "glob", "grep", "ls", "git_status", "git_diff",
                            "search_threads", "wait_thread", "stop_thread", "queue_list", "queue_add",
                            "queue_remove", "queue_edit", "queue_clear", "queue_steer", "workflow_runs",
                            "workflow_questions", "workflow_approve", "workflow_cancel",
                            "spawn_subagent"};

struct McpToolEntry {
    ToolDef def;
    bool via_registry = false;
};

struct McpServer {
    fs::path cwd;
    Config cfg;
    std::unique_ptr<ToolRegistry> registry;
    PermissionEngine permissions;
    EventQueue events;
    std::atomic<bool> cancel{false};
    ToolContext ctx;
    std::map<std::string, McpToolEntry> tools;

    McpServer() : permissions(PermissionMode::Full) {}
};

void to_lower(std::string& s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < s.size()) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(s.substr(start));
            return lines;
        }
        lines.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

// Resolves a user-supplied path against the workspace root and rejects anything
// that escapes it.
bool resolve_workspace_path(const fs::path& cwd, const std::string& user, fs::path& out) {
    fs::path p = user.empty() ? cwd : fs::path(user);
    if (p.is_relative()) p = cwd / p;
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(p, ec);
    if (ec) return false;
    fs::path base = fs::weakly_canonical(cwd, ec);
    if (ec) return false;
    std::string b = base.string();
    std::string c = canon.string();
    if (c == b) {
        out = canon;
        return true;
    }
    if (!b.empty() && b.back() != '/') b += '/';
    if (c.size() > b.size() && c.compare(0, b.size(), b) == 0) {
        out = canon;
        return true;
    }
    return false;
}

bool glob_match_at(const std::string& pat, size_t pi, const std::string& str, size_t si) {
    while (pi < pat.size()) {
        char pc = pat[pi];
        if (pc == '*') {
            size_t pj = pi;
            while (pj < pat.size() && pat[pj] == '*') pj++;
            bool cross = (pj - pi) >= 2;  // '**' crosses directory separators
            if (pj >= pat.size()) {
                if (cross) return true;
                return str.find('/', si) == std::string::npos;
            }
            if (cross && pat[pj] == '/' && glob_match_at(pat, pj + 1, str, si)) return true;  // '**/' = zero dirs
            for (size_t k = si; k <= str.size(); k++) {
                if (glob_match_at(pat, pj, str, k)) return true;
                if (k == str.size()) break;
                if (!cross && str[k] == '/') break;
            }
            return false;
        }
        if (si >= str.size()) return false;
        if (pc == '?') {
            if (str[si] == '/') return false;
            pi++;
            si++;
            continue;
        }
        if (pc != str[si]) return false;
        pi++;
        si++;
    }
    return si >= str.size();
}

bool glob_match(const std::string& pattern, const std::string& str) {
    return glob_match_at(pattern, 0, str, 0);
}

ToolOutput native_read(const Json& args, const fs::path& cwd) {
    std::string rel = args.get_str("path");
    if (rel.empty()) return ToolOutput{"read: missing 'path'", true};
    fs::path fp;
    if (!resolve_workspace_path(cwd, rel, fp)) return ToolOutput{"read: path escapes the workspace: " + rel, true};
    std::ifstream in(fp, std::ios::binary);
    if (!in) return ToolOutput{"read: cannot open " + rel, true};
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    int64_t offset = args.get_int("offset", 0);
    int64_t limit = args.get_int("limit", 2000);
    if (offset < 0) offset = 0;
    if (limit <= 0) limit = 2000;
    auto lines = split_lines(content);
    std::string out;
    int64_t end = std::min<int64_t>(static_cast<int64_t>(lines.size()), offset + limit);
    for (int64_t i = offset; i < end; i++) {
        out += lines[static_cast<size_t>(i)];
        out += '\n';
    }
    return ToolOutput{out, false};
}

ToolOutput native_write(const Json& args, const fs::path& cwd) {
    std::string rel = args.get_str("path");
    std::string content = args.get_str("content");
    if (rel.empty()) return ToolOutput{"write: missing 'path'", true};
    fs::path fp;
    if (!resolve_workspace_path(cwd, rel, fp)) return ToolOutput{"write: path escapes the workspace: " + rel, true};
    std::error_code ec;
    fs::create_directories(fp.parent_path(), ec);
    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (!out) return ToolOutput{"write: cannot open " + rel, true};
    out << content;
    out.flush();
    if (!out) return ToolOutput{"write: failed writing " + rel, true};
    return ToolOutput{"wrote " + std::to_string(content.size()) + " bytes to " + rel, false};
}

ToolOutput native_edit(const Json& args, const fs::path& cwd) {
    std::string rel = args.get_str("path");
    std::string old_s = args.get_str("old_string");
    std::string new_s = args.get_str("new_string");
    if (rel.empty() || old_s.empty()) return ToolOutput{"edit: 'path' and 'old_string' are required", true};
    fs::path fp;
    if (!resolve_workspace_path(cwd, rel, fp)) return ToolOutput{"edit: path escapes the workspace: " + rel, true};
    std::ifstream in(fp, std::ios::binary);
    if (!in) return ToolOutput{"edit: cannot open " + rel, true};
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    size_t first = content.find(old_s);
    if (first == std::string::npos) return ToolOutput{"edit: old_string not found in " + rel, true};
    if (content.find(old_s, first + 1) != std::string::npos) {
        return ToolOutput{"edit: old_string is not unique in " + rel, true};
    }
    content.replace(first, old_s.size(), new_s);
    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (!out) return ToolOutput{"edit: cannot write " + rel, true};
    out << content;
    out.flush();
    if (!out) return ToolOutput{"edit: failed writing " + rel, true};
    return ToolOutput{"edited " + rel, false};
}

ToolOutput native_ls(const Json& args, const fs::path& cwd) {
    std::string rel = args.get_str("path");
    fs::path fp;
    if (!resolve_workspace_path(cwd, rel, fp)) return ToolOutput{"ls: path escapes the workspace", true};
    std::error_code ec;
    if (!fs::is_directory(fp, ec)) {
        return ToolOutput{"ls: not a directory: " + (rel.empty() ? std::string(".") : rel), true};
    }
    std::vector<std::string> entries;
    for (fs::directory_iterator it(fp, ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = it->path().filename().string();
        std::error_code dec;
        if (it->is_directory(dec)) name += '/';
        entries.push_back(name);
    }
    std::sort(entries.begin(), entries.end());
    std::string out;
    for (const auto& e : entries) {
        out += e;
        out += '\n';
    }
    return ToolOutput{out, false};
}

ToolOutput native_glob(const Json& args, const fs::path& cwd) {
    std::string pattern = args.get_str("pattern");
    if (pattern.empty()) return ToolOutput{"glob: missing 'pattern'", true};
    fs::path base = cwd;
    std::string rel_base = args.get_str("path");
    if (!rel_base.empty() && !resolve_workspace_path(cwd, rel_base, base)) {
        return ToolOutput{"glob: path escapes the workspace", true};
    }
    bool match_basename = pattern.find('/') == std::string::npos;
    std::vector<std::string> matches;
    std::error_code ec;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end) {
        const fs::path& p = it->path();
        std::error_code dec;
        if (it->is_directory(dec)) {
            if (p.filename() == ".git") it.disable_recursion_pending();
        } else {
            std::error_code rec;
            std::string relp = fs::relative(p, base, rec).generic_string();
            if (!rec && (glob_match(pattern, relp) ||
                         (match_basename && glob_match(pattern, p.filename().string())))) {
                matches.push_back(relp);
                if (matches.size() >= 200) break;
            }
        }
        it.increment(ec);
    }
    std::sort(matches.begin(), matches.end());
    std::string out;
    for (const auto& m : matches) {
        out += m;
        out += '\n';
    }
    return ToolOutput{out, false};
}

ToolOutput native_grep(const Json& args, const fs::path& cwd) {
    std::string pattern = args.get_str("pattern");
    if (pattern.empty()) return ToolOutput{"grep: missing 'pattern'", true};
    bool ignore_case = args.get_bool("ignore_case", false);
    fs::path base = cwd;
    std::string rel_base = args.get_str("path");
    if (!rel_base.empty() && !resolve_workspace_path(cwd, rel_base, base)) {
        return ToolOutput{"grep: path escapes the workspace", true};
    }
    std::string needle = pattern;
    if (ignore_case) to_lower(needle);
    std::string out;
    size_t hits = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end && hits < 100) {
        const fs::path& p = it->path();
        std::error_code dec;
        if (it->is_directory(dec)) {
            if (p.filename() == ".git") it.disable_recursion_pending();
            it.increment(ec);
            continue;
        }
        std::error_code szec;
        uint64_t sz = it->file_size(szec);
        if (!szec && sz <= 5 * 1024 * 1024) {
            std::ifstream in(p, std::ios::binary);
            if (in) {
                std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (content.find('\0') == std::string::npos) {
                    std::string hay = content;
                    if (ignore_case) to_lower(hay);
                    auto lines = split_lines(content);
                    auto hay_lines = split_lines(hay);
                    std::error_code rec;
                    std::string relp = fs::relative(p, base, rec).generic_string();
                    for (size_t li = 0; li < lines.size() && hits < 100; li++) {
                        const std::string& probe = li < hay_lines.size() ? hay_lines[li] : lines[li];
                        if (probe.find(needle) != std::string::npos) {
                            out += relp;
                            out += ':';
                            out += std::to_string(li + 1);
                            out += ':';
                            out += lines[li];
                            out += '\n';
                            hits++;
                        }
                    }
                }
            }
        }
        it.increment(ec);
    }
    return ToolOutput{out, false};
}

ToolOutput native_git_status(const Json& args, const fs::path& cwd) {
    (void)args;
    auto st = git::status(cwd);
    if (!st.ok) return ToolOutput{"git_status: " + st.err, true};
    const git::GitStatus& g = st.value();
    if (!g.is_repo) return ToolOutput{"not a git repository", true};
    std::string out = "branch: " + g.branch;
    if (!g.upstream.empty()) {
        out += " (upstream " + g.upstream + ", ahead " + std::to_string(g.ahead) + ", behind " +
               std::to_string(g.behind) + ")";
    }
    out += '\n';
    for (const auto& f : g.files) {
        out += f.index_status;
        out += f.worktree_status;
        out += ' ';
        out += f.path;
        if (f.additions != 0 || f.deletions != 0) {
            out += " (+" + std::to_string(f.additions) + "/-" + std::to_string(f.deletions) + ")";
        }
        out += '\n';
    }
    return ToolOutput{out, false};
}

ToolOutput native_git_diff(const Json& args, const fs::path& cwd) {
    std::string rel = args.get_str("path");
    bool staged = args.get_bool("staged", false);
    std::optional<std::string_view> file;
    if (!rel.empty()) file = std::string_view(rel);
    auto d = git::diff(cwd, file, staged);
    if (!d.ok) return ToolOutput{"git_diff: " + d.err, true};
    return ToolOutput{d.value(), false};
}

// Read-only search over GreenCode's own saved threads (~/.greencode/sessions).
ToolOutput native_search_threads(const Json& args) {
    const std::string query = args.get_str("query");
    int64_t limit = args.get_int("limit", 20);
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;
    SessionStore store;
    auto hits = search_threads(store, query, static_cast<size_t>(limit));
    if (!hits.ok) return ToolOutput{"search_threads: " + hits.err, true};
    if (hits.value().empty()) return ToolOutput{"no threads match: " + query, false};
    std::string out;
    for (const ThreadSearchHit& h : hits.value()) {
        std::string id = h.meta.id.size() > 8 ? h.meta.id.substr(0, 8) : h.meta.id;
        out += id + "  " + format_timestamp_ms(h.meta.updated) + "  " + h.meta.model + "  " +
               (h.meta.title.empty() ? "(untitled)" : h.meta.title) + "\n";
        if (!h.snippet.empty()) out += "    " + h.snippet + "\n";
    }
    return ToolOutput{out, false};
}

// Polls the cross-process turn marker until the thread is idle or the timeout
// elapses. Reads only; never cancels anything.
ToolOutput native_wait_thread(const Json& args) {
    const std::string id_arg = args.get_str("id");
    if (id_arg.empty()) return ToolOutput{"wait_thread: missing 'id'", true};
    int64_t timeout_ms = args.get_int("timeout_ms", 30000);
    if (timeout_ms < 0) timeout_ms = 0;
    if (timeout_ms > 300000) timeout_ms = 300000;
    SessionStore store;
    auto resolved = store.resolve_id(id_arg);
    if (!resolved.ok) return ToolOutput{"wait_thread: " + resolved.err, true};
    const std::string id = resolved.value();
    const std::string short_id = id.size() > 8 ? id.substr(0, 8) : id;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (!session_turn_active(id)) {
            return ToolOutput{"thread " + short_id + " is idle", false};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return ToolOutput{"timeout: thread " + short_id + " is still running", false};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

// Cooperative cross-process cancellation: drops the cancel-request file the
// running worker consumes at its next turn boundary.
ToolOutput native_stop_thread(const Json& args) {
    const std::string id_arg = args.get_str("id");
    if (id_arg.empty()) return ToolOutput{"stop_thread: missing 'id'", true};
    SessionStore store;
    auto resolved = store.resolve_id(id_arg);
    if (!resolved.ok) return ToolOutput{"stop_thread: " + resolved.err, true};
    const std::string id = resolved.value();
    const std::string short_id = id.size() > 8 ? id.substr(0, 8) : id;
    if (!session_turn_active(id)) {
        return ToolOutput{"thread " + short_id + " is idle (nothing to stop)", false};
    }
    auto delivery = request_turn_cancel(id);
    if (!delivery) {
        return ToolOutput{"stop_thread: unable to deliver cancellation for thread " + short_id +
                              ": " + delivery.err,
                          true};
    }
    return ToolOutput{"cancel requested for thread " + short_id +
                          " (takes effect at the next turn boundary)",
                      false};
}

// ---------------------------------------------------------------------------
// Cross-process queue tools (queue_list / queue_add / queue_remove /
// queue_edit / queue_clear / queue_steer)
//
// The MCP server runs in a different process from the app that owns the
// session, so mutations travel through the <id>.queue command file (see
// session.hpp). While a turn is running, the owning app applies pending
// commands at its next round boundary or queue access; when no turn is
// running, these tools apply them to the persisted meta right away (applier
// of last resort) so edits materialize even with no app open. Indices are
// 1-based, matching queue_list output and the TUI's /queue command.
// ---------------------------------------------------------------------------

std::string queue_short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

std::optional<std::string> resolve_queue_thread(const Json& args, const std::string& tool, ToolOutput& err) {
    const std::string id_arg = args.get_str("id");
    if (id_arg.empty()) {
        err = ToolOutput{tool + ": missing 'id'", true};
        return std::nullopt;
    }
    SessionStore store;
    auto resolved = store.resolve_id(id_arg);
    if (!resolved.ok) {
        err = ToolOutput{tool + ": " + resolved.err, true};
        return std::nullopt;
    }
    return resolved.value();
}

struct QueueView {
    SessionMeta meta;
    std::vector<QueuedTurn> effective;  // persisted queue + pending commands applied in file order
    std::vector<QueueCommand> pending;
    QueueApplyResult preview;
    bool running = false;
};

bool load_queue_view(const std::string& id, QueueView& view, ToolOutput& err) {
    SessionStore store;
    auto meta = store.load_meta(id);
    if (!meta.ok) {
        err = ToolOutput{"queue: " + meta.err, true};
        return false;
    }
    view.meta = std::move(meta.value());
    view.running = session_turn_active(id);
    view.effective = view.meta.queue;
    view.pending = peek_queue_commands(id);
    if (!view.pending.empty())
        view.preview = apply_queue_commands(view.effective, view.pending, view.running);
    return true;
}

// Posts one command; when no turn is running, applies everything pending to
// the saved meta immediately so the edit materializes even with no app open.
ToolOutput post_or_apply_queue_command(const std::string& tool, const std::string& id,
                                       const QueueCommand& cmd, const std::string& confirm) {
    if (!post_queue_command(id, cmd))
        return ToolOutput{tool + ": could not write the queue command file for thread " + queue_short_id(id), true};
    if (session_turn_active(id)) {
        return ToolOutput{confirm +
                              " (turn running: the owning app applies pending queue commands at its next "
                              "round boundary or queue access)",
                          false};
    }
    SessionStore store;
    auto meta = store.load_meta(id);
    if (!meta.ok) return ToolOutput{tool + ": " + meta.err, true};
    const std::vector<QueueCommand> commands = consume_queue_commands(id);
    auto queue = meta.value().queue;
    QueueApplyResult applied = apply_queue_commands(queue, commands, /*turn_running=*/false);
    if (applied.changed) {
        meta.value().queue = std::move(queue);
        meta.value().updated = unix_time_ms();
        auto saved = store.save_meta(meta.value());
        if (!saved.ok) return ToolOutput{tool + ": " + saved.err, true};
    }
    std::string out = confirm + " (no turn running; applied to the saved thread now)";
    for (const auto& o : applied.outcomes) out += "\n  - " + o.op + ": " + o.detail;
    return ToolOutput{out, false};
}

ToolOutput native_queue_list(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_list", err);
    if (!id) return err;
    QueueView view;
    if (!load_queue_view(*id, view, err)) return err;
    std::string out = "thread " + queue_short_id(*id) + (view.running ? " (turn running)" : " (idle)") +
                      ": " + std::to_string(view.effective.size()) + " queued item(s)";
    if (!view.pending.empty())
        out += ", " + std::to_string(view.pending.size()) +
               " pending command(s) not yet applied by the owning app";
    out += "\n";
    if (view.effective.empty()) {
        out += "(queue is empty)\n";
    } else {
        for (size_t i = 0; i < view.effective.size(); ++i) {
            out += std::to_string(i + 1) + ". " + view.effective[i].text;
            if (!view.effective[i].images.empty())
                out += " [" + std::to_string(view.effective[i].images.size()) + " image(s)]";
            out += "\n";
        }
    }
    if (!view.pending.empty()) {
        out += "pending commands (already reflected in the list above; the owning app applies them in file order):\n";
        for (const auto& o : view.preview.outcomes) out += "  - " + o.op + ": " + o.detail + "\n";
    }
    return ToolOutput{out, false};
}

ToolOutput native_queue_add(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_add", err);
    if (!id) return err;
    const std::string text = args.get_str("text");
    if (text.empty()) return ToolOutput{"queue_add: missing 'text'", true};
    return post_or_apply_queue_command("queue_add", *id, QueueCommand{"add", 0, text},
                                       "queued follow-up added to thread " + queue_short_id(*id));
}

ToolOutput native_queue_remove(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_remove", err);
    if (!id) return err;
    const int64_t n = args.get_int("index", 0);
    if (n < 1)
        return ToolOutput{"queue_remove: 'index' is 1-based (see queue_list) and must be >= 1", true};
    QueueView view;
    if (!load_queue_view(*id, view, err)) return err;
    if (static_cast<size_t>(n) > view.effective.size())
        return ToolOutput{"queue_remove: item " + std::to_string(n) + " out of range (queue has " +
                              std::to_string(view.effective.size()) + " item(s))",
                          true};
    return post_or_apply_queue_command("queue_remove", *id,
                                       QueueCommand{"remove", static_cast<size_t>(n - 1), ""},
                                       "queue item " + std::to_string(n) + " removed from thread " +
                                           queue_short_id(*id));
}

ToolOutput native_queue_edit(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_edit", err);
    if (!id) return err;
    const int64_t n = args.get_int("index", 0);
    const std::string text = args.get_str("text");
    if (n < 1)
        return ToolOutput{"queue_edit: 'index' is 1-based (see queue_list) and must be >= 1", true};
    if (text.empty()) return ToolOutput{"queue_edit: missing 'text'", true};
    QueueView view;
    if (!load_queue_view(*id, view, err)) return err;
    if (static_cast<size_t>(n) > view.effective.size())
        return ToolOutput{"queue_edit: item " + std::to_string(n) + " out of range (queue has " +
                              std::to_string(view.effective.size()) + " item(s))",
                          true};
    return post_or_apply_queue_command("queue_edit", *id,
                                       QueueCommand{"edit", static_cast<size_t>(n - 1), text},
                                       "queue item " + std::to_string(n) + " updated on thread " +
                                           queue_short_id(*id));
}

ToolOutput native_queue_clear(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_clear", err);
    if (!id) return err;
    return post_or_apply_queue_command("queue_clear", *id, QueueCommand{"clear", 0, ""},
                                       "queue cleared on thread " + queue_short_id(*id));
}

ToolOutput native_queue_steer(const Json& args) {
    ToolOutput err;
    const auto id = resolve_queue_thread(args, "queue_steer", err);
    if (!id) return err;
    const std::string text = args.get_str("text");
    const int64_t n = args.get_int("index", 0);
    if (!text.empty() && n != 0)
        return ToolOutput{"queue_steer: pass either 'text' or 'index', not both", true};
    if (text.empty() && n == 0)
        return ToolOutput{"queue_steer: missing 'text' (inject a new instruction) or 'index' (promote a "
                          "queued item, 1-based)",
                          true};
    if (!text.empty()) {
        return post_or_apply_queue_command("queue_steer", *id, QueueCommand{"steer", 0, text},
                                           "steer posted for thread " + queue_short_id(*id));
    }
    QueueView view;
    if (!load_queue_view(*id, view, err)) return err;
    if (n < 1 || static_cast<size_t>(n) > view.effective.size())
        return ToolOutput{"queue_steer: item " + std::to_string(n) + " out of range (queue has " +
                              std::to_string(view.effective.size()) + " item(s))",
                          true};
    return post_or_apply_queue_command("queue_steer", *id,
                                       QueueCommand{"steer_at", static_cast<size_t>(n - 1), ""},
                                       "queued item " + std::to_string(n) + " promoted to steer on thread " +
                                           queue_short_id(*id));
}

// ---------------------------------------------------------------------------
// Workflow tools (durable runs, schedules' output, human approvals) — the
// agent-facing counterpart of the `workflow` CLI and the serve routes.
// ---------------------------------------------------------------------------

// Full run ids are printed (never truncated): agents pass them straight back
// to workflow_approve / workflow_cancel, and prefix matching only works when
// the prefix is unambiguous.
ToolOutput native_workflow_runs(const Json& args) {
    const int64_t limit_arg = args.get_int("limit", 10);
    const size_t limit = static_cast<size_t>(std::max<int64_t>(1, std::min<int64_t>(limit_arg, 50)));
    auto runs = list_workflow_runs();
    if (!runs.ok) return ToolOutput{"workflow_runs: " + runs.err, true};
    if (runs.value().empty()) return ToolOutput{"no workflow runs recorded yet", false};
    std::string out;
    size_t n = 0;
    for (const auto& r : runs.value()) {
        if (n++ >= limit) break;
        out += r.run_id + "  " + workflow_run_status_to_str(r.status) + "  " +
               r.trigger + "  " + r.workflow_name;
        if (!r.error.empty()) {
            std::string err = r.error;
            if (err.size() > 120) err = err.substr(0, 120) + "...";
            out += "  — " + err;
        }
        out += "\n";
    }
    if (runs.value().size() > limit)
        out += "... " + std::to_string(runs.value().size() - limit) + " more (pass a larger limit)\n";
    return ToolOutput{out, false};
}

ToolOutput native_workflow_questions(const Json& args) {
    (void)args;
    auto pending = list_pending_approvals();
    if (!pending.ok) return ToolOutput{"workflow_questions: " + pending.err, true};
    if (pending.value().empty()) return ToolOutput{"no workflows waiting for approval", false};
    const uint64_t now = unix_time_ms();
    std::string out;
    for (const auto& r : pending.value()) {
        const uint64_t waited_min = r.approval_requested_at > 0 && now > r.approval_requested_at
                                        ? (now - r.approval_requested_at) / 60000
                                        : 0;
        out += r.run_id + "  " + r.workflow_name + "  step '" + r.pending_approval_step +
               "'  waiting " + std::to_string(waited_min) + "m\n  question: " + r.pending_approval_question +
               "\n  answer with: workflow_approve {id, approve: true|false, reason?}\n";
    }
    return ToolOutput{out, false};
}

ToolOutput native_workflow_approve(const Json& args, const Config& cfg) {
    const std::string id = args.get_str("id");
    if (id.empty()) return ToolOutput{"workflow_approve: missing 'id' (run id or prefix)", true};
    const bool has_approve = args.contains("approve");
    const bool has_choice = args.contains("choice");
    if (has_approve == has_choice)
        return ToolOutput{"workflow_approve: provide exactly one of 'approve' (bool) or 'choice' (string) — never defaults",
                          true};
    const std::string reason = args.get_str("reason");
    Result<WorkflowRunRecord> rec = has_choice
        ? answer_workflow_approval_choice(id, args.get_str("choice"), reason, cfg, nullptr)
        : answer_workflow_approval(id, args.get_bool("approve", false), reason, cfg, nullptr);
    if (!rec.ok) return ToolOutput{"workflow_approve: " + rec.err, true};
    std::string out = "run " + rec.value().run_id + " -> " +
                      workflow_run_status_to_str(rec.value().status);
    if (!rec.value().error.empty()) out += " — " + rec.value().error;
    if (rec.value().status == WorkflowRunStatus::WaitingForApproval)
        out += "\nstill waiting on step '" + rec.value().pending_approval_step + "' (chained gate)";
    return ToolOutput{out, false};  // the run status is in the text; the call itself succeeded
}

ToolOutput native_workflow_cancel(const Json& args) {
    const std::string id = args.get_str("id");
    if (id.empty()) return ToolOutput{"workflow_cancel: missing 'id' (run id or prefix)", true};
    auto rec = cancel_workflow_run(id, args.get_str("reason"));
    if (!rec.ok) return ToolOutput{"workflow_cancel: " + rec.err, true};
    return ToolOutput{"run " + rec.value().run_id + " cancelled" +
                          (rec.value().error.empty() ? "" : " — " + rec.value().error),
                      false};
}

ToolOutput native_spawn_subagent(const Json& args, const fs::path& cwd, const Config& cfg) {
    const std::string prompt = args.get_str("prompt", args.get_str("task"));
    if (prompt.empty()) return ToolOutput{"spawn_subagent: missing 'prompt'", true, {}};
    Config child_cfg = cfg;
    const int64_t depth = child_cfg.raw_extra.get_int("_delegate_depth", 0);
    if (depth > 0) return ToolOutput{"spawn_subagent: nested calls are not allowed", true, {}};
    child_cfg.raw_extra["_delegate_depth"] = Json(static_cast<int64_t>(depth + 1));

    std::string backend = args.get_str("backend", args.get_str("harness"));
    std::string model = args.get_str("model");
    if (backend == "claude-code" || backend == "claude_code") backend = "claude";
    else if (backend == "mistral" || backend == "mistral-vibe") backend = "vibe";
    if (backend.empty() && !model.empty()) {
        if (auto bs = child_cfg.backend_spec(model)) {
            backend = bs->first;
            model = bs->second;
        }
    }
    if (backend.empty()) backend = "native";
    if (backend == "native" && model.empty()) {
        model = child_cfg.subagent_model.value_or(child_cfg.model);
    }

    const std::string role = args.get_str("role", args.get_str("description", "Subagent"));
    SessionMeta child_meta = SessionMeta::create_new(cwd, model, backend);
    child_meta.title = "Subagent: " + role;
    child_meta.mode = child_cfg.mode;
    child_meta.temporary = true;  // the answer goes back to the caller; no thread is left behind
    auto store = std::make_shared<SessionStore>();
    AgentSession child(child_cfg, child_meta, store, /*ephemeral=*/true);
    auto started = child.send_prompt(prompt);
    if (!started) return ToolOutput{"spawn_subagent: " + started.err, true, {}};

    uint32_t steps = 0;
    bool had_error = false;
    while (child.is_running()) {
        for (const auto& ev : child.events().drain()) {
            if (ev.kind == Event::Kind::ToolStart) ++steps;
            else if (ev.kind == Event::Kind::Error) had_error = true;
            else if (ev.kind == Event::Kind::PermissionRequest && ev.permission_reply) {
                ev.permission_reply->set_value(Decision::Deny);
            } else if (ev.kind == Event::Kind::QuestionRequest && ev.question_reply) {
                try { ev.question_reply->set_value(""); } catch (const std::future_error&) {}
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    child.wait_idle();
    for (const auto& ev : child.events().drain()) {
        if (ev.kind == Event::Kind::ToolStart) ++steps;
        else if (ev.kind == Event::Kind::Error) had_error = true;
    }

    std::string answer;
    const auto msgs = child.messages();
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
        if (it->role != Role::Assistant) continue;
        for (const auto& b : it->content) {
            if (b.kind != Block::Kind::Text || b.text.empty()) continue;
            if (!answer.empty()) answer += "\n";
            answer += b.text;
        }
        if (!answer.empty()) break;
    }
    if (answer.empty()) {
        answer = had_error ? "Subagent failed without a textual response"
                           : "Subagent completed without a textual response";
    }
    std::string safe_role = role;
    std::replace(safe_role.begin(), safe_role.end(), ' ', '_');
    std::string hdr = "[subagent harness=" + backend +
                      " role=" + safe_role + " steps=" + std::to_string(steps) + " branch=]\n";
    return ToolOutput{hdr + answer, had_error, {}};
}

ToolOutput call_native_tool(const std::string& name, const Json& args, const fs::path& cwd,
                            const Config& cfg) {
    if (name == "read") return native_read(args, cwd);
    if (name == "write") return native_write(args, cwd);
    if (name == "edit") return native_edit(args, cwd);
    if (name == "glob") return native_glob(args, cwd);
    if (name == "grep") return native_grep(args, cwd);
    if (name == "ls") return native_ls(args, cwd);
    if (name == "git_status") return native_git_status(args, cwd);
    if (name == "git_diff") return native_git_diff(args, cwd);
    if (name == "search_threads") return native_search_threads(args);
    if (name == "wait_thread") return native_wait_thread(args);
    if (name == "stop_thread") return native_stop_thread(args);
    if (name == "queue_list") return native_queue_list(args);
    if (name == "queue_add") return native_queue_add(args);
    if (name == "queue_remove") return native_queue_remove(args);
    if (name == "queue_edit") return native_queue_edit(args);
    if (name == "queue_clear") return native_queue_clear(args);
    if (name == "queue_steer") return native_queue_steer(args);
    if (name == "workflow_runs") return native_workflow_runs(args);
    if (name == "workflow_questions") return native_workflow_questions(args);
    if (name == "workflow_approve") return native_workflow_approve(args, cfg);
    if (name == "workflow_cancel") return native_workflow_cancel(args);
    if (name == "spawn_subagent") return native_spawn_subagent(args, cwd, cfg);
    return ToolOutput{"unknown tool: " + name, true};
}

Json prop_schema(const char* type, const char* description) {
    return json_obj({{"type", type}, {"description", description}});
}

ToolDef native_definition(const std::string& name) {
    ToolDef d;
    d.name = name;
    if (name == "read") {
        d.description = "Read a file inside the workspace. Returns up to 'limit' lines starting at line 'offset' (0-based).";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"path", prop_schema("string", "File path, relative to the workspace root")},
                {"offset", prop_schema("integer", "0-based line offset (default 0)")},
                {"limit", prop_schema("integer", "Maximum lines to return (default 2000)")}
            })},
            {"required", json_arr({"path"})}
        });
    } else if (name == "write") {
        d.description = "Write a file inside the workspace, replacing its whole content. Parent directories are created.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"path", prop_schema("string", "File path, relative to the workspace root")},
                {"content", prop_schema("string", "Full file content")}
            })},
            {"required", json_arr({"path", "content"})}
        });
    } else if (name == "edit") {
        d.description = "Replace an exact unique string in a workspace file.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"path", prop_schema("string", "File path, relative to the workspace root")},
                {"old_string", prop_schema("string", "Exact text to replace (must occur exactly once)")},
                {"new_string", prop_schema("string", "Replacement text")}
            })},
            {"required", json_arr({"path", "old_string", "new_string"})}
        });
    } else if (name == "glob") {
        d.description = "Find workspace files matching a glob pattern ('*', '**', '?').";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"pattern", prop_schema("string", "Glob pattern matched against workspace-relative paths, e.g. '**/*.cpp'")},
                {"path", prop_schema("string", "Optional subdirectory to search in")}
            })},
            {"required", json_arr({"pattern"})}
        });
    } else if (name == "grep") {
        d.description = "Search file contents in the workspace for a substring. Returns 'path:line: text' matches.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"pattern", prop_schema("string", "Substring to search for")},
                {"path", prop_schema("string", "Optional subdirectory to search in")},
                {"ignore_case", prop_schema("boolean", "Case-insensitive search (default false)")}
            })},
            {"required", json_arr({"pattern"})}
        });
    } else if (name == "ls") {
        d.description = "List a workspace directory. Directories are suffixed with '/'.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"path", prop_schema("string", "Directory path relative to the workspace root (default: root)")}
            })}
        });
    } else if (name == "git_status") {
        d.description = "Show git status of the workspace (branch and changed files).";
        d.schema = json_obj({{"type", "object"}, {"properties", Json::object()}});
    } else if (name == "git_diff") {
        d.description = "Show the git diff of the workspace, optionally for a single file.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"path", prop_schema("string", "Optional file to diff")},
                {"staged", prop_schema("boolean", "Diff the staged changes instead (default false)")}
            })}
        });
    } else if (name == "search_threads") {
        d.description = "Search GreenCode's saved threads by title, working directory, or message content (case-insensitive substring). Returns newest-first matches with id, time, model, title, and a content snippet.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"query", prop_schema("string", "Substring to search for")},
                {"limit", prop_schema("integer", "Maximum results (default 20, max 100)")}
            })},
            {"required", json_arr({"query"})}
        });
    } else if (name == "wait_thread") {
        d.description = "Wait until a GreenCode thread finishes its running turn (cross-process, via the turn marker). Returns immediately when the thread is idle.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")},
                {"timeout_ms", prop_schema("integer", "Maximum wait in milliseconds (default 30000, max 300000)")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "stop_thread") {
        d.description = "Request cancellation of a GreenCode thread's running turn (cross-process, cooperative: takes effect at the next turn boundary). Returns immediately when the thread is idle.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "queue_list") {
        d.description = "List a GreenCode thread's queued follow-up turns with 1-based indices, reflecting pending cross-process queue commands the owning app has not applied yet, plus the thread's running state.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "queue_add") {
        d.description = "Append a follow-up turn to a GreenCode thread's queue. Cross-process: while a turn is running the owning app applies it at its next round boundary or queue access; when the thread is idle it is applied to the saved thread immediately.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")},
                {"text", prop_schema("string", "Follow-up prompt text")}
            })},
            {"required", json_arr({"id", "text"})}
        });
    } else if (name == "queue_remove") {
        d.description = "Remove a queued follow-up turn from a GreenCode thread by 1-based index (as shown by queue_list and the TUI's /queue). Cross-process: applied by the owning app, or immediately when the thread is idle.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")},
                {"index", prop_schema("integer", "1-based queue position (see queue_list)")}
            })},
            {"required", json_arr({"id", "index"})}
        });
    } else if (name == "queue_edit") {
        d.description = "Replace the text of a queued follow-up turn in a GreenCode thread by 1-based index (as shown by queue_list and the TUI's /queue). Cross-process: applied by the owning app, or immediately when the thread is idle.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")},
                {"index", prop_schema("integer", "1-based queue position (see queue_list)")},
                {"text", prop_schema("string", "Replacement prompt text")}
            })},
            {"required", json_arr({"id", "index", "text"})}
        });
    } else if (name == "queue_clear") {
        d.description = "Remove all queued follow-up turns from a GreenCode thread. Cross-process: applied by the owning app, or immediately when the thread is idle.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "queue_steer") {
        d.description = "Steer a GreenCode thread's running turn: pass 'text' to inject a new instruction (it gets its own model round inside the current turn), or 'index' (1-based) to promote a queued follow-up into the running turn. With no turn running, 'text' is converted into a queued follow-up and 'index' leaves the item queued — nothing is lost silently.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Session id or unambiguous prefix")},
                {"text", prop_schema("string", "Steering instruction (mutually exclusive with 'index')")},
                {"index", prop_schema("integer", "1-based queued item to promote to steer (mutually exclusive with 'text')")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "workflow_runs") {
        d.description = "List recent GreenCode workflow run records (newest first): run id, status, trigger, workflow name and error snippet. Durable runs persist across restarts.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"limit", prop_schema("integer", "Max runs to list (1-50, default 10)")}
            })},
            {"required", json_arr({})}
        });
    } else if (name == "workflow_questions") {
        d.description = "List GreenCode workflow runs waiting for human approval (t3code 'Needs you'): run id, workflow, gated step, the question and how long it has been waiting. Answer with workflow_approve.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", Json::object()},
            {"required", json_arr({})}
        });
    } else if (name == "workflow_approve") {
        d.description = "Answer a GreenCode workflow run's pending human-approval question. Provide exactly one of 'approve' (bool: true resumes the run from the gated step — completed steps are not re-executed, a later chained gate may pause again; false rejects and cancels) or 'choice' (string: answers an object-form gate with one of its declared choice values; a requireReason choice refuses an empty 'reason'). Neither defaults. Fails closed if the workflow file changed incompatibly while waiting.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Run id or unambiguous prefix (from workflow_questions)")},
                {"approve", prop_schema("boolean", "true to resume, false to reject and cancel (exactly one of approve/choice required)")},
                {"choice", prop_schema("string", "Choice value for an object-form gate (exactly one of approve/choice required)")},
                {"reason", prop_schema("string", "Optional reason recorded with the decision (required for requireReason choices)")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "workflow_cancel") {
        d.description = "Withdraw a GreenCode workflow run that is waiting for human approval (mirrors t3code withdraw+cancel). Refuses runs in any other status.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"id", prop_schema("string", "Run id or unambiguous prefix")},
                {"reason", prop_schema("string", "Optional cancellation reason")}
            })},
            {"required", json_arr({"id"})}
        });
    } else if (name == "spawn_subagent") {
        d.description = "Spawn a GreenCode subagent on another harness (e.g. claude, codex, gemini, vibe, opencode, pi, hermes, native) and return its answer with session link metadata.";
        d.schema = json_obj({
            {"type", "object"},
            {"properties", json_obj({
                {"prompt", prop_schema("string", "Self-contained prompt for the subagent")},
                {"role", prop_schema("string", "Short display role/title shown in chat")},
                {"backend", prop_schema("string", "Target harness name (native, claude, codex, gemini, vibe, opencode, pi, hermes)")},
                {"model", prop_schema("string", "Optional model override; omit for external harness defaults")}
            })},
            {"required", json_arr({"prompt"})}
        });
    } else {
        d.description = "Workspace tool.";
        d.schema = json_obj({{"type", "object"}, {"properties", Json::object()}});
    }
    return d;
}

void handle_message(McpServer& srv, const std::string& line) {
    auto parsed = Json::parse(line);
    if (!parsed.has_value()) {
        rpc_send_error(Json(), -32700, "parse error");
        return;
    }
    const Json& msg = *parsed;
    if (!msg.is_object()) return;
    std::string method = msg.get_str("method");
    if (method.empty()) return;             // response to a request we never sent
    if (!msg.contains("id")) return;        // notification (e.g. notifications/initialized)
    Json id = msg["id"];
    const Json& params = msg["params"];

    if (method == "initialize") {
        std::string proto = params.get_str("protocolVersion", "2024-11-05");
        rpc_send_response(id, json_obj({
            {"protocolVersion", proto},
            {"capabilities", json_obj({{"tools", json_obj({{"listChanged", false}})}})},
            {"serverInfo", json_obj({{"name", "greencode-cli"}, {"version", GREENCODE_VERSION}})}
        }));
        return;
    }
    if (method == "ping") {
        rpc_send_response(id, Json::object());
        return;
    }
    if (method == "tools/list") {
        Json arr = Json::array();
        for (const auto& entry : srv.tools) {
            Json schema = entry.second.def.schema;
            if (!schema.is_object()) schema = json_obj({{"type", "object"}, {"properties", Json::object()}});
            arr.push_back(json_obj({{"name", entry.second.def.name},
                                    {"description", entry.second.def.description},
                                    {"inputSchema", schema}}));
        }
        rpc_send_response(id, json_obj({{"tools", arr}}));
        return;
    }
    if (method == "tools/call") {
        std::string name = params.get_str("name");
        Json arguments = params["arguments"];
        if (!arguments.is_object()) arguments = Json::object();
        auto it = srv.tools.find(name);
        if (it == srv.tools.end()) {
            rpc_send_error(id, -32602, "unknown tool: " + name);
            return;
        }
        ToolOutput out;
        if (it->second.via_registry && srv.registry) {
            out = srv.registry->invoke(name, arguments, srv.ctx);
            srv.events.drain();  // no UI attached; drop tool events
        } else {
            out = call_native_tool(name, arguments, srv.cwd, srv.cfg);
        }
        Json content = json_arr({json_obj({{"type", "text"}, {"text", out.content}})});
        rpc_send_response(id, json_obj({{"content", content}, {"isError", out.is_error}}));
        return;
    }
    rpc_send_error(id, -32601, "method not found: " + method);
}

}  // namespace

int run_mcp_server(const CliOptions& opts, const Config& cfg) {
    McpServer srv;
    srv.cwd = opts.cwd.empty() ? fs::current_path() : opts.cwd;
    srv.cfg = cfg;
    srv.registry = ToolRegistry::create_default(srv.cfg);

    // The human explicitly launched this server to expose the workspace tools,
    // so calls are auto-allowed; the exposed set is restricted to kSafeTools.
    srv.ctx.cwd = srv.cwd;
    srv.ctx.config = &srv.cfg;
    srv.ctx.permissions = &srv.permissions;
    srv.ctx.events = &srv.events;
    srv.ctx.session_id = "mcp-stdio";
    srv.ctx.cancel_flag = &srv.cancel;

    for (const char* name : kSafeTools) {
        McpToolEntry entry;
        ITool* tool = srv.registry ? srv.registry->find(name) : nullptr;
        if (tool != nullptr) {
            entry.def = tool->definition();
            entry.via_registry = true;
        } else {
            entry.def = native_definition(name);
        }
        if (entry.def.name.empty()) entry.def.name = name;
        srv.tools[name] = std::move(entry);
    }

    StdinLines lines;
    std::string line;
    while (lines.read_line(line)) {
        if (line.empty()) continue;
        handle_message(srv, line);
    }
    return 0;
}

}  // namespace greencode::cli
