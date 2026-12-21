#include "internal.hpp"

#include <cstdio>
#include <ctime>

namespace greencode::cli {

bool stdin_is_tty() { return ::isatty(STDIN_FILENO) != 0; }

bool stdout_is_tty() { return ::isatty(STDOUT_FILENO) != 0; }

std::string read_all_stdin() {
    std::string data;
    char buf[4096];
    while (true) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        data.append(buf, static_cast<size_t>(n));
    }
    return data;
}

std::string short_id(const std::string& id) {
    return id.size() > 8 ? id.substr(0, 8) : id;
}

std::string format_timestamp_ms(uint64_t ms) {
    uint64_t sec = ms;
    if (ms > 100000000000ULL) sec = ms / 1000;  // accept both ms and s epochs
    std::time_t t = static_cast<std::time_t>(sec);
    std::tm tmv{};
    localtime_r(&t, &tmv);
    char buf[32];
    if (std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tmv) == 0) return "-";
    return buf;
}

// Renders a millisecond interval with the largest exact unit: 500ms, 30s, 5m, 2h, 1d.
std::string format_interval_ms(uint64_t ms) {
    if (ms == 0) return "0s";
    struct Unit {
        uint64_t ms;
        const char* suffix;
    };
    static const Unit kUnits[] = {
        {86400000ULL, "d"}, {3600000ULL, "h"}, {60000ULL, "m"}, {1000ULL, "s"},
    };
    for (const auto& u : kUnits) {
        if (ms % u.ms == 0) return std::to_string(ms / u.ms) + u.suffix;
    }
    return std::to_string(ms) + "ms";
}

std::optional<PermissionMode> parse_mode_strict(std::string_view s) {
    if (s == "ask") return PermissionMode::Ask;
    if (s == "auto" || s == "approve-for-me") return PermissionMode::AutoApprove;
    if (s == "full" || s == "full-access" || s == "auto-approve" || s == "yolo") return PermissionMode::Full;
    if (s == "plan") return PermissionMode::Plan;
    if (s == "readonly" || s == "read-only") return PermissionMode::ReadOnly;
    return std::nullopt;
}

Result<SessionMeta> resolve_session_meta(const CliOptions& opts, const Config& cfg, SessionStore& store) {
    if (opts.resume_id.has_value()) {
        // Accept unique id prefixes like the thread subcommands do.
        auto resolved = store.resolve_id(*opts.resume_id);
        if (!resolved.ok) return Result<SessionMeta>::failure(resolved.err);
        auto meta = store.load_meta(resolved.value());
        if (!meta.ok) return Result<SessionMeta>::failure("session not found: " + *opts.resume_id);
        return meta;
    }
    if (opts.continue_latest) {
        auto latest = store.latest_for_cwd(opts.cwd);
        if (latest.ok && latest.value().has_value()) {
            return Result<SessionMeta>::success(*latest.value());
        }
    }
    SessionMeta meta =
        SessionMeta::create_new(opts.cwd, initial_model(opts, cfg), opts.backend.value_or("native"));
    meta.mode = opts.mode.value_or(cfg.mode);
    auto saved = store.save_meta(meta);
    if (!saved.ok) return Result<SessionMeta>::failure("cannot save session: " + saved.err);
    return Result<SessionMeta>::success(std::move(meta));
}

void log_event_stderr(const Event& ev, bool include_text_deltas) {
    switch (ev.kind) {
        case Event::Kind::TextDelta:
            if (include_text_deltas) {
                std::fwrite(ev.text.data(), 1, ev.text.size(), stderr);
                std::fflush(stderr);
            }
            break;
        case Event::Kind::ThinkingDelta:
            if (include_text_deltas) {
                std::fprintf(stderr, "\x1b[2m%s\x1b[0m", ev.text.c_str());
                std::fflush(stderr);
            }
            break;
        case Event::Kind::ToolStart: {
            std::string summary = summarize_tool_input(ev.input);
            if (summary.empty()) summary = ev.text;
            std::string line = "tool: " + ev.name;
            if (!summary.empty()) line += " (" + truncate_text(summary, 100) + ")";
            std::fprintf(stderr, "%s\n", line.c_str());
            break;
        }
        case Event::Kind::ToolEnd: {
            std::string line = "tool: " + ev.name + (ev.is_error ? " failed" : " done");
            if (ev.is_error && !ev.text.empty()) line += ": " + first_line(ev.text);
            std::fprintf(stderr, "%s\n", line.c_str());
            break;
        }
        case Event::Kind::PermissionRequest:
            std::fprintf(stderr, "permission request: %s %s\n", ev.name.c_str(), ev.text.c_str());
            break;
        case Event::Kind::Notify:
            std::fprintf(stderr, "note: %s\n", ev.text.c_str());
            break;
        case Event::Kind::CommandResult:
            std::fprintf(stderr, "note: %s\n", ev.text.c_str());
            break;
        case Event::Kind::SessionSwitch:
            break;
        case Event::Kind::Error:
            std::fprintf(stderr, "error: %s\n", ev.text.c_str());
            break;
        case Event::Kind::UsageUpdate:
        case Event::Kind::UsageAux:
        case Event::Kind::PlanUpdate:  // desktop-only live plan
        case Event::Kind::SubagentUpdate:  // desktop-only live subagent card
        case Event::Kind::UserMessageCommitted:
        case Event::Kind::Done:
            break;
        case Event::Kind::QuestionRequest:
            if (ev.question_reply) {
                try {
                    ev.question_reply->set_value("");
                } catch (const std::future_error&) {}
            }
            break;
    }
}

}  // namespace greencode::cli
