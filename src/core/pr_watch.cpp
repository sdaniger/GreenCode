#include "greencode/core/pr_watch.hpp"

#include "greencode/core/crypto.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <sstream>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace greencode {
namespace {

namespace fs = std::filesystem;

std::string trim_copy(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string upper_copy(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ac = static_cast<unsigned char>(a[i]);
        unsigned char bc = static_cast<unsigned char>(b[i]);
        if (ac >= 'A' && ac <= 'Z') ac = static_cast<unsigned char>(ac - 'A' + 'a');
        if (bc >= 'A' && bc <= 'Z') bc = static_cast<unsigned char>(bc - 'A' + 'a');
        if (ac != bc) return false;
    }
    return true;
}

std::string scalar_string(const Json& value) {
    if (value.is_string()) return value.as_string();
    if (value.is_int()) return std::to_string(value.as_int());
    if (value.is_double()) {
        std::ostringstream out;
        out << value.as_double();
        return out.str();
    }
    if (value.is_bool()) return value.as_bool() ? "true" : "false";
    return {};
}

std::string first_text(const Json& value, std::initializer_list<std::string_view> keys) {
    for (const std::string_view key : keys) {
        const Json& candidate = value[key];
        if (candidate.is_string() || candidate.is_int() || candidate.is_double() || candidate.is_bool()) {
            std::string out = scalar_string(candidate);
            if (!out.empty()) return out;
        }
    }
    return {};
}

// Defense in depth for direct to_json() callers: valid records always use a
// JSON integer, while an invalid out-of-range value can never wrap negative.
Json json_uint(uint64_t value) {
    if (value <= kMaxPrWatchUint64) return Json(static_cast<int64_t>(value));
    return Json(std::to_string(value));
}

bool read_u64_field(const Json& value,
                    std::string_view key,
                    uint64_t fallback,
                    uint64_t& out,
                    std::string& error) {
    if (!value.contains(key)) {
        out = fallback;
        return true;
    }
    const Json& candidate = value[key];
    // JSON integers beyond INT64_MAX are parsed as doubles by Json. Reject all
    // doubles/strings here rather than casting or silently restoring defaults.
    if (!candidate.is_int() || candidate.as_int() < 0) {
        error = std::string(key) + " must be an integer between 0 and INT64_MAX";
        return false;
    }
    out = static_cast<uint64_t>(candidate.as_int());
    return true;
}

Result<uint64_t> add_interval(uint64_t now, uint64_t interval) {
    if (now > kMaxPrWatchUint64) {
        return Result<uint64_t>::failure("timestamp exceeds INT64_MAX");
    }
    if (interval > kMaxPrWatchUint64) {
        return Result<uint64_t>::failure("interval exceeds INT64_MAX");
    }
    if (interval > kMaxPrWatchUint64 - now) {
        return Result<uint64_t>::failure("next poll timestamp exceeds INT64_MAX");
    }
    return Result<uint64_t>::success(now + interval);
}

std::optional<uint64_t> parse_numeric_id_string(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0 || value > kMaxPrWatchUint64) {
        return std::nullopt;
    }
    return value;
}

std::optional<uint64_t> numeric_comment_id(const PrWatchComment& comment) {
    return parse_numeric_id_string(comment.database_id.empty() ? comment.id : comment.database_id);
}

bool numeric_range_contains(const std::vector<PrWatchIdRange>& ranges, uint64_t id) {
    const auto it = std::lower_bound(
        ranges.begin(), ranges.end(), id,
        [](const PrWatchIdRange& range, uint64_t value) { return range.last < value; });
    return it != ranges.end() && it->first <= id && id <= it->last;
}

Result<void> insert_numeric_id(std::vector<PrWatchIdRange>& ranges, uint64_t id) {
    if (id == 0 || id > kMaxPrWatchUint64) {
        return Result<void>::failure("numeric comment ID is outside 1..INT64_MAX");
    }
    size_t index = 0;
    while (index < ranges.size() && ranges[index].last < id && ranges[index].last + 1 < id) {
        ++index;
    }

    if (index < ranges.size() && ranges[index].first <= id + 1) {
        // The loop guarantees overlap/adjacency on the right as well. Coalesce
        // every range connected by the new ID, preserving exact membership.
        uint64_t first = std::min(id, ranges[index].first);
        uint64_t last = std::max(id, ranges[index].last);
        size_t end = index + 1;
        while (end < ranges.size() && ranges[end].first <= last + 1) {
            last = std::max(last, ranges[end].last);
            ++end;
        }
        ranges[index] = PrWatchIdRange{first, last};
        ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index + 1),
                     ranges.begin() + static_cast<std::ptrdiff_t>(end));
        return Result<void>::success();
    }

    if (ranges.size() >= kMaxNumericIdRanges) {
        return Result<void>::failure("numeric ID range capacity " +
                                     std::to_string(kMaxNumericIdRanges) + " exhausted");
    }
    ranges.insert(ranges.begin() + static_cast<std::ptrdiff_t>(index), PrWatchIdRange{id, id});
    return Result<void>::success();
}

std::string validate_numeric_ranges(const std::vector<PrWatchIdRange>& ranges,
                                    const std::string& kind) {
    if (ranges.size() > kMaxNumericIdRanges) {
        return kind + " numeric ID ranges exceed the configured cap";
    }
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& range = ranges[i];
        if (range.first == 0 || range.last < range.first || range.last > kMaxPrWatchUint64) {
            return kind + " numeric ID range is empty, reversed, or exceeds INT64_MAX";
        }
        if (i > 0) {
            const auto& previous = ranges[i - 1];
            if (range.first <= previous.last) {
                return kind + " numeric ID ranges overlap or are unsorted";
            }
            if (range.first <= previous.last + 1) {
                return kind + " numeric ID ranges are adjacent instead of canonical";
            }
        }
    }
    return {};
}

std::vector<PrWatchIdRange>& numeric_ranges_for_kind(PrWatchRecord& record,
                                                     const std::string& kind) {
    return kind == "review" ? record.review_id_ranges : record.comment_id_ranges;
}

uint64_t maximum_numeric_id(const std::vector<PrWatchIdRange>& ranges) {
    return ranges.empty() ? 0 : ranges.back().last;
}

std::string legacy_kind_for_id(const PrWatchRecord& record,
                               const std::string& id,
                               uint64_t numeric,
                               bool& ambiguous) {
    std::string kind;
    for (const auto& candidate : record.last_seen.comments) {
        const auto candidate_numeric = numeric_comment_id(candidate);
        const bool raw_match = candidate.id == id ||
                               (!candidate.database_id.empty() && candidate.database_id == id);
        const bool numeric_match = candidate_numeric.has_value() && *candidate_numeric == numeric;
        if (!raw_match && !numeric_match) continue;
        const std::string candidate_kind = candidate.kind == "review" ? "review" : "comment";
        if (!kind.empty() && kind != candidate_kind) ambiguous = true;
        if (kind.empty()) kind = candidate_kind;
    }
    // The legacy field is named seen_comment_ids. With no kind evidence, treat
    // it as comment state only; numeric membership moves into that kind's range.
    return kind.empty() ? "comment" : kind;
}

Result<void> migrate_dedup_state(PrWatchRecord& record, bool has_range_state) {
    const uint64_t legacy_comment_high_water = record.comment_id_high_water;
    const uint64_t legacy_review_high_water = record.review_id_high_water;
    if (!has_range_state) {
        record.comment_id_ranges.clear();
        record.review_id_ranges.clear();
        // A high-water mark cannot reveal which lower IDs were actually seen.
        // Stop visibly for reset instead of guessing and suppressing late IDs or
        // duplicating evicted IDs.
        if (legacy_comment_high_water > 0 || legacy_review_high_water > 0) {
            record.dedup_migration_uncertain = true;
        }
        for (const auto& comment : record.last_seen.comments) {
            const auto numeric = numeric_comment_id(comment);
            if (!numeric.has_value()) continue;
            auto inserted = insert_numeric_id(numeric_ranges_for_kind(record, comment.kind), *numeric);
            if (!inserted.ok) return inserted;
        }
    }

    // Range-bearing records trust their canonical ranges rather than re-seeding
    // from last_seen on every load. If an active snapshot contains a numeric ID
    // not represented by its kind's ranges, the state is not exact: stop visibly
    // instead of suppressing a notification through snapshot fallback.
    if (has_range_state && record.active) {
        for (const auto& comment : record.last_seen.comments) {
            const auto numeric = numeric_comment_id(comment);
            if (!numeric.has_value()) continue;
            const auto& ranges = comment.kind == "review" ? record.review_id_ranges
                                                          : record.comment_id_ranges;
            if (!numeric_range_contains(ranges, *numeric)) {
                record.dedup_migration_uncertain = true;
            }
        }
    }

    // Any numeric raw-array IDs are still migrated below so additive/legacy
    // mixed records cannot bypass kind-aware membership.
    std::vector<std::string> nonnumeric_ids;
    for (const auto& id : record.seen_comment_ids) {
        const auto numeric = parse_numeric_id_string(id);
        if (!numeric.has_value()) {
            nonnumeric_ids.push_back(id);
            continue;
        }
        bool ambiguous = false;
        const std::string kind = legacy_kind_for_id(record, id, *numeric, ambiguous);
        if (ambiguous) record.dedup_migration_uncertain = true;
        auto inserted = insert_numeric_id(numeric_ranges_for_kind(record, kind), *numeric);
        if (!inserted.ok) return inserted;
        // Numeric membership now lives only in the kind-specific exact range.
        // Keeping it in the shared raw array could suppress the other kind.
    }
    record.seen_comment_ids = std::move(nonnumeric_ids);

    // Old fields remain only as compatible observability maxima.
    record.comment_id_high_water = maximum_numeric_id(record.comment_id_ranges);
    record.review_id_high_water = maximum_numeric_id(record.review_id_ranges);
    return Result<void>::success();
}

Result<uint64_t> next_revision(uint64_t current) {
    if (current == 0) return Result<uint64_t>::failure("persisted revision must be positive");
    if (current >= kMaxPrWatchUint64) {
        return Result<uint64_t>::failure("PR watch revision exceeds INT64_MAX");
    }
    return Result<uint64_t>::success(current + 1);
}

std::string make_id(const char* prefix) {
    static std::atomic<uint64_t> sequence{1};
    static const uint64_t tag = [] {
        std::random_device random;
        return (static_cast<uint64_t>(random()) << 32) ^ static_cast<uint64_t>(random());
    }();
    const uint64_t n = sequence.fetch_add(1, std::memory_order_relaxed);
    const uint64_t mixed = unix_time_ms() ^ (tag << 1) ^ (n * 0x9E3779B97F4A7C15ull);
    std::ostringstream out;
    out << prefix << '-' << std::hex << std::setw(16) << std::setfill('0') << mixed;
    return out.str();
}

bool valid_id(std::string_view id) {
    if (id.empty()) return false;
    for (const unsigned char c : id) {
        if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

bool valid_repository(std::string_view repository) {
    const size_t slash = repository.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repository.size() ||
        repository.find('/', slash + 1) != std::string_view::npos) {
        return false;
    }
    for (const unsigned char c : repository) {
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/')) return false;
    }
    return true;
}

bool parse_positive_number(std::string_view text, int& out) {
    if (text.empty()) return false;
    int value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value <= 0) return false;
    out = value;
    return true;
}

