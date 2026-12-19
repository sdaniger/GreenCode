#include "greencode/core/monitors.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace greencode {
namespace {

namespace fs = std::filesystem;
constexpr uint64_t kJsonUintMax = static_cast<uint64_t>(INT64_MAX);

std::string trim_copy(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' || text[begin] == '\r')) {
        ++begin;
    }
    size_t end = text.size();
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' || text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::string lower_copy(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

bool parse_uint_digits(const std::string& text, uint64_t& out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

uint64_t saturating_add(uint64_t a, uint64_t b) {
    if (a > kJsonUintMax) return kJsonUintMax;
    if (b > kJsonUintMax - a) return kJsonUintMax;
    return a + b;
}

uint64_t saturating_increment(uint64_t value) {
    return value >= kJsonUintMax ? kJsonUintMax : value + 1;
}

Json unsigned_json(uint64_t value, const char* field) {
    if (value > kJsonUintMax) {
        throw std::overflow_error("monitor field '" + std::string(field) +
                                  "' exceeds the JSON signed 64-bit range");
    }
    return Json(static_cast<int64_t>(value));
}

bool valid_id(const std::string& id) {
    if (id.empty()) return false;
    const auto alpha_numeric = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    if (!alpha_numeric(id.front())) return false;
    for (const char c : id) {
        if (!alpha_numeric(c) && c != '-' && c != '_') return false;
    }
    return true;
}

std::string make_monitor_id(uint64_t now_ms) {
    static std::atomic<uint64_t> sequence{1};
    static const uint64_t tag = [] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }();
    const uint64_t n = sequence.fetch_add(1, std::memory_order_relaxed);
    const uint64_t mixed = now_ms ^ (tag << 1) ^ (n * 0x9E3779B97F4A7C15ull) ^
                           static_cast<uint64_t>(::getpid());
    std::ostringstream out;
    out << "monitor-" << std::hex << std::setw(16) << std::setfill('0') << mixed;
    return out.str();
}

std::string validate_monitor(const Monitor& monitor) {
    if (monitor.kind != MonitorKind::Interval && monitor.kind != MonitorKind::OneShot) {
        return "monitor '" + monitor.id + "' has an invalid kind";
    }
    if (!valid_id(monitor.id)) {
        return "invalid monitor id '" + monitor.id +
               "' (use letters, digits, '-' or '_', starting with a letter or digit)";
    }
    if (monitor.argv.empty() && trim_copy(monitor.command).empty()) {
        return "monitor '" + monitor.id + "' has an empty command and argv";
    }
    if (!monitor.argv.empty() && monitor.argv.front().empty()) {
        return "monitor '" + monitor.id + "' has an empty argv[0]";
    }
    if (monitor.kind == MonitorKind::Interval && monitor.interval_ms == 0) {
        return "interval monitor '" + monitor.id + "' requires a positive interval_ms";
    }
    // Json stores signed 64-bit integers.  Reject values that cannot be
    // round-tripped instead of allowing a static_cast to turn them negative.
    const std::pair<const char*, uint64_t> unsigned_fields[] = {
        {"interval_ms", monitor.interval_ms},
        {"created_at", monitor.created_at},
        {"next_due_at", monitor.next_due_at},
        {"expires_at", monitor.expires_at},
        {"failure_threshold", monitor.failure_threshold},
        {"timeout_ms", monitor.timeout_ms},
        {"last_run_at", monitor.last_run_at},
        {"last_finished_at", monitor.last_finished_at},
        {"run_count", monitor.run_count},
        {"consecutive_failures", monitor.consecutive_failures},
    };
    for (const auto& field : unsigned_fields) {
        if (field.second > kJsonUintMax) {
            return "monitor field '" + std::string(field.first) + "' exceeds the JSON integer range";
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Bounded output capture
// ---------------------------------------------------------------------------

bool ends_with_truncation_marker(const std::string& text) {
    const std::string marker(kMonitorOutputTruncationMarker);
    return text.size() >= marker.size() &&
           text.compare(text.size() - marker.size(), marker.size(), marker) == 0;
}

// The marker is included in the limit, so callers can rely on a hard byte
// bound rather than limit + marker_size.  The operation is idempotent for
// values already capped by the drain or an earlier save.
std::string cap_output(std::string text, bool truncated = false) {
    if (text.size() > kMonitorOutputCaptureLimit) truncated = true;
    if (!truncated) return text;
    if (text.size() <= kMonitorOutputCaptureLimit && ends_with_truncation_marker(text)) {
        return text;
    }
    const std::string marker(kMonitorOutputTruncationMarker);
    const size_t payload_limit = kMonitorOutputCaptureLimit - marker.size();
    if (text.size() > payload_limit) text.resize(payload_limit);
    text += marker;
    return text;
}

std::string combined_output(const std::string& stdout_text, const std::string& stderr_text) {
    if (stdout_text.empty()) return stderr_text;
    if (stderr_text.empty()) return stdout_text;
    std::string output = stdout_text;
    if (output.back() != '\n') output.push_back('\n');
    output += stderr_text;
    return output;
}

MonitorCommandResult cap_result(MonitorCommandResult result) {
    const bool stdout_truncated = result.stdout_truncated ||
                                  result.stdout_text.size() > kMonitorOutputCaptureLimit;
    const bool stderr_truncated = result.stderr_truncated ||
                                  result.stderr_text.size() > kMonitorOutputCaptureLimit;
    result.stdout_text = cap_output(std::move(result.stdout_text), stdout_truncated);
    result.stderr_text = cap_output(std::move(result.stderr_text), stderr_truncated);
    result.stdout_truncated = stdout_truncated;
    result.stderr_truncated = stderr_truncated;

    std::string combined = std::move(result.output);
    if (combined.empty()) combined = combined_output(result.stdout_text, result.stderr_text);
    const bool output_truncated = result.output_truncated || stdout_truncated || stderr_truncated ||
                                  combined.size() > kMonitorOutputCaptureLimit;
    result.output = cap_output(std::move(combined), output_truncated);
    result.output_truncated = output_truncated;
    return result;
}

Monitor cap_monitor_output(Monitor monitor) {
    monitor.last_stdout = cap_output(std::move(monitor.last_stdout));
    monitor.last_stderr = cap_output(std::move(monitor.last_stderr));
    if (monitor.last_output.empty()) {
        monitor.last_output = combined_output(monitor.last_stdout, monitor.last_stderr);
    }
    monitor.last_output = cap_output(std::move(monitor.last_output));
    return monitor;
}

struct CaptureBuffer {
    std::string text;
    bool truncated = false;

    void append(const char* data, size_t size) {
        if (size == 0) return;
        const size_t available = text.size() < kMonitorOutputCaptureLimit
                                     ? kMonitorOutputCaptureLimit - text.size()
                                     : 0;
        const size_t keep = std::min(size, available);
        if (keep != 0) text.append(data, keep);
        if (keep != size) truncated = true;
    }

    std::string finish() {
        return cap_output(std::move(text), truncated);
    }
};

std::string clipped(const std::string& text, size_t limit = 2000) {
    if (text.size() <= limit) return text;
    return text.substr(0, limit) + "...";
}

// ---------------------------------------------------------------------------
// Private persistence and strict JSON parsing
// ---------------------------------------------------------------------------

Result<void> ensure_private_directory(const fs::path& directory) {
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        return Result<void>::failure("cannot create directory " + directory.string() + ": " +
                                     ec.message());
    }
    const bool is_directory = fs::is_directory(directory, ec);
    if (ec || !is_directory) {
        return Result<void>::failure("monitor path is not a directory: " + directory.string());
    }
    if (::chmod(directory.c_str(), 0700) != 0) {
        return Result<void>::failure("cannot chmod directory " + directory.string() + " to 0700: " +
                                     std::string(std::strerror(errno)));
    }
    return Result<void>::success();
}

Result<void> write_json_atomic(const fs::path& path, const Json& value) {
    const auto directory_ok = ensure_private_directory(path.parent_path());
    if (!directory_ok.ok) return directory_ok;

    static std::atomic<uint64_t> temp_sequence{1};
    const uint64_t sequence = temp_sequence.fetch_add(1, std::memory_order_relaxed);
    const fs::path temporary = fs::path(path.string() + ".tmp." + std::to_string(::getpid()) + "." +
                                        std::to_string(sequence));
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = -1;
    do {
        fd = ::open(temporary.c_str(), flags, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return Result<void>::failure("cannot write " + temporary.string() + ": " +
                                     std::string(std::strerror(errno)));
    }
    // Set the mode before any contents are written and before rename.
    if (::fchmod(fd, 0600) != 0) {
        const int error = errno;
        (void)::close(fd);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure("cannot chmod temporary monitor file " + temporary.string() +
                                     ": " + std::string(std::strerror(error)));
    }

    std::string serialized = value.dump(2);
    serialized.push_back('\n');
    size_t offset = 0;
    int write_error = 0;
    while (offset < serialized.size()) {
        const ssize_t written = ::write(fd, serialized.data() + offset, serialized.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
        } else if (written < 0 && errno == EINTR) {
            continue;
        } else {
            write_error = errno == 0 ? EIO : errno;
            break;
        }
    }
    if (write_error == 0 && ::fsync(fd) != 0) write_error = errno == 0 ? EIO : errno;
    if (::close(fd) != 0 && write_error == 0) write_error = errno == 0 ? EIO : errno;
    if (write_error != 0) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure("cannot write " + temporary.string() + ": " +
                                     std::string(std::strerror(write_error)));
    }

    std::error_code ec;
    fs::rename(temporary, path, ec);
    if (ec) {
        const std::string rename_error = ec.message();
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return Result<void>::failure("cannot rename " + temporary.string() + " to " + path.string() +
                                     ": " + rename_error);
    }
    return Result<void>::success();
}

Result<Json> read_json(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return Result<Json>::failure("cannot read " + path.string());
    std::ostringstream contents;
    contents << in.rdbuf();
    if (!in.good() && !in.eof()) return Result<Json>::failure("cannot read " + path.string());
    std::string error;
    const auto parsed = Json::parse(contents.str(), &error);
    if (!parsed.has_value()) {
        return Result<Json>::failure("cannot parse " + path.string() +
                                     (error.empty() ? "" : ": " + error));
    }
    return Result<Json>::success(std::move(*parsed));
}

bool parse_error(std::string& error, const std::string& message) {
    if (error.empty()) error = message;
    return false;
}

bool read_string_field(const Json& object, const char* key, std::string& destination,
                       std::string& error) {
    if (!object.contains(key)) return true;
    const Json& value = object[key];
    if (!value.is_string()) {
        return parse_error(error, "monitor field '" + std::string(key) + "' must be a string");
    }
    destination = value.as_string();
    return true;
}

bool read_bool_field(const Json& object, const char* key, bool& destination, bool fallback,
                     std::string& error) {
    if (!object.contains(key)) {
        destination = fallback;
        return true;
    }
    const Json& value = object[key];
    if (!value.is_bool()) {
        return parse_error(error, "monitor field '" + std::string(key) + "' must be a boolean");
    }
    destination = value.as_bool();
    return true;
}

bool read_unsigned_field(const Json& object, const char* key, uint64_t& destination,
                         uint64_t fallback, std::string& error) {
    if (!object.contains(key)) {
        destination = fallback;
        return true;
    }
    const Json& value = object[key];
    // Doubles are rejected too: this rejects fractional values and large
    // integers that Json had to represent as a lossy double.
    if (!value.is_int()) {
        return parse_error(error, "monitor unsigned field '" + std::string(key) +
                                      "' must be a non-negative JSON integer in the signed 64-bit range");
    }
    const int64_t parsed = value.as_int();
    if (parsed < 0) {
        return parse_error(error, "monitor unsigned field '" + std::string(key) +
                                      "' must not be negative");
    }
    destination = static_cast<uint64_t>(parsed);
    return true;
}

bool read_signed_int_field(const Json& object, const char* key, int& destination, int fallback,
                           std::string& error) {
    if (!object.contains(key)) {
        destination = fallback;
        return true;
    }
    const Json& value = object[key];
    if (!value.is_int()) {
        return parse_error(error, "monitor field '" + std::string(key) + "' must be an integer");
    }
    const int64_t parsed = value.as_int();
    if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max()) {
        return parse_error(error, "monitor field '" + std::string(key) + "' is outside the int range");
    }
    destination = static_cast<int>(parsed);
    return true;
}

bool read_argv_field(const Json& object, std::vector<std::string>& destination, std::string& error) {
    if (!object.contains("argv")) {
        destination.clear();
        return true;
    }
    const Json& value = object["argv"];
    if (!value.is_array()) return parse_error(error, "monitor field 'argv' must be an array of strings");
    destination.clear();
    for (const auto& item : value.as_array()) {
        if (!item.is_string()) return parse_error(error, "monitor field 'argv' must contain only strings");
        destination.push_back(item.as_string());
    }
    return true;
}

bool parse_monitor_json(const Json& value, Monitor& monitor, std::string& error) {
    if (!value.is_object()) return parse_error(error, "monitor JSON must be an object");
    Monitor parsed;
    if (!read_string_field(value, "id", parsed.id, error) ||
        !read_string_field(value, "name", parsed.name, error)) {
        return false;
    }

    std::string kind_text = "interval";
    if (!read_string_field(value, "kind", kind_text, error)) return false;
    parsed.kind = monitor_kind_from_str(kind_text);
    if (parsed.kind == MonitorKind::Invalid) {
        return parse_error(error, "monitor has unknown kind '" + kind_text + "'");
    }

    std::string command;
    std::string command_alias;
    if (!read_string_field(value, "command", command, error) ||
        !read_string_field(value, "cmd", command_alias, error) ||
        !read_argv_field(value, parsed.argv, error)) {
        return false;
    }
    parsed.command = command.empty() ? command_alias : command;

    uint64_t alias_uint = 0;
    if (!read_unsigned_field(value, "interval_ms", parsed.interval_ms, 0, error) ||
        !read_unsigned_field(value, "created_at", parsed.created_at, 0, error) ||
        !read_unsigned_field(value, "next_due_at", parsed.next_due_at, 0, error) ||
        !read_unsigned_field(value, "expires_at", parsed.expires_at, 0, error) ||
        !read_unsigned_field(value, "failure_threshold", parsed.failure_threshold, 0, error) ||
        !read_unsigned_field(value, "max_failures", alias_uint, 0, error)) {
        return false;
    }
    if (!value.contains("failure_threshold")) parsed.failure_threshold = alias_uint;
    // Missing timeout gets the finite default; an explicit zero remains zero.
    if (!read_unsigned_field(value, "timeout_ms", parsed.timeout_ms, kMonitorDefaultTimeoutMs, error) ||
        !read_unsigned_field(value, "last_run_at", parsed.last_run_at, 0, error) ||
        !read_unsigned_field(value, "last_finished_at", parsed.last_finished_at, 0, error) ||
        !read_unsigned_field(value, "run_count", parsed.run_count, 0, error) ||
        !read_unsigned_field(value, "consecutive_failures", parsed.consecutive_failures, 0, error)) {
        return false;
    }

    bool alias_bool = true;
    if (!read_bool_field(value, "enabled", parsed.enabled, true, error) ||
        !read_bool_field(value, "active", alias_bool, true, error)) {
        return false;
    }
    if (!value.contains("enabled")) parsed.enabled = alias_bool;
    alias_bool = false;
    if (!read_bool_field(value, "auto_stop_on_success", parsed.auto_stop_on_success, false, error) ||
        !read_bool_field(value, "stop_on_success", alias_bool, false, error)) {
        return false;
    }
    if (!value.contains("auto_stop_on_success")) parsed.auto_stop_on_success = alias_bool;

    if (!read_signed_int_field(value, "last_exit_code", parsed.last_exit_code, -1, error) ||
        !read_string_field(value, "last_status", parsed.last_status, error) ||
        !read_string_field(value, "last_stdout", parsed.last_stdout, error) ||
        !read_string_field(value, "last_stderr", parsed.last_stderr, error) ||
        !read_string_field(value, "last_output", parsed.last_output, error) ||
        !read_string_field(value, "last_error", parsed.last_error, error) ||
        !read_string_field(value, "stop_reason", parsed.stop_reason, error)) {
        return false;
    }

    const std::string validation_error = validate_monitor(parsed);
    if (!validation_error.empty()) return parse_error(error, validation_error);
    monitor = std::move(parsed);
    return true;
}

Json argv_to_json(const std::vector<std::string>& argv) {
    Json result = Json::array();
    for (const auto& argument : argv) result.push_back(argument);
    return result;
}

void add_file_issue(MonitorListResult& result, const fs::path& path, const std::string& error) {
    result.issues.push_back(MonitorFileIssue{path.string(), error});
}

std::string issues_summary(const std::vector<MonitorFileIssue>& issues) {
    if (issues.empty()) return {};
    std::string summary = "skipped monitor file issue(s): ";
    for (size_t i = 0; i < issues.size(); ++i) {
        if (i != 0) summary += "; ";
        summary += issues[i].path + ": " + issues[i].error;
    }
    return summary;
}

Result<std::optional<std::string>> match_id_prefix(const std::string& id_or_prefix,
                                                   const std::vector<std::string>& ids) {
    if (trim_copy(id_or_prefix).empty()) {
        return Result<std::optional<std::string>>::failure("monitor id prefix must not be empty");
    }
    for (const auto& id : ids) {
        if (id == id_or_prefix) return Result<std::optional<std::string>>::success(id);
    }
    std::optional<std::string> match;
    for (const auto& id : ids) {
        if (id.rfind(id_or_prefix, 0) != 0) continue;
        if (match.has_value()) {
            return Result<std::optional<std::string>>::failure("ambiguous monitor id prefix '" +
                                                               id_or_prefix + "'");
        }
        match = id;
    }
    return Result<std::optional<std::string>>::success(std::move(match));
}

std::string display_name(const Monitor& monitor) {
    return monitor.name.empty() ? monitor.id : monitor.name;
}

void emit_wake(EventQueue* events, const Monitor& monitor, uint64_t now_ms) {
    if (events == nullptr) return;
    Event event;
    event.kind = Event::Kind::Notify;
    event.id = monitor.id;
    event.name = kMonitorWakeEvent;
    event.text = "monitor '" + display_name(monitor) + "' waking";
    event.input = Json::object();
    event.input["monitor_id"] = monitor.id;
    event.input["monitor_name"] = display_name(monitor);
    event.input["kind"] = monitor_kind_to_str(monitor.kind);
    event.input["command"] = monitor.command;
    event.input["argv"] = argv_to_json(monitor.argv);
    event.input["due_at"] = unsigned_json(monitor.next_due_at, "next_due_at");
    event.input["now"] = unsigned_json(now_ms, "now_ms");
    event.input["run_count"] = unsigned_json(monitor.run_count, "run_count");
    events->push(std::move(event));
}

void emit_notification(EventQueue* events, const MonitorRunOutcome& outcome) {
    if (events == nullptr) return;
    const Monitor& monitor = outcome.monitor;
    Event event;
    event.kind = Event::Kind::Notify;
    event.id = monitor.id;
    event.name = kMonitorNotificationEvent;
    event.is_error = !outcome.error.empty() || (outcome.fired && !outcome.result.success());
    if (!outcome.fired) {
        event.text = "monitor '" + display_name(monitor) + "' stopped: " + monitor.stop_reason;
    } else if (outcome.result.success()) {
        event.text = "monitor '" + display_name(monitor) + "' succeeded (exit 0)";
    } else {
        event.text = "monitor '" + display_name(monitor) + "' failed (exit " +
                     std::to_string(outcome.result.exit_code) + ")";
    }
    if (outcome.fired && !outcome.monitor.last_output.empty()) {
        event.text += "\n" + clipped(outcome.monitor.last_output);
    }
    if (!outcome.error.empty()) event.text += "\n" + outcome.error;
    if (outcome.stopped && outcome.fired) event.text += "\nstopped: " + monitor.stop_reason;
    event.input = Json::object();
    event.input["monitor_id"] = monitor.id;
    event.input["monitor_name"] = display_name(monitor);
    event.input["fired"] = outcome.fired;
    event.input["stopped"] = outcome.stopped;
    event.input["expired"] = outcome.expired;
    event.input["error"] = outcome.error;
    event.input["file_issue"] = outcome.file_issue;
    event.input["stop_reason"] = monitor.stop_reason;
    event.input["monitor"] = monitor.to_json();
    if (outcome.fired) event.input["result"] = outcome.result.to_json();
    events->push(std::move(event));
}

MonitorRunOutcome make_outcome(const Monitor& monitor) {
    MonitorRunOutcome outcome;
    outcome.monitor_id = monitor.id;
    outcome.monitor_name = display_name(monitor);
    outcome.monitor = monitor;
    return outcome;
}

MonitorRunOutcome make_file_issue_outcome(const MonitorFileIssue& issue) {
    MonitorRunOutcome outcome;
    const std::string stem = fs::path(issue.path).stem().string();
    outcome.monitor_id = stem;
    outcome.monitor_name = stem;
    outcome.monitor.id = stem;
    outcome.monitor.name = stem;
    outcome.error = issue.path + ": " + issue.error;
    outcome.file_issue = true;
    return outcome;
}

uint64_t next_interval_due(uint64_t previous_due, uint64_t interval_ms, uint64_t now_ms) {
    if (interval_ms == 0) return 0;
    if (now_ms > kJsonUintMax || previous_due > kJsonUintMax) return kJsonUintMax;
    if (previous_due == 0) return saturating_add(now_ms, interval_ms);
    if (previous_due > now_ms) return previous_due;
    const uint64_t elapsed = now_ms - previous_due;
    uint64_t steps = elapsed / interval_ms;
    if (steps == kJsonUintMax) return kJsonUintMax;
    ++steps;
    if (steps > (kJsonUintMax - previous_due) / interval_ms) return kJsonUintMax;
    return previous_due + steps * interval_ms;
}

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void close_fd(int& fd) {
    if (fd >= 0) {
        (void)::close(fd);
        fd = -1;
    }
}

MonitorCommandResult command_error(const std::string& message) {
    MonitorCommandResult result;
    result.error = message;
    return result;
}

class SweepLock {
public:
    Result<void> acquire() {
        const auto directory_ok = ensure_private_directory(monitors_dir());
        if (!directory_ok.ok) return directory_ok;
        const fs::path path = monitors_dir() / ".sweep.lock";
        int flags = O_RDWR | O_CREAT;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        int fd = -1;
        do {
            fd = ::open(path.c_str(), flags, 0600);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            return Result<void>::failure("cannot open monitor sweep lock " + path.string() + ": " +
                                         std::string(std::strerror(errno)));
        }
        if (::fchmod(fd, 0600) != 0) {
            const int error = errno;
            (void)::close(fd);
            return Result<void>::failure("cannot chmod monitor sweep lock: " +
                                         std::string(std::strerror(error)));
        }
        // Do not let a command or one of its descendants inherit the sweep
        // lock and keep it held after the sweeping process exits.
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
            const int error = errno;
            (void)::close(fd);
            return Result<void>::failure("cannot set close-on-exec on monitor sweep lock: " +
                                         std::string(std::strerror(error)));
        }
        while (::flock(fd, LOCK_EX) != 0) {
            if (errno == EINTR) continue;
            const int error = errno;
            (void)::close(fd);
            return Result<void>::failure("cannot lock monitor sweep: " +
                                         std::string(std::strerror(error)));
        }
        fd_ = fd;
        return Result<void>::success();
    }

    ~SweepLock() {
        if (fd_ >= 0) {
            (void)::flock(fd_, LOCK_UN);
            (void)::close(fd_);
        }
    }

    SweepLock(const SweepLock&) = delete;
    SweepLock& operator=(const SweepLock&) = delete;
    SweepLock() = default;

private:
    int fd_ = -1;
};

}  // namespace

