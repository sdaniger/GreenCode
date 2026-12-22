#pragma once

// Internal declarations shared among src/cli/*.cpp. Not installed.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <poll.h>
#include <unistd.h>

#include "greencode/core/agent.hpp"
#include "greencode/core/auth.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/git.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/tools.hpp"
#include "greencode/core/types.hpp"

#ifndef GREENCODE_VERSION
#define GREENCODE_VERSION "0.0.0"
#endif

#ifndef GREENCODE_BUILD_COMMIT
#define GREENCODE_BUILD_COMMIT "unknown"
#endif

namespace greencode::cli {

// Parsed command-line options shared by every frontend.
struct CliOptions {
    std::filesystem::path cwd;
    std::optional<std::string> prompt;     // -p <text>; "-" reads the prompt from stdin
    bool json = false;                     // --json: NDJSON event stream on stdout
    bool text = false;                     // --text: one turn per stdin line
    bool continue_latest = false;          // --continue
    std::optional<std::string> resume_id;  // --resume <id>
    std::optional<std::string> export_path;  // --export <path>: export the resolved transcript and exit
    uint16_t serve_port = 47831;             // --port <n> (serve/service)
    bool serve_rotate = false;                // --rotate (serve): regenerate the API token
    bool dry_run = false;                     // --dry-run (service install): print without writing
    bool due = false;                         // --due (workflow run): sweep all due workflow schedules
    std::optional<std::string> workflow_every;  // --every <dur> (workflow schedule add): interval
    std::optional<std::string> workflow_at;     // --at <HH:MM> (workflow schedule add): daily local time
    std::optional<std::string> workflow_name;   // --name <n> (workflow schedule add): friendly name
    bool approve_yes = false;                   // --yes (workflow approve): resume the gated step
    bool approve_no = false;                    // --no (workflow approve): reject and cancel the run
    std::optional<std::string> approve_choice;  // --choice <value> (workflow approve): answer a choice gate
    std::optional<std::string> approve_reason;  // --reason <text> (workflow approve/cancel)
    std::optional<std::string> model;      // --model <spec>
    std::optional<std::string> backend;    // --backend <name>
    std::optional<PermissionMode> mode;    // --mode <ask|full|plan|readonly>
    bool version = false;
    bool help = false;
    std::string subcommand;                // auth | thread | workflow | update | acp | mcp
    std::vector<std::string> sub_args;
};

// Model for a new session. cfg.model names a native model, so an external backend starts on its own default.
inline std::string initial_model(const CliOptions& opts, const Config& cfg) {
    if (opts.model) return *opts.model;
    return opts.backend.value_or("native") == "native" ? cfg.model : std::string();
}

// Frontend entry points, one per translation unit.
int run_headless(const CliOptions& opts, const Config& cfg);
int run_tui(const CliOptions& opts, const Config& cfg);
int run_serve(const CliOptions& opts, const Config& cfg);
int run_service(const CliOptions& opts, const Config& cfg);
int run_acp_server(const CliOptions& opts, const Config& cfg);
int run_mcp_server(const CliOptions& opts, const Config& cfg);
int run_mcp_computer_server(const CliOptions& opts, const Config& cfg);
int run_mcp_helpers_server();
int run_subcommand(const CliOptions& opts, const Config& cfg);

// Shared helpers defined in cli_shared.cpp.
bool stdin_is_tty();
bool stdout_is_tty();
std::string read_all_stdin();
std::string short_id(const std::string& id);
std::string format_timestamp_ms(uint64_t ms);
std::string format_interval_ms(uint64_t ms);
std::optional<PermissionMode> parse_mode_strict(std::string_view s);
Result<SessionMeta> resolve_session_meta(const CliOptions& opts, const Config& cfg, SessionStore& store);
void log_event_stderr(const Event& ev, bool include_text_deltas = false);

// ---------------------------------------------------------------------------
// Small inline utilities
// ---------------------------------------------------------------------------

inline void write_all(int fd, const std::string& s) {
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = ::write(fd, s.data() + off, s.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += static_cast<size_t>(n);
    }
}

inline size_t utf8_seq_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;  // invalid lead byte: treat as a single byte
}

inline size_t utf8_prev(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    size_t p = pos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) p--;
    return p;
}

inline size_t utf8_next(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t len = utf8_seq_len(static_cast<unsigned char>(s[pos]));
    if (pos + len > s.size()) return s.size();
    return pos + len;
}

inline uint32_t utf8_decode(const std::string& s, size_t i, size_t len) {
    unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (len <= 1) return c0;
    if (len == 2) {
        return static_cast<uint32_t>(((c0 & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F));
    }
    if (len == 3) {
        return static_cast<uint32_t>(((c0 & 0x0F) << 12) |
                                     ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                                     (static_cast<unsigned char>(s[i + 2]) & 0x3F));
    }
    return static_cast<uint32_t>(((c0 & 0x07) << 18) |
                                 ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                                 ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                                 (static_cast<unsigned char>(s[i + 3]) & 0x3F));
}

inline bool utf8_wide(uint32_t cp) {
    return cp >= 0x1100 &&
           (cp <= 0x115F || cp == 0x2329 || cp == 0x232A ||
            (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
            (cp >= 0xAC00 && cp <= 0xD7A3) ||
            (cp >= 0xF900 && cp <= 0xFAFF) ||
            (cp >= 0xFE10 && cp <= 0xFE19) ||
            (cp >= 0xFE30 && cp <= 0xFE6F) ||
            (cp >= 0xFF00 && cp <= 0xFF60) ||
            (cp >= 0xFFE0 && cp <= 0xFFE6) ||
            (cp >= 0x1F300 && cp <= 0x1FAFF) ||
            (cp >= 0x20000 && cp <= 0x3FFFD));
}

inline size_t codepoint_width(const std::string& s, size_t i, size_t len) {
    if (len == 0 || i >= s.size()) return 0;
    if (i + len > s.size()) len = 1;
    uint32_t cp = utf8_decode(s, i, len);
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;  // control characters
    return utf8_wide(cp) ? 2 : 1;
}

inline size_t visible_width_range(const std::string& s, size_t begin, size_t end) {
    size_t w = 0;
    size_t i = begin;
    while (i < end && i < s.size()) {
        size_t len = utf8_seq_len(static_cast<unsigned char>(s[i]));
        if (i + len > end || i + len > s.size()) len = 1;
        w += codepoint_width(s, i, len);
        i += len;
    }
    return w;
}

inline size_t visible_width(const std::string& s) {
    return visible_width_range(s, 0, s.size());
}

// Strips escape and control characters (keeps '\n' and '\t') so model output and
// pasted text can never inject terminal sequences into the TUI.
inline std::string sanitize_text(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char ch : in) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c == 0x1B || c == 0x7F) continue;
        if (c < 0x20 && c != '\n' && c != '\t') continue;
        out.push_back(ch);
    }
    return out;
}

