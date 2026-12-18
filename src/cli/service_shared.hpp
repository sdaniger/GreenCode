#pragma once

// Pure helpers for `greencode-cli service` (launchd on macOS, systemd user
// units on Linux). Header-only and side-effect free so tests can include it
// directly; the command implementation lives in service.cpp.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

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

// launchd plist running `greencode-cli serve --port <port>` at load, kept
// alive, logging under the GreenCode home.
inline std::string plist_content(const std::string& cli_binary, uint16_t port) {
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
           "    </array>\n"
           "    <key>RunAtLoad</key>\n    <true/>\n"
           "    <key>KeepAlive</key>\n    <true/>\n"
           "    <key>StandardOutPath</key>\n    <string>" + log + "</string>\n"
           "    <key>StandardErrorPath</key>\n    <string>" + log + "</string>\n"
           "</dict>\n</plist>\n";
}

// systemd user unit (Linux) with the same semantics.
inline std::string unit_content(const std::string& cli_binary, uint16_t port) {
    return "[Unit]\nDescription=GreenCode serve (JSON API)\nAfter=network.target\n\n"
           "[Service]\nExecStart=" + cli_binary + " serve --port " + std::to_string(port) + "\n"
           "Restart=always\n"
           "StandardOutput=append:" + log_path().string() + "\n"
           "StandardError=append:" + log_path().string() + "\n\n"
           "[Install]\nWantedBy=default.target\n";
}

}  // namespace greencode::cli::service
