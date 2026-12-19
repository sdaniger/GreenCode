#pragma once

// Pure helpers for `greencode-cli service` (launchd on macOS, systemd user
// units on Linux) and serve-local TLS options. Header-only and side-effect
// free so tests can include it directly; command implementations live in
// service.cpp and serve.cpp.

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "greencode/core/config.hpp"

namespace greencode::cli::service {

inline const char* kLabel = "dev.greencode.serve";
inline constexpr uint16_t kDefaultPort = 47831;

// LaunchAgents dir. When GREENCODE_HOME is set (tests, isolated runs) the
// dir lives under it so nothing touches the real user session.
inline std::filesystem::path launch_agents_dir() {
    if (const char* gc_home = std::getenv("GREENCODE_HOME"); gc_home && *gc_home) {
        return std::filesystem::path(gc_home) / "Library" / "LaunchAgents";
    }
    return home_dir().parent_path() / "Library" / "LaunchAgents";
}

inline std::filesystem::path plist_path() {
    return launch_agents_dir() / (std::string(kLabel) + ".plist");
}

inline std::filesystem::path systemd_user_dir() {
    if (const char* gc_home = std::getenv("GREENCODE_HOME"); gc_home && *gc_home) {
        return std::filesystem::path(gc_home) / ".config" / "systemd" / "user";
    }
    return home_dir().parent_path() / ".config" / "systemd" / "user";
}

inline std::filesystem::path unit_path() {
    return systemd_user_dir() / (std::string(kLabel) + ".service");
}

inline std::filesystem::path log_path() {
    return home_dir() / "serve.log";
}

inline std::string xml_escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out += c; break;
        }
    }
    return out;
}

// TLS materials are serve-local configuration, kept here alongside the other
// side-effect-free service/serve helpers so the frontend and CLI parser can
// share exactly the same option spelling and env fallback.
struct ServeTlsOptions {
    std::string cert_file;
    std::string key_file;
};