std::string validate_record(const PrWatchRecord& record) {
    if (!valid_id(record.id)) return "invalid or empty PR watch id";
    if (!valid_repository(record.repository)) return "repository must have the form owner/repo";
    if (record.pr_number <= 0) return "PR number must be positive";
    if (record.project_path.empty()) return "project_path is required";
    if (trim_copy(record.thread_id).empty()) return "thread_id is required";
    const std::pair<uint64_t, const char*> bounded_fields[] = {
        {record.revision, "revision"},
        {record.interval_ms, "interval_ms"},
        {record.created_at, "created_at"},
        {record.next_poll_at, "next_poll_at"},
        {record.last_polled_at, "last_polled_at"},
        {record.last_successful_poll_at, "last_successful_poll_at"},
        {record.consecutive_errors, "consecutive_errors"},
        {record.max_consecutive_errors, "max_consecutive_errors"},
        {record.comment_id_high_water, "comment_id_high_water"},
        {record.review_id_high_water, "review_id_high_water"},
    };
    for (const auto& [value, name] : bounded_fields) {
        if (value > kMaxPrWatchUint64) {
            return std::string(name) + " exceeds INT64_MAX";
        }
    }
    if (record.interval_ms == 0) return "interval_ms must be positive";
    const std::string comment_ranges = validate_numeric_ranges(record.comment_id_ranges, "comment");
    if (!comment_ranges.empty()) return comment_ranges;
    const std::string review_ranges = validate_numeric_ranges(record.review_id_ranges, "review");
    if (!review_ranges.empty()) return review_ranges;
    if (record.seen_comment_ids.size() > kMaxSeenCommentIds) {
        return "seen_comment_ids exceeds the configured cap";
    }
    if (record.dedup_overflow && record.active) {
        return "active watch has comment dedup overflow; explicit reset is required";
    }
    if (!record.dedup_overflow && !record.dedup_overflow_id.empty()) {
        return "dedup_overflow_id is set without dedup_overflow";
    }
    if (record.dedup_migration_uncertain && record.active && !record.stop_reason.empty()) {
        return "active legacy dedup migration record must not have another stop reason";
    }
    if (!record.dedup_migration_uncertain &&
        record.stop_reason == "comment_dedup_migration_required") {
        return "comment_dedup_migration_required is set without migration uncertainty";
    }
    if (record.has_last_seen) {
        if (record.last_seen.state != "OPEN" && record.last_seen.state != "CLOSED" &&
            record.last_seen.state != "MERGED") {
            return "has_last_seen is true but last_seen.state is missing/unknown";
        }
        if (record.last_seen.fetched_at > kMaxPrWatchUint64) {
            return "last_seen.fetched_at exceeds INT64_MAX";
        }
    }
    if (record.desktop_pending_events.size() > kMaxDesktopPendingEvents) {
        return "desktop_pending_events exceeds the configured cap";
    }
    for (const auto& event : record.desktop_pending_events) {
        if (event.watch_id != record.id || event.repository != record.repository ||
            event.pr_number != record.pr_number || event.project_path != record.project_path ||
            event.thread_id != record.thread_id) {
            return "desktop pending event routing does not match its PR watch record; "
                   "drain and acknowledge pending events before changing routing";
        }
        if (event.created_at > kMaxPrWatchUint64) {
            return "desktop pending event created_at exceeds INT64_MAX";
        }
    }
    return {};
}

std::string system_error(int error_number) {
    return std::string(std::strerror(error_number));
}

Result<void> ensure_private_directory(const fs::path& directory) {
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        return Result<void>::failure("cannot create directory " + directory.string() + ": " + ec.message());
    }
    struct stat status {};
    if (::lstat(directory.c_str(), &status) != 0) {
        return Result<void>::failure("cannot stat directory " + directory.string() + ": " +
                                     system_error(errno));
    }
    if (!S_ISDIR(status.st_mode)) {
        return Result<void>::failure("refusing non-directory or symlink path " + directory.string());
    }
    if (::chmod(directory.c_str(), 0700) != 0) {
        return Result<void>::failure("cannot chmod directory " + directory.string() + " to 0700: " +
                                     system_error(errno));
    }
    if (::lstat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode) ||
        (status.st_mode & 0777) != 0700) {
        return Result<void>::failure("cannot verify private directory " + directory.string());
    }
    return Result<void>::success();
}

void cleanup_stale_temps(const fs::path& directory) {
    // Cooperating writers hold the same lock. The age check also avoids
    // deleting a live temp left by a non-cooperating writer.
    const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24);
    std::error_code ec;
    fs::directory_iterator it(directory, ec);
    const fs::directory_iterator end;
    while (!ec && it != end) {
        const fs::path path = it->path();
        it.increment(ec);
        if (path.filename().string().find(".tmp-") == std::string::npos) continue;
        const auto status = fs::symlink_status(path, ec);
        if (ec || !fs::is_regular_file(status)) {
            ec.clear();
            continue;
        }
        const auto modified = fs::last_write_time(path, ec);
        if (ec) {
            ec.clear();
            continue;
        }
        if (modified < cutoff) {
            fs::remove(path, ec);
            if (ec) ec.clear();  // stale cleanup is best-effort
        }
    }
}

Result<void> write_json_atomic(const fs::path& path, const Json& value) {
    auto directory_ready = ensure_private_directory(path.parent_path());
    if (!directory_ready.ok) return directory_ready;
    cleanup_stale_temps(path.parent_path());
    const std::string payload = value.dump(2) + "\n";

    std::string pattern = path.string() + ".tmp-XXXXXX";
    std::vector<char> temporary_name(pattern.begin(), pattern.end());
    temporary_name.push_back('\0');
    int fd = ::mkstemp(temporary_name.data());  // mode 0600 from birth
    if (fd < 0) {
        return Result<void>::failure("cannot create temporary file for " + path.string() + ": " +
                                     system_error(errno));
    }
    const fs::path temporary(temporary_name.data());
    auto fail = [&](const std::string& message, int error_number) {
        std::string full_message = message;
        if (error_number != 0) full_message += ": " + system_error(error_number);
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        if (::unlink(temporary.c_str()) != 0 && errno != ENOENT) {
            full_message += "; temporary cleanup failed: " + system_error(errno);
        }
        return Result<void>::failure(full_message);
    };

    if (::fchmod(fd, 0600) != 0) return fail("cannot chmod temporary file " + temporary.string(), errno);
    size_t offset = 0;
    while (offset < payload.size()) {
        const ssize_t written = ::write(fd, payload.data() + offset, payload.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            return fail("cannot write temporary file " + temporary.string(),
                        written < 0 ? errno : EIO);
        }
        offset += static_cast<size_t>(written);
    }
    if (::fsync(fd) != 0) return fail("cannot fsync temporary file " + temporary.string(), errno);
    if (::close(fd) != 0) {
        const int close_error = errno;
        fd = -1;  // do not retry close: the descriptor state is unspecified
        return fail("cannot close temporary file " + temporary.string(), close_error);
    }
    fd = -1;
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        return fail("cannot rename " + temporary.string() + " to " + path.string(), errno);
    }
    return Result<void>::success();
}

Result<void> write_pr_watch_unlocked(const PrWatchRecord& record) {
    if (record.revision == 0) return Result<void>::failure("persisted revision must be positive");
    const std::string validation = validate_record(record);
    if (!validation.empty()) return Result<void>::failure(validation);
    return write_json_atomic(pr_watches_dir() / (record.id + ".json"), record.to_json());
}

bool terminal_state(const std::string& state, std::string& terminal);

Result<void> check_dedup_reset_guard(const PrWatchRecord& current, const PrWatchRecord& updated) {
    const bool clears_migration = current.dedup_migration_uncertain &&
                                  !updated.dedup_migration_uncertain;
    const bool clears_overflow = current.dedup_overflow && !updated.dedup_overflow;
    if (!clears_migration && !clears_overflow) return Result<void>::success();
    const bool complete_reset = updated.seen_comment_ids.empty() &&
                                updated.comment_id_ranges.empty() && updated.review_id_ranges.empty() &&
                                updated.comment_id_high_water == 0 && updated.review_id_high_water == 0 &&
                                updated.dedup_overflow_id.empty() && !updated.has_last_seen &&
                                updated.last_seen.state.empty() && updated.last_error.empty() &&
                                updated.consecutive_errors == 0 && updated.last_polled_at == 0 &&
                                updated.last_successful_poll_at == 0 && updated.stop_reason.empty();
    if (!complete_reset) {
        return Result<void>::failure(
            "partial dedup reset is forbidden; use reset_pr_watch_dedup or remove and recreate");
    }
    return Result<void>::success();
}

Result<void> check_terminal_guard(const PrWatchRecord& current, const PrWatchRecord& updated) {
    std::string terminal;
    const bool terminal_snapshot = current.has_last_seen && terminal_state(current.last_seen.state, terminal);
    const bool terminal_stop = current.stop_reason == "merged" || current.stop_reason == "closed";
    if (!terminal_snapshot && !terminal_stop) return Result<void>::success();
    if (updated.active || updated.stop_reason != current.stop_reason ||
        updated.has_last_seen != current.has_last_seen ||
        updated.last_seen.state != current.last_seen.state) {
        return Result<void>::failure("terminal PR watch is immutable; remove and recreate it explicitly");
    }
    return Result<void>::success();
}

// Public CAS/mutation callers may change ordinary fields only while preserving
// the desktop journal byte-for-byte. Poll appends and the dedicated ack API use
// the locked internal write path instead, so stale clients cannot erase wakes.
Result<void> check_desktop_pending_guard(const PrWatchRecord& current,
                                         const PrWatchRecord& updated) {
    if (current.desktop_pending_events.size() != updated.desktop_pending_events.size()) {
        return Result<void>::failure(
            "desktop_pending_events is append/ack owned; preserve it or use ack_pr_watch_desktop_events");
    }
    for (size_t i = 0; i < current.desktop_pending_events.size(); ++i) {
        if (current.desktop_pending_events[i].to_json() != updated.desktop_pending_events[i].to_json()) {
            return Result<void>::failure(
                "desktop_pending_events is append/ack owned; preserve it or use ack_pr_watch_desktop_events");
        }
    }
    return Result<void>::success();
}

Result<void> check_desktop_routing_guard(const PrWatchRecord& current,
                                         const PrWatchRecord& updated) {
    if (current.desktop_pending_events.empty()) return Result<void>::success();
    if (current.repository != updated.repository || current.pr_number != updated.pr_number ||
        current.project_path != updated.project_path || current.thread_id != updated.thread_id) {
        return Result<void>::failure(
            "drain and acknowledge desktop pending events before changing PR watch routing");
    }
    return Result<void>::success();
}

thread_local int t_pr_watch_lock_depth = 0;

class PrWatchLock {
public:
    PrWatchLock() = default;
    PrWatchLock(const PrWatchLock&) = delete;
    PrWatchLock& operator=(const PrWatchLock&) = delete;
    ~PrWatchLock() { release(); }

    void release() noexcept {
        if (fd_ < 0) return;
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
        fd_ = -1;
        --t_pr_watch_lock_depth;
    }

    // wait=false is used only by run-due. Same-thread reentry is rejected:
    // sharing the outer lock would let nested mutations and poll saves reuse a
    // revision and overwrite one another. Other threads/processes use flock.
    Result<bool> acquire(bool wait) {
        if (t_pr_watch_lock_depth > 0) {
            return Result<bool>::failure(
                "reentrant PR-watch store acquisition is not allowed; do not call "
                "PR-watch store APIs from runner or mutation callbacks");
        }
        const fs::path directory = pr_watches_dir();
        auto ready = ensure_private_directory(directory);
        if (!ready.ok) return Result<bool>::failure(ready.err);

        int fd = -1;
        do {
            fd = ::open((directory / ".sweep.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            return Result<bool>::failure("cannot open PR watch lockfile: " + system_error(errno));
        }
        if (::fchmod(fd, 0600) != 0) {
            const int error_number = errno;
            ::close(fd);
            return Result<bool>::failure("cannot chmod PR watch lockfile: " + system_error(error_number));
        }

        int lock_result = -1;
        do {
            lock_result = ::flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB));
        } while (lock_result != 0 && errno == EINTR);
        if (lock_result != 0) {
            const int error_number = errno;
            ::close(fd);
            if (!wait && (error_number == EWOULDBLOCK || error_number == EAGAIN)) {
                return Result<bool>::success(false);
            }
            return Result<bool>::failure("cannot lock PR watch lockfile: " + system_error(error_number));
        }
        cleanup_stale_temps(directory);  // now exclusive with cooperating writers
        fd_ = fd;
        ++t_pr_watch_lock_depth;
        return Result<bool>::success(true);
    }

private:
    int fd_ = -1;
};

enum class ReadStatus { Success, TransientIo, Corrupt };

struct TimespecStamp {
    int64_t seconds = 0;
    int64_t nanoseconds = 0;
    bool operator==(const TimespecStamp&) const = default;
};

struct FileStamp {
    dev_t device = 0;
    ino_t inode = 0;
    mode_t mode = 0;
    off_t size = 0;
    TimespecStamp mtime;
    TimespecStamp ctime;
    bool operator==(const FileStamp&) const = default;
};

FileStamp file_stamp_from_stat(const struct stat& status) {
    FileStamp out;
    out.device = status.st_dev;
    out.inode = status.st_ino;
    out.mode = status.st_mode;
    out.size = status.st_size;
#if defined(__APPLE__)
    out.mtime = {static_cast<int64_t>(status.st_mtimespec.tv_sec),
                 static_cast<int64_t>(status.st_mtimespec.tv_nsec)};
    out.ctime = {static_cast<int64_t>(status.st_ctimespec.tv_sec),
                 static_cast<int64_t>(status.st_ctimespec.tv_nsec)};
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__) || defined(__sun)
    out.mtime = {static_cast<int64_t>(status.st_mtim.tv_sec),
                 static_cast<int64_t>(status.st_mtim.tv_nsec)};
    out.ctime = {static_cast<int64_t>(status.st_ctim.tv_sec),
                 static_cast<int64_t>(status.st_ctim.tv_nsec)};
