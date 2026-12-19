#pragma once

// Optional OpenSSL transport for the raw-socket serve frontend. This header
// is deliberately header-only so serve.cpp (and the test binary, which
// includes serve.cpp directly) does not need another translation unit.
//
// GREENCODE_TLS_USE_OPENSSL is an explicit build-mode switch, not a per-TU
// header probe. The parent build must define it as 0 or 1 for every target;
// an undefined value defaults to 0 for a plain-HTTP-only build. Mode 1
// requires OpenSSL >= 1.1.0 and matching headers/libraries. In particular,
// do not enable it in one translation unit while linking another mode.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef GREENCODE_TLS_USE_OPENSSL
# define GREENCODE_TLS_USE_OPENSSL 0
#endif

#if GREENCODE_TLS_USE_OPENSSL == 1
# define GREENCODE_TLS_HAS_OPENSSL 1
#elif GREENCODE_TLS_USE_OPENSSL == 0
# define GREENCODE_TLS_HAS_OPENSSL 0
#else
# error "GREENCODE_TLS_USE_OPENSSL must be defined as 0 or 1"
# define GREENCODE_TLS_HAS_OPENSSL 0
#endif

#if GREENCODE_TLS_HAS_OPENSSL
# include <openssl/opensslv.h>
# if OPENSSL_VERSION_NUMBER < 0x10100000L
#  error "GreenCode TLS requires OpenSSL >= 1.1.0"
# endif
# include <openssl/err.h>
# include <openssl/ssl.h>
# include <fcntl.h>
# include <poll.h>
#endif

namespace greencode::cli::tls {

#if GREENCODE_TLS_HAS_OPENSSL
using ContextHandle = SSL_CTX;
using SessionHandle = SSL;
#else
struct ContextHandle;
struct SessionHandle;
#endif

inline constexpr bool kOpenSSLAvailable = GREENCODE_TLS_HAS_OPENSSL == 1;
inline constexpr int kDefaultHandshakeTimeoutMs = 10000;

#if GREENCODE_TLS_HAS_OPENSSL
namespace detail {

inline std::string openssl_error(const std::string& prefix) {
    const unsigned long code = ERR_get_error();
    if (code == 0) return prefix;
    char buffer[256] = {};
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return prefix + ": " + buffer;
}

inline int reject_encrypted_key_password(char*, int, int, void*) {
    // Never prompt on the serve process's stdin. An encrypted key without a
    // supplied password is a startup error, not an interactive question.
    return 0;
}

// Returns 1 when the descriptor is ready, 0 at the absolute deadline, and
// -1 on a poll error. The deadline is never extended by incoming bytes.
inline int wait_until(int fd, short events, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return 0;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining <= 0) return 0;
        const auto capped = std::min<int64_t>(remaining + 1,
                                              static_cast<int64_t>(std::numeric_limits<int>::max()));
        pollfd descriptor{};
        descriptor.fd = fd;
        descriptor.events = events;
        const int result = ::poll(&descriptor, 1, static_cast<int>(capped));
        if (result > 0) {
            if ((descriptor.revents & POLLNVAL) != 0) {
                errno = EBADF;
                return -1;
            }
            // Let SSL_accept consume EOF/error notifications so its own
            // error handling remains authoritative.
            return 1;
        }
        if (result == 0) return 0;
        if (errno == EINTR) continue;
        return -1;
    }
}

}  // namespace detail
#endif