const char* monitor_kind_to_str(MonitorKind kind) noexcept {
    switch (kind) {
        case MonitorKind::Interval: return "interval";
        case MonitorKind::OneShot: return "one-shot";
        case MonitorKind::Invalid: return "invalid";
    }
    return "invalid";
}

MonitorKind monitor_kind_from_str(std::string_view value) noexcept {
    const std::string normalized = lower_copy(std::string(value));
    if (normalized == "interval") return MonitorKind::Interval;
    if (normalized == "one-shot" || normalized == "one_shot" || normalized == "oneshot" ||
        normalized == "once") {
        return MonitorKind::OneShot;
    }
    return MonitorKind::Invalid;
}

Json Monitor::to_json() const {
    Json value = Json::object();
    value["id"] = id;
    value["name"] = name;
    value["kind"] = monitor_kind_to_str(kind);
    value["command"] = command;
    value["argv"] = argv_to_json(argv);
    value["interval_ms"] = unsigned_json(interval_ms, "interval_ms");
    value["created_at"] = unsigned_json(created_at, "created_at");
    value["next_due_at"] = unsigned_json(next_due_at, "next_due_at");
    value["expires_at"] = unsigned_json(expires_at, "expires_at");
    value["enabled"] = enabled;
    value["auto_stop_on_success"] = auto_stop_on_success;
    value["failure_threshold"] = unsigned_json(failure_threshold, "failure_threshold");
    value["timeout_ms"] = unsigned_json(timeout_ms, "timeout_ms");
    value["last_run_at"] = unsigned_json(last_run_at, "last_run_at");
    value["last_finished_at"] = unsigned_json(last_finished_at, "last_finished_at");
    value["last_exit_code"] = last_exit_code;
    value["last_status"] = last_status;
    value["last_stdout"] = cap_output(last_stdout);
    value["last_stderr"] = cap_output(last_stderr);
    value["last_output"] = cap_output(last_output);
    value["last_error"] = last_error;
    value["run_count"] = unsigned_json(run_count, "run_count");
    value["consecutive_failures"] = unsigned_json(consecutive_failures, "consecutive_failures");
    value["stop_reason"] = stop_reason;
    return value;
}

