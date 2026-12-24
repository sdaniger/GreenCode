#include "greencode/core/agent.hpp"

#include "greencode/core/git.hpp"
#include "greencode/core/workspace_meta.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace greencode {
namespace {

namespace fs = std::filesystem;
constexpr size_t kDocumentCap = 16 * 1024;
constexpr size_t kContextCap = 64 * 1024;

std::string trim(std::string_view value) {
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) ++first;
    size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) --last;
    return std::string(value.substr(first, last - first));
}

size_t utf8_cut(std::string_view value, size_t maximum) {
    if (maximum >= value.size()) return value.size();
    size_t cut = maximum;
    while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xc0) == 0x80) --cut;
    return cut;
}

std::string bounded(std::string_view value, size_t maximum) {
    if (value.size() <= maximum) return std::string(value);
    const std::string marker = "... [truncated]";
    if (marker.size() >= maximum) return std::string(marker.substr(0, maximum));
    std::string result = std::string(value.substr(0, utf8_cut(value, maximum - marker.size())));
    result += marker;
    return result;
}

struct Document {
    std::string text;
    bool truncated = false;
    bool binary = false;
};

Document read_document(const fs::path& path, size_t cap) {
    Document document;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return document;
    std::array<char, 4096> buffer{};
    while (stream && document.text.size() <= cap) {
        stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = stream.gcount();
        if (count <= 0) break;
        const size_t remaining = cap + 1 - document.text.size();
        const size_t take = std::min<size_t>(static_cast<size_t>(count), remaining);
        document.text.append(buffer.data(), take);
        if (take < static_cast<size_t>(count)) {
            document.truncated = true;
            break;
        }
    }
    if (document.text.size() > cap) {
        document.text.resize(utf8_cut(document.text, cap));
        document.truncated = true;
    }
    for (const unsigned char c : document.text) {
        if (c == 0) {
            document.binary = true;
            break;
        }
    }
    return document;
}

void append_context(std::string& context, std::string_view section) {
    if (context.size() >= kContextCap || section.empty()) return;
    const size_t remaining = kContextCap - context.size();
    if (section.size() <= remaining) {
        context.append(section);
    } else {
        const std::string marker = "\n... [context truncated] ...\n";
        const size_t keep = remaining > marker.size() ? remaining - marker.size() : 0;
        context.append(section.substr(0, utf8_cut(section, keep)));
        context.append(marker.substr(0, kContextCap - context.size()));
    }
}

std::string operating_system() {
#if defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#elif defined(_WIN32)
    return "Windows";
#else
    return "Unix";
#endif
}

std::string base_prompt(const fs::path& cwd) {
    std::string prompt =
        "You are GreenCode, a concise Ponytail-style engineering agent. "
        "Make the smallest complete change, reuse existing code and platform APIs, "
        "and finish the requested work rather than merely describing a next step.\n"
        "Read files before editing them, preserve existing style, update affected callers, "
        "and never weaken validation, security, accessibility, or error handling to save code.\n"
        "Verify with the narrowest relevant test or compile check; report any check you could not run "
        "and any known risk. Batch independent reads and keep tool output bounded.\n";
    prompt += "\nEnvironment:\n- OS: " + operating_system() + "\n- Working directory: " + cwd.generic_string() + "\n";
    const std::string branch = git::current_branch(cwd);
    if (!branch.empty()) prompt += "- Git branch: " + branch + "\n";
    return prompt;
}

std::vector<fs::path> instruction_directories(const fs::path& cwd) {
    std::error_code ec;
    fs::path current = fs::absolute(cwd, ec);
    if (ec) current = cwd;
    current = current.lexically_normal();
    std::optional<fs::path> repository = git::repo_root(current);
    fs::path home = user_home_dir();
    if (home.empty()) {
        if (const char* value = std::getenv("HOME")) home = value;
    }

    std::vector<fs::path> directories;
    for (size_t depth = 0; depth < 128; ++depth) {
        directories.push_back(current);
        if (repository && current == repository->lexically_normal()) break;
        if (!repository && !home.empty() && current == home.lexically_normal()) break;
        const fs::path parent = current.parent_path();
        if (parent.empty() || parent == current) break;
        current = parent;
    }
    std::reverse(directories.begin(), directories.end());
    return directories;
}

}  // namespace