#else
    out.mtime = {static_cast<int64_t>(status.st_mtime), 0};
    out.ctime = {static_cast<int64_t>(status.st_ctime), 0};
#endif
    return out;
}

PrWatchFileError report_bad_file_in_place(const fs::path& path,
                                          const std::string& reason,
                                          const std::string& validated_bytes) {
    PrWatchFileError out;
    out.path = path.string();
    out.error = reason + "; original left untouched; manual fix/removal required";

    // Evidence is only a COPY of bytes independently validated as corrupt. The
    // original pathname is never renamed, removed, or otherwise modified.
    // O_EXCL/mkstemp creates non-clobbering mode-0600 destinations directly,
    // so there is no destination-rename or original-identity TOCTOU window.
    const fs::path quarantine = pr_watches_dir() / "quarantine";
    auto ready = ensure_private_directory(quarantine);
    if (!ready.ok) {
        out.error += "; evidence copy failed: " + ready.err;
        return out;
    }

    const fs::path base = quarantine / (path.filename().string() + ".evidence");
    auto identical_evidence = [&](const fs::path& candidate) {
        int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        int evidence_fd = -1;
        do {
            evidence_fd = ::open(candidate.c_str(), flags);
        } while (evidence_fd < 0 && errno == EINTR);
        if (evidence_fd < 0) return false;

        struct stat before {};
        if (::fstat(evidence_fd, &before) != 0 || !S_ISREG(before.st_mode) ||
            (before.st_mode & 0777) != 0600 || before.st_size < 0 ||
            static_cast<size_t>(before.st_size) != validated_bytes.size()) {
            ::close(evidence_fd);
            return false;
        }
        const FileStamp before_stamp = file_stamp_from_stat(before);
        std::string existing;
        existing.reserve(validated_bytes.size());
        char buffer[4096];
        while (true) {
            const ssize_t count = ::read(evidence_fd, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                ::close(evidence_fd);
                return false;
            }
            if (count == 0) break;
            if (existing.size() + static_cast<size_t>(count) > validated_bytes.size()) {
                ::close(evidence_fd);
                return false;
            }
            existing.append(buffer, static_cast<size_t>(count));
        }
        struct stat after {};
        if (::fstat(evidence_fd, &after) != 0) {
            ::close(evidence_fd);
            return false;
        }
        const FileStamp after_stamp = file_stamp_from_stat(after);
        if (::close(evidence_fd) != 0) return false;
        struct stat path_status {};
        if (::stat(candidate.c_str(), &path_status) != 0 ||
            !(file_stamp_from_stat(path_status) == after_stamp) ||
            !(before_stamp == after_stamp)) {
            return false;
        }
        return existing == validated_bytes;
    };

    fs::path evidence;
    int fd = -1;
    do {
        fd = ::open(base.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd >= 0) {
        evidence = base;
    } else {
        const int open_error = errno;
        if (open_error == EEXIST && identical_evidence(base)) {
            // Repeated reports of identical corruption reuse the existing copy
            // rather than growing the quarantine directory without bound.
            out.evidence_path = base.string();
            return out;
        }
        if (open_error != EEXIST) {
            out.error += "; evidence copy failed: " + system_error(open_error);
            return out;
        }
        // Different existing evidence is preserved. Use a fresh unique name
        // rather than clobbering it or the original record.
        std::string pattern = (quarantine / (path.filename().string() + ".evidence-XXXXXX")).string();
        std::vector<char> evidence_name(pattern.begin(), pattern.end());
        evidence_name.push_back('\0');
        fd = ::mkstemp(evidence_name.data());
        if (fd < 0) {
            out.error += "; evidence copy failed: " + system_error(errno);
            return out;
        }
        evidence = fs::path(evidence_name.data());
    }
    auto fail = [&](const std::string& message, int error_number) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        out.error += "; evidence copy failed: " + message;
        if (error_number != 0) out.error += ": " + system_error(error_number);
        if (::unlink(evidence.c_str()) != 0 && errno != ENOENT) {
            out.error += "; evidence cleanup failed: " + system_error(errno);
        }
        return out;
    };

    if (::fchmod(fd, 0600) != 0) return fail("cannot chmod evidence", errno);
    size_t offset = 0;
    while (offset < validated_bytes.size()) {
        const ssize_t written = ::write(fd, validated_bytes.data() + offset,
                                       validated_bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return fail("cannot write evidence", written < 0 ? errno : EIO);
        offset += static_cast<size_t>(written);
    }
    if (::fsync(fd) != 0) return fail("cannot fsync evidence", errno);
    if (::close(fd) != 0) {
        const int close_error = errno;
        fd = -1;  // do not retry close: descriptor state is unspecified
        return fail("cannot close evidence", close_error);
    }
    fd = -1;
    out.evidence_path = evidence.string();
    return out;
}

struct ReadBytesResult {
    ReadStatus status = ReadStatus::TransientIo;
    std::string bytes;
    FileStamp stamp;
    std::string error;
};

struct RecordReadResult {
    ReadStatus status = ReadStatus::TransientIo;
    PrWatchRecord record;
    std::string error;
    std::string validated_bytes;  // populated only for confirmed corruption
};

RecordReadResult record_read_error(ReadStatus status, std::string error) {
    RecordReadResult out;
    out.status = status;
    out.error = std::move(error);
    return out;
}

ReadBytesResult read_file_bytes(const fs::path& path) {
    constexpr size_t kMaxRecordBytes = 16 * 1024 * 1024;
    int fd = -1;
    auto transient = [&](const std::string& message, int error_number) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        ReadBytesResult out;
        out.error = message;
        if (error_number != 0) out.error += ": " + system_error(error_number);
        return out;
    };

    do {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return transient("cannot open " + path.string(), errno);

    struct stat before {};
    if (::fstat(fd, &before) != 0) return transient("cannot stat " + path.string(), errno);
    if (!S_ISREG(before.st_mode) && !S_ISDIR(before.st_mode)) {
        return transient("record is not a regular file; left in place for retry: " + path.string(), 0);
    }
    // Without reading the bytes we cannot independently prove identical
    // corruption, so oversize files are retryable in-place errors, never move candidates.
    if (S_ISREG(before.st_mode) && before.st_size > static_cast<off_t>(kMaxRecordBytes)) {
        return transient("record exceeds 16 MiB; left in place for inspection: " + path.string(), 0);
    }

    std::string contents;
    char buffer[4096];
    while (true) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return transient("cannot read " + path.string(), errno);
        if (count == 0) break;
        if (contents.size() + static_cast<size_t>(count) > kMaxRecordBytes) {
            return transient("record changed or exceeds 16 MiB while reading " + path.string(), 0);
        }
        contents.append(buffer, static_cast<size_t>(count));
    }

    struct stat after {};
    if (::fstat(fd, &after) != 0) return transient("cannot stat " + path.string(), errno);
    if (::close(fd) != 0) {
        const int close_error = errno;
        fd = -1;  // do not retry close: descriptor state is unspecified
        return transient("cannot close " + path.string(), close_error);
    }
    fd = -1;

    // fstat detects in-place writes; stat(path) also detects atomic replacement
    // of the directory entry while the old inode was being read.
    struct stat path_after {};
    if (::stat(path.c_str(), &path_after) != 0) {
        return transient("cannot re-stat " + path.string(), errno);
    }
    const FileStamp before_stamp = file_stamp_from_stat(before);
    const FileStamp after_stamp = file_stamp_from_stat(after);
    const FileStamp path_stamp = file_stamp_from_stat(path_after);
    if (!(before_stamp == after_stamp) || !(after_stamp == path_stamp)) {
        return transient("record changed while reading " + path.string() +
                             "; full device/inode/size/mtime/ctime comparison failed",
                         0);
    }

    ReadBytesResult out;
    out.status = ReadStatus::Success;
    out.bytes = std::move(contents);
    out.stamp = path_stamp;
    return out;
}

RecordReadResult classify_record_bytes(const fs::path& path, const ReadBytesResult& input) {
    RecordReadResult out;
    std::string parse_error;
    auto parsed = Json::parse(input.bytes, &parse_error);
    if (!parsed.has_value()) {
        out.status = ReadStatus::Corrupt;
        out.error = "cannot parse " + path.string() + ": " + parse_error;
        return out;
    }
    if (!parsed->is_object()) {
        out.status = ReadStatus::Corrupt;
        out.error = "expected a JSON object in " + path.string();
        return out;
    }
    auto record = PrWatchRecord::from_json(*parsed);
    if (!record.ok) {
        out.status = ReadStatus::Corrupt;
        out.error = record.err;
        return out;
    }
    const std::string validation = validate_record(record.value());
    if (!validation.empty()) {
        out.status = ReadStatus::Corrupt;
        out.error = validation;
        return out;
    }
    if (path.filename() != fs::path(record.value().id + ".json")) {
        out.status = ReadStatus::Corrupt;
        out.error = "PR watch id does not match filename in " + path.string();
        return out;
    }
    out.status = ReadStatus::Success;
    out.record = std::move(record.value());
    return out;
}

RecordReadResult read_record_file(const fs::path& path) {
    // Every accepted or reported record is independently read twice. This
    // exceeds the minimum second-read requirement for in-place corruption
    // reporting/evidence and also prevents a torn but parseable first read from
    // being accepted on file systems with coarse timestamp resolution.
    auto first = read_file_bytes(path);
    if (first.status != ReadStatus::Success) {
        return record_read_error(ReadStatus::TransientIo, first.error);
    }
    auto first_class = classify_record_bytes(path, first);

    auto second = read_file_bytes(path);
    if (second.status != ReadStatus::Success) {
        return record_read_error(ReadStatus::TransientIo,
                                 "cannot confirm record with a second stable read: " + second.error);
    }
    if (first.bytes != second.bytes || !(first.stamp == second.stamp)) {
        return record_read_error(
            ReadStatus::TransientIo,
            "record bytes or full stat signature changed between reads; left in place for retry: " +
                path.string());
    }

    auto second_class = classify_record_bytes(path, second);
    if (first_class.status != second_class.status) {
        return record_read_error(
            ReadStatus::TransientIo,
            "validation changed between byte-identical reads; left in place for retry: " + path.string());
    }
    if (second_class.status == ReadStatus::Corrupt) {
        second_class.error = "corruption confirmed by two byte-identical full-stat-stable reads: " +
                             second_class.error;
        second_class.validated_bytes = std::move(second.bytes);
    }
    return second_class;
}

Result<std::optional<std::string>> match_id_prefix(const std::string& id_or_prefix,
                                                   const std::vector<std::string>& ids) {
    if (id_or_prefix.empty()) return Result<std::optional<std::string>>::failure("PR watch id is empty");
    for (const auto& id : ids) {
        if (id == id_or_prefix) return Result<std::optional<std::string>>::success(id);
    }
    std::optional<std::string> match;
    for (const auto& id : ids) {
        if (id.rfind(id_or_prefix, 0) != 0) continue;
        if (match.has_value()) {
            return Result<std::optional<std::string>>::failure("ambiguous PR watch id prefix '" +
                                                               id_or_prefix + "'");
        }
        match = id;
    }
    return Result<std::optional<std::string>>::success(std::move(match));
}

git::CommandRunner effective_runner(const git::CommandRunner& runner) {
    if (runner) return runner;
    return [](const fs::path& cwd, const std::vector<std::string>& args, int timeout_sec) {
        return git::run_command(cwd, args, timeout_sec);
    };
}

std::string check_key(const PrWatchCheck& check) {
    if (!check.id.empty()) return "id:" + check.id;
    return "name:" + lower_copy(check.name);
}

const PrWatchCheck* find_check(const PrWatchSnapshot& snapshot, const std::string& key) {
    for (const auto& check : snapshot.checks) {
        if (check_key(check) == key) return &check;
    }
    return nullptr;
}

bool contains_string(const std::vector<std::string>& values, const std::string& wanted) {
    return std::find(values.begin(), values.end(), wanted) != values.end();
}