Result<Monitor> Monitor::from_json_strict(const Json& value) {
    Monitor monitor;
    std::string error;
    if (!parse_monitor_json(value, monitor, error)) return Result<Monitor>::failure(error);
    return Result<Monitor>::success(std::move(monitor));
}

Monitor Monitor::from_json(const Json& value) {
    auto parsed = from_json_strict(value);
    if (!parsed.ok) throw std::invalid_argument(parsed.err);
    return std::move(parsed.value());
}

Json MonitorCommandResult::to_json() const {
    const std::string bounded_stdout = cap_output(stdout_text, stdout_truncated);
    const std::string bounded_stderr = cap_output(stderr_text, stderr_truncated);
    std::string bounded_output = output;
    if (bounded_output.empty()) bounded_output = combined_output(bounded_stdout, bounded_stderr);
    const bool bounded_output_truncated = output_truncated || stdout_truncated || stderr_truncated ||
                                          bounded_output.size() > kMonitorOutputCaptureLimit;
    bounded_output = cap_output(std::move(bounded_output), bounded_output_truncated);
    Json value = Json::object();
    value["exit_code"] = exit_code;
    value["stdout"] = bounded_stdout;
    value["stderr"] = bounded_stderr;
    value["output"] = bounded_output;
    value["error"] = error;
    value["timed_out"] = timed_out;
    value["stdout_truncated"] = stdout_truncated;
    value["stderr_truncated"] = stderr_truncated;
    value["output_truncated"] = bounded_output_truncated;
    value["success"] = success();
    return value;
}