class Session {
public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    ~Session() {
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ != nullptr) SSL_free(handle_);
#else
        (void)handle_;
#endif
    }

    // Takes ownership of neither fd nor context. The caller keeps the context
    // alive until all sessions made from it have been destroyed. The
    // handshake has an absolute deadline; slow drip input cannot extend it.
    static std::unique_ptr<Session> accept(ContextHandle* context, int fd, std::string& error,
                                           int timeout_ms = kDefaultHandshakeTimeoutMs) {
        error.clear();
#if GREENCODE_TLS_HAS_OPENSSL
        if (context == nullptr) {
            error = "TLS context is not initialized";
            return nullptr;
        }
        const int effective_timeout_ms = std::max(1, timeout_ms);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(effective_timeout_ms);
        const int original_flags = ::fcntl(fd, F_GETFL, 0);
        if (original_flags < 0) {
            error = std::string("cannot inspect TLS socket flags: ") + std::strerror(errno);
            return nullptr;
        }

        SSL* handle = SSL_new(context);
        if (handle == nullptr) {
            error = detail::openssl_error("cannot allocate TLS session");
            return nullptr;
        }
        if (SSL_set_fd(handle, fd) != 1) {
            error = detail::openssl_error("cannot attach TLS session to socket");
            SSL_free(handle);
            return nullptr;
        }
        if (::fcntl(fd, F_SETFL, original_flags | O_NONBLOCK) < 0) {
            error = std::string("cannot make TLS handshake nonblocking: ") + std::strerror(errno);
            SSL_free(handle);
            return nullptr;
        }

        auto fail = [&](const std::string& message) -> std::unique_ptr<Session> {
            // Preserve the diagnostic before restoring flags or freeing SSL,
            // either of which is allowed to touch the OpenSSL error queue.
            error = message;
            (void)::fcntl(fd, F_SETFL, original_flags);
            SSL_free(handle);
            return nullptr;
        };

        for (;;) {
            ERR_clear_error();
            const int result = SSL_accept(handle);
            if (result == 1) {
                if (::fcntl(fd, F_SETFL, original_flags) < 0) {
                    return fail(std::string("cannot restore TLS socket flags: ") + std::strerror(errno));
                }
                return std::unique_ptr<Session>(new Session(handle));
            }

            const int ssl_error = SSL_get_error(handle, result);
            if (ssl_error == SSL_ERROR_WANT_READ || ssl_error == SSL_ERROR_WANT_WRITE) {
                const short events = ssl_error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
                const int ready = detail::wait_until(fd, events, deadline);
                if (ready == 0) {
                    return fail("TLS handshake timed out after " +
                                std::to_string(effective_timeout_ms) + " ms");
                }
                if (ready < 0) {
                    return fail(std::string("TLS handshake wait failed: ") + std::strerror(errno));
                }
                continue;
            }
            if (ssl_error == SSL_ERROR_SYSCALL && errno == EINTR) continue;

            std::string reason = detail::openssl_error("TLS handshake failed");
            if (reason == "TLS handshake failed") {
                reason += " (SSL error " + std::to_string(ssl_error) + ")";
            }
            return fail(reason);
        }
#else
        (void)context;
        (void)fd;
        (void)timeout_ms;
        error = "TLS support is unavailable (GREENCODE_TLS_USE_OPENSSL=0); "
                "rebuild with OpenSSL >= 1.1.0 and matching headers/libraries";
        return nullptr;
#endif
    }

    ssize_t read(void* buffer, size_t size) {
        if (size == 0) return 0;
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ == nullptr) {
            errno = EINVAL;
            return -1;
        }
        const size_t chunk = std::min(size, static_cast<size_t>(std::numeric_limits<int>::max()));
        for (;;) {
            const int result = SSL_read(handle_, buffer, static_cast<int>(chunk));
            if (result > 0) return result;
            const int error = SSL_get_error(handle_, result);
            if (error == SSL_ERROR_ZERO_RETURN) return 0;
            if (error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
                // The accepted socket is blocking after negotiation and has
                // SO_RCVTIMEO/SO_SNDTIMEO set by serve. Do not spin if a
                // caller supplied a nonblocking descriptor itself.
                errno = EAGAIN;
            } else if (error != SSL_ERROR_SYSCALL) {
                errno = EIO;
            }
            return -1;
        }
#else
        (void)buffer;
        (void)size;
        errno = ENOTSUP;
        return -1;
#endif
    }

    ssize_t write(const void* buffer, size_t size) {
        if (size == 0) return 0;
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ == nullptr) {
            errno = EINVAL;
            return -1;
        }
        const size_t chunk = std::min(size, static_cast<size_t>(std::numeric_limits<int>::max()));
        for (;;) {
            const int result = SSL_write(handle_, buffer, static_cast<int>(chunk));
            if (result > 0) return result;
            const int error = SSL_get_error(handle_, result);
            if (error == SSL_ERROR_SYSCALL && errno == EINTR) continue;
            if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
                errno = EAGAIN;
            } else if (error != SSL_ERROR_SYSCALL) {
                errno = EIO;
            }
            return -1;
        }