std::string fallback_comment_id(const PrWatchComment& comment) {
    // FNV-1a, used only when gh omits an ID. This is stable across processes,
    // unlike std::hash, and avoids treating the same comment as new each poll.
    const std::string source = comment.kind + '\n' + comment.created_at + '\n' + comment.author + '\n' +
                               comment.url + '\n' + comment.body;
    uint64_t hash = 14695981039346656037ull;
    for (const unsigned char c : source) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    std::ostringstream out;
    out << "fnv-" << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

PrWatchCheck parse_check(const Json& value) {
    PrWatchCheck check;
    check.id = first_text(value, {"id", "nodeId", "node_id", "databaseId"});
    check.name = first_text(value, {"name", "context", "workflowName"});
    check.status = first_text(value, {"status", "state"});
    check.conclusion = first_text(value, {"conclusion", "state"});
    check.url = first_text(value, {"detailsUrl", "details_url", "targetUrl", "url", "html_url"});
    return check;
}

PrWatchComment parse_comment(const Json& value, const std::string& kind) {
    PrWatchComment comment;
    comment.kind = kind;
    comment.id = first_text(value, {"id", "nodeId", "node_id", "databaseId"});
    comment.database_id = first_text(value, {"databaseId", "database_id"});
    const Json& author = value["author"].is_object() ? value["author"] : value["user"];
    comment.author = first_text(author, {"login", "name", "email"});
    comment.body = first_text(value, {"body", "bodyText", "body_text"});
    if (comment.body.empty() && kind == "review") comment.body = first_text(value, {"state"});
    comment.url = first_text(value, {"url", "htmlUrl", "html_url"});
    comment.created_at = first_text(value, {"createdAt", "submittedAt", "created_at", "submitted_at"});
    if (comment.id.empty()) comment.id = fallback_comment_id(comment);
    return comment;
}

void append_comments(const Json& value, const std::string& kind, PrWatchSnapshot& snapshot) {
    std::set<std::string> existing;
    for (const auto& comment : snapshot.comments) existing.insert(comment.id);
    for (const auto& item : value.as_array()) {
        if (!item.is_object()) continue;
        PrWatchComment comment = parse_comment(item, kind);
        if (existing.insert(comment.id).second) snapshot.comments.push_back(std::move(comment));
    }
}

Result<PrWatchSnapshot> fetch_snapshot_at(const PrWatchRecord& record,
                                          const git::CommandRunner& runner,
                                          uint64_t fetched_at) {
    if (fetched_at > kMaxPrWatchUint64) {
        return Result<PrWatchSnapshot>::failure("fetch timestamp exceeds INT64_MAX");
    }
    if (!valid_repository(record.repository) || record.pr_number <= 0) {
        return Result<PrWatchSnapshot>::failure("invalid PR watch repository or number");
    }
    const std::string number = std::to_string(record.pr_number);
    const std::vector<std::string> args = {
        "gh", "pr", "view", number,
        "--repo", record.repository,
        "--json", "number,state,title,url,headRefOid,mergeable,mergeStateStatus,updatedAt,statusCheckRollup,comments,reviews",
    };
    // --repo makes the command independent of the checkout. Prefer the linked
    // project as cwd, but let a temporarily missing project not mask PR state.
    fs::path command_cwd = record.project_path;
    std::error_code cwd_error;
    if (!command_cwd.empty() && !fs::is_directory(command_cwd, cwd_error)) command_cwd.clear();
    auto completed = effective_runner(runner)(command_cwd, args, kPrWatchCommandTimeoutSec);
    if (completed.exit_code != 0) {
        std::string detail = trim_copy(completed.stderr_str);
        if (detail.empty()) detail = trim_copy(completed.stdout_str);
        if (detail.size() > 2000) detail = detail.substr(0, 2000) + "...";
        std::string error = "gh pr view failed for " + record.repository + "#" + number +
                            " (exit " + std::to_string(completed.exit_code) + ")";
        if (!detail.empty()) error += ": " + detail;
        return Result<PrWatchSnapshot>::failure(std::move(error));
    }

    std::string parse_error;
    auto root = Json::parse(completed.stdout_str, &parse_error);
    if (!root.has_value() || !root->is_object()) {
        return Result<PrWatchSnapshot>::failure("invalid gh pr view JSON for " + record.repository + "#" +
                                                number + ": " + parse_error);
    }
    if (root->contains("number") && (*root)["number"].is_number() &&
        (*root)["number"].as_int(-1) != record.pr_number) {
        return Result<PrWatchSnapshot>::failure("gh returned a different PR number than requested");
    }

    PrWatchSnapshot snapshot;
    snapshot.state = upper_copy(first_text(*root, {"state"}));
    if (snapshot.state != "OPEN" && snapshot.state != "CLOSED" && snapshot.state != "MERGED") {
        return Result<PrWatchSnapshot>::failure("gh pr view returned missing/unknown state '" +
                                                snapshot.state + "'");
    }
    snapshot.title = first_text(*root, {"title"});
    snapshot.url = first_text(*root, {"url", "html_url"});
    snapshot.head_oid = first_text(*root, {"headRefOid", "head_oid"});
    snapshot.mergeable = first_text(*root, {"mergeable"});
    snapshot.merge_state_status = first_text(*root, {"mergeStateStatus", "merge_state_status"});
    snapshot.updated_at = first_text(*root, {"updatedAt", "updated_at"});
    snapshot.fetched_at = fetched_at;
    for (const auto& item : (*root)["statusCheckRollup"].as_array()) {
        if (item.is_object()) snapshot.checks.push_back(parse_check(item));
    }
    append_comments((*root)["comments"], "comment", snapshot);
    append_comments((*root)["reviews"], "review", snapshot);
    return Result<PrWatchSnapshot>::success(std::move(snapshot));
}

PrWatchEvent make_event(const PrWatchRecord& record,
                        const PrWatchSnapshot& snapshot,
                        PrWatchEventKind kind,
                        uint64_t now,
                        std::string message) {
    PrWatchEvent event;
    event.kind = kind;
    event.watch_id = record.id;
    event.repository = record.repository;
    event.pr_number = record.pr_number;
    event.project_path = record.project_path;
    event.thread_id = record.thread_id;
    event.message = std::move(message);
    event.created_at = now;
    event.details["state"] = snapshot.state;
    event.details["title"] = snapshot.title;
    event.details["url"] = snapshot.url;
    event.details["head_oid"] = snapshot.head_oid;
    return event;
}

void mark_auto_stopped(PrWatchEvent& event) {
    event.auto_stopped = true;
    event.details["auto_stopped"] = true;
    event.message += " Watch stopped.";
}

std::string one_line(std::string_view text, size_t limit = 240) {
    std::string out = trim_copy(text);
    for (char& c : out) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    if (out.size() > limit) out = out.substr(0, limit) + "...";
    return out;
}

std::string check_label(const PrWatchCheck& check) {
    std::string label = check.name.empty() ? (check.id.empty() ? "unnamed check" : check.id) : check.name;
    const std::string conclusion = check.conclusion.empty() ? check.status : check.conclusion;
    if (!conclusion.empty()) label += " (" + conclusion + ")";
    return label;
}

std::string pr_label(const PrWatchRecord& record) {
    return record.repository + "#" + std::to_string(record.pr_number);
}

bool terminal_state(const std::string& state, std::string& terminal) {
    if (state == "MERGED") {
        terminal = "merged";
        return true;
    }
    if (state == "CLOSED") {
        terminal = "closed";
        return true;
    }
    return false;
}

void commit_poll_update(const PrWatchRecord& previous,
                        PrWatchRecord& updated,
                        std::vector<PrWatchEvent>& events,
                        bool desktop_pending,
                        uint64_t now,
                        bool success_ok,
                        const std::string& success_error,
                        const std::string& failure_prefix,
                        PrWatchPollOutcome& outcome) {
    if (desktop_pending && !events.empty()) {
        const size_t pending = previous.desktop_pending_events.size();
        if (pending > kMaxDesktopPendingEvents ||
            events.size() > kMaxDesktopPendingEvents - pending) {
            // Backpressure without advancing snapshot/dedup state or dropping
            // prior journal entries. The next successful poll re-detects the
            // same events after acknowledgement frees space. Most importantly,
            // a full journal must not leave next_poll_at unchanged and hammer
            // gh once per scheduler tick (including for merged/closed PRs).
            const std::string cap_message =
                "desktop pending event cap " + std::to_string(kMaxDesktopPendingEvents) +
                " reached; prior events were preserved and poll state was deferred";
            PrWatchRecord backoff = previous;
            backoff.last_polled_at = now;
            backoff.last_error = cap_message;
            if (backoff.consecutive_errors < kMaxPrWatchUint64) ++backoff.consecutive_errors;

            const uint64_t base = std::max<uint64_t>(previous.interval_ms, 1000);
            const uint64_t maximum = std::max<uint64_t>(base, 30000);
            uint64_t delay = base;
            for (uint64_t i = 1; i < backoff.consecutive_errors && i <= 5 && delay < maximum; ++i) {
                if (delay > maximum / 2) {
                    delay = maximum;
                    break;
                }
                delay *= 2;
            }

            bool scheduling_failed = false;
            std::string scheduling_error;
            if (backoff.max_consecutive_errors > 0 &&
                backoff.consecutive_errors >= backoff.max_consecutive_errors) {
                backoff.active = false;
                backoff.next_poll_at = 0;
                backoff.stop_reason = "consecutive_poll_errors";
            } else {
                auto next_poll = add_interval(now, delay);
                if (!next_poll.ok) {
                    scheduling_failed = true;
                    scheduling_error = next_poll.err;
                } else {
                    backoff.next_poll_at = next_poll.value();
                    backoff.stop_reason.clear();
                }
            }

            outcome.ok = false;
            outcome.error = success_error.empty() ? cap_message
                                                  : success_error + "; " + cap_message;
            outcome.events.clear();
            if (scheduling_failed) {
                outcome.error += "; " + scheduling_error;
                outcome.record = previous;
                return;
            }
            auto revised = next_revision(previous.revision);
            if (!revised.ok) {
                outcome.error += "; " + revised.err;
                outcome.record = previous;
                return;
            }
            backoff.revision = revised.value();
            auto saved = write_pr_watch_unlocked(backoff);
            if (!saved.ok) {
                outcome.error += "; additionally could not save cap backoff: " + saved.err;
                outcome.record = previous;
                return;
            }
            outcome.record = std::move(backoff);
            return;
        }
        updated.desktop_pending_events.insert(updated.desktop_pending_events.end(),
                                              events.begin(), events.end());
    }

    auto saved = write_pr_watch_unlocked(updated);
    if (!saved.ok) {
        outcome.ok = false;
        outcome.error = failure_prefix + saved.err;
        outcome.record = previous;
        // Events from an unsaved generation must never be mirrored as though
        // they were journaled. Snapshot/dedup remains at `previous`, so a later
        // poll can detect and persist them again.
        outcome.events.clear();
        return;
    }
    outcome.ok = success_ok;
    outcome.error = success_error;
    outcome.record = std::move(updated);
    outcome.events = std::move(events);
}

PrWatchPollOutcome poll_one(const PrWatchRecord& record,
                            uint64_t now,
                            const git::CommandRunner& runner,
                            bool desktop_pending) {
    PrWatchPollOutcome outcome;
    outcome.watch_id = record.id;
    if (record.dedup_migration_uncertain) {
        const std::string message =
            "dedup migration state is ambiguous (legacy high-water or inconsistent ranges); "
            "watch stopped before polling. Call reset_pr_watch_dedup for a fresh baseline "
            "or remove and recreate the watch";
        PrWatchRecord updated = record;
        updated.active = false;
        updated.stop_reason = "comment_dedup_migration_required";
        updated.next_poll_at = 0;
        updated.last_error = message;
        auto revised = next_revision(record.revision);
        if (!revised.ok) {
            outcome.error = message + "; " + revised.err;
            outcome.record = record;
            return outcome;
        }
        updated.revision = revised.value();
        PrWatchSnapshot empty;
        const PrWatchSnapshot& snapshot = record.has_last_seen ? record.last_seen : empty;
        PrWatchEvent event = make_event(updated, snapshot, PrWatchEventKind::PollError, now, message);
        event.details["policy"] = "legacy_highwater_reset_required";
        event.details["error"] = message;
        mark_auto_stopped(event);
        std::vector<PrWatchEvent> events;
        events.push_back(std::move(event));
        commit_poll_update(record, updated, events, desktop_pending, now, false, message,
                           message + "; could not persist migration stop: ", outcome);
        return outcome;
    }

    auto fetched = fetch_snapshot_at(record, runner, now);
    if (!fetched.ok) {
        PrWatchRecord updated = record;
        updated.last_polled_at = now;
        updated.last_error = fetched.err;
        updated.stop_reason.clear();
        if (updated.consecutive_errors < kMaxPrWatchUint64) ++updated.consecutive_errors;
        auto next_poll = add_interval(now, updated.interval_ms);
        if (!next_poll.ok) {
            outcome.error = fetched.err + "; " + next_poll.err;
            outcome.record = record;
            return outcome;
        }
        updated.next_poll_at = next_poll.value();

        std::vector<PrWatchEvent> events;
        if (updated.max_consecutive_errors > 0 &&
            updated.consecutive_errors >= updated.max_consecutive_errors) {
            updated.active = false;
            updated.next_poll_at = 0;
            updated.stop_reason = "consecutive_poll_errors";
            PrWatchSnapshot empty;
            PrWatchEvent event = make_event(
                updated, empty, PrWatchEventKind::PollError, now,
                "PR watch " + updated.id + " reached " + std::to_string(updated.consecutive_errors) +
                    " consecutive poll errors while watching " + pr_label(updated) + ": " + one_line(fetched.err, 500));
            event.details["error"] = fetched.err;
            event.details["consecutive_errors"] = json_uint(updated.consecutive_errors);
            mark_auto_stopped(event);
            events.push_back(std::move(event));
        }

        auto revised = next_revision(record.revision);
        if (!revised.ok) {
            outcome.error = fetched.err + "; " + revised.err;
            outcome.record = record;
            return outcome;
        }
        updated.revision = revised.value();
        commit_poll_update(record, updated, events, desktop_pending, now, false, fetched.err,
                           fetched.err + "; additionally could not save watch state: ", outcome);
        return outcome;
    }

    const PrWatchSnapshot& current = fetched.value();
    const bool had_previous = record.has_last_seen;
    const PrWatchSnapshot& previous = record.last_seen;
    const bool new_head = had_previous && !previous.head_oid.empty() && !current.head_oid.empty() &&
                          previous.head_oid != current.head_oid;
    PrWatchRecord updated = record;
    updated.last_polled_at = now;
    updated.last_successful_poll_at = now;
    updated.last_error.clear();
    updated.consecutive_errors = 0;

    std::vector<PrWatchCheck> failed_checks;
    std::vector<PrWatchCheck> newly_failed_checks;
    for (const auto& check : current.checks) {
        if (!pr_watch_check_failed(check)) continue;
        failed_checks.push_back(check);
        const PrWatchCheck* old = had_previous ? find_check(previous, check_key(check)) : nullptr;
        const bool changed = old != nullptr &&
                             (lower_copy(old->conclusion) != lower_copy(check.conclusion) ||
                              lower_copy(old->status) != lower_copy(check.status));
        if (!had_previous || new_head || old == nullptr || !pr_watch_check_failed(*old) || changed) {
            newly_failed_checks.push_back(check);
        }
    }

    const bool conflict = pr_watch_snapshot_has_conflict(current);
    const bool was_conflict = had_previous && pr_watch_snapshot_has_conflict(previous);
    std::string terminal;
    const bool is_terminal = terminal_state(current.state, terminal);
    const bool stop_checks = updated.stop_on_checks_failed && !failed_checks.empty();
    const bool stop_conflict = updated.stop_on_merge_conflicts && conflict;

    std::vector<PrWatchEvent> events;
    if (!newly_failed_checks.empty() || stop_checks) {
        const auto& reported = newly_failed_checks.empty() ? failed_checks : newly_failed_checks;
        std::string names;
        Json checks = Json::array();
        for (const auto& check : reported) {
            if (!names.empty()) names += ", ";
            names += check_label(check);
            checks.push_back(check.to_json());
        }
        PrWatchEvent event = make_event(updated, current, PrWatchEventKind::ChecksFailed, now,
                                        "PR " + pr_label(updated) + " has " +
                                            std::to_string(reported.size()) + " failed check(s): " + names);
        event.details["checks"] = std::move(checks);
        if (stop_checks && !is_terminal) mark_auto_stopped(event);
        events.push_back(std::move(event));
    }

    std::vector<std::string> seen = record.seen_comment_ids;
    auto comment_ranges = record.comment_id_ranges;
    auto review_ranges = record.review_id_ranges;
    const PrWatchComment* overflow_comment = nullptr;
    std::string overflow_reason;
    uint64_t overflow_capacity = 0;
    bool overflow_numeric = false;
    auto in_previous = [&](const PrWatchComment& comment) {
        if (!had_previous) return false;
        for (const auto& candidate : previous.comments) {
            if (candidate.kind == comment.kind && candidate.id == comment.id) return true;
        }
        return false;
    };

    for (const auto& comment : current.comments) {
        const auto numeric = numeric_comment_id(comment);
        bool is_new = false;
        if (numeric.has_value()) {
            auto& ranges = comment.kind == "review" ? review_ranges : comment_ranges;
            // Range membership is exact and kind-specific. Insertion is done for
            // the whole batch as we iterate, so duplicate numeric identities in
            // one response coalesce while late lower IDs still notify exactly once.
            const bool known = numeric_range_contains(ranges, *numeric);
            is_new = had_previous && !known;
            auto inserted = insert_numeric_id(ranges, *numeric);
            if (!inserted.ok && !is_terminal) {
                overflow_comment = &comment;
                overflow_reason = inserted.err;
                overflow_capacity = static_cast<uint64_t>(kMaxNumericIdRanges);
                overflow_numeric = true;
                break;
            }
            // A terminal watch stops after this poll, so a range-cap failure must
            // not suppress its terminal event or grow persisted state beyond cap.
        } else {
            const bool known = contains_string(seen, comment.id) || in_previous(comment);
            is_new = had_previous && !known;
            if (!contains_string(seen, comment.id)) {
                if (seen.size() >= kMaxSeenCommentIds) {
                    if (!is_terminal) {
                        overflow_comment = &comment;
                        overflow_reason = "nonnumeric raw ID capacity " +
                                          std::to_string(kMaxSeenCommentIds) + " exhausted";
                        overflow_capacity = static_cast<uint64_t>(kMaxSeenCommentIds);
                        break;
                    }
                    // A terminal watch is about to stop anyway. Never grow the
                    // set beyond its bound, but allow the terminal event through.
                } else {
                    seen.push_back(comment.id);
                }
            }
        }
        if (is_new) {
            const std::string author = comment.author.empty() ? "unknown author" : comment.author;
            const std::string noun = comment.kind == "review" ? "review" : "comment";
            std::string message = "New " + noun + " on PR " + pr_label(updated) + " by " + author;
            const std::string body = one_line(comment.body);
            if (!body.empty()) message += ": " + body;
            PrWatchEvent event = make_event(updated, current, PrWatchEventKind::NewComment, now, std::move(message));
            event.details["comment"] = comment.to_json();
            events.push_back(std::move(event));
        }
    }

    if (overflow_comment != nullptr) {
        // Preserve the previous snapshot and complete dedup history. Stopping is
        // explicit and operational; silently evicting or guessing membership
        // could duplicate or suppress notifications.
        const std::string message = overflow_reason + " for " +
                                    (overflow_numeric ? "numeric" : "nonnumeric") + " ID '" +
                                    overflow_comment->id +
                                    "'; watch stopped without evicting history";
        updated.active = false;
        updated.stop_reason = "comment_dedup_overflow";
        updated.next_poll_at = 0;
        updated.last_error = message;
        updated.dedup_overflow = true;
        updated.dedup_overflow_id = overflow_comment->id;
        auto revised = next_revision(record.revision);
        if (!revised.ok) {
            outcome.error = "could not persist comment dedup overflow: " + revised.err;
            outcome.record = record;
            return outcome;
        }
        updated.revision = revised.value();
        PrWatchEvent event = make_event(updated, current, PrWatchEventKind::PollError, now, message);
        event.details["comment"] = overflow_comment->to_json();
        event.details["capacity"] = json_uint(overflow_capacity);
        event.details["numeric_id"] = overflow_numeric;
        event.details["reason"] = overflow_reason;
        event.details["policy"] = "stop_without_eviction";
        mark_auto_stopped(event);
        events.push_back(std::move(event));
        // Operational CLI/scheduler failure, not a PR detection. Notifications
        // created earlier in this batch accompany the saved overflow transition.
        commit_poll_update(record, updated, events, desktop_pending, now, false, message,
                           "could not persist comment dedup overflow: ", outcome);
        return outcome;
    }

    if (conflict && (!had_previous || !was_conflict || new_head || stop_conflict)) {
        PrWatchEvent event = make_event(updated, current, PrWatchEventKind::MergeConflict, now,
                                        "PR " + pr_label(updated) + " has merge conflicts (mergeable=" +
                                            (current.mergeable.empty() ? "unknown" : current.mergeable) +
                                            ", mergeStateStatus=" +
                                            (current.merge_state_status.empty() ? "unknown" : current.merge_state_status) +
                                            ")");
        event.details["mergeable"] = current.mergeable;
        event.details["merge_state_status"] = current.merge_state_status;
        if (stop_conflict && !is_terminal) mark_auto_stopped(event);
        events.push_back(std::move(event));
    }

    if (is_terminal) {
        const PrWatchEventKind kind = terminal == "merged" ? PrWatchEventKind::Merged : PrWatchEventKind::Closed;
        PrWatchEvent event = make_event(updated, current, kind, now,
                                        "PR " + pr_label(updated) + " was " + terminal +
                                            (current.title.empty() ? "" : ": " + one_line(current.title, 160)));
        mark_auto_stopped(event);
        events.push_back(std::move(event));
    }

    if (is_terminal) {
        updated.active = false;
        updated.stop_reason = terminal;
        updated.next_poll_at = 0;
    } else if (stop_checks) {
        updated.active = false;
        updated.stop_reason = "checks_failed";
        updated.next_poll_at = 0;
    } else if (stop_conflict) {
        updated.active = false;
        updated.stop_reason = "merge_conflicts";
        updated.next_poll_at = 0;
    } else {
        auto next_poll = add_interval(now, updated.interval_ms);
        if (!next_poll.ok) {
            outcome.error = "could not schedule PR watch " + record.id + ": " + next_poll.err;
            outcome.record = record;
            return outcome;
        }
        updated.stop_reason.clear();
        updated.next_poll_at = next_poll.value();
    }
    updated.has_last_seen = true;
    updated.last_seen = current;
    updated.comment_id_ranges = std::move(comment_ranges);
    updated.review_id_ranges = std::move(review_ranges);
    updated.comment_id_high_water = maximum_numeric_id(updated.comment_id_ranges);
    updated.review_id_high_water = maximum_numeric_id(updated.review_id_ranges);
    updated.seen_comment_ids = std::move(seen);

    auto revised = next_revision(record.revision);
    if (!revised.ok) {
        outcome.error = "could not revise PR watch " + record.id + ": " + revised.err;
        outcome.record = record;
        return outcome;
    }
    updated.revision = revised.value();
    commit_poll_update(record, updated, events, desktop_pending, now, true, "",
                       "could not save PR watch " + record.id + ": ", outcome);
    return outcome;
}

void mirror_event(EventQueue* queue, const PrWatchEvent& source) {
    if (queue == nullptr) return;
    Event event;
    event.kind = Event::Kind::Notify;
    event.text = source.message;
    event.id = source.thread_id;
    event.name = std::string("pr_watch.") + pr_watch_event_kind_to_str(source.kind);
    event.input = source.to_json();
    event.is_error = source.kind == PrWatchEventKind::ChecksFailed ||
                     source.kind == PrWatchEventKind::MergeConflict ||
                     source.kind == PrWatchEventKind::PollError;
    queue->push(std::move(event));
}

Result<PrWatchListResult> list_pr_watches_unlocked() {
    PrWatchListResult out;
    const fs::path directory = pr_watches_dir();
    std::error_code ec;
    const bool exists = fs::exists(directory, ec);
    if (ec) {
        return Result<PrWatchListResult>::failure("cannot inspect " + directory.string() + ": " +
                                                  ec.message());
    }
    if (!exists) return Result<PrWatchListResult>::success(std::move(out));
    cleanup_stale_temps(directory);

    auto skip_file = [&](const fs::path& path, const std::string& reason,
                         const std::string& validated_bytes) {
        out.file_errors.push_back(report_bad_file_in_place(path, reason, validated_bytes));
    };
    auto retry_file = [&](const fs::path& path, const std::string& reason) {
        PrWatchFileError error;
        error.path = path.string();
        error.error = reason;
        error.transient = true;
        out.file_errors.push_back(std::move(error));
    };
    fs::directory_iterator it(directory, ec);
    const fs::directory_iterator end;
    if (ec) {
        return Result<PrWatchListResult>::failure("cannot list " + directory.string() + ": " +
                                                  ec.message());
    }
    while (it != end) {
        const fs::path path = it->path();
        it.increment(ec);
        if (ec) {
            return Result<PrWatchListResult>::failure("cannot list " + directory.string() + ": " +
                                                      ec.message());
        }
        if (path.extension() != ".json") continue;
        auto read = read_record_file(path);
        if (read.status == ReadStatus::TransientIo) {
            retry_file(path, read.error);
            continue;
        }
        if (read.status == ReadStatus::Corrupt) {
            skip_file(path, "invalid PR watch record " + path.string() + ": " + read.error,
                      read.validated_bytes);
            continue;
        }
        out.records.push_back(std::move(read.record));
    }
    std::sort(out.records.begin(), out.records.end(), [](const PrWatchRecord& a, const PrWatchRecord& b) {
        if (a.active != b.active) return a.active > b.active;
        if (a.active && a.next_poll_at != b.next_poll_at) return a.next_poll_at < b.next_poll_at;
        if (a.created_at != b.created_at) return a.created_at > b.created_at;
        return a.id < b.id;
    });
    return Result<PrWatchListResult>::success(std::move(out));
}

}  // namespace