inline std::string truncate_text(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    if (max_len < 3) return s.substr(0, max_len);
    size_t cut = max_len - 3;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) cut--;
    return s.substr(0, cut) + "...";
}

inline std::string first_line(const std::string& s, size_t max_len = 120) {
    size_t nl = s.find('\n');
    return truncate_text(nl == std::string::npos ? s : s.substr(0, nl), max_len);
}

inline std::string trim_copy(const std::string& s) {
    size_t begin = 0;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\n' || s[begin] == '\r')) begin++;
    size_t end = s.size();
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\n' || s[end - 1] == '\r')) end--;
    return s.substr(begin, end - begin);
}

inline const char* decision_str(Decision d) {
    switch (d) {
        case Decision::Allow: return "allow";
        case Decision::Always: return "always";
        case Decision::Deny: return "deny";
    }
    return "deny";
}

// Picks a human-readable summary out of a tool-call input object.
inline std::string summarize_tool_input(const Json& input) {
    static const char* kKeys[] = {"file_path", "path", "command", "pattern", "query", "url", "name", "title"};
    for (const char* key : kKeys) {
        if (input.contains(key)) {
            const Json& v = input[key];
            if (v.is_string() && !v.as_string().empty()) return v.as_string();
        }
    }
    return "";
}

inline Json json_obj(std::initializer_list<std::pair<std::string, Json>> items) {
    Json o = Json::object();
    for (const auto& item : items) o[item.first] = item.second;
    return o;
}

inline Json json_arr(std::initializer_list<Json> items) {
    Json a = Json::array();
    for (const auto& item : items) a.push_back(item);
    return a;
}

// ---------------------------------------------------------------------------
// Newline-delimited JSON-RPC over stdio (ACP and MCP transports)
// ---------------------------------------------------------------------------

inline void rpc_send(const Json& msg) {
    std::string s = msg.dump();
    // The transport is newline-delimited: keep every message on a single line.
    // Raw newlines can only come from pretty-printing; string content is escaped.
    std::replace(s.begin(), s.end(), '\n', ' ');
    s.push_back('\n');
    write_all(STDOUT_FILENO, s);
}

inline void rpc_send_response(const Json& id, const Json& result) {
    rpc_send(json_obj({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}));
}

inline void rpc_send_error(const Json& id, int code, const std::string& message) {
    rpc_send(json_obj({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"error", json_obj({{"code", code}, {"message", message}})}}));
}

inline void rpc_send_notify(const std::string& method, const Json& params) {
    rpc_send(json_obj({{"jsonrpc", "2.0"}, {"method", method}, {"params", params}}));
}

// Buffered newline-delimited reader on stdin. Uses raw fd reads so it can be
// polled with a timeout while a turn is streaming.
class StdinLines {
public:
    // Blocks until a full line arrives. Returns false on EOF.
    bool read_line(std::string& out) {
        while (true) {
            if (extract(out)) return true;
            if (eof_) return false;
            if (!fill(-1)) return false;
        }
    }

    // Waits up to timeout_ms for one full line. Returns false on timeout or EOF
    // (check eof() to distinguish); partial lines stay buffered.
    bool try_read_line(std::string& out, int timeout_ms) {
        if (extract(out)) return true;
        if (eof_) return false;
        if (!fill(timeout_ms)) return false;
        return extract(out);
    }

    bool eof() const { return eof_; }

private:
    bool extract(std::string& out) {
        size_t nl = buf_.find('\n', pos_);
        if (nl != std::string::npos) {
            out = buf_.substr(pos_, nl - pos_);
            if (!out.empty() && out.back() == '\r') out.pop_back();
            pos_ = nl + 1;
            if (pos_ >= 65536) {
                buf_.erase(0, pos_);
                pos_ = 0;
            }
            return true;
        }
        if (eof_ && pos_ < buf_.size()) {
            out = buf_.substr(pos_);
            if (!out.empty() && out.back() == '\r') out.pop_back();
            pos_ = buf_.size();
            return true;
        }
        return false;
    }

    bool fill(int timeout_ms) {
        if (pos_ > 0) {
            buf_.erase(0, pos_);
            pos_ = 0;
        }
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        int pr;
        do {
            pr = ::poll(&pfd, 1, timeout_ms);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) return false;
        char tmp[4096];
        ssize_t n;
        do {
            n = ::read(STDIN_FILENO, tmp, sizeof tmp);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            eof_ = true;
            return false;
        }
        buf_.append(tmp, static_cast<size_t>(n));
        return true;
    }

    std::string buf_;
    size_t pos_ = 0;
    bool eof_ = false;
};

}  // namespace greencode::cli
