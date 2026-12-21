#include "internal.hpp"

#include "greencode/core/workflow.hpp"

#include <cstdio>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace greencode::cli {
namespace {

// ---------------------------------------------------------------------------
// Signal handling: handlers only set flags; the main loop exits and the RAII
// guard restores the terminal. No SA_RESTART so poll/read return EINTR.
// ---------------------------------------------------------------------------

volatile sig_atomic_t g_signal_flag = 0;
volatile sig_atomic_t g_resize_flag = 0;

void tui_signal_handler(int sig) {
    if (sig == SIGWINCH) g_resize_flag = 1;
    else g_signal_flag = sig;
}

void install_signal_handlers() {
    struct sigaction sa {};
    sa.sa_handler = tui_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGHUP, &sa, nullptr);
    ::sigaction(SIGQUIT, &sa, nullptr);
    struct sigaction sw {};
    sw.sa_handler = tui_signal_handler;
    sigemptyset(&sw.sa_mask);
    sw.sa_flags = SA_RESTART;
    ::sigaction(SIGWINCH, &sw, nullptr);
}

// Raw-mode guard. Restores termios, the primary screen, cursor visibility and
// bracketed paste on destruction, however the scope is exited.
class TermGuard {
public:
    TermGuard() {
        if (::tcgetattr(STDIN_FILENO, &saved_) != 0) return;
        struct termios raw = saved_;
        raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
        raw.c_oflag &= ~OPOST;
        raw.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        raw.c_cflag &= ~(CSIZE | PARENB);
        raw.c_cflag |= CS8;
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return;
        active_ = true;
        write_all(STDOUT_FILENO, "\x1b[?1049h\x1b[?2004h\x1b[?25l");
        alt_screen_ = true;
    }
    ~TermGuard() {
        if (alt_screen_) write_all(STDOUT_FILENO, "\x1b[?2004l\x1b[?25h\x1b[0m\x1b[?1049l");
        if (active_) ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_);
    }
    TermGuard(const TermGuard&) = delete;
    TermGuard& operator=(const TermGuard&) = delete;
    bool active() const { return active_; }

private:
    struct termios saved_ {};
    bool active_ = false;
    bool alt_screen_ = false;
};

// ---------------------------------------------------------------------------
// Display model
// ---------------------------------------------------------------------------

enum class LineKind { User, Assistant, Thinking, Tool, ToolError, Info, Error };

struct Line {
    LineKind kind;
    std::string text;
};

const char* style_for(LineKind kind) {
    switch (kind) {
        case LineKind::User: return "\x1b[1m\x1b[36m";
        case LineKind::Assistant: return "";
        case LineKind::Thinking: return "\x1b[2m";
        case LineKind::Tool: return "\x1b[2m\x1b[36m";
        case LineKind::ToolError: return "\x1b[31m";
        case LineKind::Info: return "\x1b[2m";
        case LineKind::Error: return "\x1b[1m\x1b[31m";
    }
    return "";
}

struct TuiState {
    Config cfg;
    std::filesystem::path cwd;
    std::shared_ptr<SessionStore> store;
    std::unique_ptr<AgentSession> session;
    std::string model;
    PermissionMode mode = PermissionMode::Ask;
    PermissionMode pre_plan_mode = PermissionMode::Ask;
    std::optional<std::string> effort;
    std::string branch;
    bool running = false;
    bool quit = false;
    bool dirty = true;
    std::vector<Line> lines;
    std::string draft;
    size_t cursor = 0;
    std::vector<std::string> history;  // submitted prompts and cleared drafts, oldest first
    size_t hist_pos = std::string::npos;
    std::string saved_draft;
    bool ctrl_c_armed = false;
    bool perm_active = false;
    std::shared_ptr<std::promise<Decision>> perm_promise;
    std::string perm_tool;
    std::string perm_summary;
    Usage usage;
    bool stream_assistant = false;
    bool stream_thinking = false;
};

void push_line(TuiState& st, LineKind kind, const std::string& text) {
    st.lines.push_back(Line{kind, sanitize_text(text)});
    st.stream_assistant = false;
    st.stream_thinking = false;
    st.dirty = true;
}

void append_stream(TuiState& st, LineKind kind, bool& flag, const std::string& delta) {
    std::string clean = sanitize_text(delta);
    if (clean.empty()) return;
    if (flag && !st.lines.empty() && st.lines.back().kind == kind) {
        st.lines.back().text += clean;
    } else {
        st.lines.push_back(Line{kind, clean});
        flag = true;
    }
    if (kind == LineKind::Thinking && st.lines.back().text.size() > 400) {
        st.lines.back().text = truncate_text(st.lines.back().text, 400);  // keep a summary
    }
    st.dirty = true;
}

void append_message_lines(TuiState& st, const Message& m) {
    for (const auto& b : m.content) {
        switch (b.kind) {
            case Block::Kind::Text:
                push_line(st, m.role == Role::User ? LineKind::User : LineKind::Assistant, b.text);
                break;
            case Block::Kind::Thinking:
                push_line(st, LineKind::Thinking, truncate_text(b.text, 200));
                break;
            case Block::Kind::ToolUse: {
                std::string summary = summarize_tool_input(b.input);
                push_line(st, LineKind::Tool,
                          "tool " + b.name + (summary.empty() ? "" : " (" + truncate_text(summary, 80) + ")"));
                break;
            }
            case Block::Kind::ToolResult:
                if (b.is_error) push_line(st, LineKind::ToolError, "tool error: " + first_line(b.text));
                break;
            default:
                break;
        }
    }
    // Persisted failed-turn annotation (an assistant message with empty content and
    // an error string): render it when the transcript is rebuilt from the store on
    // startup or session switch, matching the live Event::Kind::Error line.
    if (!m.error.empty()) push_line(st, LineKind::Error, m.error);
}

// ---------------------------------------------------------------------------
// Terminal size and text wrapping
// ---------------------------------------------------------------------------

void term_size(int& rows, int& cols) {
    struct winsize ws {};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        cols = static_cast<int>(ws.ws_col);
        rows = static_cast<int>(ws.ws_row);
    } else {
        cols = 80;
        rows = 24;
    }
}

struct WrappedLine {
    std::string text;
    size_t start;  // byte offset in the source string
};

size_t rfind_space(const std::string& s, size_t begin, size_t end) {
    for (size_t i = end; i-- > begin;) {
        if (s[i] == ' ') return i;
    }
    return std::string::npos;
}

// Greedy word wrap over plain UTF-8 text. Every input byte (except '\n') stays
// in exactly one output line, in order, so byte offsets map to cursor cells.
std::vector<WrappedLine> wrap_text_ex(const std::string& text, size_t width) {
    std::vector<WrappedLine> out;
    if (width == 0) width = 1;
    const size_t n = text.size();
    size_t line_start = 0;
    size_t i = 0;
    size_t cur_width = 0;
    size_t last_space = std::string::npos;
    auto emit = [&](size_t end) {
        out.push_back(WrappedLine{text.substr(line_start, end - line_start), line_start});
        line_start = end;
        cur_width = 0;
        last_space = std::string::npos;
    };
    while (i < n) {
        if (text[i] == '\n') {
            emit(i);
            i++;
            line_start = i;
            continue;
        }
        size_t len = utf8_seq_len(static_cast<unsigned char>(text[i]));
        if (i + len > n) len = 1;
        size_t cw = codepoint_width(text, i, len);
        if (cur_width + cw > width && i > line_start) {
            if (last_space != std::string::npos && last_space >= line_start) {
                size_t sp = last_space;
                emit(sp + 1);  // the breaking space stays at the end of the emitted line
                cur_width = visible_width_range(text, line_start, i);
                last_space = rfind_space(text, line_start, i);
                continue;
            }
            emit(i);
            continue;
        }
        if (text[i] == ' ') last_space = i;
        cur_width += cw;
        i += len;
    }
    emit(n);
    return out;
}

void composer_cursor(const std::vector<WrappedLine>& lines, const std::string& text, size_t cursor_pos,
                     size_t& out_line, size_t& out_col) {
    out_line = 0;
    out_col = 0;
    for (size_t k = 0; k < lines.size(); k++) {
        size_t end = lines[k].start + lines[k].text.size();
        if (cursor_pos <= end || k + 1 == lines.size()) {
            out_line = k;
            size_t upto = std::min(cursor_pos, end);
            if (upto > lines[k].start) out_col = visible_width_range(text, lines[k].start, upto);
            return;
        }
    }
}