Json PrWatchCheck::to_json() const {
    Json out = Json::object();
    out["id"] = id;
    out["name"] = name;
    out["status"] = status;
    out["conclusion"] = conclusion;
    out["url"] = url;
    return out;
}

PrWatchCheck PrWatchCheck::from_json(const Json& j) {
    PrWatchCheck out;
    out.id = j.get_str("id");
    out.name = j.get_str("name");
    out.status = j.get_str("status");
    out.conclusion = j.get_str("conclusion");
    out.url = j.get_str("url");
    return out;
}

Json PrWatchComment::to_json() const {
    Json out = Json::object();
    out["id"] = id;
    out["database_id"] = database_id;
    out["kind"] = kind;
    out["author"] = author;
    out["body"] = body;
    out["url"] = url;
    out["created_at"] = created_at;
    return out;
}

PrWatchComment PrWatchComment::from_json(const Json& j) {
    PrWatchComment out;
    out.id = j.get_str("id");
    out.database_id = j.get_str("database_id");
    out.kind = j.get_str("kind", "comment");
    out.author = j.get_str("author");
    out.body = j.get_str("body");
    out.url = j.get_str("url");
    out.created_at = j.get_str("created_at");
    return out;
}

Json PrWatchSnapshot::to_json() const {
    Json out = Json::object();
    out["state"] = state;
    out["title"] = title;
    out["url"] = url;
    out["head_oid"] = head_oid;
    out["mergeable"] = mergeable;
    out["merge_state_status"] = merge_state_status;
    out["updated_at"] = updated_at;
    out["fetched_at"] = json_uint(fetched_at);
    Json checks_json = Json::array();
    for (const auto& check : checks) checks_json.push_back(check.to_json());
    out["checks"] = std::move(checks_json);
    Json comments_json = Json::array();
    for (const auto& comment : comments) comments_json.push_back(comment.to_json());
    out["comments"] = std::move(comments_json);
    return out;
}

