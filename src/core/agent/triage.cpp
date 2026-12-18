#include "greencode/core/agent.hpp"

namespace greencode {

std::string triage_playbook(const std::string& symptom) {
    std::string out =
        "You are triaging a problem report in GreenCode, a native coding-agent workspace.\n"
        "\n"
        "Your job in this thread is INVESTIGATION ONLY until the user explicitly confirms\n"
        "otherwise.\n"
        "\n"
        "1. Read the GreenCode state under ~/.greencode (config.toml, sessions/, and any\n"
        "   logs present) and the relevant source code in the current repository to\n"
        "   understand how the system works.\n"
        "2. "
        "If the symptom is not described yet, ask the user for it before investigating.\n"
        "   Symptom reported so far: ";
    out += symptom.empty() ? "(none provided yet)" : symptom;
    out +=
        "\n"
        "3. Narrow down the cause using read-only actions only (read, grep, glob, git\n"
        "   status/diff). Do not modify any files.\n"
        "4. Report what you found, the likely cause, and a proposed fix plan.\n"
        "5. REQUIRE explicit user confirmation before applying any fix, and before\n"
        "   posting anything externally (pull requests, comments, messages).\n";
    return out;
}

}  // namespace greencode
