#include "internal.hpp"

#include "greencode/core/git.hpp"

#include <future>
#include <regex>
#include <set>

namespace greencode::tools_internal {
namespace {

const std::set<std::string>& skipped_directories() {
    static const std::set<std::string> skipped{".git", "node_modules", "target", "build"};
    return skipped;
}

std::string regex_literal(char c) {
    switch (c) {
        case '^': case '$': case '\\': case '.': case '|': case '(': case ')':
        case '[': case ']': case '{': case '}': case '*': case '+': case '?':
            return std::string("\\") + c;
        default:
            return std::string(1, c);
    }
}

std::optional<std::regex> compile_glob(std::string_view raw_pattern) {
    std::string pattern(raw_pattern);
    while (pattern.rfind("./", 0) == 0) pattern.erase(0, 2);
    if (pattern.empty()) return std::nullopt;
    std::string expression = "^";
    for (size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '*') {
            if (i + 1 < pattern.size() && pattern[i + 1] == '*') {
                while (i + 1 < pattern.size() && pattern[i + 1] == '*') ++i;
                if (i + 1 < pattern.size() && pattern[i + 1] == '/') {
                    expression += "(.*/)?";
                    ++i;
                } else {
                    expression += ".*";
                }
            } else {
                expression += "[^/]*";
            }
        } else if (c == '?') {
            expression += "[^/]";
        } else {
            expression += regex_literal(c);
        }
    }
    expression += "$";
    try {
        return std::regex(expression, std::regex::ECMAScript);
    } catch (const std::regex_error&) {
        return std::nullopt;
    }
}

bool glob_matches(const std::regex& regex, std::string_view pattern, const fs::path& relative) {
    const std::string path = relative.generic_string();
    if (std::regex_match(path, regex)) return true;
    // A pattern without a slash is a filename pattern, which is useful for
    // recursive searches such as `*.cpp` as well as root-only globs.
    return pattern.find('/') == std::string_view::npos &&
        std::regex_match(relative.filename().generic_string(), regex);
}

std::vector<fs::path> collect_files(const fs::path& root) {
    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_regular_file(root, ec) && !ec) {
        files.push_back(root);
        return files;
    }
    if (!fs::is_directory(root, ec) || ec) return files;

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const auto entry = *it;
        std::error_code type_ec;
        if (entry.is_directory(type_ec) && !type_ec) {
            if (skipped_directories().count(entry.path().filename().generic_string()) != 0)
                it.disable_recursion_pending();
        } else if (entry.is_regular_file(type_ec) && !type_ec) {
            files.push_back(entry.path());
        }
        it.increment(ec);
    }
    std::sort(files.begin(), files.end(), [](const fs::path& left, const fs::path& right) {
        return left.generic_string() < right.generic_string();
    });
    return files;
}

fs::path relative_path(const fs::path& path, const fs::path& root) {
    std::error_code ec;
    if (fs::is_regular_file(root, ec) && !ec) return path.filename();
    fs::path relative = path.lexically_relative(root);
    if (relative.empty() || relative == ".") relative = path.filename();
    return relative;
}

std::string relative_name(const fs::path& path, const fs::path& root) {
    return relative_path(path, root).generic_string();
}

ToolOutput glob_files(const Json& input, ToolContext& ctx) {
    const auto pattern = required_string(input, {"pattern", "glob"});
    if (!pattern) return tool_error("glob requires a non-empty pattern");
    const std::string raw_path = first_string(input, {"path", "file_path"});
    const fs::path root = raw_path.empty() ? context_cwd(ctx) : resolve_path(ctx, raw_path);
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return tool_error("Search path does not exist: " + root.string());
    const auto regex = compile_glob(*pattern);
    if (!regex) return tool_error("Invalid glob pattern: " + *pattern);

    std::string output;
    size_t matches = 0;
    for (const auto& file : collect_files(root)) {
        const fs::path relative = relative_path(file, root);
        if (!glob_matches(*regex, *pattern, relative)) continue;
        output += relative_name(file, root) + "\n";
        ++matches;
        if (matches >= 5000 || output.size() >= kOutputCap) break;
    }
    if (output.size() > kOutputCap) output = cap_end(output, kOutputCap, "\n... [glob output truncated] ...\n");
    return tool_ok(std::move(output));
}