Result<PrWatchSnapshot> PrWatchSnapshot::from_json(const Json& j) {
    if (!j.is_object()) return Result<PrWatchSnapshot>::failure("PR watch snapshot must be an object");
    PrWatchSnapshot out;
    out.state = j.get_str("state");
    out.title = j.get_str("title");
    out.url = j.get_str("url");
    out.head_oid = j.get_str("head_oid");
    out.mergeable = j.get_str("mergeable");
    out.merge_state_status = j.get_str("merge_state_status");
    out.updated_at = j.get_str("updated_at");
    std::string error;
    if (!read_u64_field(j, "fetched_at", 0, out.fetched_at, error)) {
        return Result<PrWatchSnapshot>::failure(error);
    }
    for (const auto& check : j["checks"].as_array()) {
        if (check.is_object()) out.checks.push_back(PrWatchCheck::from_json(check));
    }
    for (const auto& comment : j["comments"].as_array()) {
        if (comment.is_object()) out.comments.push_back(PrWatchComment::from_json(comment));
    }
    return Result<PrWatchSnapshot>::success(std::move(out));
}

Json PrWatchIdRange::to_json() const {
    Json out = Json::object();
    out["first"] = json_uint(first);
    out["last"] = json_uint(last);
    return out;
}

Result<PrWatchIdRange> PrWatchIdRange::from_json(const Json& j) {
    if (!j.is_object()) return Result<PrWatchIdRange>::failure("numeric ID range must be an object");
    PrWatchIdRange out;
    std::string error;
    if (!read_u64_field(j, "first", 0, out.first, error) ||
        !read_u64_field(j, "last", 0, out.last, error)) {
        return Result<PrWatchIdRange>::failure(error);
    }
    if (out.first == 0 || out.last < out.first || out.last > kMaxPrWatchUint64) {
        return Result<PrWatchIdRange>::failure(
            "numeric ID range must be within 1..INT64_MAX and have first <= last");
    }
    return Result<PrWatchIdRange>::success(out);
}

Json PrWatchRecord::to_json() const {
    Json out = Json::object();
    out["version"] = 1;
    out["id"] = id;
    out["revision"] = json_uint(revision);
    out["repository"] = repository;
    out["pr_number"] = pr_number;
    out["project_path"] = project_path.string();
    out["thread_id"] = thread_id;
    out["interval_ms"] = json_uint(interval_ms);
    out["created_at"] = json_uint(created_at);
    out["next_poll_at"] = json_uint(next_poll_at);
    out["last_polled_at"] = json_uint(last_polled_at);
    out["last_successful_poll_at"] = json_uint(last_successful_poll_at);
    out["active"] = active;
    out["stop_reason"] = stop_reason;
    out["last_error"] = last_error;
    out["consecutive_errors"] = json_uint(consecutive_errors);
    out["stop_on_checks_failed"] = stop_on_checks_failed;
    out["stop_on_merge_conflicts"] = stop_on_merge_conflicts;
    out["max_consecutive_errors"] = json_uint(max_consecutive_errors);
    out["has_last_seen"] = has_last_seen;
    out["last_seen"] = has_last_seen ? last_seen.to_json() : Json(nullptr);
    Json comment_ranges = Json::array();
    for (const auto& range : comment_id_ranges) comment_ranges.push_back(range.to_json());
    out["comment_id_ranges"] = std::move(comment_ranges);
    Json review_ranges = Json::array();
    for (const auto& range : review_id_ranges) review_ranges.push_back(range.to_json());
    out["review_id_ranges"] = std::move(review_ranges);
    out["comment_id_high_water"] = json_uint(comment_id_high_water);
    out["review_id_high_water"] = json_uint(review_id_high_water);
    out["dedup_migration_uncertain"] = dedup_migration_uncertain;
    out["dedup_overflow"] = dedup_overflow;
    out["dedup_overflow_id"] = dedup_overflow_id;
    Json seen = Json::array();
    for (const auto& comment_id : seen_comment_ids) seen.push_back(comment_id);
    out["seen_comment_ids"] = std::move(seen);
    if (!desktop_pending_events.empty()) {
        Json pending = Json::array();
        for (const auto& event : desktop_pending_events) pending.push_back(event.to_json());
        out["desktop_pending_events"] = std::move(pending);
    }
    return out;
}

Result<PrWatchRecord> PrWatchRecord::from_json(const Json& j) {
    if (!j.is_object()) return Result<PrWatchRecord>::failure("PR watch record must be an object");
    if (!j.contains("version") || !j["version"].is_int() || j["version"].as_int() != 1) {
        return Result<PrWatchRecord>::failure("unsupported or missing PR watch record version (expected 1)");
    }

    PrWatchRecord out;
    out.id = j.get_str("id");
    out.repository = j.get_str("repository");
    const Json& number = j["pr_number"];
    if (!number.is_int() || number.as_int() <= 0 ||
        number.as_int() > static_cast<int64_t>(std::numeric_limits<int>::max())) {
        return Result<PrWatchRecord>::failure("pr_number must be a positive 32-bit integer");
    }
    out.pr_number = static_cast<int>(number.as_int());
    out.project_path = j.get_str("project_path");
    out.thread_id = j.get_str("thread_id");

    std::string error;
    if (!read_u64_field(j, "revision", 1, out.revision, error)) {
        return Result<PrWatchRecord>::failure(error);
    }
    if (out.revision == 0) {
        return Result<PrWatchRecord>::failure("persisted revision must be positive");
    }
    if (!read_u64_field(j, "interval_ms", kDefaultPrWatchIntervalMs, out.interval_ms, error) ||
        !read_u64_field(j, "created_at", 0, out.created_at, error) ||
        !read_u64_field(j, "next_poll_at", 0, out.next_poll_at, error) ||
        !read_u64_field(j, "last_polled_at", 0, out.last_polled_at, error) ||
        !read_u64_field(j, "last_successful_poll_at", 0, out.last_successful_poll_at, error) ||
        !read_u64_field(j, "consecutive_errors", 0, out.consecutive_errors, error) ||
        !read_u64_field(j, "max_consecutive_errors", kDefaultPrWatchMaxConsecutiveErrors,
                        out.max_consecutive_errors, error) ||
        !read_u64_field(j, "comment_id_high_water", 0, out.comment_id_high_water, error) ||
        !read_u64_field(j, "review_id_high_water", 0, out.review_id_high_water, error)) {
        return Result<PrWatchRecord>::failure(error);
    }
    out.active = j.get_bool("active", true);
    out.stop_reason = j.get_str("stop_reason");
    out.last_error = j.get_str("last_error");
    out.stop_on_checks_failed = j.get_bool("stop_on_checks_failed", false);
    out.stop_on_merge_conflicts = j.get_bool("stop_on_merge_conflicts", false);
    out.has_last_seen = j.get_bool("has_last_seen", j["last_seen"].is_object());
    if (j["last_seen"].is_object()) {
        auto snapshot = PrWatchSnapshot::from_json(j["last_seen"]);
        if (!snapshot.ok) return Result<PrWatchRecord>::failure("invalid last_seen: " + snapshot.err);
        out.last_seen = std::move(snapshot.value());
    } else if (out.has_last_seen) {
        return Result<PrWatchRecord>::failure("has_last_seen is true but last_seen is not an object");
    }
    if (j.contains("seen_comment_ids") && !j["seen_comment_ids"].is_array()) {
        return Result<PrWatchRecord>::failure("seen_comment_ids must be an array");
    }
    for (const auto& id : j["seen_comment_ids"].as_array()) {
        std::string value = scalar_string(id);
        if (!value.empty()) out.seen_comment_ids.push_back(std::move(value));
    }
    const bool has_comment_ranges = j.contains("comment_id_ranges");
    const bool has_review_ranges = j.contains("review_id_ranges");
    if (has_comment_ranges != has_review_ranges) {
        return Result<PrWatchRecord>::failure(
            "comment_id_ranges and review_id_ranges must be persisted together");
    }
    const bool has_range_state = has_comment_ranges && has_review_ranges;
    if (has_range_state) {
        auto read_ranges = [&](const char* key, std::vector<PrWatchIdRange>& destination) {
            if (!j[key].is_array()) {
                error = std::string(key) + " must be an array";
                return false;
            }
            for (const auto& value : j[key].as_array()) {
                auto range = PrWatchIdRange::from_json(value);
                if (!range.ok) {
                    error = range.err;
                    return false;
                }
                destination.push_back(range.value());
            }
            return true;
        };
        if (!read_ranges("comment_id_ranges", out.comment_id_ranges) ||
            !read_ranges("review_id_ranges", out.review_id_ranges)) {
            return Result<PrWatchRecord>::failure(error);
        }
    }
    out.dedup_migration_uncertain = j.get_bool("dedup_migration_uncertain", false);
    out.dedup_overflow = j.get_bool("dedup_overflow", false);
    out.dedup_overflow_id = j.get_str("dedup_overflow_id");
    if (j.contains("desktop_pending_events")) {
        if (!j["desktop_pending_events"].is_array()) {
            return Result<PrWatchRecord>::failure("desktop_pending_events must be an array");
        }
        for (const auto& value : j["desktop_pending_events"].as_array()) {
            auto event = PrWatchEvent::from_json(value);
            if (!event.ok) {
                return Result<PrWatchRecord>::failure("invalid desktop pending event: " + event.err);
            }
            out.desktop_pending_events.push_back(std::move(event.value()));
        }
    }
    auto migrated = migrate_dedup_state(out, has_range_state);
    if (!migrated.ok) return Result<PrWatchRecord>::failure(migrated.err);
    const std::string validation = validate_record(out);
    if (!validation.empty()) return Result<PrWatchRecord>::failure(validation);
    return Result<PrWatchRecord>::success(std::move(out));
}

const char* pr_watch_event_kind_to_str(PrWatchEventKind kind) noexcept {
    switch (kind) {
        case PrWatchEventKind::ChecksFailed: return "checks_failed";
        case PrWatchEventKind::NewComment: return "new_comment";
        case PrWatchEventKind::MergeConflict: return "merge_conflict";
        case PrWatchEventKind::Merged: return "merged";
        case PrWatchEventKind::Closed: return "closed";
        case PrWatchEventKind::PollError: return "poll_error";
    }
    return "poll_error";
}

bool pr_watch_check_failed(const PrWatchCheck& check) noexcept {
    static constexpr std::string_view kFailedConclusions[] = {
        "failure", "failed", "timed_out", "action_required", "startup_failure", "error", "cancelled",
    };
    for (const std::string_view conclusion : kFailedConclusions) {
        if (iequals(check.conclusion, conclusion)) return true;
    }
    return iequals(check.status, "failure") || iequals(check.status, "failed") ||
           iequals(check.status, "error");
}