// Truncates a string that may contain ANSI escape sequences to a visible width.
std::string truncate_ansi(const std::string& s, size_t width) {
    std::string out;
    size_t col = 0;
    size_t i = 0;
    bool truncated = false;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1B) {
            size_t j = i + 1;
            if (j < s.size() && s[j] == '[') {
                j++;
                while (j < s.size() && !(s[j] >= 0x40 && s[j] <= 0x7E)) j++;
                if (j < s.size()) j++;
            } else if (j < s.size()) {
                j++;
            }
            out.append(s, i, j - i);
            i = j;
            continue;
        }
        size_t len = utf8_seq_len(c);
        if (i + len > s.size()) len = 1;
        size_t w = codepoint_width(s, i, len);
        if (col + w > width) {
            truncated = true;
            break;
        }
        out.append(s, i, len);
        col += w;
        i += len;
    }
    if (truncated) out += "\x1b[0m";
    return out;
}

std::string display_path(const std::filesystem::path& p) {
    std::string s = p.string();
    std::string home = user_home_dir().string();
    if (!home.empty() && s.compare(0, home.size(), home) == 0 &&
        (s.size() == home.size() || s[home.size()] == '/')) {
        s = "~" + s.substr(home.size());
    }
    return s;
}

std::string build_header(const TuiState& st) {
    std::string h;
    h += "\x1b[1m\x1b[36mGreenCode\x1b[0m";
    h += "\x1b[2m ";
    h += GREENCODE_VERSION;
    h += " (";
    h += GREENCODE_BUILD_COMMIT;
    h += ")\x1b[0m";
    h += "\x1b[2m  " + display_path(st.cwd) + "\x1b[0m";
    if (!st.branch.empty()) h += "\x1b[32m  " + st.branch + "\x1b[0m";
    h += "\x1b[36m  " + st.model + "\x1b[0m";
    h += "\x1b[2m  mode:";
    h += permission_mode_to_str(st.mode);
    h += "\x1b[0m";
    if (st.effort.has_value()) h += "\x1b[2m  thinking:" + *st.effort + "\x1b[0m";
    return h;
}

std::string build_goal_bar(const TuiState& st) {
    if (!st.session) return "";
    const std::optional<GoalState> goal = st.session->meta().goal;
    if (!goal) return "";
    const bool armed = st.session->goal_armed();
    const std::string state = goal->paused ? "paused" : (armed ? "active" : "waiting");
    const std::string color = goal->paused ? "\x1b[33m" : (armed ? "\x1b[32m" : "\x1b[36m");
    return color + "\x1b[1mGoal (" + state + ")\x1b[0m\x1b[2m  " +
           truncate_text(sanitize_text(goal->criteria), 160) + "\x1b[0m";
}

std::string build_hint(const TuiState& st) {
    std::string hint;
    if (st.perm_active) {
        hint = "\x1b[1m\x1b[33mpermit " + st.perm_tool;
        if (!st.perm_summary.empty()) hint += " (" + truncate_text(st.perm_summary, 60) + ")";
        hint += "? [a] Allow / [A] Always / [d] Deny\x1b[0m";
    } else if (st.ctrl_c_armed) {
        hint = "\x1b[33mpress Ctrl+C again to quit\x1b[0m";
    } else if (st.running) {
        hint = "\x1b[2mworking... (Esc to cancel)\x1b[0m";
        const size_t queued = st.session ? st.session->queued_turns().size() : 0;
        if (queued > 0) {
            hint += "\x1b[2m  " + std::to_string(queued) + " queued\x1b[0m";
        }
    } else {
        hint = "\x1b[2m/help for commands | mode: ";
        hint += permission_mode_to_str(st.mode);
        hint += "\x1b[0m";
    }
    if (st.usage.context() > 0) {
        hint += "\x1b[2m  " + std::to_string(st.usage.context()) + " tok\x1b[0m";
    }
    return hint;
}

// ---------------------------------------------------------------------------
// Input parsing: bytes -> key events (arrows, paste, UTF-8, standalone Esc)
// ---------------------------------------------------------------------------

enum class Key { Char, Enter, Newline, Backspace, Delete, Left, Right, Up, Down, Home, End, Esc, CtrlC, CtrlD, Paste, AltUp, Unknown };

struct KeyEvent {
    Key key;
    std::string text;
};

class InputParser {
public:
    std::vector<KeyEvent> feed(const char* data, size_t n) {
        buf_.append(data, n);
        std::vector<KeyEvent> out;
        parse(out);
        return out;
    }

    // Called on poll timeout: a lone leading ESC is a standalone Esc keypress.
    std::vector<KeyEvent> flush_escape() {
        std::vector<KeyEvent> out;
        if (!pasting_ && !buf_.empty() && buf_[0] == '\x1B') {
            out.push_back(KeyEvent{Key::Esc, {}});
            buf_.clear();
        }
        return out;
    }

private:
    static std::string paste_clean(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (size_t k = 0; k < s.size(); k++) {
            if (s[k] == '\r') {
                if (k + 1 < s.size() && s[k + 1] == '\n') continue;  // '\n' is appended next round
                out.push_back('\n');
                continue;
            }
            out.push_back(s[k]);
        }
        return out;
    }

    static Key map_csi(const std::string& seq) {
        if (seq == "\x1b[1;3A") return Key::AltUp;  // xterm Alt+Up
        if (seq.size() >= 3 && (seq[1] == '[' || seq[1] == 'O')) {
            switch (seq.back()) {
                case 'A': return Key::Up;
                case 'B': return Key::Down;
                case 'C': return Key::Right;
                case 'D': return Key::Left;
                case 'H': return Key::Home;
                case 'F': return Key::End;
                case '~':
                    if (seq == "\x1b[3~") return Key::Delete;
                    if (seq == "\x1b[1~") return Key::Home;
                    if (seq == "\x1b[4~") return Key::End;
                    return Key::Unknown;
                default: return Key::Unknown;
            }
        }
        return Key::Unknown;
    }

