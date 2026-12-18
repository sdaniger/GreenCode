#include "internal.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>

#include "greencode/core/crypto.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 1024 * 1024;
constexpr int kTurnTimeoutSeconds = 120;

fs::path token_path() {
    return home_dir() / "serve-token";
}

// Loads the API token, creating it on first use; --rotate replaces it.
std::string load_or_create_token(bool rotate) {
    const fs::path path = token_path();
    if (!rotate) {
        std::ifstream file(path, std::ios::binary);
        if (file) {
            std::string token;
            std::getline(file, token);
            if (!token.empty()) return token;
        }
    }
    const std::string token = crypto::random_hex(24);
    {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << token << "\n";
    }
    ::chmod(path.c_str(), 0600);
    return token;
}

std::string json_string(const std::string& text) {
    Json j = text;
    return j.dump();
}

void send_all(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) return;
        sent += static_cast<size_t>(n);
    }
}

void send_json(int fd, int status, const std::string& body) {
    const char* reason = status == 200 ? "OK" : status == 400 ? "Bad Request"
                         : status == 401 ? "Unauthorized" : status == 403 ? "Forbidden"
                         : status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed"
                         : "Internal Server Error";
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, head + body);
}

// One Server-Sent Events frame. Socket writes are unbuffered, so each frame
// reaches the client immediately.
void send_sse(int fd, const Json& j) {
    send_all(fd, "data: " + j.dump() + "\n\n");
}

void send_sse_headers(int fd) {
    send_all(fd, "HTTP/1.1 200 OK\r\n"
                 "Content-Type: text/event-stream\r\n"
                 "Cache-Control: no-cache\r\n"
                 "Connection: close\r\n\r\n");
}

struct Request {
    std::string method;
    std::string path;   // without query string
    std::string query;
    std::string body;
    std::string authorization;
};

// Reads one HTTP request (headers + Content-Length body). Returns false on
// EOF, timeout, or malformed input.
bool read_request(int fd, Request& req) {
    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string data;
    char buf[8192];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        data.append(buf, static_cast<size_t>(n));
        if (data.size() > kMaxHeaderBytes) return false;
        header_end = data.find("\r\n\r\n");
    }
    const std::string head = data.substr(0, header_end);
    std::string rest = data.substr(header_end + 4);

    // Request line.
    const size_t line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const size_t sp1 = line.find(' ');
    const size_t sp2 = line.find(' ', sp1 == std::string::npos ? sp1 : sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = line.substr(0, sp1);
    const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = target.find('?');
    req.path = q == std::string::npos ? target : target.substr(0, q);
    req.query = q == std::string::npos ? "" : target.substr(q + 1);

    // Headers we care about.
    size_t content_length = 0;
    size_t pos = line_end == std::string::npos ? head.size() : line_end + 2;
    while (pos < head.size()) {
        const size_t eol = head.find("\r\n", pos);
        const std::string h = head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        const size_t colon = h.find(':');
        if (colon != std::string::npos) {
            std::string name = h.substr(0, colon);
            std::string value = h.substr(colon + 1);
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t b = 0;
            while (b < value.size() && value[b] == ' ') ++b;
            value = value.substr(b);
            if (name == "content-length") content_length = static_cast<size_t>(std::atol(value.c_str()));
            else if (name == "authorization") req.authorization = value;
        }
        if (eol == std::string::npos) break;
        pos = eol + 2;
    }
    if (content_length > kMaxBodyBytes) return false;

    while (rest.size() < content_length) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        rest.append(buf, static_cast<size_t>(n));
    }
    req.body = rest.substr(0, content_length);
    return true;
}

std::string query_param(const std::string& query, const std::string& name) {
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == name) return pair.substr(eq + 1);
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

bool token_ok(const Request& req, const std::string& token) {
    if (query_param(req.query, "token") == token) return true;
    const std::string prefix = "Bearer ";
    if (req.authorization.rfind(prefix, 0) == 0 && req.authorization.substr(prefix.size()) == token) {
        return true;
    }
    return false;
}

// The presented credential: query ?token= or Authorization: Bearer.
std::string presented_token(const Request& req) {
    std::string presented = query_param(req.query, "token");
    if (presented.empty() && req.authorization.rfind("Bearer ", 0) == 0) {
        presented = req.authorization.substr(7);
    }
    return presented;
}