Json MonitorFileIssue::to_json() const {
    Json value = Json::object();
    value["path"] = path;
    value["error"] = error;
    return value;
}

Json MonitorRunOutcome::to_json() const {
    Json value = Json::object();
    value["monitor_id"] = monitor_id;
    value["monitor_name"] = monitor_name;
    value["fired"] = fired;
    value["stopped"] = stopped;
    value["expired"] = expired;
    value["error"] = error;
    value["file_issue"] = file_issue;
    value["monitor"] = monitor.to_json();
    if (fired) value["result"] = result.to_json();
    return value;
}

std::filesystem::path monitors_dir() {
    return home_dir() / "monitors";
}

Result<uint64_t> parse_monitor_duration_ms(const std::string& text) {
    const std::string stripped = trim_copy(text);
    size_t digits = 0;
    while (digits < stripped.size() && stripped[digits] >= '0' && stripped[digits] <= '9') ++digits;
    uint64_t value = 0;
    if (!parse_uint_digits(stripped.substr(0, digits), value) || value == 0) {
        return Result<uint64_t>::failure("invalid duration '" + text +
                                         "' (expected a positive duration like 500ms, 30s, 5m, 2h, 1d)");
    }
    const std::string unit = lower_copy(trim_copy(stripped.substr(digits)));
    uint64_t multiplier = 0;
    if (unit.empty() || unit == "s" || unit == "sec" || unit == "secs" || unit == "second" ||
        unit == "seconds") {
        multiplier = 1000;
    } else if (unit == "ms" || unit == "msec" || unit == "millisecond" || unit == "milliseconds") {
        multiplier = 1;
    } else if (unit == "m" || unit == "min" || unit == "mins" || unit == "minute" ||
               unit == "minutes") {
        multiplier = 60ull * 1000ull;
    } else if (unit == "h" || unit == "hr" || unit == "hrs" || unit == "hour" || unit == "hours") {
        multiplier = 60ull * 60ull * 1000ull;
    } else if (unit == "d" || unit == "day" || unit == "days") {
        multiplier = 24ull * 60ull * 60ull * 1000ull;
    } else {
        return Result<uint64_t>::failure("unknown duration unit in '" + text + "' (use ms, s, m, h or d)");
    }
    if (value > UINT64_MAX / multiplier) {
        return Result<uint64_t>::failure("duration too large: '" + text + "'");
    }
    return Result<uint64_t>::success(value * multiplier);
}