bool pr_watch_snapshot_has_conflict(const PrWatchSnapshot& snapshot) noexcept {
    return iequals(snapshot.mergeable, "CONFLICTING") ||
           iequals(snapshot.merge_state_status, "DIRTY") ||
           iequals(snapshot.merge_state_status, "CONFLICTING");
}

Json PrWatchEvent::to_json() const {
    Json out = Json::object();
    out["kind"] = pr_watch_event_kind_to_str(kind);
    out["watch_id"] = watch_id;
    out["repository"] = repository;
    out["pr_number"] = pr_number;
    out["project_path"] = project_path.string();
    out["thread_id"] = thread_id;
    out["message"] = message;
    out["created_at"] = json_uint(created_at);
    out["auto_stopped"] = auto_stopped;
    out["details"] = details;
    return out;
}

Result<PrWatchEvent> PrWatchEvent::from_json(const Json& j) {
    if (!j.is_object()) return Result<PrWatchEvent>::failure("PR watch event must be an object");
    const std::string kind_value = j.get_str("kind");
    PrWatchEventKind parsed_kind;
    if (kind_value == "checks_failed") parsed_kind = PrWatchEventKind::ChecksFailed;
    else if (kind_value == "new_comment") parsed_kind = PrWatchEventKind::NewComment;
    else if (kind_value == "merge_conflict") parsed_kind = PrWatchEventKind::MergeConflict;
    else if (kind_value == "merged") parsed_kind = PrWatchEventKind::Merged;
    else if (kind_value == "closed") parsed_kind = PrWatchEventKind::Closed;
    else if (kind_value == "poll_error") parsed_kind = PrWatchEventKind::PollError;
    else return Result<PrWatchEvent>::failure("unknown PR watch event kind '" + kind_value + "'");
    if (!j["watch_id"].is_string() || !j["repository"].is_string() ||
        !j["project_path"].is_string() || !j["thread_id"].is_string() ||
        !j["message"].is_string() || !j["pr_number"].is_int() ||
        j["pr_number"].as_int() <= 0 ||
        j["pr_number"].as_int() > static_cast<int64_t>(std::numeric_limits<int>::max()) ||
        (j.contains("details") && !j["details"].is_object()) ||
        (j.contains("auto_stopped") && !j["auto_stopped"].is_bool())) {
        return Result<PrWatchEvent>::failure("invalid PR watch event field types");
    }
    PrWatchEvent out;
    out.kind = parsed_kind;
    out.watch_id = j["watch_id"].as_string();
    out.repository = j["repository"].as_string();
    out.pr_number = static_cast<int>(j["pr_number"].as_int());
    out.project_path = j["project_path"].as_string();
    out.thread_id = j["thread_id"].as_string();
    out.message = j["message"].as_string();
    out.auto_stopped = j.get_bool("auto_stopped", false);
    out.details = j.contains("details") ? j["details"] : Json::object();
    std::string error;
    if (!read_u64_field(j, "created_at", 0, out.created_at, error)) {
        return Result<PrWatchEvent>::failure(error);
    }
    if (out.watch_id.empty() || out.repository.empty() || out.thread_id.empty()) {
        return Result<PrWatchEvent>::failure("PR watch event routing IDs must not be empty");
    }
    return Result<PrWatchEvent>::success(std::move(out));
}

std::string pr_watch_event_key(const PrWatchEvent& event) {
    const std::string canonical = std::string("greencode-pr-watch-desktop-v1\n") +
                                  "pr_watch." + pr_watch_event_kind_to_str(event.kind) + "\n" +
                                  event.thread_id + "\n" + event.message + "\n" +
                                  event.to_json().dump();
    return crypto::sha256_hex(canonical);
}

Json PrWatchPollOutcome::to_json() const {
    Json out = Json::object();
    out["watch_id"] = watch_id;
    out["ok"] = ok;
    out["error"] = error;
    out["record"] = record.to_json();
    Json event_json = Json::array();
    for (const auto& event : events) event_json.push_back(event.to_json());
    out["events"] = std::move(event_json);
    return out;
}

Json PrWatchFileError::to_json() const {
    Json out = Json::object();
    out["path"] = path;
    out["error"] = error;
    out["quarantine_path"] = quarantine_path;  // deprecated; empty for library errors
    out["quarantined"] = !quarantine_path.empty();
    out["evidence_path"] = evidence_path;
    out["evidence_copied"] = !evidence_path.empty();
    out["transient"] = transient;
    return out;
}

Json PrWatchListResult::to_json() const {
    Json out = Json::object();
    Json records_json = Json::array();
    for (const auto& record : records) records_json.push_back(record.to_json());
    out["watches"] = std::move(records_json);
    Json errors_json = Json::array();
    for (const auto& error : file_errors) errors_json.push_back(error.to_json());
    out["file_errors"] = std::move(errors_json);
    out["watch_count"] = json_uint(static_cast<uint64_t>(records.size()));
    out["file_error_count"] = json_uint(static_cast<uint64_t>(file_errors.size()));
    return out;
}

Json PrWatchSweepResult::to_json() const {
    Json out = Json::object();
    Json outcome_json = Json::array();
    for (const auto& outcome : outcomes) outcome_json.push_back(outcome.to_json());
    out["outcomes"] = std::move(outcome_json);
    out["polled"] = json_uint(static_cast<uint64_t>(outcomes.size()));
    Json event_json = Json::array();
    for (const auto& event : events) event_json.push_back(event.to_json());
    out["events"] = std::move(event_json);
    out["event_count"] = json_uint(static_cast<uint64_t>(events.size()));
    Json errors_json = Json::array();
    for (const auto& error : file_errors) errors_json.push_back(error.to_json());
    out["file_errors"] = std::move(errors_json);
    out["lock_acquired"] = lock_acquired;
    out["skipped"] = skipped;
    out["skip_reason"] = skip_reason;
    if (!desktop_records.empty()) {
        Json records = Json::array();
        for (const auto& record : desktop_records) records.push_back(record.to_json());
        out["desktop_records"] = std::move(records);
    }
    return out;
}

fs::path pr_watches_dir() {
    return home_dir() / "pr-watches";
}

Result<PrTarget> parse_pr_target(std::string_view text) {
    const std::string value = trim_copy(text);
    if (value.empty()) return Result<PrTarget>::failure("PR target is empty");
    std::string repository;
    std::string number;
    static constexpr std::string_view kGithubPrefix = "https://github.com/";
    if (lower_copy(value).rfind(kGithubPrefix, 0) == 0) {
        std::string rest = value.substr(kGithubPrefix.size());
        const size_t suffix = rest.find_first_of("?#");
        if (suffix != std::string::npos) rest = rest.substr(0, suffix);
        const size_t pull = lower_copy(rest).find("/pull/");
        if (pull == std::string::npos) {
            return Result<PrTarget>::failure("GitHub PR URL must have the form https://github.com/owner/repo/pull/123");
        }
        repository = rest.substr(0, pull);
        number = rest.substr(pull + 6);
        if (!number.empty() && number.back() == '/') number.pop_back();
    } else {
        const size_t hash = value.rfind('#');
        if (hash == std::string::npos) {
            return Result<PrTarget>::failure("PR target must be owner/repo#123 or a GitHub /pull/ URL");
        }
        repository = value.substr(0, hash);
        number = value.substr(hash + 1);
    }
    if (!valid_repository(repository)) {
        return Result<PrTarget>::failure("invalid repository '" + repository + "' (expected owner/repo)");
    }
    PrTarget out;
    out.repository = std::move(repository);
    if (!parse_positive_number(number, out.pr_number)) {
        return Result<PrTarget>::failure("invalid PR number '" + number + "'");
    }
    return Result<PrTarget>::success(std::move(out));
}

Result<PrWatchRecord> add_pr_watch(const PrWatchCreateOptions& options) {
    return add_pr_watch(options, unix_time_ms());
}

Result<PrWatchRecord> add_pr_watch(const PrWatchCreateOptions& options, uint64_t now_ms) {
    PrWatchRecord record;
    record.id = make_id("prw");
    record.repository = options.repository;
    record.pr_number = options.pr_number;
    record.project_path = options.project_path;
    record.thread_id = options.thread_id;
    record.interval_ms = options.interval_ms;
    record.stop_on_checks_failed = options.stop_on_checks_failed;
    record.stop_on_merge_conflicts = options.stop_on_merge_conflicts;
    record.max_consecutive_errors = options.max_consecutive_errors;
    record.created_at = now_ms;
    auto next_poll = add_interval(record.created_at, record.interval_ms);
    if (!next_poll.ok) return Result<PrWatchRecord>::failure(next_poll.err);
    record.next_poll_at = next_poll.value();
    const std::string validation = validate_record(record);
    if (!validation.empty()) return Result<PrWatchRecord>::failure(validation);
    auto saved = save_pr_watch(record);
    if (!saved.ok) return Result<PrWatchRecord>::failure(saved.err);
    record.revision = 1;
    return Result<PrWatchRecord>::success(std::move(record));
}

Result<void> save_pr_watch(const PrWatchRecord& record) {
    const std::string validation = validate_record(record);
    if (!validation.empty()) return Result<void>::failure(validation);
    PrWatchLock lock;
    auto acquired = lock.acquire(true);
    if (!acquired.ok) return Result<void>::failure(acquired.err);

    const fs::path path = pr_watches_dir() / (record.id + ".json");
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) return Result<void>::failure("cannot inspect PR watch " + record.id + ": " + ec.message());
    if (!exists) {
        if (record.revision != 0) {
            return Result<void>::failure("cannot recreate missing PR watch " + record.id +
                                         " with nonzero revision; use add_pr_watch");
        }
        if (!record.desktop_pending_events.empty()) {
            return Result<void>::failure(
                "desktop_pending_events is append/ack owned; a new watch cannot seed pending events");
        }
        PrWatchRecord created = record;
        created.revision = 1;
        return write_pr_watch_unlocked(created);
    }

    auto current_read = read_record_file(path);
    if (current_read.status != ReadStatus::Success) {
        return Result<void>::failure("cannot CAS PR watch " + record.id + ": " + current_read.error);
    }
    const PrWatchRecord& current = current_read.record;
    if (current.id != record.id) {
        return Result<void>::failure("PR watch ID changed during CAS for " + record.id);
    }
    if (record.revision == 0 || record.revision != current.revision) {
        return Result<void>::failure("PR watch revision conflict for " + record.id + ": expected " +
                                     std::to_string(record.revision) + ", current " +
                                     std::to_string(current.revision));
    }
    auto dedup_guard = check_dedup_reset_guard(current, record);
    if (!dedup_guard.ok) return dedup_guard;
    auto terminal_guard = check_terminal_guard(current, record);
    if (!terminal_guard.ok) return terminal_guard;
    auto pending_guard = check_desktop_pending_guard(current, record);
    if (!pending_guard.ok) return pending_guard;
    auto routing_guard = check_desktop_routing_guard(current, record);
    if (!routing_guard.ok) return routing_guard;
    auto revised = next_revision(current.revision);
    if (!revised.ok) return Result<void>::failure(revised.err);
    PrWatchRecord updated = record;
    updated.revision = revised.value();
    return write_pr_watch_unlocked(updated);
}