    void parse(std::vector<KeyEvent>& out) {
        size_t i = 0;
        while (i < buf_.size()) {
            if (pasting_) {
                size_t end = buf_.find("\x1b[201~", i);
                if (end == std::string::npos) {
                    // Emit everything except a possible partial terminator (max 5 bytes).
                    size_t avail = buf_.size() - i;
                    size_t keep = std::min(avail, static_cast<size_t>(5));
                    size_t emit_end = buf_.size() - keep;
                    if (emit_end > i) {
                        out.push_back(KeyEvent{Key::Paste, paste_clean(buf_.substr(i, emit_end - i))});
                        i = emit_end;
                    }
                    break;
                }
                if (end > i) out.push_back(KeyEvent{Key::Paste, paste_clean(buf_.substr(i, end - i))});
                i = end + 6;
                pasting_ = false;
                continue;
            }
            unsigned char c = static_cast<unsigned char>(buf_[i]);
            if (c == 0x1B) {
                if (i + 1 >= buf_.size()) break;  // wait for more bytes (or flush_escape)
                unsigned char c2 = static_cast<unsigned char>(buf_[i + 1]);
                if (c2 == '[' || c2 == 'O') {
                    size_t j = i + 2;
                    while (j < buf_.size()) {
                        unsigned char f = static_cast<unsigned char>(buf_[j]);
                        if (f >= 0x40 && f <= 0x7E) break;
                        j++;
                    }
                    if (j >= buf_.size()) break;  // incomplete sequence
                    std::string seq = buf_.substr(i, j - i + 1);
                    if (seq == "\x1b[200~") {
                        pasting_ = true;
                        i = j + 1;
                        continue;
                    }
                    if (seq == "\x1b[201~") {
                        i = j + 1;
                        continue;
                    }
                    out.push_back(KeyEvent{map_csi(seq), {}});
                    i = j + 1;
                    continue;
                }
                if (c2 == '\r' || c2 == '\n') {
                    out.push_back(KeyEvent{Key::Newline, {}});  // Alt+Enter
                    i += 2;
                    continue;
                }
                out.push_back(KeyEvent{Key::Esc, {}});  // Alt+key: Esc, then reprocess
                i += 1;
                continue;
            }
            if (c == '\r') { out.push_back(KeyEvent{Key::Enter, {}}); i++; continue; }
            if (c == '\n') { out.push_back(KeyEvent{Key::Newline, {}}); i++; continue; }
            if (c == 0x7F || c == 0x08) { out.push_back(KeyEvent{Key::Backspace, {}}); i++; continue; }
            if (c == 0x03) { out.push_back(KeyEvent{Key::CtrlC, {}}); i++; continue; }
            if (c == 0x04) { out.push_back(KeyEvent{Key::CtrlD, {}}); i++; continue; }
            if (c == 0x01) { out.push_back(KeyEvent{Key::Home, {}}); i++; continue; }
            if (c == 0x05) { out.push_back(KeyEvent{Key::End, {}}); i++; continue; }
            if (c < 0x20) { i++; continue; }  // other control characters: ignore
            if (c < 0x80) {
                out.push_back(KeyEvent{Key::Char, std::string(1, static_cast<char>(c))});
                i++;
                continue;
            }
            size_t len = utf8_seq_len(c);
            if (i + len > buf_.size()) break;  // incomplete UTF-8: wait for the rest
            bool ok = true;
            for (size_t k = 1; k < len; k++) {
                if ((static_cast<unsigned char>(buf_[i + k]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                out.push_back(KeyEvent{Key::Char, std::string(1, static_cast<char>(c))});
                i++;
                continue;
            }
            out.push_back(KeyEvent{Key::Char, buf_.substr(i, len)});
            i += len;
        }
        buf_.erase(0, i);
    }

    std::string buf_;
    bool pasting_ = false;
};

// ---------------------------------------------------------------------------
// Composer editing, history, permissions
// ---------------------------------------------------------------------------

void insert_text(TuiState& st, const std::string& text) {
    std::string clean = sanitize_text(text);
    if (clean.empty()) return;
    st.hist_pos = std::string::npos;  // editing a recalled draft makes it live
    st.draft.insert(st.cursor, clean);
    st.cursor += clean.size();
}

void backspace(TuiState& st) {
    if (st.cursor == 0) return;
    size_t prev = utf8_prev(st.draft, st.cursor);
    st.draft.erase(prev, st.cursor - prev);
    st.cursor = prev;
}

void delete_forward(TuiState& st) {
    if (st.cursor >= st.draft.size()) return;
    size_t next = utf8_next(st.draft, st.cursor);
    st.draft.erase(st.cursor, next - st.cursor);
}

void push_history(TuiState& st, const std::string& text) {
    st.history.push_back(text);
    if (st.history.size() > 100) st.history.erase(st.history.begin());
}

void history_prev(TuiState& st) {
    if (st.history.empty()) return;
    if (st.hist_pos == std::string::npos) {
        st.saved_draft = st.draft;
        st.hist_pos = st.history.size() - 1;
    } else if (st.hist_pos > 0) {
        st.hist_pos--;
    } else {
        return;
    }
    st.draft = st.history[st.hist_pos];
    st.cursor = st.draft.size();
}

void history_next(TuiState& st) {
    if (st.hist_pos == std::string::npos) return;
    if (st.hist_pos + 1 < st.history.size()) {
        st.hist_pos++;
        st.draft = st.history[st.hist_pos];
    } else {
        st.hist_pos = std::string::npos;
        st.draft = st.saved_draft;
    }
    st.cursor = st.draft.size();
}

void resolve_permission(TuiState& st, Decision d) {
    if (st.perm_promise) st.perm_promise->set_value(d);
    st.perm_promise = nullptr;
    st.perm_active = false;
    push_line(st, LineKind::Info,
              std::string("permission: ") + decision_str(d) + " " + st.perm_tool);
}

void handle_ctrl_c(TuiState& st) {
    if (st.ctrl_c_armed) {
        st.quit = true;
        return;
    }
    st.ctrl_c_armed = true;
    if (!st.draft.empty()) {
        push_history(st, st.draft);  // cleared drafts stay recallable via Up
        st.draft.clear();
        st.cursor = 0;
        st.hist_pos = std::string::npos;
    }
}

void handle_esc(TuiState& st) {
    if (st.running && st.session) {
        st.session->cancel();
        push_line(st, LineKind::Info, "cancel requested");
        return;
    }
    if (st.hist_pos != std::string::npos) {
        st.hist_pos = std::string::npos;
        st.draft = st.saved_draft;
        st.cursor = st.draft.size();
    }
}

// ---------------------------------------------------------------------------
// Slash commands
// ---------------------------------------------------------------------------

void slash_help(TuiState& st) {
    static const char* kLines[] = {
        "/help - show this help",
        "/mode <ask|full|plan|readonly> - set the permission mode",
        "/plan - toggle plan mode",
        "/model <spec> [token-budget] - switch provider/model in this session with budgeted context transfer",
        "/models - list available models",
        "/thinking <low|medium|high|xhigh|max|off> - set the reasoning effort",
        "/goal <criteria> | /goal show|pause|resume|clear - control the persistent goal",
        "/compact - compact the conversation context into a forked session",
        "/clear - start a fresh session (the old one stays resumable)",
        "/resume [id] - list recent sessions or resume one",
        "/fork - fork the current session",
        "/retry - re-run the last failed turn (rewinds the transcript and resends the failed prompt)",
        "/quit, /exit - leave the TUI",
        "/queue | /queue clear | /queue remove <n> | /queue edit <n> <text> | /queue steer <n> - manage queued follow-ups",
        "/steer <text> - inject text into the running turn (while a turn runs)",
        "/queue <text> - enqueue text as the next turn (while a turn runs, overrides follow_up = steer)",
        "/workflows [n] - list the n most recent workflow runs (default 10)",
        "/schedules - list workflow schedules (next due, run count, last status)",
        "/questions - list workflow runs waiting for human approval (choices + timeout shown)",
        "/approve <run-id> yes|no|<choice> [reason] - answer a waiting workflow run (yes resumes, no rejects, <choice> picks a declared choice)",
        "/wf-cancel <run-id> [reason] - withdraw a workflow run waiting for approval",
        "keys: Enter send (follow_up setting decides queue vs steer while a turn runs) | Alt+Enter or Ctrl+J newline | Alt+Up recall last queued into draft | Up/Down history | Esc cancel turn | Ctrl+C clear draft (twice to quit)",
    };
    for (const char* line : kLines) push_line(st, LineKind::Info, line);
    // Commands only the core handles (this TUI does not intercept them).
    for (const auto& info : AgentSession::slash_commands()) {
        if (info.name == "usage" || info.name == "export") {
            push_line(st, LineKind::Info, info.usage + " - " + info.description + " (core)");
        }
    }
}

void slash_compact(TuiState& st) {
    if (st.running) {
        push_line(st, LineKind::Error, "wait for the turn to finish");
        return;
    }
    st.session->wait_idle();
    auto msgs = st.session->messages();
    if (msgs.size() < 2) {
        push_line(st, LineKind::Info, "nothing to compact");
        return;
    }
    auto prov = ProviderRegistry::create_provider(st.cfg, st.model);
    if (!prov.ok) {
        push_line(st, LineKind::Error, "compact failed: " + prov.err);
        return;
    }
    auto compacted = ContextCompactor::compact(prov.value().get(), st.model, msgs, st.cfg.compaction_method);
    if (!compacted.ok) {
        push_line(st, LineKind::Error, "compact failed: " + compacted.err);
        return;
    }
    auto forked = st.store->fork_session(st.session->meta().id);
    if (!forked.ok) {
        push_line(st, LineKind::Error, "compact failed: " + forked.err);
        return;
    }
    auto rewritten = st.store->rewrite_messages(forked.value().id, compacted.value());
    if (!rewritten.ok) {
        push_line(st, LineKind::Error, "compact failed: " + rewritten.err);
        return;
    }
    st.session = std::make_unique<AgentSession>(st.cfg, forked.value(), st.store);
    st.session->set_mode(st.mode);
    push_line(st, LineKind::Info,
              "compacted " + std::to_string(msgs.size()) + " -> " + std::to_string(compacted.value().size()) +
                  " messages (session " + short_id(forked.value().id) + ")");
}

void slash_clear(TuiState& st) {
    if (st.running) {
        push_line(st, LineKind::Error, "wait for the turn to finish");
        return;
    }
    st.session->wait_idle();
    std::string backend = st.session->meta().backend;
    SessionMeta meta = SessionMeta::create_new(st.cwd, st.model, backend);
    meta.mode = st.mode;
    auto saved = st.store->save_meta(meta);
    if (!saved.ok) {
        push_line(st, LineKind::Error, "clear failed: " + saved.err);
        return;
    }
    st.session = std::make_unique<AgentSession>(st.cfg, meta, st.store);
    st.session->set_mode(st.mode);
    st.lines.clear();
    st.usage = Usage{};
    push_line(st, LineKind::Info, "new session " + short_id(meta.id));
}

// Flat text of a message's text blocks (tool payloads skipped); used by
// /retry to recover the exact prompt of the failed turn.
std::string message_flat_text(const Message& m) {
    std::string out;
    for (const auto& b : m.content) {
        if (b.kind != Block::Kind::Text) continue;
        if (!out.empty()) out += '\n';
        out += b.text;
    }
    return out;
}

// /retry: re-run the last failed turn of the current thread. Finds the last
// persisted failed-turn annotation (an assistant-role message with empty
// content and a non-empty error string, see append_message_lines), locates
// the user message that produced it, rewinds the transcript to that message
// (dropping it and everything after, including the annotation), rebuilds the
// in-memory line list from the truncated transcript so no stale
// error/assistant lines remain, and resends the same text. Refuses while a
// turn is running, while queued turns are pending (the rewind truncates
// everything after the index and would silently wipe the queue), when no
// failed turn or preceding user message exists, or when that message is the
// synthetic summary anchor left by compaction.
void slash_retry(TuiState& st) {
    if (st.running) {
        push_line(st, LineKind::Error, "cannot retry while a turn is running - wait for it to finish");
        return;
    }
    st.session->wait_idle();
    if (!st.session->queued_turns().empty()) {
        push_line(st, LineKind::Error,
                  "cannot retry with queued turns pending - clear or remove them first (/queue clear)");
        return;
    }
    const auto msgs = st.session->messages();
    size_t err_idx = std::string::npos;
    for (size_t i = msgs.size(); i-- > 0;) {
        if (!msgs[i].error.empty()) {
            err_idx = i;
            break;
        }
    }
    if (err_idx == std::string::npos) {
        push_line(st, LineKind::Error, "no failed turn to retry");
        return;
    }
    // The user message that produced the failed turn: the nearest preceding
    // user-role message (partial assistant content may sit in between).
    size_t user_idx = std::string::npos;
    for (size_t i = err_idx; i-- > 0;) {
        if (msgs[i].role == Role::User) {
            user_idx = i;
            break;
        }
    }
    if (user_idx == std::string::npos) {
        push_line(st, LineKind::Error, "no user message found for the failed turn");
        return;
    }
    // A summary handoff can preserve an old error annotation next to the
    // synthetic summary user message. Rewinding to that anchor would erase the
    // whole compacted transcript and resend summary text as a new prompt.
    if (!is_retry_anchor_valid(msgs[user_idx])) {
        push_line(st, LineKind::Error,
                  "cannot retry: the failed turn is anchored to a synthetic conversation summary; "
                  "transcript unchanged");
        return;
    }
    const std::string text = message_flat_text(msgs[user_idx]);
    if (trim_copy(text).empty()) {
        push_line(st, LineKind::Error, "the failed turn's user message has no text to resend");
        return;
    }
    auto rewound = st.session->rewind_to(user_idx);
    if (!rewound.ok) {
        push_line(st, LineKind::Error, "retry failed: " + rewound.err);
        return;
    }
    // The rewind truncated the persisted transcript from user_idx on. Rebuild
    // the in-memory lines from the truncated transcript (the same reload path
    // SessionSwitch uses) so the stale user/error/assistant lines are gone;
    // the resend below then shows exactly one user message for the retried turn.
    st.lines.clear();
    st.stream_assistant = false;
    st.stream_thinking = false;
    for (const auto& m : st.session->messages()) append_message_lines(st, m);
    push_line(st, LineKind::Info, "retrying last failed turn...");
    push_line(st, LineKind::User, text);
    auto res = st.session->send_prompt(text);
    if (!res.ok) {
        push_line(st, LineKind::Error, "retry send failed: " + res.err);
        return;
    }
    st.running = true;
}

// Shared /queue handling for both the idle slash path and the mid-turn
// submit override. Supports t3code-style queue management:
//   /queue                     list queued follow-ups
//   /queue clear               remove all
//   /queue remove <n>          remove item n (1-based, as listed)
//   /queue edit <n> <text...>  replace item n's text in place
//   /queue steer <n>           promote item n into the running turn now
//   /queue <text...>           (mid-turn only) enqueue text as a follow-up
void handle_queue_arg(TuiState& st, const std::string& arg, bool running) {
    auto usage = [&]() {
        push_line(st, LineKind::Info,
                  "usage: /queue | /queue clear | /queue remove <n> | /queue edit <n> <text>"
                  " | /queue steer <n> (while running) | /queue <text> (while running)");
    };
    if (arg.empty()) {
        const auto queued = st.session->queued_turn_entries();
        if (queued.empty()) {
            push_line(st, LineKind::Info, "queue is empty");
            return;
        }
        for (size_t i = 0; i < queued.size(); ++i) {
            const std::string images = queued[i].images.empty() ? "" :
                " [" + std::to_string(queued[i].images.size()) + " image(s)]";
            push_line(st, LineKind::Info,
                      std::to_string(i + 1) + ". " + truncate_text(queued[i].text, 80) + images);
        }
        push_line(st, LineKind::Info, "usage: /queue | /queue clear | /queue remove <n> | /queue edit <n> <text>");
        return;
    }
    if (arg == "clear") {
        st.session->clear_queued_turns();
        push_line(st, LineKind::Info, "queue cleared");
        return;
    }
    // Subcommands take "<verb> <n> [text...]".
    const size_t sp = arg.find(' ');
    const std::string verb = sp == std::string::npos ? arg : arg.substr(0, sp);
    if (verb == "remove" || verb == "edit" || verb == "steer") {
        std::string rest = sp == std::string::npos ? "" : trim_copy(arg.substr(sp + 1));
        const size_t sp2 = rest.find(' ');
        const std::string num = sp2 == std::string::npos ? rest : rest.substr(0, sp2);
        const std::string text = sp2 == std::string::npos ? "" : trim_copy(rest.substr(sp2 + 1));
        int n = 0;
        try {
            n = std::stoi(num);
        } catch (...) {
            n = 0;
        }
        const auto queued = st.session->queued_turn_entries();
        if (n < 1 || static_cast<size_t>(n) > queued.size()) {
            push_line(st, LineKind::Error, "queue item " + num + " out of range (1.." +
                                               std::to_string(queued.size()) + ")");
            return;
        }
        const size_t index = static_cast<size_t>(n - 1);
        if (verb == "remove") {
            st.session->remove_queued_turn(index);
            push_line(st, LineKind::Info, "removed queue item " + std::to_string(n));
            return;
        }
        if (verb == "edit") {
            if (text.empty()) {
                push_line(st, LineKind::Error, "usage: /queue edit <n> <text>");
                return;
            }
            if (st.session->set_queued_turn(index, text)) {
                push_line(st, LineKind::Info, "updated queue item " + std::to_string(n));
            } else {
                push_line(st, LineKind::Error, "could not update queue item " + std::to_string(n));
            }
            return;
        }
        // steer: promote the item into the running turn now.
        if (!running) {
            push_line(st, LineKind::Error, "no running turn to steer into - wait for a turn or use /queue remove");
            return;
        }
        QueuedTurn turn = queued[index];
        st.session->remove_queued_turn(index);
        st.session->steer(std::move(turn.text), std::move(turn.images));
        push_line(st, LineKind::Info, "submitted queue item " + std::to_string(n));
        return;
    }
    if (running) {
        // Mid-turn plain text enqueues as a follow-up (overrides a
        // follow_up = "steer" setting).
        st.session->enqueue_turn(arg);
        push_line(st, LineKind::Info,
                  "queued (" + std::to_string(st.session->queued_turns().size()) + " waiting)");
        return;
    }
    usage();
}

// ---------------------------------------------------------------------------
// Workflow slash commands: durable run records, schedules, and human-approval
// gates (mirrors `greencode-cli workflow list|schedule list|questions|
// approve|cancel`; run-id prefixes resolve in the core functions).
// ---------------------------------------------------------------------------

void slash_workflows(TuiState& st, const std::string& arg) {
    size_t limit = 10;
    if (!arg.empty()) {
        int n = 0;
        try {
            n = std::stoi(arg);
        } catch (...) {
            n = 0;
        }
        if (n < 1) {
            push_line(st, LineKind::Error, "usage: /workflows [n] - list the n most recent workflow runs");
            return;
        }
        limit = static_cast<size_t>(n);
    }
    const auto runs = list_workflow_runs();  // newest first
    if (!runs.ok) {
        push_line(st, LineKind::Error, "workflows: " + runs.err);
        return;
    }
    if (runs.value().empty()) {
        push_line(st, LineKind::Info, "no workflow runs");
        return;
    }
    size_t shown = 0;
    for (const auto& r : runs.value()) {
        if (shown >= limit) break;
        std::string line = r.run_id + " " + workflow_run_status_to_str(r.status) + " " + r.trigger + " " +
                           truncate_text(r.workflow_name, 24) + " " + format_timestamp_ms(r.created_at);
        if (!r.error.empty()) line += " | " + first_line(r.error, 80);
        push_line(st, LineKind::Info, line);
        ++shown;
    }
    if (shown < runs.value().size()) {
        push_line(st, LineKind::Info,
                  "... " + std::to_string(runs.value().size() - shown) + " older (use /workflows <n>)");
    }
}

void slash_schedules(TuiState& st) {
    const auto scheds = list_workflow_schedules();  // by next_due_at
    if (!scheds.ok) {
        push_line(st, LineKind::Error, "schedules: " + scheds.err);
        return;
    }
    if (scheds.value().empty()) {
        push_line(st, LineKind::Info, "no workflow schedules");
        return;
    }
    for (const auto& s : scheds.value()) {
        const std::string when = s.kind == "daily" ? "daily " + s.daily_hhmm
                                 : s.kind == "cron" ? "cron " + s.cron_expr
                                                   : s.kind + " every " + format_interval_ms(s.interval_ms);
        push_line(st, LineKind::Info,
                  s.id + " " + truncate_text(s.name, 20) + " " + when + " next " +
                      format_timestamp_ms(s.next_due_at) + " runs " + std::to_string(s.run_count) + " last " +
                      (s.last_status.empty() ? "-" : s.last_status));
    }
}

// Renders one declared approval choice as "value (description, reason required)";
// the parenthetical is omitted when the choice carries neither.
std::string approval_choice_label(const WorkflowApprovalChoice& c) {
    std::string note = c.description;
    if (c.require_reason) {
        if (!note.empty()) note += ", ";
        note += "reason required";
    }
    return note.empty() ? c.value : c.value + " (" + note + ")";
}

// Joins a gate's declared choices for display:
// "ship (Ship now) | hold (Hold, reason required)".
std::string approval_choices_summary(const std::vector<WorkflowApprovalChoice>& choices) {
    std::string out;
    for (const auto& c : choices) {
        if (!out.empty()) out += " | ";
        out += approval_choice_label(c);
    }
    return out;
}

// Human countdown for an approval timeout: largest whole unit, floored.
std::string format_countdown_ms(uint64_t ms) {
    if (ms >= 86400000ULL) return std::to_string(ms / 86400000ULL) + "d";
    if (ms >= 3600000ULL) return std::to_string(ms / 3600000ULL) + "h";
    if (ms >= 60000ULL) return std::to_string(ms / 60000ULL) + "m";
    if (ms >= 1000ULL) return std::to_string(ms / 1000ULL) + "s";
    return std::to_string(ms) + "ms";
}

// Pushes a waiting run's object-form gate extras: the declared choices and the
// timeout countdown (approval_requested_at + pending_approval_timeout_ms vs
// now). Binary yes/no gates have neither, so this pushes nothing for them.
void push_pending_gate_extras(TuiState& st, const WorkflowRunRecord& r) {
    if (!r.pending_approval_choices.empty()) {
        push_line(st, LineKind::Info, "  choices: " + approval_choices_summary(r.pending_approval_choices));
    }
    if (r.pending_approval_timeout_ms != 0) {
        std::string line = "  timeout " + format_interval_ms(r.pending_approval_timeout_ms);
        if (r.approval_requested_at != 0) {
            const uint64_t due = r.approval_requested_at + r.pending_approval_timeout_ms;
            const uint64_t now = unix_time_ms();
            line += due > now ? " - times out in " + format_countdown_ms(due - now) : " - timed out";
            line += " (due " + format_timestamp_ms(due) + ")";
        }
        push_line(st, LineKind::Info, line);
    }
}

void slash_questions(TuiState& st) {
    const auto pending = list_pending_approvals();  // longest-waiting first
    if (!pending.ok) {
        push_line(st, LineKind::Error, "questions: " + pending.err);
        return;
    }
    if (pending.value().empty()) {
        push_line(st, LineKind::Info, "no workflows waiting for approval");
        return;
    }
    for (const auto& r : pending.value()) {
        std::string line = r.run_id + " " + truncate_text(r.workflow_name, 20) + " step " +
                           truncate_text(r.pending_approval_step, 16) + " since " +
                           format_timestamp_ms(r.approval_requested_at);
        if (!r.pending_approval_question.empty()) {
            line += " | " + first_line(r.pending_approval_question, 60);
        }
        push_line(st, LineKind::Info, line);
        push_pending_gate_extras(st, r);
    }
    push_line(st, LineKind::Info,
              "answer with: /approve <run-id> yes|no|<choice> [reason] | withdraw with: /wf-cancel <run-id> [reason]");
}

void slash_approve(TuiState& st, const std::string& arg) {
    const size_t sp = arg.find(' ');
    const std::string run_id = sp == std::string::npos ? arg : arg.substr(0, sp);
    const std::string rest = sp == std::string::npos ? "" : trim_copy(arg.substr(sp + 1));
    const size_t sp2 = rest.find(' ');
    const std::string answer = sp2 == std::string::npos ? rest : rest.substr(0, sp2);
    const std::string reason = sp2 == std::string::npos ? "" : trim_copy(rest.substr(sp2 + 1));
    if (run_id.empty() || answer.empty()) {
        push_line(st, LineKind::Error, "usage: /approve <run-id> yes|no|<choice> [reason]");
        return;
    }
    // yes/no keep the binary path (same semantics as `workflow approve
    // --yes|--no`: yes resumes the run synchronously from the gated step, no
    // records the rejection and cancels it). Any other token answers an
    // object-form gate with that declared choice value (same semantics as
    // `workflow approve --choice <value>`): the core validates it against the
    // gate's declared choices and enforces requireReason, refusing with a
    // descriptive error that leaves the run waiting. Binary gates accept only
    // yes/no through either path.
    const bool binary = answer == "yes" || answer == "no";
    const auto rec = binary ? answer_workflow_approval(run_id, answer == "yes", reason, st.cfg, nullptr)
                            : answer_workflow_approval_choice(run_id, answer, reason, st.cfg, nullptr);
    if (!rec.ok) {
        push_line(st, LineKind::Error, "approve: " + rec.err);
        return;
    }
    const WorkflowRunRecord& r = rec.value();
    if (r.status == WorkflowRunStatus::WaitingForApproval) {
        // A later gate in the chain paused the resumed run again.
        push_line(st, LineKind::Info,
                  "run " + r.run_id + " paused again before step '" + r.pending_approval_step +
                      "' waiting for approval");
        if (!r.pending_approval_question.empty()) {
            push_line(st, LineKind::Info, "question: " + first_line(r.pending_approval_question, 80));
        }
        push_pending_gate_extras(st, r);
        if (r.pending_approval_choices.empty()) {
            push_line(st, LineKind::Info, "answer with: /approve " + r.run_id + " yes|no [reason]");
        } else {
            push_line(st, LineKind::Info, "answer with: /approve " + r.run_id + " <choice> [reason]");
        }
        return;
    }
    if (r.status == WorkflowRunStatus::Completed) {
        push_line(st, LineKind::Info, "run " + r.run_id + " completed");
        return;
    }
    push_line(st, r.status == WorkflowRunStatus::Failed ? LineKind::Error : LineKind::Info,
              "run " + r.run_id + " " + workflow_run_status_to_str(r.status) +
                  (r.error.empty() ? "" : ": " + first_line(r.error, 80)));
}

void slash_wf_cancel(TuiState& st, const std::string& arg) {
    const size_t sp = arg.find(' ');
    const std::string run_id = sp == std::string::npos ? arg : arg.substr(0, sp);
    const std::string reason = sp == std::string::npos ? "" : trim_copy(arg.substr(sp + 1));
    if (run_id.empty()) {
        push_line(st, LineKind::Error, "usage: /wf-cancel <run-id> [reason]");
        return;
    }
    const auto rec = cancel_workflow_run(run_id, reason);
    if (!rec.ok) {
        push_line(st, LineKind::Error, "wf-cancel: " + rec.err);
        return;
    }
    push_line(st, LineKind::Info,
              "cancelled run " + rec.value().run_id + " (" + rec.value().workflow_name + ")");
    if (!rec.value().error.empty()) {
        push_line(st, LineKind::Info, "reason: " + first_line(rec.value().error, 80));
    }
}

void handle_slash(TuiState& st, const std::string& text) {
    size_t sp = text.find_first_of(" \t");
    std::string cmd = text.substr(1, sp == std::string::npos ? std::string::npos : sp - 1);
    std::string arg = sp == std::string::npos ? "" : trim_copy(text.substr(sp + 1));

    if (cmd == "help") {
        slash_help(st);
    } else if (cmd == "mode") {
        if (arg.empty()) {
            push_line(st, LineKind::Info, std::string("mode: ") + permission_mode_to_str(st.mode));
            return;
        }
        auto m = parse_mode_strict(arg);
        if (!m.has_value()) {
            push_line(st, LineKind::Error, "usage: /mode ask|full|plan|readonly");
            return;
        }
        st.mode = *m;
        st.session->set_mode(*m);
        push_line(st, LineKind::Info, std::string("mode: ") + permission_mode_to_str(st.mode));
    } else if (cmd == "plan") {
        if (st.mode == PermissionMode::Plan) {
            st.mode = st.pre_plan_mode;
        } else {
            st.pre_plan_mode = st.mode;
            st.mode = PermissionMode::Plan;
        }
        st.session->set_mode(st.mode);
        push_line(st, LineKind::Info, std::string("mode: ") + permission_mode_to_str(st.mode));
    } else if (cmd == "model") {
        if (arg.empty()) {
            push_line(st, LineKind::Info, "model: " + st.model);
            return;
        }
        if (st.running) {
            push_line(st, LineKind::Error, "wait for the turn to finish before handing off the model");
            return;
        }
        // Use the core worker so summarization never blocks the terminal UI.
        // st.model/st.cfg.model are updated only by the completed handoff event.
        auto res = st.session->send_prompt(text);
        if (!res.ok) {
            push_line(st, LineKind::Error, "model handoff failed to start: " + res.err);
            return;
        }
        st.running = true;
        st.stream_assistant = false;
        st.stream_thinking = false;
    } else if (cmd == "models") {
        auto models = st.cfg.all_picker_models();
        if (models.empty()) models = st.cfg.models;
        if (models.empty()) {
            push_line(st, LineKind::Info, "no models configured");
            return;
        }
        size_t shown = 0;
        for (const auto& m : models) {
            if (shown >= 50) {
                push_line(st, LineKind::Info, "...");
                break;
            }
            push_line(st, LineKind::Info, std::string(m == st.model ? "* " : "  ") + m);
            shown++;
        }
    } else if (cmd == "thinking") {
        if (arg.empty()) {
            push_line(st, LineKind::Info,
                      st.effort.has_value() ? "thinking: " + *st.effort : "thinking: default");
            return;
        }
        if (arg == "off" || arg == "none" || arg == "default") {
            st.effort.reset();
        } else if (arg == "low" || arg == "medium" || arg == "high" || arg == "xhigh" || arg == "max") {
            st.effort = arg;
        } else {
            push_line(st, LineKind::Error, "usage: /thinking low|medium|high|xhigh|max|off");
            return;
        }
        st.session->set_effort(st.effort);
        push_line(st, LineKind::Info,
                  st.effort.has_value() ? "thinking: " + *st.effort : "thinking: default");
    } else if (cmd == "compact") {
        slash_compact(st);
    } else if (cmd == "clear") {
        slash_clear(st);
    } else if (cmd == "retry") {
        if (!arg.empty()) {
            push_line(st, LineKind::Error, "usage: /retry - re-run the last failed turn (no arguments)");
            return;
        }
        slash_retry(st);
    } else if (cmd == "quit" || cmd == "exit") {
        st.quit = true;
    } else if (cmd == "queue") {
        handle_queue_arg(st, arg, /*running=*/false);
        return;
    } else if (cmd == "steer") {
        push_line(st, LineKind::Info, "/steer <text> injects into the running turn - only meaningful while a turn runs");
    } else if (cmd == "workflows") {
        slash_workflows(st, arg);
    } else if (cmd == "schedules") {
        slash_schedules(st);
    } else if (cmd == "questions") {
        slash_questions(st);
    } else if (cmd == "approve") {
        slash_approve(st, arg);
    } else if (cmd == "wf-cancel") {
        slash_wf_cancel(st, arg);
    } else if (AgentSession::is_slash_command(text)) {
        // Core-handled command (e.g. /usage, /export): run it through the session;
        // the event pump renders the Notify/Error output as lines.
        auto res = st.session->send_prompt(text);
        if (!res.ok) {
            push_line(st, LineKind::Error, "send failed: " + res.err);
            return;
        }
        st.running = true;
        st.stream_assistant = false;
        st.stream_thinking = false;
    } else {
        push_line(st, LineKind::Error, "unknown command: /" + cmd + " (try /help)");
    }
}

void submit_draft(TuiState& st) {
    std::string text = st.draft;
    while (!text.empty() && text.back() == '\n') text.pop_back();
    if (trim_copy(text).empty()) {
        st.draft.clear();
        st.cursor = 0;
        return;
    }
    st.draft.clear();
    st.cursor = 0;
    st.hist_pos = std::string::npos;
    st.saved_draft.clear();
    push_history(st, text);
    if (st.running) {
        // t3code-style follow-up handling: the text runs as the next turn once
        // the current one finishes, or steers the running turn when the
        // `follow_up` setting is "steer". /steer <text> and /queue <text>
        // override the setting explicitly; other commands are rejected (they
        // need an idle session) rather than silently queued.
        if (text.rfind("/steer ", 0) == 0) {
            const std::string steer_text = trim_copy(text.substr(7));
            if (steer_text.empty()) {
                push_line(st, LineKind::Error, "usage: /steer <text>");
            } else {
                st.session->steer(steer_text);
                push_line(st, LineKind::Info, "steered into the running turn");
            }
            st.dirty = true;
            return;
        }
        if (text.rfind("/queue ", 0) == 0 || text == "/queue") {
            // /queue keeps its idle meanings mid-turn (list, clear); any other
            // argument is treated as text to enqueue, overriding a
            // follow_up = "steer" setting. /queue keeps its idle meanings
            // mid-turn (list, clear) and adds remove/edit/steer management.
            const std::string arg = text == "/queue" ? "" : trim_copy(text.substr(7));
            handle_queue_arg(st, arg, /*running=*/true);
            st.dirty = true;
            return;
        }
        const size_t goal_sp = text.find_first_of(" \t");
        const std::string goal_cmd = text.substr(1, goal_sp == std::string::npos
            ? std::string::npos : goal_sp - 1);
        if (text[0] == '/' && goal_cmd == "goal") {
            std::string action = goal_sp == std::string::npos ? "" : trim_copy(text.substr(goal_sp + 1));
            const bool literal = action.size() >= 2 && action[0] == '-' && action[1] == '-' &&
                                 (action.size() == 2 ||
                                  std::isspace(static_cast<unsigned char>(action[2])));
            if (literal) action = trim_copy(action.substr(2));
            if (action.empty() && literal) {
                push_line(st, LineKind::Error, "usage: /goal <criteria>|show|pause|resume|clear");
                st.dirty = true;
                return;
            }

            // Validate controls before a resume/new-goal interrupt can cancel
            // useful work. The core revalidates when the queued command runs.
            const SessionMeta current = st.session->meta();
            if (!literal && action == "clear" && !current.goal) {
                push_line(st, LineKind::Error, "goal clear failed: no active goal to clear");
                st.dirty = true;
                return;
            }
            if (!literal && action == "pause" && (!current.goal || current.goal->paused)) {
                push_line(st, LineKind::Error,
                          current.goal ? "goal pause failed: goal is already paused"
                                       : "goal pause failed: no active goal to pause");
                st.dirty = true;
                return;
            }
            if (!literal && action == "resume" &&
                (!current.goal || (!current.goal->paused && st.session->goal_armed()))) {
                push_line(st, LineKind::Error,
                          !current.goal ? "goal resume failed: no goal to resume"
                                        : "goal resume failed: goal is already armed");
                st.dirty = true;
                return;
            }

            bool interrupts = literal || (!literal && action == "resume");
            if (!literal && !action.empty() && action != "show" && action != "clear" &&
                action != "pause" && action != "resume") {
                interrupts = true;  // set/replace criteria
            }
            const size_t queued = st.session->queued_turns().size();
            if (interrupts && queued == 0) {
                st.session->cancel();
                st.session->enqueue_turn(text);
                push_line(st, LineKind::Info, "goal command queued; current turn interrupted");
            } else {
                // Queued user work wins: never overtake it with a goal command.
                st.session->enqueue_turn(text);
                push_line(st, LineKind::Info,
                          "goal command queued (" + std::to_string(queued + 1) + " waiting)");
            }
            st.dirty = true;
            return;
        }
        if (text == "/retry" || text.rfind("/retry ", 0) == 0) {
            // /retry rewinds the transcript and needs an idle session; refuse
            // mid-turn with retry-specific wording rather than the generic
            // "commands cannot be queued" guard below.
            push_line(st, LineKind::Error, "cannot retry while a turn is running - wait for it to finish");
            st.dirty = true;
            return;
        }
        if (text[0] == '/') {
            push_line(st, LineKind::Error, "commands cannot be queued - wait for the turn to finish");
            st.dirty = true;
            return;
        }
        if (st.cfg.follow_up == "steer") {
            st.session->steer(text);
            push_line(st, LineKind::Info, "steered into the running turn");
        } else {
            st.session->enqueue_turn(text);
            push_line(st, LineKind::Info,
                      "queued (" + std::to_string(st.session->queued_turns().size()) + " waiting)");
        }
        st.dirty = true;
        return;
    }
    if (text[0] == '/') {
        handle_slash(st, text);
        return;
    }
    push_line(st, LineKind::User, text);
    auto res = st.session->send_prompt(text);
    if (!res.ok) {
        push_line(st, LineKind::Error, "send failed: " + res.err);
        return;
    }
    st.running = true;
    st.stream_assistant = false;
    st.stream_thinking = false;
}

void handle_key(TuiState& st, const KeyEvent& kev) {
    if (st.perm_active) {
        if (kev.key == Key::Char && kev.text == "a") resolve_permission(st, Decision::Allow);
        else if (kev.key == Key::Char && kev.text == "A") resolve_permission(st, Decision::Always);
        else if (kev.key == Key::Char && (kev.text == "d" || kev.text == "D")) resolve_permission(st, Decision::Deny);
        else if (kev.key == Key::Esc || kev.key == Key::CtrlC) resolve_permission(st, Decision::Deny);
        st.dirty = true;
        return;  // swallow everything else while a permission is pending
    }
    if (kev.key != Key::CtrlC) st.ctrl_c_armed = false;
    switch (kev.key) {
        case Key::Char:
        case Key::Paste:
            insert_text(st, kev.text);
            break;
        case Key::Enter:
            submit_draft(st);
            break;
        case Key::Newline:
            insert_text(st, "\n");
            break;
        case Key::Backspace:
            backspace(st);
            break;
        case Key::Delete:
            delete_forward(st);
            break;
        case Key::Left:
            if (st.cursor > 0) st.cursor = utf8_prev(st.draft, st.cursor);
            break;
        case Key::Right:
            if (st.cursor < st.draft.size()) st.cursor = utf8_next(st.draft, st.cursor);
            break;
        case Key::Up:
            history_prev(st);
            break;
        case Key::AltUp: {
            // Recall the last queued follow-up into the draft for editing
            // (t3code's edit-last-queued shortcut).
            const auto queued = st.session->queued_turn_entries();
            if (queued.empty()) {
                push_line(st, LineKind::Info, "queue is empty");
                break;
            }
            if (!queued.back().images.empty()) {
                push_line(st, LineKind::Error,
                          "the last queued message has images; recall it in the desktop app to keep them");
                break;
            }
            std::string text = queued.back().text;
            st.session->remove_queued_turn(queued.size() - 1);
            st.draft = text;
            st.cursor = text.size();
            push_line(st, LineKind::Info, "recalled last queued message into the draft");
            st.dirty = true;
            break;
        }
        case Key::Down:
            history_next(st);
            break;
        case Key::Home:
            st.cursor = 0;
            break;
        case Key::End:
            st.cursor = st.draft.size();
            break;
        case Key::Esc:
            handle_esc(st);
            break;
        case Key::CtrlC:
            handle_ctrl_c(st);
            break;
        case Key::CtrlD:
            if (st.draft.empty()) st.quit = true;
            else delete_forward(st);
            break;
        case Key::Unknown:
            break;
    }
    st.dirty = true;
}

// ---------------------------------------------------------------------------
// Event pump and rendering
// ---------------------------------------------------------------------------

void process_events(TuiState& st) {
    if (!st.session) return;
    for (const auto& ev : st.session->events().drain()) {
        switch (ev.kind) {
            case Event::Kind::TextDelta:
                st.stream_thinking = false;
                append_stream(st, LineKind::Assistant, st.stream_assistant, ev.text);
                break;
            case Event::Kind::ThinkingDelta:
                st.stream_assistant = false;
                append_stream(st, LineKind::Thinking, st.stream_thinking, ev.text);
                break;
            case Event::Kind::ToolStart: {
                std::string summary = summarize_tool_input(ev.input);
                if (summary.empty()) summary = ev.text;
                push_line(st, LineKind::Tool,
                          "tool " + ev.name + (summary.empty() ? "" : " (" + truncate_text(summary, 80) + ")"));
                break;
            }
            case Event::Kind::ToolEnd:
                if (ev.is_error) {
                    push_line(st, LineKind::ToolError, "tool " + ev.name + " failed: " + first_line(ev.text));
                } else {
                    push_line(st, LineKind::Tool, "tool " + ev.name + " done");
                }
                break;
            case Event::Kind::PermissionRequest:
                if (st.perm_active && st.perm_promise) st.perm_promise->set_value(Decision::Deny);
                st.perm_active = true;
                st.perm_promise = ev.permission_reply;
                st.perm_tool = ev.name;
                st.perm_summary = ev.text;
                if (st.perm_summary.empty()) st.perm_summary = summarize_tool_input(ev.input);
                push_line(st, LineKind::Tool,
                          "permit " + ev.name +
                              (st.perm_summary.empty() ? "" : " (" + truncate_text(st.perm_summary, 80) + ")"));
                break;
            case Event::Kind::UsageUpdate:
                st.usage = ev.usage;
                break;
            case Event::Kind::UsageAux:
            case Event::Kind::PlanUpdate:  // desktop-only live plan
            case Event::Kind::SubagentUpdate:  // desktop-only live subagent card
                break;
            case Event::Kind::QuestionRequest: {
                std::string msg = "question: " + ev.text;
                const Json& opts_val = ev.input["options"];
                if (opts_val.is_array() && !opts_val.as_array().empty()) {
                    msg += " [";
                    bool first = true;
                    for (const auto& item : opts_val.as_array()) {
                        std::string label = item.is_string()
                                                ? item.as_string()
                                                : (item.is_object() ? item.get_str("label") : "");
                        if (label.empty()) continue;
                        if (!first) msg += " | ";
                        first = false;
                        msg += label;
                    }
                    msg += "]";
                }
                push_line(st, LineKind::Info, msg);
                if (ev.question_reply) {
                    try {
                        ev.question_reply->set_value("");
                    } catch (const std::future_error&) {}
                }
                break;
            }
            case Event::Kind::Notify:
                push_line(st, LineKind::Info, ev.text);
                break;
            case Event::Kind::CommandResult:
                if (ev.name == "model_handoff" && ev.input.get_str("status") == "completed") {
                    const std::string activated = ev.input.get_str("model");
                    if (!activated.empty()) {
                        st.model = activated;
                        st.cfg.model = activated;
                    }
                }
                push_line(st, LineKind::Info, ev.text);
                break;
            case Event::Kind::SessionSwitch: {
                // Core /fork or /resume performed the store operation; swap the
                // session object and reload the transcript. The emitting
                // agent's trailing Done is discarded with it, so clear the
                // running flag here.
                auto meta = st.store->load_meta(ev.id);
                if (!meta.ok) {
                    push_line(st, LineKind::Error, "switch failed: " + meta.err);
                    break;
                }
                st.session->wait_idle();
                st.session = std::make_unique<AgentSession>(st.cfg, meta.value(), st.store);
                st.session->set_mode(st.mode);
                st.lines.clear();
                st.usage = Usage{};
                st.running = false;
                st.stream_assistant = false;
                st.stream_thinking = false;
                for (const auto& m : st.session->messages()) append_message_lines(st, m);
                if (!ev.text.empty()) push_line(st, LineKind::Info, ev.text);
                st.dirty = true;
                break;
            }
            case Event::Kind::Error:
                push_line(st, LineKind::Error, ev.text);
                break;
            case Event::Kind::UserMessageCommitted:
                break;
            case Event::Kind::Done: {
                st.running = false;
                st.stream_assistant = false;
                st.stream_thinking = false;
                st.branch = git::current_branch(st.cwd);
                // Real user work always drains first. Only an uncancelled turn
                // with no queued work may consume an armed goal continuation.
                auto next = st.session->pop_next_queued_turn();
                bool goal_next = false;
                if (!next && ev.text != "cancelled") {
                    if (auto goal = st.session->pop_next_goal_continuation()) {
                        next = QueuedTurn{std::move(*goal)};
                        goal_next = true;
                    }
                }
                if (next) {
                    // Core-local commands (including queued /goal controls) do
                    // not create user transcript messages. Synthetic goal prompts
                    // are real turns, so show their exact text like any prompt.
                    if (!AgentSession::is_slash_command(next->text)) push_line(st, LineKind::User, next->text);
                    auto res = st.session->send_prompt_automatic(next->text, std::move(next->images));
                    if (res.ok) {
                        st.running = true;
                        push_line(st, LineKind::Info,
                                  goal_next ? "sending goal continuation" : "sending queued turn");
                    } else {
                        push_line(st, LineKind::Error,
                                  std::string(goal_next ? "goal continuation" : "queued turn") +
                                      " failed to send: " + res.err);
                        if (goal_next) st.session->cancel();  // failed autonomy pauses, never spins
                    }
                }
                break;
            }
        }
        st.dirty = true;
    }
}

void render(TuiState& st) {
    int rows = 24, cols = 80;
    term_size(rows, cols);
    if (cols < 20) cols = 20;
    if (rows < 4) rows = 4;

    const std::string goal_bar = build_goal_bar(st);
    const int goal_rows = goal_bar.empty() ? 0 : 1;
    std::string composer_text = "> " + st.draft;
    auto cl = wrap_text_ex(composer_text, static_cast<size_t>(cols));
    size_t cursor_pos = 2 + st.cursor;
    size_t cursor_line = 0, cursor_col = 0;
    composer_cursor(cl, composer_text, cursor_pos, cursor_line, cursor_col);

    int max_composer = std::max(3, std::min(10, rows / 3));
    size_t comp_start = 0;
    if (cl.size() > static_cast<size_t>(max_composer) && cursor_line >= static_cast<size_t>(max_composer)) {
        comp_start = cursor_line - static_cast<size_t>(max_composer) + 1;
    }
    size_t comp_shown = std::min(cl.size() - comp_start, static_cast<size_t>(max_composer));

    // Chrome is header, optional goal bar, separator, and hint.
    int body_rows = rows - 3 - goal_rows - static_cast<int>(comp_shown);
    if (body_rows < 1) body_rows = 1;

    std::vector<std::string> tail;
    for (size_t i = st.lines.size(); i-- > 0 && static_cast<int>(tail.size()) < body_rows;) {
        auto wl = wrap_text_ex(st.lines[i].text, static_cast<size_t>(cols));
        const char* style = style_for(st.lines[i].kind);
        std::vector<std::string> styled;
        styled.reserve(wl.size());
        for (const auto& w : wl) styled.push_back(std::string(style) + w.text + "\x1b[0m");
        tail.insert(tail.begin(), styled.begin(), styled.end());
    }
    while (static_cast<int>(tail.size()) > body_rows) tail.erase(tail.begin());

    std::string out;
    out += "\x1b[?25l\x1b[H";
    out += truncate_ansi(build_header(st), static_cast<size_t>(cols));
    out += "\x1b[K\r\n";
    if (goal_rows != 0) {
        out += truncate_ansi(goal_bar, static_cast<size_t>(cols));
        out += "\x1b[K\r\n";
    }
    for (const auto& l : tail) {
        out += l;
        out += "\x1b[K\r\n";
    }
    out += "\x1b[2m";
    out.append(static_cast<size_t>(cols), '-');
    out += "\x1b[0m\x1b[K\r\n";
    for (size_t k = comp_start; k < comp_start + comp_shown; k++) {
        if (k == 0 && cl[k].text.size() >= 2) {
            out += "\x1b[1m\x1b[36m> \x1b[0m";
            out += cl[k].text.substr(2);
        } else {
            out += cl[k].text;
        }
        out += "\x1b[K\r\n";
    }
    out += truncate_ansi(build_hint(st), static_cast<size_t>(cols));
    out += "\x1b[K\x1b[J";
    write_all(STDOUT_FILENO, out);

    int cur_row = 3 + goal_rows + static_cast<int>(tail.size()) +
                  static_cast<int>(cursor_line - comp_start);
    int cur_col = static_cast<int>(cursor_col) + 1;
    if (cur_col > cols) cur_col = cols;
    if (cur_row > rows) cur_row = rows;
    if (cur_row < 1) cur_row = 1;
    std::string cur = "\x1b[" + std::to_string(cur_row) + ";" + std::to_string(cur_col) + "H\x1b[?25h";
    write_all(STDOUT_FILENO, cur);
}

}  // namespace

int run_tui(const CliOptions& opts, const Config& cfg) {
    if (!stdin_is_tty() || !stdout_is_tty()) {
        std::fprintf(stderr,
                     "greencode-cli: the interactive TUI needs a terminal on stdin and stdout; "
                     "use -p <text> or --text for headless mode\n");
        return 2;
    }

    TuiState st;
    st.cfg = cfg;
    st.cwd = opts.cwd.empty() ? std::filesystem::current_path() : opts.cwd;
    st.store = std::make_shared<SessionStore>();
    auto meta = resolve_session_meta(opts, cfg, *st.store);
    if (!meta.ok) {
        std::fprintf(stderr, "greencode-cli: %s\n", meta.err.c_str());
        return 1;
    }
    st.model = meta.value().model;
    if (st.model.empty() && meta.value().backend == "native") st.model = cfg.model;
    if (opts.model.has_value()) st.model = *opts.model;
    st.mode = opts.mode.value_or(cfg.mode);
    st.effort = cfg.effort;
    st.session = std::make_unique<AgentSession>(cfg, meta.value(), st.store);
    st.session->set_mode(st.mode);
    st.session->set_model(st.model);
    if (cfg.effort.has_value()) st.session->set_effort(cfg.effort);
    st.branch = git::current_branch(st.cwd);
    for (const auto& m : st.session->messages()) append_message_lines(st, m);
    if (st.lines.empty()) {
        push_line(st, LineKind::Info, "session " + short_id(meta.value().id) + " - type /help for commands");
    }

    install_signal_handlers();
    {
        TermGuard term;
        if (!term.active()) {
            std::fprintf(stderr, "greencode-cli: failed to set raw terminal mode\n");
            return 1;
        }
        InputParser parser;
        while (!st.quit) {
            if (g_signal_flag != 0) break;
            if (g_resize_flag != 0) {
                g_resize_flag = 0;
                st.dirty = true;
            }
            process_events(st);
            if (st.dirty) {
                render(st);
                st.dirty = false;
            }
            pollfd pfd{STDIN_FILENO, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 30);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) {
                for (const auto& ev : parser.flush_escape()) handle_key(st, ev);
                continue;
            }
            if (pfd.revents & POLLIN) {
                char buf[256];
                ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;  // EOF
                for (const auto& ev : parser.feed(buf, static_cast<size_t>(n))) handle_key(st, ev);
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        }
        if (st.session) {
            if (st.session->is_running()) st.session->cancel();
            st.session->wait_idle();
        }
    }  // TermGuard restores the terminal here

    // Leave the transcript in the primary screen so the conversation survives exit.
    for (const auto& ln : st.lines) {
        write_all(STDOUT_FILENO, std::string(style_for(ln.kind)) + ln.text + "\x1b[0m\n");
    }
    if (st.session) {
        write_all(STDOUT_FILENO,
                  "\x1b[2msession " + short_id(st.session->meta().id) +
                      " saved; resume with: greencode-cli --resume " + st.session->meta().id + "\x1b[0m\n");
    }
    return 0;
}

}  // namespace greencode::cli