Result<void> save_monitor(const Monitor& monitor) {
    const std::string validation_error = validate_monitor(monitor);
    if (!validation_error.empty()) return Result<void>::failure(validation_error);
    Monitor bounded = cap_monitor_output(monitor);
    return write_json_atomic(monitors_dir() / (monitor.id + ".json"), bounded.to_json());
}

Result<MonitorListResult> list_monitors_with_issues() {
    MonitorListResult result;
    std::error_code ec;
    const fs::path directory = monitors_dir();
    const bool exists = fs::exists(directory, ec);
    if (ec) return Result<MonitorListResult>::failure("cannot inspect " + directory.string() + ": " + ec.message());
    if (!exists) return Result<MonitorListResult>::success(std::move(result));
    const auto private_ok = ensure_private_directory(directory);
    if (!private_ok.ok) return Result<MonitorListResult>::failure(private_ok.err);

    fs::directory_iterator iterator(directory, ec);
    const fs::directory_iterator end;
    if (ec) return Result<MonitorListResult>::failure("cannot list " + directory.string() + ": " + ec.message());
    for (; iterator != end; iterator.increment(ec)) {
        if (ec) return Result<MonitorListResult>::failure("cannot list " + directory.string() + ": " + ec.message());
        const fs::path path = iterator->path();
        if (path.extension() != ".json") continue;
        auto raw = read_json(path);
        if (!raw.ok) {
            add_file_issue(result, path, raw.err);
            continue;
        }
        Monitor monitor;
        std::string parse_error_text;
        if (!parse_monitor_json(raw.value(), monitor, parse_error_text)) {
            add_file_issue(result, path, parse_error_text);
            continue;
        }
        if (path.stem().string() != monitor.id) {
            add_file_issue(result, path,
                           "JSON id '" + monitor.id + "' does not match filename stem '" +
                               path.stem().string() + "'");
            continue;
        }
        result.monitors.push_back(std::move(monitor));
    }
    std::sort(result.monitors.begin(), result.monitors.end(), [](const Monitor& a, const Monitor& b) {
        if (a.enabled != b.enabled) return a.enabled > b.enabled;
        if (a.next_due_at != b.next_due_at) return a.next_due_at < b.next_due_at;
        return a.id < b.id;
    });
    std::sort(result.issues.begin(), result.issues.end(), [](const MonitorFileIssue& a,
                                                              const MonitorFileIssue& b) {
        return a.path < b.path;
    });
    return Result<MonitorListResult>::success(std::move(result));
}