Result<PrWatchRecord> mutate_pr_watch(const std::string& id_or_prefix,
                                      uint64_t expected_revision,
                                      const PrWatchMutation& mutation) {
    if (expected_revision > kMaxPrWatchUint64) {
        return Result<PrWatchRecord>::failure("expected_revision exceeds INT64_MAX");
    }
    if (!mutation) return Result<PrWatchRecord>::failure("PR watch mutation callback is empty");
    PrWatchLock lock;
    auto acquired = lock.acquire(true);
    if (!acquired.ok) return Result<PrWatchRecord>::failure(acquired.err);
    auto all = list_pr_watches_unlocked();
    if (!all.ok) return Result<PrWatchRecord>::failure(all.err);

    std::vector<std::string> ids;
    for (const auto& record : all.value().records) ids.push_back(record.id);
    auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<PrWatchRecord>::failure(matched.err);
    if (!matched.value().has_value()) {
        for (const auto& error : all.value().file_errors) {
            const std::string stem = fs::path(error.path).stem().string();
            if (stem == id_or_prefix || stem.rfind(id_or_prefix, 0) == 0) {
                return Result<PrWatchRecord>::failure("cannot mutate PR watch '" + id_or_prefix +
                                                      "': " + error.error);
            }
        }
        return Result<PrWatchRecord>::failure("no PR watch matches '" + id_or_prefix + "'");
    }

    PrWatchRecord current;
    for (const auto& record : all.value().records) {
        if (record.id == *matched.value()) {
            current = record;
            break;
        }
    }
    if (current.revision != expected_revision) {
        return Result<PrWatchRecord>::failure("PR watch revision conflict for " + current.id +
                                              ": expected " + std::to_string(expected_revision) +
                                              ", current " + std::to_string(current.revision));
    }
    PrWatchRecord updated = current;
    auto mutated = mutation(updated);
    if (!mutated.ok) return Result<PrWatchRecord>::failure("PR watch mutation aborted: " + mutated.err);
    if (updated.id != current.id) {
        return Result<PrWatchRecord>::failure("PR watch mutation cannot change the record ID");
    }
    auto dedup_guard = check_dedup_reset_guard(current, updated);
    if (!dedup_guard.ok) return Result<PrWatchRecord>::failure(dedup_guard.err);
    auto terminal_guard = check_terminal_guard(current, updated);
    if (!terminal_guard.ok) return Result<PrWatchRecord>::failure(terminal_guard.err);
    auto pending_guard = check_desktop_pending_guard(current, updated);
    if (!pending_guard.ok) return Result<PrWatchRecord>::failure(pending_guard.err);
    auto routing_guard = check_desktop_routing_guard(current, updated);
    if (!routing_guard.ok) return Result<PrWatchRecord>::failure(routing_guard.err);
    const std::string validation = validate_record(updated);
    if (!validation.empty()) return Result<PrWatchRecord>::failure(validation);
    auto revised = next_revision(current.revision);
    if (!revised.ok) return Result<PrWatchRecord>::failure(revised.err);
    updated.revision = revised.value();
    auto saved = write_pr_watch_unlocked(updated);
    if (!saved.ok) return Result<PrWatchRecord>::failure(saved.err);
    return Result<PrWatchRecord>::success(std::move(updated));
}

Result<PrWatchRecord> ack_pr_watch_desktop_events(
    const std::string& id_or_prefix,
    uint64_t expected_revision,
    const std::vector<std::string>& event_keys,
    bool wait_for_lock) {
    if (expected_revision > kMaxPrWatchUint64) {
        return Result<PrWatchRecord>::failure("expected_revision exceeds INT64_MAX");
    }
    if (event_keys.empty()) {
        return Result<PrWatchRecord>::failure("desktop event acknowledgement list is empty");
    }
    std::set<std::string> keys;
    for (const auto& key : event_keys) {
        if (key.size() != 64) {
            return Result<PrWatchRecord>::failure("desktop event key must be 64 lowercase hex characters");
        }
        for (const char c : key) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return Result<PrWatchRecord>::failure(
                    "desktop event key must be 64 lowercase hex characters");
            }
        }
        keys.insert(key);
    }

    PrWatchLock lock;
    auto acquired = lock.acquire(wait_for_lock);
    if (!acquired.ok) return Result<PrWatchRecord>::failure(acquired.err);
    if (!acquired.value()) {
        return Result<PrWatchRecord>::failure("PR watch acknowledgement skipped: lock contention");
    }
    auto all = list_pr_watches_unlocked();
    if (!all.ok) return Result<PrWatchRecord>::failure(all.err);
    std::vector<std::string> ids;
    for (const auto& record : all.value().records) ids.push_back(record.id);
    auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<PrWatchRecord>::failure(matched.err);
    if (!matched.value().has_value()) {
        return Result<PrWatchRecord>::failure("no PR watch matches '" + id_or_prefix + "'");
    }
    auto current_it = std::find_if(all.value().records.begin(), all.value().records.end(),
                                   [&](const PrWatchRecord& record) {
                                       return record.id == *matched.value();
                                   });
    if (current_it == all.value().records.end()) {
        return Result<PrWatchRecord>::failure("matched PR watch disappeared during acknowledgement");
    }
    const PrWatchRecord& current = *current_it;
    if (current.revision != expected_revision) {
        return Result<PrWatchRecord>::failure(
            "PR watch revision conflict for " + current.id + ": expected " +
            std::to_string(expected_revision) + ", current " +
            std::to_string(current.revision));
    }
    PrWatchRecord updated = current;
    auto& pending = updated.desktop_pending_events;
    pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const PrWatchEvent& event) {
        return keys.count(pr_watch_event_key(event)) != 0;
    }), pending.end());
    if (pending.size() == current.desktop_pending_events.size()) {
        return Result<PrWatchRecord>::success(current);  // idempotent already-acked key
    }
    auto dedup_guard = check_dedup_reset_guard(current, updated);
    if (!dedup_guard.ok) return Result<PrWatchRecord>::failure(dedup_guard.err);
    auto terminal_guard = check_terminal_guard(current, updated);
    if (!terminal_guard.ok) return Result<PrWatchRecord>::failure(terminal_guard.err);
    const std::string validation = validate_record(updated);
    if (!validation.empty()) return Result<PrWatchRecord>::failure(validation);
    auto revised = next_revision(current.revision);
    if (!revised.ok) return Result<PrWatchRecord>::failure(revised.err);
    updated.revision = revised.value();
    auto saved = write_pr_watch_unlocked(updated);
    if (!saved.ok) return Result<PrWatchRecord>::failure(saved.err);
    return Result<PrWatchRecord>::success(std::move(updated));
}

Result<PrWatchRecord> reset_pr_watch_dedup(const std::string& id_or_prefix,
                                           uint64_t expected_revision,
                                           uint64_t next_poll_at) {
    if (next_poll_at > kMaxPrWatchUint64) {
        return Result<PrWatchRecord>::failure("next_poll_at exceeds INT64_MAX");
    }
    return mutate_pr_watch(
        id_or_prefix, expected_revision, [next_poll_at](PrWatchRecord& updated) {
            const bool overflow = updated.dedup_overflow ||
                                  updated.stop_reason == "comment_dedup_overflow";
            const bool migration = updated.dedup_migration_uncertain ||
                                   updated.stop_reason == "comment_dedup_migration_required";
            if (!overflow && !migration) {
                return Result<void>::failure(
                    "dedup reset requires comment_dedup_overflow or legacy migration uncertainty");
            }
            if (updated.active && !migration) {
                return Result<void>::failure("an active watch cannot reset its dedup history");
            }

            updated.seen_comment_ids.clear();
            updated.comment_id_ranges.clear();
            updated.review_id_ranges.clear();
            updated.comment_id_high_water = 0;
            updated.review_id_high_water = 0;
            updated.dedup_migration_uncertain = false;
            updated.dedup_overflow = false;
            updated.dedup_overflow_id.clear();
            updated.has_last_seen = false;
            updated.last_seen = PrWatchSnapshot();
            updated.last_error.clear();
            updated.consecutive_errors = 0;
            updated.last_polled_at = 0;
            updated.last_successful_poll_at = 0;
            updated.active = true;
            updated.stop_reason.clear();
            updated.next_poll_at = next_poll_at;
            return Result<void>::success();
        });
}

Result<PrWatchListResult> list_pr_watches_ex() {
    PrWatchLock lock;
    auto acquired = lock.acquire(true);
    if (!acquired.ok) return Result<PrWatchListResult>::failure(acquired.err);
    return list_pr_watches_unlocked();
}

Result<std::vector<PrWatchRecord>> list_pr_watches() {
    auto listed = list_pr_watches_ex();
    if (!listed.ok) return Result<std::vector<PrWatchRecord>>::failure(listed.err);
    return Result<std::vector<PrWatchRecord>>::success(std::move(listed.value().records));
}

Result<PrWatchRecord> load_pr_watch(const std::string& id_or_prefix) {
    auto all = list_pr_watches_ex();
    if (!all.ok) return Result<PrWatchRecord>::failure(all.err);
    std::vector<std::string> ids;
    for (const auto& record : all.value().records) ids.push_back(record.id);
    auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<PrWatchRecord>::failure(matched.err);
    if (!matched.value().has_value()) {
        for (const auto& error : all.value().file_errors) {
            const std::string stem = fs::path(error.path).stem().string();
            if (stem == id_or_prefix || stem.rfind(id_or_prefix, 0) == 0) {
                return Result<PrWatchRecord>::failure("cannot load PR watch '" + id_or_prefix +
                                                      "': " + error.error);
            }
        }
        return Result<PrWatchRecord>::failure("no PR watch matches '" + id_or_prefix + "'");
    }
    for (const auto& record : all.value().records) {
        if (record.id == *matched.value()) return Result<PrWatchRecord>::success(record);
    }
    return Result<PrWatchRecord>::failure("no PR watch matches '" + id_or_prefix + "'");
}

Result<bool> remove_pr_watch(const std::string& id_or_prefix) {
    PrWatchLock lock;
    auto acquired = lock.acquire(true);
    if (!acquired.ok) return Result<bool>::failure(acquired.err);
    auto all = list_pr_watches_unlocked();
    if (!all.ok) return Result<bool>::failure(all.err);
    std::vector<std::string> ids;
    for (const auto& record : all.value().records) ids.push_back(record.id);
    auto matched = match_id_prefix(id_or_prefix, ids);
    if (!matched.ok) return Result<bool>::failure(matched.err);
    if (!matched.value().has_value()) {
        for (const auto& error : all.value().file_errors) {
            const std::string stem = fs::path(error.path).stem().string();
            if (stem == id_or_prefix || stem.rfind(id_or_prefix, 0) == 0) {
                return Result<bool>::failure("cannot remove PR watch '" + id_or_prefix +
                                             "': " + error.error);
            }
        }
        return Result<bool>::success(false);
    }
    const auto current = std::find_if(all.value().records.begin(), all.value().records.end(),
                                      [&](const PrWatchRecord& record) {
                                          return record.id == *matched.value();
                                      });
    if (current != all.value().records.end() && !current->desktop_pending_events.empty()) {
        return Result<bool>::failure(
            "cannot remove PR watch " + current->id + ": " +
            std::to_string(current->desktop_pending_events.size()) +
            " desktop pending event(s) must be drained and acknowledged first");
    }
    std::error_code ec;
    const bool removed = fs::remove(pr_watches_dir() / (*matched.value() + ".json"), ec);
    if (ec) return Result<bool>::failure("cannot remove PR watch " + *matched.value() + ": " + ec.message());
    return Result<bool>::success(removed);
}

Result<PrWatchSnapshot> fetch_pr_snapshot(const PrWatchRecord& record, const git::CommandRunner& runner) {
    return fetch_snapshot_at(record, runner, unix_time_ms());
}

Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms) {
    return run_due_pr_watches(now_ms, git::CommandRunner{}, nullptr);
}

Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms,
                                              const git::CommandRunner& runner,
                                              EventQueue* queue) {
    return run_due_pr_watches(now_ms, runner, queue, false);
}

Result<PrWatchSweepResult> run_due_pr_watches(uint64_t now_ms,
                                              const git::CommandRunner& runner,
                                              EventQueue* queue,
                                              bool desktop_pending) {
    if (now_ms > kMaxPrWatchUint64) {
        return Result<PrWatchSweepResult>::failure("now_ms exceeds INT64_MAX");
    }
    PrWatchLock lock;
    auto acquired = lock.acquire(false);
    if (!acquired.ok) return Result<PrWatchSweepResult>::failure(acquired.err);

    PrWatchSweepResult result;
    if (!acquired.value()) {
        result.lock_acquired = false;
        result.skipped = true;
        result.skip_reason = "another PR watch sweep is already running";
        return Result<PrWatchSweepResult>::success(std::move(result));
    }

    // The lock remains held across this entire list -> poll -> save sequence.
    auto all = list_pr_watches_unlocked();
    if (!all.ok) return Result<PrWatchSweepResult>::failure(all.err);
    result.file_errors = all.value().file_errors;
    if (desktop_pending) result.desktop_records = all.value().records;
    std::vector<PrWatchRecord> due;
    for (const auto& record : all.value().records) {
        if (record.active && record.next_poll_at <= now_ms) due.push_back(record);
    }
    std::sort(due.begin(), due.end(), [](const PrWatchRecord& a, const PrWatchRecord& b) {
        if (a.next_poll_at != b.next_poll_at) return a.next_poll_at < b.next_poll_at;
        return a.id < b.id;
    });

    for (const auto& record : due) {
        PrWatchPollOutcome outcome = poll_one(record, now_ms, runner, desktop_pending);
        if (desktop_pending) {
            for (auto& desktop : result.desktop_records) {
                if (desktop.id == outcome.watch_id) {
                    desktop = outcome.record;
                    break;
                }
            }
        }
        for (const auto& event : outcome.events) result.events.push_back(event);
        result.outcomes.push_back(std::move(outcome));
    }

    // EventQueue::push invokes its notification callback synchronously. Release
    // the sweep lock first so a callback can wait for another thread that calls
    // back into PR-watch operations without deadlocking the sweeper.
    lock.release();
    for (const auto& event : result.events) mirror_event(queue, event);
    return Result<PrWatchSweepResult>::success(std::move(result));
}

}  // namespace greencode