inline std::string serve_tls_env(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

inline ServeTlsOptions serve_tls_options_from_env() {
    return ServeTlsOptions{serve_tls_env("GREENCODE_TLS_CERT"),
                           serve_tls_env("GREENCODE_TLS_KEY")};
}

inline bool serve_tls_requested(const ServeTlsOptions& options) {
    return !options.cert_file.empty() || !options.key_file.empty();
}

inline bool serve_tls_complete(const ServeTlsOptions& options) {
    return !options.cert_file.empty() && !options.key_file.empty();
}

// launchd environment entries. Emit either half of a pair when present: the
// serve startup pair check must see the misconfiguration and fail closed,
// rather than the generated service silently falling back to plain HTTP.
inline std::string plist_tls_environment(const ServeTlsOptions& options) {
    if (!serve_tls_requested(options)) return "";
    std::string out = "    <key>EnvironmentVariables</key>\n"
                      "    <dict>\n";
    if (!options.cert_file.empty()) {
        out += "        <key>GREENCODE_TLS_CERT</key>\n"
               "        <string>" + xml_escape(options.cert_file) + "</string>\n";
    }
    if (!options.key_file.empty()) {
        out += "        <key>GREENCODE_TLS_KEY</key>\n"
               "        <string>" + xml_escape(options.key_file) + "</string>\n";
    }
    out += "    </dict>\n";
    return out;
}

// systemd Environment= takes assignments, not shell commands. Quote the
// complete assignment when needed, escape quotes/backslashes/control bytes,
// and double percent signs so specifier expansion cannot alter a path.
inline std::string systemd_quote_assignment(const std::string& assignment) {
    bool quote = assignment.empty();
    for (unsigned char c : assignment) {
        const bool safe = std::isalnum(c) != 0 || c == '_' || c == '=' || c == '/' || c == '.' ||
                          c == '-' || c == ':' || c == '@' || c == '+';
        if (!safe) quote = true;
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string escaped;
    for (unsigned char c : assignment) {
        switch (c) {
            case '\\': escaped += "\\\\"; quote = true; break;
            case '"': escaped += "\\\""; quote = true; break;
            case '%': escaped += "%%"; quote = true; break;
            case '\n': escaped += "\\n"; quote = true; break;
            case '\r': escaped += "\\r"; quote = true; break;
            case '\t': escaped += "\\t"; quote = true; break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    escaped += "\\x";
                    escaped += kHex[(c >> 4) & 0x0f];
                    escaped += kHex[c & 0x0f];
                    quote = true;
                } else {
                    escaped += static_cast<char>(c);
                }
                break;
        }
    }
    return quote ? "\"" + escaped + "\"" : escaped;
}

inline std::string unit_tls_environment(const ServeTlsOptions& options) {
    std::string out;
    if (!options.cert_file.empty()) {
        out += "Environment=" +
               systemd_quote_assignment("GREENCODE_TLS_CERT=" + options.cert_file) + "\n";
    }
    if (!options.key_file.empty()) {
        out += "Environment=" +
               systemd_quote_assignment("GREENCODE_TLS_KEY=" + options.key_file) + "\n";
    }
    return out;
}

// launchd plist running `greencode-cli serve --port <port>` at load, kept
// alive, logging under the GreenCode home. The explicit-options overload is
// for callers that have already resolved serve-local arguments.
inline std::string plist_content(const std::string& cli_binary, uint16_t port,
                                 const ServeTlsOptions& tls_options) {
    const std::string bin = xml_escape(cli_binary);
    const std::string log = xml_escape(log_path().string());
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n<dict>\n"
           "    <key>Label</key>\n    <string>" + std::string(kLabel) + "</string>\n"
           "    <key>ProgramArguments</key>\n    <array>\n"
           "        <string>" + bin + "</string>\n"
           "        <string>serve</string>\n"
           "        <string>--port</string>\n"
           "        <string>" + std::to_string(port) + "</string>\n"
           "    </array>\n" +
           plist_tls_environment(tls_options) +
           "    <key>RunAtLoad</key>\n    <true/>\n"
           "    <key>KeepAlive</key>\n    <true/>\n"
           "    <key>StandardOutPath</key>\n    <string>" + log + "</string>\n"
           "    <key>StandardErrorPath</key>\n    <string>" + log + "</string>\n"
           "</dict>\n</plist>\n";
}

// Existing service.cpp callers automatically preserve TLS environment
// configuration. No service is installed by this header; it only renders text.
inline std::string plist_content(const std::string& cli_binary, uint16_t port) {
    return plist_content(cli_binary, port, serve_tls_options_from_env());
}

inline std::string plist_content(const std::string& cli_binary, uint16_t port,
                                 const std::string& cert_file, const std::string& key_file) {
    return plist_content(cli_binary, port, ServeTlsOptions{cert_file, key_file});
}

// systemd user unit (Linux) with the same semantics.
inline std::string unit_content(const std::string& cli_binary, uint16_t port,
                                const ServeTlsOptions& tls_options) {
    return "[Unit]\nDescription=GreenCode serve (JSON API)\nAfter=network.target\n\n"
           "[Service]\nExecStart=" + cli_binary + " serve --port " + std::to_string(port) + "\n" +
           unit_tls_environment(tls_options) +
           "Restart=always\n"
           "StandardOutput=append:" + log_path().string() + "\n"
           "StandardError=append:" + log_path().string() + "\n\n"
           "[Install]\nWantedBy=default.target\n";
}

inline std::string unit_content(const std::string& cli_binary, uint16_t port) {
    return unit_content(cli_binary, port, serve_tls_options_from_env());
}

inline std::string unit_content(const std::string& cli_binary, uint16_t port,
                                const std::string& cert_file, const std::string& key_file) {
    return unit_content(cli_binary, port, ServeTlsOptions{cert_file, key_file});
}

// Parse only options owned by `serve`; --port and --rotate remain global
// options. Both --tls-cert PATH and --tls-cert=PATH forms are accepted (and
// likewise for --tls-key). The caller applies these values over the env
// values, so an explicit serve-local path wins without discarding the other
// half of a deliberately mixed env/CLI configuration.
inline bool parse_serve_tls_options(const std::vector<std::string>& args,
                                    ServeTlsOptions& out,
                                    std::string& error) {
    out = ServeTlsOptions{};
    error.clear();
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        std::string* destination = nullptr;
        std::string attached_value;
        bool has_attached_value = false;
        if (arg == "--tls-cert" || arg == "--tls-key") {
            destination = arg == "--tls-cert" ? &out.cert_file : &out.key_file;
        } else if (arg.rfind("--tls-cert=", 0) == 0 || arg.rfind("--tls-key=", 0) == 0) {
            const size_t equals = arg.find('=');
            destination = arg.rfind("--tls-cert=", 0) == 0 ? &out.cert_file : &out.key_file;
            attached_value = arg.substr(equals + 1);
            has_attached_value = true;
        } else {
            error = "unknown serve option '" + arg + "'";
            return false;
        }

        std::string value;
        if (has_attached_value) {
            value = attached_value;
        } else {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].rfind("--", 0) == 0) {
                error = arg + " requires a path";
                return false;
            }
            value = args[++i];
        }
        if (value.empty()) {
            error = arg + " requires a non-empty path";
            return false;
        }
        *destination = value;
    }
    return true;
}

}  // namespace greencode::cli::service
