#include <curl/curl.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

#include "greencode/core/provider.hpp"

namespace greencode {
namespace {

void ensure_curl_global_init() {
    static std::once_flag flag;
    std::call_once(flag, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

constexpr size_t kMaxHttpBodyBytes = 32 * 1024 * 1024;  // 32 MiB safety cap
constexpr size_t kMaxSseLineBytes = 16 * 1024 * 1024;   // 16 MiB line safety cap
constexpr size_t kMaxSseErrorPreview = 4096;

size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* body = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    if (body->size() + total > kMaxHttpBodyBytes) {
        return 0;  // Abort oversized response to prevent OOM
    }
    body->append(ptr, total);
    return total;
}

size_t header_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* headers = static_cast<std::map<std::string, std::string>*>(userdata);
    const size_t total = size * nmemb;
    std::string_view line(ptr, total);
    // Strip trailing CRLF
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    const auto colon = line.find(':');
    if (colon != std::string_view::npos) {
        std::string key(line.substr(0, colon));
        std::string value(line.substr(colon + 1));
        // Trim leading whitespace from value
        const auto first = value.find_first_not_of(" \t");
        if (first != std::string::npos) {
            value = value.substr(first);
        } else {
            value.clear();
        }
        (*headers)[std::move(key)] = std::move(value);
    }
    return total;
}

struct SseContext {
    const std::function<bool(std::string_view)>* on_line = nullptr;
    const std::atomic<bool>* cancel_flag = nullptr;
    std::string line_buffer;
    std::string error_preview;
    bool cancelled = false;
    std::string callback_error;
};

size_t sse_write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<SseContext*>(userdata);
    const size_t total = size * nmemb;

    if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_relaxed)) {
        ctx->cancelled = true;
        return 0;  // Abort transfer
    }

    if (ctx->error_preview.size() < kMaxSseErrorPreview) {
        const size_t take = std::min(total, kMaxSseErrorPreview - ctx->error_preview.size());
        ctx->error_preview.append(ptr, take);
    }

    if (ctx->line_buffer.size() + total > kMaxSseLineBytes) {
        ctx->callback_error = "SSE line exceeded maximum size";
        return 0;
    }

    ctx->line_buffer.append(ptr, total);

    // Emit complete lines
    size_t pos = 0;
    while (true) {
        const auto nl = ctx->line_buffer.find('\n', pos);
        if (nl == std::string::npos) break;
        std::string_view line(ctx->line_buffer.data() + pos, nl - pos);
        // Strip trailing \r
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (ctx->on_line && !line.empty()) {
            if (!(*ctx->on_line)(line)) {
                ctx->cancelled = true;
                return 0;
            }
        }
        pos = nl + 1;
    }
    if (pos > 0) {
        ctx->line_buffer.erase(0, pos);
    }
    return total;
}

int progress_callback(void* userdata, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
                      curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto* ctx = static_cast<SseContext*>(userdata);
    if (ctx->cancel_flag && ctx->cancel_flag->load(std::memory_order_relaxed)) {
        ctx->cancelled = true;
        return 1;  // Non-zero aborts the transfer
    }
    return 0;
}

void set_common_opts(CURL* curl, uint32_t timeout_ms) {
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    // TCP keepalive for long-lived SSE streams
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 120L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 60L);
}

std::string curl_error_message(CURLcode code, const char* errbuf) {
    if (errbuf && errbuf[0] != '\0') {
        return std::string(errbuf);
    }
    return std::string(curl_easy_strerror(code));
}

}  // namespace

HttpResponse HttpClient::post_json(
    std::string_view url,
    const std::map<std::string, std::string>& headers,
    std::string_view json_body,
    uint32_t timeout_ms) {
    ensure_curl_global_init();

    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "failed to initialize curl";
        return resp;
    }

    std::string url_str(url);
    std::string body_str(json_body);
    char errbuf[CURL_ERROR_SIZE] = {0};

    curl_easy_setopt(curl, CURLOPT_URL, url_str.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.headers);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    set_common_opts(curl, timeout_ms);

    struct curl_slist* header_list = nullptr;
    for (const auto& [k, v] : headers) {
        std::string h = k + ": " + v;
        header_list = curl_slist_append(header_list, h.c_str());
    }
    if (header_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    const CURLcode code = curl_easy_perform(curl);

    if (header_list) {
        curl_slist_free_all(header_list);
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    curl_easy_cleanup(curl);

    if (code != CURLE_OK) {
        resp.error = curl_error_message(code, errbuf);
    }
    return resp;
}

HttpResponse HttpClient::get(
    std::string_view url,
    const std::map<std::string, std::string>& headers,
    uint32_t timeout_ms) {
    ensure_curl_global_init();

    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "failed to initialize curl";
        return resp;
    }

    std::string url_str(url);
    char errbuf[CURL_ERROR_SIZE] = {0};

    curl_easy_setopt(curl, CURLOPT_URL, url_str.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.headers);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    set_common_opts(curl, timeout_ms);

    struct curl_slist* header_list = nullptr;
    for (const auto& [k, v] : headers) {
        std::string h = k + ": " + v;
        header_list = curl_slist_append(header_list, h.c_str());
    }
    if (header_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    const CURLcode code = curl_easy_perform(curl);

    if (header_list) {
        curl_slist_free_all(header_list);
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    curl_easy_cleanup(curl);

    if (code != CURLE_OK) {
        resp.error = curl_error_message(code, errbuf);
    }
    return resp;
}

HttpResponse HttpClient::post_sse(
    std::string_view url,
    const std::map<std::string, std::string>& headers,
    std::string_view json_body,
    const std::function<bool(std::string_view line)>& on_line,
    const std::atomic<bool>* cancel_flag,
    uint32_t timeout_ms) {
    ensure_curl_global_init();

    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "failed to initialize curl";
        return resp;
    }

    std::string url_str(url);
    std::string body_str(json_body);
    char errbuf[CURL_ERROR_SIZE] = {0};

    SseContext ctx;
    ctx.on_line = &on_line;
    ctx.cancel_flag = cancel_flag;

    curl_easy_setopt(curl, CURLOPT_URL, url_str.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.headers);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    // Cooperative cancellation via progress callback
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    set_common_opts(curl, timeout_ms);
    // SSE streams can pause while a model thinks, so allow up to 90s of zero
    // bytes before aborting a stalled/half-open connection.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 90L);

    struct curl_slist* header_list = nullptr;
    for (const auto& [k, v] : headers) {
        std::string h = k + ": " + v;
        header_list = curl_slist_append(header_list, h.c_str());
    }
    // Ensure Accept: text/event-stream for SSE endpoints
    header_list = curl_slist_append(header_list, "Accept: text/event-stream");
    header_list = curl_slist_append(header_list, "Cache-Control: no-cache");
    if (header_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }

    const CURLcode code = curl_easy_perform(curl);

    if (header_list) {
        curl_slist_free_all(header_list);
    }

    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    curl_easy_cleanup(curl);

    if (resp.status >= 400 && resp.body.empty() && !ctx.error_preview.empty()) {
        resp.body = ctx.error_preview;
    }

    // Flush any remaining partial line
    if (!ctx.line_buffer.empty() && !ctx.cancelled) {
        std::string_view line(ctx.line_buffer);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (!line.empty() && ctx.on_line) {
            (*ctx.on_line)(line);
        }
    }

    if (ctx.cancelled) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
            resp.error = "cancelled";
        } else {
            resp.error = "stream aborted by callback";
        }
    } else if (code != CURLE_OK) {
        resp.error = curl_error_message(code, errbuf);
    }
    return resp;
}

}  // namespace greencode