// Read-only tools may run without asking when a prompt arrives over the API;
// anything mutating is denied (the API has no interactive approver).
bool tool_is_read_only(const std::string& name) {
    static const char* kReadOnly[] = {"read_file", "search", "glob", "ls", "grep",
                                      "git_status", "git_diff", "web_search", "web_fetch"};
    for (const char* ro : kReadOnly) {
        if (name == ro) return true;
    }
    return false;
}

void handle_connection(int fd, const Config& cfg, const std::string& token) {
    Request req;
    if (!read_request(fd, req)) {
        ::close(fd);
        return;
    }
    // Auth: the master token grants everything; a valid guest link grants
    // read-only GET access to its own thread only.
    const bool master = token_ok(req, token);
    std::optional<GuestLink> guest;
    if (!master) {
        guest = find_guest_link(presented_token(req));
    }
    if (!master && !guest.has_value()) {
        send_json(fd, 401, "{\"error\":\"unauthorized\"}");
        ::close(fd);
        return;
    }
    const auto forbid_guest = [&]() {
        send_json(fd, 403, "{\"error\":\"guest links are read-only for one thread\"}");
        ::close(fd);
    };

    SessionStore store;
    if (req.method == "GET" && req.path == "/api/health") {
        send_json(fd, 200, "{\"ok\":true}");
    } else if (req.method == "GET" && req.path == "/api/threads") {
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        auto metas = store.list_metas(true);
        if (!metas.ok) {
            send_json(fd, 500, "{\"error\":" + json_string(metas.err) + "}");
        } else {
            Json arr = Json::array();
            for (const SessionMeta& m : metas.value()) arr.push_back(m.to_json());
            Json root = Json::object();
            root["threads"] = std::move(arr);
            send_json(fd, 200, root.dump());
        }
    } else if (req.method == "GET" && req.path.rfind("/api/threads/", 0) == 0) {
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size());
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(fd, 404, "{\"error\":" + json_string(resolved.err) + "}");
        } else if (guest.has_value() && guest->thread_id != resolved.value()) {
            send_json(fd, 403, "{\"error\":\"guest link covers a different thread\"}");
        } else {
            auto full = store.load_full(resolved.value());
            if (!full.ok) {
                send_json(fd, 404, "{\"error\":" + json_string(full.err) + "}");
            } else {
                Json root = Json::object();
                root["meta"] = full.value().meta.to_json();
                Json msgs = Json::array();
                for (const Message& m : full.value().messages) msgs.push_back(m.to_json());
                root["messages"] = std::move(msgs);
                send_json(fd, 200, root.dump());
            }
        }
    } else if (req.method == "POST" && req.path.rfind("/api/threads/", 0) == 0 &&
               req.path.size() > std::string("/api/threads/").size() &&
               req.path.compare(req.path.size() - 7, 7, "/prompt") == 0) {
        if (guest.has_value()) {
            forbid_guest();
            return;
        }
        const std::string id_arg = req.path.substr(std::string("/api/threads/").size(),
                                                   req.path.size() - std::string("/api/threads/").size() - 7);
        auto resolved = store.resolve_id(id_arg);
        if (!resolved.ok) {
            send_json(fd, 404, "{\"error\":" + json_string(resolved.err) + "}");
            ::close(fd);
            return;
        }
        auto meta = store.load_meta(resolved.value());
        if (!meta.ok) {
            send_json(fd, 404, "{\"error\":" + json_string(meta.err) + "}");
            ::close(fd);
            return;
        }
        std::string error;
        const auto body = Json::parse(req.body, &error);
        const std::string text = body.has_value() ? body->get_str("text") : "";
        if (text.empty()) {
            send_json(fd, 400, "{\"error\":\"missing 'text'\"}");
            ::close(fd);
            return;
        }
        // Streaming is opt-in: {"stream": true} in the body or ?stream=1.
        // The event frames mirror the headless --json NDJSON shapes.
        const bool stream = query_param(req.query, "stream") == "1" ||
                            (body.has_value() && body->get_bool("stream", false));
        auto store_shared = std::make_shared<SessionStore>();
        AgentSession session(cfg, meta.value(), store_shared);
        auto started = session.send_prompt(text);
        if (!started.ok) {
            send_json(fd, 500, "{\"error\":" + json_string(started.err) + "}");
            ::close(fd);
            return;
        }
        if (stream) send_sse_headers(fd);
        std::string reply;
        std::string turn_error;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kTurnTimeoutSeconds);
        bool done = false;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            Event ev;
            if (!session.events().wait_pop(ev, 100)) {
                if (!session.is_running()) break;
                continue;
            }
            switch (ev.kind) {
                case Event::Kind::TextDelta:
                    reply += ev.text;
                    if (stream) send_sse(fd, json_obj({{"type", "text"}, {"text", ev.text}}));
                    break;
                case Event::Kind::ThinkingDelta:
                    if (stream) send_sse(fd, json_obj({{"type", "thinking"}, {"text", ev.text}}));
                    break;
                case Event::Kind::ToolStart:
                    if (stream) {
                        send_sse(fd, json_obj({{"type", "tool_start"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"input", ev.input}}));
                    }
                    break;
                case Event::Kind::ToolEnd:
                    if (stream) {
                        send_sse(fd, json_obj({{"type", "tool_end"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"is_error", ev.is_error},
                                               {"output", ev.text}}));
                    }
                    break;
                case Event::Kind::CommandResult:
                    if (!reply.empty()) reply += "\n";
                    reply += ev.text;
                    if (stream) send_sse(fd, json_obj({{"type", "command"}, {"text", ev.text}}));
                    break;
                case Event::Kind::Error:
                    turn_error = ev.text;
                    if (stream) send_sse(fd, json_obj({{"type", "error"}, {"message", ev.text}}));
                    break;
                case Event::Kind::PermissionRequest: {
                    const Decision d = tool_is_read_only(ev.name) ? Decision::Allow : Decision::Deny;
                    if (ev.permission_reply) ev.permission_reply->set_value(d);
                    if (stream) {
                        send_sse(fd, json_obj({{"type", "permission"},
                                               {"id", ev.id},
                                               {"name", ev.name},
                                               {"summary", ev.text},
                                               {"decision", decision_str(d)}}));
                    }
                    break;
                }
                case Event::Kind::UsageUpdate:
                    if (stream) {
                        send_sse(fd, json_obj({{"type", "usage"},
                                               {"input", static_cast<int64_t>(ev.usage.input)},
                                               {"output", static_cast<int64_t>(ev.usage.output)},
                                               {"cache_read", static_cast<int64_t>(ev.usage.cache_read)},
                                               {"cache_write", static_cast<int64_t>(ev.usage.cache_write)}}));
                    }
                    break;
                case Event::Kind::Done:
                    done = true;
                    break;
                default:
                    break;
            }
        }
        session.wait_idle();
        if (stream) {
            if (!done) {
                send_sse(fd, json_obj({{"type", "error"}, {"message", "turn timed out"}}));
            }
            send_sse(fd, json_obj({{"type", "done"}}));
            send_all(fd, "data: [DONE]\n\n");
        } else {
            Json root = Json::object();
            root["reply"] = reply;
            root["error"] = turn_error;
            root["done"] = done;
            send_json(fd, 200, root.dump());
        }
    } else if (req.path.rfind("/api/", 0) == 0) {
        send_json(fd, 405, "{\"error\":\"method or route not allowed\"}");
    } else {
        send_json(fd, 404, "{\"error\":\"not found\"}");
    }
    ::close(fd);
}

