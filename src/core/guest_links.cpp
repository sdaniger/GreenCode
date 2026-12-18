#include "greencode/core/session.hpp"

#include <fstream>
#include <sstream>

#include <sys/stat.h>

#include "greencode/core/crypto.hpp"
#include "greencode/core/json.hpp"

namespace greencode {
namespace {

std::filesystem::path guest_links_path() {
    return home_dir() / "guest-links.json";
}

Result<std::vector<GuestLink>> read_links() {
    std::ifstream file(guest_links_path(), std::ios::binary);
    if (!file) return Result<std::vector<GuestLink>>::success({});
    std::stringstream ss;
    ss << file.rdbuf();
    std::string error;
    const auto parsed = Json::parse(ss.str(), &error);
    if (!parsed.has_value() || !parsed->is_object()) {
        return Result<std::vector<GuestLink>>::failure("cannot parse " + guest_links_path().string() +
                                                       ": " + error);
    }
    std::vector<GuestLink> out;
    for (const Json& entry : (*parsed)["links"].as_array()) {
        GuestLink link;
        link.token = entry.get_str("token");
        link.thread_id = entry.get_str("thread");
        link.created_ms = static_cast<uint64_t>(entry.get_int("created", 0));
        link.expires_ms = static_cast<uint64_t>(entry.get_int("expires", 0));
        if (!link.token.empty() && !link.thread_id.empty()) out.push_back(std::move(link));
    }
    return Result<std::vector<GuestLink>>::success(std::move(out));
}

Result<void> write_links(const std::vector<GuestLink>& links) {
    Json arr = Json::array();
    for (const GuestLink& link : links) {
        Json entry = Json::object();
        entry["token"] = link.token;
        entry["thread"] = link.thread_id;
        entry["created"] = static_cast<int64_t>(link.created_ms);
        entry["expires"] = static_cast<int64_t>(link.expires_ms);
        arr.push_back(std::move(entry));
    }
    Json root = Json::object();
    root["links"] = std::move(arr);
    const auto path = guest_links_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return Result<void>::failure("cannot write " + path.string());
    file << root.dump(2) << "\n";
    if (!file.good()) return Result<void>::failure("write failed on " + path.string());
    ::chmod(path.c_str(), 0600);
    return Result<void>::success();
}

}  // namespace

Result<GuestLink> create_guest_link(const std::string& thread_id, uint64_t ttl_ms) {
    if (thread_id.empty()) return Result<GuestLink>::failure("empty thread id");
    if (ttl_ms == 0) ttl_ms = 24ULL * 60 * 60 * 1000;
    auto links = read_links();
    if (!links) return Result<GuestLink>::failure(links.err);
    // Drop expired entries while we are here.
    const uint64_t now = unix_time_ms();
    std::vector<GuestLink> kept;
    for (const GuestLink& l : links.value()) {
        if (l.expires_ms > now) kept.push_back(l);
    }
    GuestLink link;
    link.token = crypto::random_hex(24);
    link.thread_id = thread_id;
    link.created_ms = now;
    link.expires_ms = now + ttl_ms;
    kept.push_back(link);
    auto written = write_links(kept);
    if (!written) return Result<GuestLink>::failure(written.err);
    return Result<GuestLink>::success(std::move(link));
}

Result<std::vector<GuestLink>> list_guest_links() {
    auto links = read_links();
    if (!links) return links;
    const uint64_t now = unix_time_ms();
    std::vector<GuestLink> out;
    for (const GuestLink& l : links.value()) {
        if (l.expires_ms > now) out.push_back(l);
    }
    return Result<std::vector<GuestLink>>::success(std::move(out));
}

std::optional<GuestLink> find_guest_link(const std::string& token) {
    auto links = read_links();
    if (!links) return std::nullopt;
    const uint64_t now = unix_time_ms();
    for (const GuestLink& l : links.value()) {
        if (l.token == token && l.expires_ms > now) return l;
    }
    return std::nullopt;
}

Result<bool> revoke_guest_link(const std::string& token_prefix) {
    auto links = read_links();
    if (!links) return Result<bool>::failure(links.err);
    std::vector<GuestLink> kept;
    bool removed = false;
    for (const GuestLink& l : links.value()) {
        if (!removed && l.token.size() > token_prefix.size() &&
            l.token.compare(0, token_prefix.size(), token_prefix) == 0) {
            removed = true;
            continue;
        }
        kept.push_back(l);
    }
    if (!removed) return Result<bool>::success(false);
    auto written = write_links(kept);
    if (!written) return Result<bool>::failure(written.err);
    return Result<bool>::success(true);
}

}  // namespace greencode