std::string build_system_prompt(const Config& cfg, const std::filesystem::path& cwd) {
    std::error_code cwd_ec;
    const fs::path absolute_cwd = cwd.empty() ? fs::current_path(cwd_ec) : cwd;
    const bool is_subagent = cfg.raw_extra.get_int("_delegate_depth", 0) > 0;
    std::string prompt = cfg.system_prompt ? *cfg.system_prompt : base_prompt(absolute_cwd);
    if (!cfg.system_prompt && !is_subagent) {
        std::string harnesses = "native";
        for (const auto& b : cfg.backends) {
            if (b.available && b.enabled && !b.name.empty() && b.name != "native") {
                harnesses += ", " + b.name;
            }
        }
        prompt += "\nSubagents & Cross-Harness Delegation:\n"
                  "- Available harnesses: " + harnesses + "\n"
                  "- Use `spawn_subagent` ({prompt, role?, backend?, model?, mode?, worktree?}) "
                  "to delegate a focused subtask to another harness or native agent, or "
                  "`spawn_subagents` ({agents: [...]}) to run multiple subagents in parallel. "
                  "Omit `model` for external harnesses unless overriding their default.\n";
    }
    std::string context;

    if (cfg.context_files) {
        std::set<std::string> seen;
        for (const auto& directory : instruction_directories(absolute_cwd)) {
            for (const char* name : {"AGENTS.md", "CLAUDE.md", "GREENCODE.md"}) {
                const fs::path path = directory / name;
                const std::string key = path.lexically_normal().generic_string();
                if (!seen.insert(key).second) continue;
                Document document = read_document(path, kDocumentCap);
                if (document.text.empty() || document.binary) continue;
                std::string section = "\n\n# Project instructions (" + key + ")\n" + trim(document.text);
                if (document.truncated) section += "\n... [file truncated] ...";
                section += "\n";
                append_context(context, section);
            }
        }
    }

    if (cfg.skills_enabled && !is_subagent) {
        try {
            const auto skills = discover_skills(absolute_cwd);
            size_t count = 0;
            for (const auto& skill : skills) {
                if (count++ >= 32) break;
                const std::string description = bounded(trim(skill.description), 256);
                append_context(context, "\n\n# Skill: " + skill.name + "\n" + description +
                    "\nPath: " + skill.path.generic_string() + "\n");
            }
        } catch (const std::exception&) {
            // Discovery is optional context; a broken skill must not prevent a turn.
        }
    }

    if (cfg.rules_enabled) {
        try {
            const auto rules = discover_rules(absolute_cwd);
            size_t count = 0;
            for (const auto& rule : rules) {
                if (count++ >= 32) break;
                Document document{rule.content, false, false};
                if (document.text.size() > kDocumentCap) {
                    document.text = bounded(document.text, kDocumentCap);
                    document.truncated = true;
                }
                if (document.text.empty()) continue;
                std::string section = "\n\n# Rule: " + rule.name + " (" + rule.path.generic_string() + ")\n" +
                    trim(document.text) + "\n";
                if (document.truncated) section += "... [rule truncated] ...\n";
                append_context(context, section);
            }
        } catch (const std::exception&) {
            // Rules are additive context and are allowed to be unavailable.
        }
    }

    prompt += context;
    if (cfg.append_system_prompt && !cfg.append_system_prompt->empty()) {
        if (!prompt.empty()) prompt += "\n\n";
        prompt += *cfg.append_system_prompt;
    }
    if (cfg.computer_use && operating_system() == "macOS") {
        prompt += "\n\n# Computer use\n"
                  "The computer tool is available on macOS. Prefer semantic Accessibility actions in the background first: "
                  "list_apps, get_state (returns ax-N refs), click_ref, set_value, invoke_menu, activate_window, "
                  "move_window, verify_state, and run (batch 1..20 steps with a single optional final screenshot). "
                  "For visual/display workflows, start with create_display for an isolated virtual display; "
                  "use list_displays and use_display only when the user explicitly asks to operate a physical display. "
                  "Pass the returned display_id to every target action. Read the latest screenshot before choosing "
                  "coordinates: coordinates are pixels in that image, including after zoom, not display points. "
                  "Mutating actions return a fresh screenshot by default; use screenshot:false only when the next "
                  "step does not need visual confirmation. Never claim an action succeeded without checking its result. "
                  "If computer_input_paused is returned, stop immediately and wait for the user to resume control.\n";
    }
    return prompt;
}

}  // namespace greencode