Result<std::vector<Monitor>> list_monitors() {
    auto loaded = list_monitors_with_issues();
    if (!loaded.ok) return Result<std::vector<Monitor>>::failure(loaded.err);
    const std::string summary = issues_summary(loaded.value().issues);
    Result<std::vector<Monitor>> result =
        Result<std::vector<Monitor>>::success(std::move(loaded.value().monitors));
    result.err = summary;
    return result;
}

Result<Monitor> load_monitor(const std::string& id_or_prefix) {
    if (trim_copy(id_or_prefix).empty()) {
        return Result<Monitor>::failure("monitor id prefix must not be empty");
    }
    const auto loaded = list_monitors_with_issues();
    if (!loaded.ok) return Result<Monitor>::failure(loaded.err);
    const std::string summary = issues_summary(loaded.value().issues);
    std::vector<std::string> ids;
    ids.reserve(loaded.value().monitors.size());
    for (const auto& monitor : loaded.value().monitors) ids.push_back(monitor.id);
    const auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<Monitor>::failure(matched.err);
    if (!matched.value().has_value()) {
        std::string error = "no monitor matches '" + id_or_prefix + "'";
        if (!summary.empty()) error += "; " + summary;
        return Result<Monitor>::failure(error);
    }
    for (const auto& monitor : loaded.value().monitors) {
        if (monitor.id == *matched.value()) {
            Result<Monitor> result = Result<Monitor>::success(monitor);
            result.err = summary;
            return result;
        }
    }
    return Result<Monitor>::failure("no monitor matches '" + id_or_prefix + "'");
}

Result<Monitor> add_monitor(Monitor monitor) {
    return add_monitor(std::move(monitor), unix_time_ms());
}

Result<Monitor> add_monitor(Monitor monitor, uint64_t now_ms) {
    if (monitor.kind == MonitorKind::Interval && monitor.interval_ms == 0) {
        return Result<Monitor>::failure("an interval monitor requires a positive interval_ms");
    }
    if (monitor.argv.empty() && trim_copy(monitor.command).empty()) {
        return Result<Monitor>::failure("a monitor requires command or argv");
    }
    if (!monitor.argv.empty() && monitor.argv.front().empty()) {
        return Result<Monitor>::failure("argv[0] must not be empty");
    }

    const auto existing = list_monitors_with_issues();
    if (!existing.ok) return Result<Monitor>::failure(existing.err);
    const std::string summary = issues_summary(existing.value().issues);
    if (monitor.id.empty()) {
        do {
            monitor.id = make_monitor_id(now_ms);
        } while (std::any_of(existing.value().monitors.begin(), existing.value().monitors.end(),
                             [&](const Monitor& other) { return other.id == monitor.id; }));
    } else if (!valid_id(monitor.id)) {
        return Result<Monitor>::failure("invalid monitor id '" + monitor.id + "'");
    } else if (std::any_of(existing.value().monitors.begin(), existing.value().monitors.end(),
                           [&](const Monitor& other) { return other.id == monitor.id; })) {
        return Result<Monitor>::failure("monitor id '" + monitor.id + "' already exists");
    }
    if (monitor.name.empty()) monitor.name = monitor.id;
    if (monitor.created_at == 0) monitor.created_at = now_ms;
    if (monitor.next_due_at == 0) {
        if (monitor.kind == MonitorKind::OneShot) {
            monitor.next_due_at = now_ms;
        } else {
            if (monitor.interval_ms > UINT64_MAX - now_ms) {
                return Result<Monitor>::failure("interval is too large for the current timestamp");
            }
            monitor.next_due_at = now_ms + monitor.interval_ms;
        }
    }
    const std::string validation_error = validate_monitor(monitor);
    if (!validation_error.empty()) return Result<Monitor>::failure(validation_error);
    const auto saved = save_monitor(monitor);
    if (!saved.ok) return Result<Monitor>::failure(saved.err);
    Result<Monitor> result = Result<Monitor>::success(std::move(monitor));
    result.err = summary;
    return result;
}

