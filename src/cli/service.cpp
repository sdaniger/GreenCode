#include "internal.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "service_shared.hpp"

namespace greencode::cli {
namespace {

namespace fs = std::filesystem;

// Path of the running greencode-cli binary, so an installed service runs the
// same build the user installed from.
std::string current_binary_path() {
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) == 0) {
        buf.resize(std::strlen(buf.c_str()));
        return buf;
    }
    return "";
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    return buf;
#endif
}

std::string run_capture(const std::string& command) {
    std::string out;
    FILE* pipe = ::popen(command.c_str(), "r");
    if (!pipe) return out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), pipe)) out += buf;
    ::pclose(pipe);
    return out;
}

std::string gui_domain() {
    return "gui/" + std::to_string(::getuid());
}

// Single-quotes a string for safe embedding in a shell command.
std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out += c;
        }
    }
    out += '\'';
    return out;
}

bool write_file(const fs::path& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file << content;
    return file.good();
}

int usage_service() {
    std::fprintf(stderr,
                 "usage: greencode-cli service install [--dry-run] [--port N] | status | restart | uninstall\n"
                 "macOS: launchd user agent; Linux: systemd user unit; Windows unsupported\n");
    return 2;
}

}  // namespace

int run_service(const CliOptions& opts, const Config& cfg) {
    (void)cfg;
    if (opts.sub_args.empty()) return usage_service();
    const std::string& action = opts.sub_args[0];
    if (opts.sub_args.size() > 1) return usage_service();  // flags are global; extras are errors
    const bool dry_run = opts.dry_run;
    const uint16_t port = opts.serve_port;

#ifdef _WIN32
    std::fprintf(stderr, "service: Windows is unsupported\n");
    return 1;
#elif defined(__APPLE__)
    const fs::path plist = service::plist_path();
    const std::string domain = gui_domain();
    const std::string label = service::kLabel;

    if (action == "install") {
        const std::string bin = current_binary_path();
        if (bin.empty()) {
            std::fprintf(stderr, "service: cannot resolve the running binary path\n");
            return 1;
        }
        const std::string content = service::plist_content(bin, port);
        if (dry_run) {
            std::printf("%s", content.c_str());
            return 0;
        }
        if (!write_file(plist, content)) {
            std::fprintf(stderr, "service: cannot write %s\n", plist.string().c_str());
            return 1;
        }
        const std::string out = run_capture("launchctl bootstrap " + domain + " " +
                                            shell_quote(plist.string()) + " 2>&1");
        // "service already loaded" is fine: kickstart it instead.
        if (out.find("already loaded") != std::string::npos ||
            out.find("Bootstrap failed") != std::string::npos) {
            (void)run_capture("launchctl kickstart -k " + domain + "/" + label + " 2>&1");
        }
        std::printf("installed %s (port %u)\n", plist.string().c_str(), port);
        std::printf("log: %s\n", service::log_path().string().c_str());
        return 0;
    }
    if (action == "status") {
        const bool installed = fs::exists(plist);
        std::printf("plist: %s (%s)\n", plist.string().c_str(), installed ? "present" : "not installed");
        if (installed) {
            const std::string out = run_capture("launchctl print " + domain + "/" + label + " 2>&1");
            // Surface the state line and pid when launchd knows the service.
            std::istringstream stream(out);
            std::string line;
            bool any = false;
            while (std::getline(stream, line)) {
                const size_t t = line.find_first_not_of(" \t");
                if (t == std::string::npos) continue;
                const std::string trimmed = line.substr(t);
                if (trimmed.rfind("state =", 0) == 0 || trimmed.rfind("pid =", 0) == 0) {
                    std::printf("  %s\n", trimmed.c_str());
                    any = true;
                }
            }
            if (!any) std::printf("  launchd: not loaded (or launchctl unavailable)\n");
        }
        return installed ? 0 : 1;
    }
    if (action == "restart") {
        if (!fs::exists(plist)) {
            std::fprintf(stderr, "service: not installed (%s)\n", plist.string().c_str());
            return 1;
        }
        (void)run_capture("launchctl kickstart -k " + domain + "/" + label + " 2>&1");
        std::printf("restarted %s\n", label.c_str());
        return 0;
    }
    if (action == "uninstall") {
        if (fs::exists(plist)) {
            (void)run_capture("launchctl bootout " + domain + "/" + label + " 2>&1");
            std::error_code ec;
            fs::remove(plist, ec);
        }
        std::printf("uninstalled %s\n", label.c_str());
        return 0;
    }
    return usage_service();
#else
    const fs::path unit = service::unit_path();
    const std::string label = service::kLabel;

    if (action == "install") {
        const std::string bin = current_binary_path();
        if (bin.empty()) {
            std::fprintf(stderr, "service: cannot resolve the running binary path\n");
            return 1;
        }
        const std::string content = service::unit_content(bin, port);
        if (dry_run) {
            std::printf("%s", content.c_str());
            return 0;
        }
        if (!write_file(unit, content)) {
            std::fprintf(stderr, "service: cannot write %s\n", unit.string().c_str());
            return 1;
        }
        (void)run_capture("systemctl --user daemon-reload 2>&1");
        (void)run_capture("systemctl --user enable --now " + label + " 2>&1");
        std::printf("installed %s (port %u)\n", unit.string().c_str(), port);
        return 0;
    }
    if (action == "status") {
        const bool installed = fs::exists(unit);
        std::printf("unit: %s (%s)\n", unit.string().c_str(), installed ? "present" : "not installed");
        if (installed) {
            const std::string out = run_capture("systemctl --user is-active " + label + " 2>&1");
            std::printf("  state: %s", out.c_str());
            if (out.empty() || out.back() != '\n') std::printf("\n");
        }
        return installed ? 0 : 1;
    }
    if (action == "restart") {
        if (!fs::exists(unit)) {
            std::fprintf(stderr, "service: not installed (%s)\n", unit.string().c_str());
            return 1;
        }
        (void)run_capture("systemctl --user restart " + label + " 2>&1");
        std::printf("restarted %s\n", label.c_str());
        return 0;
    }
    if (action == "uninstall") {
        if (fs::exists(unit)) {
            (void)run_capture("systemctl --user disable --now " + label + " 2>&1");
            std::error_code ec;
            fs::remove(unit, ec);
        }
        std::printf("uninstalled %s\n", label.c_str());
        return 0;
    }
    return usage_service();
#endif
}

}  // namespace greencode::cli
