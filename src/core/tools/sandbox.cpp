#include "internal.hpp"

#include <unistd.h>

namespace greencode {
namespace {

std::string sandbox_quote(const std::filesystem::path& path) {
    const std::string value = path.generic_string();
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back('"');
    for (const char c : value) {
        if (c == '\\' || c == '"') quoted.push_back('\\');
        if (static_cast<unsigned char>(c) < 0x20) quoted.push_back(' ');
        else quoted.push_back(c);
    }
    quoted.push_back('"');
    return quoted;
}

}  // namespace

std::vector<std::string> ShellSandbox::wrap_command(
    std::string_view shell_cmd,
    const std::filesystem::path& cwd,
    bool enable_sandbox) {
    const std::string command(shell_cmd);
#ifdef __APPLE__
    if (enable_sandbox && ::access("/usr/bin/sandbox-exec", X_OK) == 0) {
        std::error_code ec;
        std::filesystem::path absolute_cwd = std::filesystem::absolute(cwd, ec);
        if (ec) absolute_cwd = cwd;
        absolute_cwd = absolute_cwd.lexically_normal();

        // The final write rule is deliberately narrower than the preceding
        // denial: reads and process creation remain available to the shell,
        // while network and all non-whitelisted writes are refused.
        std::string profile =
            "(version 1)\n"
            "(allow default)\n"
            "(allow file-read*)\n"
            "(deny network*)\n"
            "(deny file-write*)\n"
            "(allow file-write* (subpath " + sandbox_quote(absolute_cwd) + ")"
            " (subpath \"/tmp\") (subpath \"/private/tmp\")"
            " (literal \"/dev/null\"))\n";
        return {"/usr/bin/sandbox-exec", "-p", std::move(profile), "/bin/sh", "-c", command};
    }
#else
    (void)enable_sandbox;
    (void)cwd;
#endif
    return {"/bin/sh", "-c", command};
}

}  // namespace greencode