ToolOutput grep_files(const Json& input, ToolContext& ctx) {
    const auto pattern = required_string(input, {"pattern", "query"});
    if (!pattern) return tool_error("grep requires a non-empty pattern");
    const std::string raw_path = first_string(input, {"path", "file_path"});
    const fs::path root = raw_path.empty() ? context_cwd(ctx) : resolve_path(ctx, raw_path);
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return tool_error("Search path does not exist: " + root.string());

    bool use_regex = input.get_bool("regex", true);
    if (input.get_bool("literal", false) || input.get_bool("fixed_strings", false) ||
        input.get_bool("substring", false)) use_regex = false;
    std::optional<std::regex> regex;
    if (use_regex) {
        try {
            auto flags = std::regex::ECMAScript;
            if (input.get_bool("ignore_case", false) || !input.get_bool("case_sensitive", true)) flags |= std::regex::icase;
            regex.emplace(*pattern, flags);
        } catch (const std::regex_error& error) {
            return tool_error("Invalid regular expression: " + std::string(error.what()));
        }
    }

    std::optional<std::regex> filter;
    const std::string glob = first_string(input, {"glob", "file_glob"});
    if (!glob.empty()) {
        filter = compile_glob(glob);
        if (!filter) return tool_error("Invalid glob filter: " + glob);
    }

    int64_t requested_max = input.get_int("max_matches", 200);
    if (requested_max <= 0) requested_max = 200;
    const size_t max_matches = static_cast<size_t>(std::min<int64_t>(requested_max, 200));
    size_t matches = 0;
    std::string output;

    for (const auto& file : collect_files(root)) {
        if (matches >= max_matches) break;
        const fs::path relative = relative_path(file, root);
        if (filter && !glob_matches(*filter, glob, relative)) continue;
        std::ifstream stream(file, std::ios::binary);
        if (!stream) continue;
        std::string line;
        size_t line_number = 0;
        bool binary = false;
        while (std::getline(stream, line)) {
            ++line_number;
            if (binary_bytes(line)) {
                binary = true;
                break;
            }
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const bool matched = use_regex ? std::regex_search(line, *regex) : line.find(*pattern) != std::string::npos;
            if (!matched) continue;
            output += display_path(file, context_cwd(ctx)) + ":" + std::to_string(line_number) + ":" + line + "\n";
            ++matches;
            if (matches >= max_matches) break;
        }
        (void)binary;
    }
    if (output.size() > kOutputCap) output = cap_end(output, kOutputCap, "\n... [grep output truncated] ...\n");
    return tool_ok(std::move(output));
}

ToolOutput git_status(const Json& input, ToolContext& ctx) {
    (void)input;
    auto result = greencode::git::status(context_cwd(ctx));
    if (!result) return tool_error(result.err);
    const auto& status = result.value();
    if (!status.is_repo) return tool_ok("Not a git repository: " + context_cwd(ctx).string());
    std::string output = "Branch: " + status.branch + "\n";
    if (!status.upstream.empty()) output += "Upstream: " + status.upstream + "\n";
    output += "Ahead: " + std::to_string(status.ahead) + " Behind: " + std::to_string(status.behind) + "\n";
    for (const auto& file : status.files) {
        output += file.index_status;
        output += file.worktree_status;
        output += " " + file.path;
        if (file.additions != 0 || file.deletions != 0)
            output += " (+" + std::to_string(file.additions) + "/-" + std::to_string(file.deletions) + ")";
        if (file.untracked) output += " [untracked]";
        output += "\n";
    }
    return tool_ok(cap_end(output, kOutputCap, "\n... [status truncated] ...\n"));
}

ToolOutput git_diff(const Json& input, ToolContext& ctx) {
    const std::string file = first_string(input, {"path", "file_path"});
    std::optional<std::string_view> file_view;
    if (!file.empty()) file_view.emplace(file);
    auto result = greencode::git::diff(context_cwd(ctx), file_view, input.get_bool("staged", false));
    if (!result) return tool_error(result.err);
    if (result.value().empty()) return tool_ok("No differences.");
    return tool_ok(cap_head_tail(result.value(), kOutputCap));
}

bool parse_todos(const Json& input, std::vector<TodoItem>& todos, std::string& error) {
    const Json* list = nullptr;
    if (input.is_array()) list = &input;
    else if (input["todos"].is_array()) list = &input["todos"];
    else if (input["items"].is_array()) list = &input["items"];
    else if (input["todo"].is_array()) list = &input["todo"];
    if (list == nullptr) {
        error = "todo_write requires a todos array";
        return false;
    }
    if (list->as_array().size() > 1000) {
        error = "todo_write accepts at most 1000 items";
        return false;
    }
    size_t index = 0;
    for (const Json& value : list->as_array()) {
        ++index;
        TodoItem item;
        if (value.is_string()) {
            item.content = value.as_string();
        } else if (value.is_object()) {
            item.id = value.get_str("id");
            item.content = value.get_str("content", value.get_str("text"));
            item.status = value.get_str("status", "pending");
            item.priority = value.get_str("priority", "medium");
        } else {
            error = "Each todo must be a string or an object";
            return false;
        }
        if (item.content.empty()) {
            error = "Todo item " + std::to_string(index) + " has empty content";
            return false;
        }
        if (item.id.empty()) item.id = "todo-" + std::to_string(index);
        if (item.status != "pending" && item.status != "in_progress" &&
            item.status != "needs_you" && item.status != "completed" &&
            item.status != "cancelled") {
            error = "Invalid todo status: " + item.status;
            return false;
        }
        todos.push_back(std::move(item));
    }
    return true;
}