Result<bool> remove_monitor(const std::string& id_or_prefix) {
    if (trim_copy(id_or_prefix).empty()) {
        return Result<bool>::failure("monitor id prefix must not be empty");
    }
    const auto loaded = list_monitors_with_issues();
    if (!loaded.ok) return Result<bool>::failure(loaded.err);
    const std::string summary = issues_summary(loaded.value().issues);
    std::vector<std::string> ids;
    ids.reserve(loaded.value().monitors.size());
    for (const auto& monitor : loaded.value().monitors) ids.push_back(monitor.id);
    const auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<bool>::failure(matched.err);
    if (!matched.value().has_value()) {
        Result<bool> result = Result<bool>::success(false);
        result.err = summary;
        return result;
    }
    std::error_code ec;
    const bool removed = fs::remove(monitors_dir() / (*matched.value() + ".json"), ec);
    if (ec) return Result<bool>::failure("cannot remove monitor " + *matched.value() + ": " + ec.message());
    Result<bool> result = Result<bool>::success(removed);
    result.err = summary;
    return result;
}

MonitorCommandResult run_local_monitor_command(const Monitor& monitor) {
    if (monitor.argv.empty() && trim_copy(monitor.command).empty()) {
        return command_error("empty monitor command and argv");
    }
    if (!monitor.argv.empty() && monitor.argv.front().empty()) {
        return command_error("empty monitor argv[0]");
    }

    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    if (::pipe(stdout_pipe) != 0) {
        return command_error("cannot create stdout pipe: " + std::string(std::strerror(errno)));
    }
    if (::pipe(stderr_pipe) != 0) {
        const std::string message = "cannot create stderr pipe: " + std::string(std::strerror(errno));
        close_fd(stdout_pipe[0]);
        close_fd(stdout_pipe[1]);
        return command_error(message);
    }

    // Build the exec vector before fork so the child does not allocate or
    // manipulate C++ containers after fork in a potentially threaded parent.
    std::vector<char*> arguments;
    if (!monitor.argv.empty()) {
        arguments.reserve(monitor.argv.size() + 1);
        for (const auto& argument : monitor.argv) {
            arguments.push_back(const_cast<char*>(argument.c_str()));
        }
        arguments.push_back(nullptr);
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        const std::string message = "cannot fork monitor command: " + std::string(std::strerror(errno));
        close_fd(stdout_pipe[0]);
        close_fd(stdout_pipe[1]);
        close_fd(stderr_pipe[0]);
        close_fd(stderr_pipe[1]);
        return command_error(message);
    }
    if (pid == 0) {
        (void)::setpgid(0, 0);
        if (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 || ::dup2(stderr_pipe[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]);
        ::close(stderr_pipe[1]);
        if (!monitor.argv.empty()) {
            ::execvp(arguments[0], arguments.data());
        } else {
            // Explicit command-only records are the documented shell escape
            // hatch.  CLI-created records use argv and never take this path.
            ::execl("/bin/sh", "sh", "-c", monitor.command.c_str(), static_cast<char*>(nullptr));
        }
        _exit(127);
    }

    (void)::setpgid(pid, pid);
    close_fd(stdout_pipe[1]);
    close_fd(stderr_pipe[1]);
    set_nonblocking(stdout_pipe[0]);
    set_nonblocking(stderr_pipe[0]);

    MonitorCommandResult result;
    CaptureBuffer stdout_capture;
    CaptureBuffer stderr_capture;
    bool stdout_open = true;
    bool stderr_open = true;
    bool child_done = false;
    bool timed_out = false;
    int status = 0;
    std::string io_error;
    const auto started = std::chrono::steady_clock::now();
    char buffer[4096];

    auto drain = [&](int& fd, bool& open, CaptureBuffer& destination) {
        while (open) {
            const ssize_t count = ::read(fd, buffer, sizeof(buffer));
            if (count > 0) {
                // CaptureBuffer discards excess bytes while continuing to
                // drain the pipe, bounding RAM without deadlocking the child.
                destination.append(buffer, static_cast<size_t>(count));
                continue;
            }
            if (count == 0) {
                open = false;
                close_fd(fd);
                continue;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (io_error.empty()) {
                io_error = "cannot read monitor command output: " + std::string(std::strerror(errno));
            }
            open = false;
            close_fd(fd);
        }
    };

    while (!child_done || stdout_open || stderr_open) {
        if (!child_done) {
            const pid_t waited = ::waitpid(pid, &status, WNOHANG);
            if (waited == pid) {
                child_done = true;
            } else if (waited < 0 && errno != EINTR) {
                if (io_error.empty()) {
                    io_error = "cannot wait for monitor command: " + std::string(std::strerror(errno));
                }
                child_done = true;
            }
        }

        // timeout_ms == 0 is an explicit opt-out.  Monitor's default and a
        // missing JSON field are kMonitorDefaultTimeoutMs instead.
        if (monitor.timeout_ms > 0 && !timed_out) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - started)
                                     .count();
            if (elapsed >= 0 && static_cast<uint64_t>(elapsed) >= monitor.timeout_ms) {
                timed_out = true;
                (void)::kill(-pid, SIGTERM);
                (void)::kill(pid, SIGTERM);
                ::usleep(50000);
                (void)::kill(-pid, SIGKILL);
                (void)::kill(pid, SIGKILL);
                stdout_open = false;
                stderr_open = false;
                close_fd(stdout_pipe[0]);
                close_fd(stderr_pipe[0]);
                if (!child_done) {
                    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    }
                    child_done = true;
                }
                break;
            }
        }

        pollfd descriptors[2];
        nfds_t count = 0;
        int stdout_index = -1;
        int stderr_index = -1;
        if (stdout_open) {
            stdout_index = static_cast<int>(count);
            descriptors[count++] = pollfd{stdout_pipe[0], POLLIN, 0};
        }
        if (stderr_open) {
            stderr_index = static_cast<int>(count);
            descriptors[count++] = pollfd{stderr_pipe[0], POLLIN, 0};
        }
        const int polled = ::poll(descriptors, count, 50);
        if (polled < 0) {
            if (errno == EINTR) continue;
            if (io_error.empty()) {
                io_error = "cannot poll monitor command output: " + std::string(std::strerror(errno));
            }
            break;
        }
        if (stdout_index >= 0 &&
            (descriptors[stdout_index].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain(stdout_pipe[0], stdout_open, stdout_capture);
        }
        if (stderr_index >= 0 &&
            (descriptors[stderr_index].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain(stderr_pipe[0], stderr_open, stderr_capture);
        }
    }

    close_fd(stdout_pipe[0]);
    close_fd(stderr_pipe[0]);
    if (!child_done) {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }

    if (timed_out) {
        result.exit_code = 124;
        result.timed_out = true;
        result.error = "monitor command timed out";
    } else if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
    } else {
        result.exit_code = -1;
        if (result.error.empty()) result.error = "monitor command did not return an exit status";
    }
    if (!io_error.empty() && result.error.empty()) result.error = io_error;
    result.stdout_truncated = stdout_capture.truncated;
    result.stderr_truncated = stderr_capture.truncated;
    result.stdout_text = stdout_capture.finish();
    result.stderr_text = stderr_capture.finish();
    return cap_result(std::move(result));
}