int usage_serve() {
    std::fprintf(stderr, "usage: greencode-cli serve [--port N] [--rotate]\n"
                         "serves a token-authenticated JSON API on 127.0.0.1 (no web UI yet)\n");
    return 2;
}
}  // namespace

int run_serve(const CliOptions& opts, const Config& cfg) {
    if (!opts.sub_args.empty()) return usage_serve();
    const uint16_t port = opts.serve_port;
    if (port == 0) return usage_serve();

    const std::string token = load_or_create_token(opts.serve_rotate);

    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        std::fprintf(stderr, "serve: socket failed: %s\n", std::strerror(errno));
        return 1;
    }
    int one = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr, "serve: bind failed on port %u: %s\n", port, std::strerror(errno));
        ::close(server);
        return 1;
    }
    if (::listen(server, 16) < 0) {
        std::fprintf(stderr, "serve: listen failed: %s\n", std::strerror(errno));
        ::close(server);
        return 1;
    }

    std::printf("greencode serve: http://127.0.0.1:%u/?token=%s\n", port, token.c_str());
    std::printf("API: GET /api/health | GET /api/threads | GET /api/threads/<id> | "
                "POST /api/threads/<id>/prompt {\"text\":\"...\"} (add \"stream\":true or ?stream=1 for SSE)\n");
    std::fflush(stdout);

    for (;;) {
        const int client = ::accept(server, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            std::fprintf(stderr, "serve: accept failed: %s\n", std::strerror(errno));
            break;
        }
        std::thread([client, &cfg, token]() { handle_connection(client, cfg, token); }).detach();
    }
    ::close(server);
    return 0;
}

}  // namespace greencode::cli