#else
        (void)buffer;
        (void)size;
        errno = ENOTSUP;
        return -1;
#endif
    }

    void shutdown() {
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ != nullptr) {
            // One call sends close_notify when possible. serve sets
            // SO_SNDTIMEO before negotiation, so an abandoned peer cannot
            // pin this worker indefinitely in the shutdown write.
            (void)SSL_shutdown(handle_);
        }
#endif
    }

private:
    explicit Session(SessionHandle* handle) : handle_(handle) {}

    SessionHandle* handle_ = nullptr;
};

class Context {
public:
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    ~Context() {
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ != nullptr) SSL_CTX_free(handle_);
#endif
    }

    bool initialize(const std::string& cert_file, const std::string& key_file, std::string& error) {
        error.clear();
#if GREENCODE_TLS_HAS_OPENSSL
        if (handle_ != nullptr) {
            SSL_CTX_free(handle_);
            handle_ = nullptr;
        }
        ERR_clear_error();
#endif
        if (cert_file.empty() || key_file.empty()) {
            error = "TLS requires both a certificate and a private key";
            return false;
        }
        if (!readable_file(cert_file)) {
            error = "TLS certificate is not readable: " + cert_file;
            return false;
        }
        if (!readable_file(key_file)) {
            error = "TLS private key is not readable: " + key_file;
            return false;
        }
        warn_if_key_is_group_or_world_readable(key_file);
#if GREENCODE_TLS_HAS_OPENSSL
        SSL_CTX* context = SSL_CTX_new(TLS_server_method());
        if (context == nullptr) {
            error = detail::openssl_error("cannot create TLS context");
            return false;
        }
        SSL_CTX_set_verify(context, SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_default_passwd_cb(context, detail::reject_encrypted_key_password);
        SSL_CTX_set_mode(context, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#ifdef TLS1_2_VERSION
        if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1) {
            error = detail::openssl_error("cannot set minimum TLS version");
            SSL_CTX_free(context);
            return false;
        }
#endif
        if (SSL_CTX_use_certificate_chain_file(context, cert_file.c_str()) != 1) {
            error = detail::openssl_error("invalid TLS certificate '" + cert_file + "'");
            SSL_CTX_free(context);
            return false;
        }
        if (SSL_CTX_use_PrivateKey_file(context, key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
            // OpenSSL can reject a mismatch while loading the key, before the
            // explicit check below. Keep a stable, useful diagnostic for both
            // malformed keys and mismatched pairs without relying on its
            // version-specific error strings.
            error = detail::openssl_error("invalid TLS private key or certificate/key mismatch '" +
                                          key_file + "'");
            SSL_CTX_free(context);
            return false;
        }
        if (SSL_CTX_check_private_key(context) != 1) {
            error = detail::openssl_error("TLS certificate and private key do not match");
            SSL_CTX_free(context);
            return false;
        }
        handle_ = context;
        return true;
#else
        error = "TLS support is unavailable (GREENCODE_TLS_USE_OPENSSL=0); "
                "rebuild with OpenSSL >= 1.1.0 and matching headers/libraries";
        return false;
#endif
    }

    bool ready() const { return handle_ != nullptr; }

    std::unique_ptr<Session> accept(int fd, std::string& error,
                                    int timeout_ms = kDefaultHandshakeTimeoutMs) const {
        return Session::accept(handle_, fd, error, timeout_ms);
    }

private:
    static bool readable_file(const std::string& path) {
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) return false;
        std::fclose(file);
        return true;
    }

    static void warn_if_key_is_group_or_world_readable(const std::string& path) {
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0) return;
        if ((info.st_mode & (S_IRGRP | S_IROTH)) != 0) {
            std::fprintf(stderr,
                         "serve: warning: TLS private key '%s' is group/other-readable; "
                         "chmod 600 is recommended\n",
                         path.c_str());
        }
    }

    ContextHandle* handle_ = nullptr;
};

}  // namespace greencode::cli::tls