Result<std::vector<MonitorRunOutcome>> run_due_monitors(uint64_t now_ms, MonitorRunner runner,
                                                         EventQueue* events) {
    if (now_ms > kJsonUintMax) {
        return Result<std::vector<MonitorRunOutcome>>::failure(
            "now_ms exceeds the JSON signed 64-bit range");
    }
    SweepLock sweep_lock;
    const auto lock_ok = sweep_lock.acquire();
    if (!lock_ok.ok) return Result<std::vector<MonitorRunOutcome>>::failure(lock_ok.err);

    const auto loaded = list_monitors_with_issues();
    if (!loaded.ok) return Result<std::vector<MonitorRunOutcome>>::failure(loaded.err);
    std::vector<MonitorRunOutcome> outcomes;
    outcomes.reserve(loaded.value().monitors.size() + loaded.value().issues.size());

    for (const Monitor& monitor : loaded.value().monitors) {
        MonitorRunOutcome outcome = make_outcome(monitor);
        if (!monitor.enabled) {
            outcomes.push_back(std::move(outcome));
            continue;
        }
        if (monitor.expires_at != 0 && now_ms >= monitor.expires_at) {
            Monitor updated = monitor;
            updated.enabled = false;
            updated.next_due_at = 0;
            updated.stop_reason = "expired";
            outcome.monitor = updated;
            outcome.stopped = true;
            outcome.expired = true;
            const auto saved = save_monitor(updated);
            if (!saved.ok) outcome.error = saved.err;
            emit_notification(events, outcome);
            outcomes.push_back(std::move(outcome));
            continue;
        }
        if (!monitor.is_due(now_ms)) {
            outcomes.push_back(std::move(outcome));
            continue;
        }

        Monitor updated = monitor;
        updated.last_run_at = now_ms;
        updated.last_finished_at = 0;
        updated.last_status = "running";
        updated.last_error.clear();
        // M4: the pre-run save records execution state, not a completed run.
        updated.run_count = monitor.run_count;
        const auto running_saved = save_monitor(updated);
        if (!running_saved.ok) {
            outcome.error = running_saved.err;
            outcomes.push_back(std::move(outcome));
            continue;
        }
        outcome.monitor = updated;
        outcome.fired = true;
        emit_wake(events, updated, now_ms);

        MonitorCommandResult result;
        try {
            result = runner ? runner(monitor) : run_local_monitor_command(monitor);
        } catch (const std::exception& error) {
            result = command_error(std::string("monitor runner threw: ") + error.what());
        } catch (...) {
            result = command_error("monitor runner threw an unknown exception");
        }
        // This second bound covers injectable runners as well as the default
        // pipe drain, before any outcome/event/persistence serialization.
        result = cap_result(std::move(result));

        updated.last_finished_at = now_ms;
        updated.last_exit_code = result.exit_code;
        updated.last_stdout = result.stdout_text;
        updated.last_stderr = result.stderr_text;
        updated.last_output = result.output;
        updated.last_status = result.success() ? "success" : "failed";
        if (!result.error.empty()) {
            updated.last_error = result.error;
        } else if (result.timed_out) {
            updated.last_error = "monitor command timed out";
        } else if (result.exit_code != 0) {
            updated.last_error = "command exited with status " + std::to_string(result.exit_code);
        } else {
            updated.last_error.clear();
        }
        if (result.success()) {
            updated.consecutive_failures = 0;
        } else {
            updated.consecutive_failures = saturating_increment(monitor.consecutive_failures);
        }
        // M4: only a completed runner invocation increments the durable count.
        updated.run_count = saturating_increment(monitor.run_count);
        updated.next_due_at = monitor.kind == MonitorKind::Interval
                                  ? next_interval_due(monitor.next_due_at, monitor.interval_ms, now_ms)
                                  : 0;

        std::string stop_reason;
        if (monitor.kind == MonitorKind::OneShot) {
            stop_reason = "one-shot";
        } else if (monitor.expires_at != 0 && now_ms >= monitor.expires_at) {
            stop_reason = "expired";
        } else if (result.success() && monitor.auto_stop_on_success) {
            stop_reason = "success";
        } else if (!result.success() && monitor.failure_threshold > 0 &&
                   updated.consecutive_failures >= monitor.failure_threshold) {
            stop_reason = "failure-threshold";
        }
        if (!stop_reason.empty()) {
            updated.enabled = false;
            updated.next_due_at = 0;
            updated.stop_reason = stop_reason;
            outcome.stopped = true;
            outcome.expired = stop_reason == "expired";
        }

        outcome.monitor = updated;
        outcome.result = result;
        const auto saved = save_monitor(updated);
        if (!saved.ok) outcome.error = saved.err;
        emit_notification(events, outcome);
        outcomes.push_back(std::move(outcome));
    }

    for (const auto& issue : loaded.value().issues) {
        outcomes.push_back(make_file_issue_outcome(issue));
    }
    Result<std::vector<MonitorRunOutcome>> result =
        Result<std::vector<MonitorRunOutcome>>::success(std::move(outcomes));
    result.err = issues_summary(loaded.value().issues);
    return result;
}

}  // namespace greencode