ToolOutput todo_write(const Json& input, ToolContext& ctx) {
    std::vector<TodoItem> todos;
    std::string error;
    if (!parse_todos(input, todos, error)) return tool_error(error);
    try {
        WorkspaceDb db;
        auto saved = db.save_todos(ctx.session_id, todos);
        if (!saved) return tool_error(saved.err);
    } catch (const std::exception& exception) {
        return tool_error("Unable to save todos: " + std::string(exception.what()));
    }
    std::string output = "Saved " + std::to_string(todos.size()) + " todo items";
    if (!ctx.session_id.empty()) output += " for " + ctx.session_id;
    output += ".\n";
    for (const auto& todo : todos)
        output += todo.id + " [" + todo.status + "] " + todo.content + "\n";
    return tool_ok(cap_end(output, kOutputCap, "\n... [todo output truncated] ...\n"));
}

ToolOutput ask_user_exec(const Json& input, ToolContext& ctx) {
    const std::string question = first_string(input, {"question", "prompt"});
    if (question.empty()) return tool_error("ask_user requires a non-empty question");
    if (!ctx.events) return tool_error("ask_user requires an interactive session");

    const Json& opts = input["options"];
    const bool allow_custom = input["allow_custom"].is_bool() ? input["allow_custom"].as_bool() : true;
    Json payload = make_object({
        {"options", opts.is_array() ? opts : Json(Json::Array{})},
        {"allow_custom", Json(allow_custom)},
    });

    auto reply = std::make_shared<std::promise<std::string>>();
    auto fut = reply->get_future();

    Event ev;
    ev.kind = Event::Kind::QuestionRequest;
    ev.name = "ask_user";
    ev.text = question;
    ev.input = std::move(payload);
    ev.question_reply = reply;
    ctx.events->push(std::move(ev));

    while (fut.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (ctx.cancel_flag && ctx.cancel_flag->load(std::memory_order_acquire)) {
            try {
                reply->set_value("");
            } catch (const std::future_error&) {}
            return tool_error("Question cancelled");
        }
    }

    const std::string ans = fut.get();
    if (ans.empty()) return tool_ok("User dismissed the question.");
    return tool_ok("User answered: " + ans);
}

}  // namespace

std::unique_ptr<ITool> make_glob_tool() {
    ToolDef def{"glob", "Recursively list files matching a glob with *, **, and ?; dependency and VCS directories are skipped.",
        make_schema({{"pattern", string_schema()}, {"path", string_schema()}}, {"pattern"})};
    return std::make_unique<BasicTool>(std::move(def), false, glob_files, [](const Json& input) {
        return "glob " + input.get_str("pattern");
    });
}

std::unique_ptr<ITool> make_grep_tool() {
    ToolDef def{"grep", "Search file contents with a regex (or literal substring), returning file:line:text matches (max 200).",
        make_schema({{"pattern", string_schema()}, {"path", string_schema()}, {"glob", string_schema()},
            {"regex", boolean_schema()}, {"ignore_case", boolean_schema()}, {"max_matches", integer_schema()}}, {"pattern"})};
    return std::make_unique<BasicTool>(std::move(def), false, grep_files, [](const Json& input) {
        return "grep " + input.get_str("pattern");
    });
}

std::unique_ptr<ITool> make_git_status_tool() {
    ToolDef def{"git_status", "Show the current git branch, upstream, and working-tree changes.", make_schema({})};
    return std::make_unique<BasicTool>(std::move(def), false, git_status, [](const Json&) { return "git_status"; });
}

std::unique_ptr<ITool> make_git_diff_tool() {
    ToolDef def{"git_diff", "Show a git diff, optionally for one path or only staged changes.",
        make_schema({{"path", string_schema()}, {"staged", boolean_schema()}})};
    return std::make_unique<BasicTool>(std::move(def), false, git_diff, [](const Json& input) {
        return "git_diff " + input.get_str("path");
    });
}

std::unique_ptr<ITool> make_todo_write_tool() {
    ToolDef def{"todo_write", "Replace the session's todo list and persist it in the workspace database.",
        make_schema({{"todos", make_object({{"type", Json("array")}})}}, {"todos"})};
    return std::make_unique<BasicTool>(std::move(def), true, todo_write, [](const Json&) { return "todo_write"; });
}

std::unique_ptr<ITool> make_ask_user_tool() {
    ToolDef def{
        "ask_user",
        "Ask the user a clarifying question with optional choices.",
        make_schema({
            {"question", string_schema()},
            {"options", make_object({{"type", Json("array")}})},
            {"allow_custom", boolean_schema()},
        }, {"question"})};
    return std::make_unique<BasicTool>(std::move(def), false, ask_user_exec, [](const Json& input) {
        return "ask_user " + first_string(input, {"question", "prompt"});
    });
}

}  // namespace greencode::tools_internal
