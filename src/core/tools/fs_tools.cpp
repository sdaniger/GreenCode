#include "internal.hpp"

#include <map>
#include <set>

namespace greencode::tools_internal {
namespace {

struct EditSpec {
    fs::path path;
    std::string old_string;
    std::string new_string;
    bool replace_all = false;
};

size_t occurrence_count(std::string_view text, std::string_view needle) {
    if (needle.empty()) return 0;
    size_t count = 0;
    size_t position = 0;
    while ((position = text.find(needle, position)) != std::string_view::npos) {
        ++count;
        position += needle.size();
    }
    return count;
}

bool apply_edit(std::string& text, const EditSpec& edit, std::string& error) {
    if (edit.old_string.empty()) {
        error = "old_string must not be empty";
        return false;
    }
    const size_t count = occurrence_count(text, edit.old_string);
    if (count == 0) {
        error = "old_string was not found in " + edit.path.string();
        return false;
    }
    if (!edit.replace_all && count != 1) {
        error = "old_string is ambiguous in " + edit.path.string() + " (found " +
            std::to_string(count) + " matches; set replace_all to true to replace all)";
        return false;
    }

    if (edit.replace_all) {
        size_t position = 0;
        while ((position = text.find(edit.old_string, position)) != std::string::npos) {
            text.replace(position, edit.old_string.size(), edit.new_string);
            position += edit.new_string.empty() ? 0 : edit.new_string.size();
            if (edit.new_string.empty() && position > text.size()) break;
        }
    } else {
        const size_t position = text.find(edit.old_string);
        text.replace(position, edit.old_string.size(), edit.new_string);
    }
    return true;
}

std::string path_summary(const Json& input) {
    const std::string path = first_string(input, {"path", "file_path", "file"});
    return path.empty() ? std::string("file") : path;
}

ToolOutput read_file(const Json& input, ToolContext& ctx) {
    const auto raw_path = required_string(input, {"path", "file_path", "file"});
    if (!raw_path) return tool_error("read requires a non-empty path");
    const fs::path path = resolve_path(ctx, *raw_path);
    auto bytes = read_bytes(path);
    if (!bytes) return tool_error(bytes.err);
    if (binary_bytes(bytes.value())) return tool_error("Binary file cannot be read as text: " + path.string());

    int64_t offset = input.get_int("offset", 1);
    int64_t limit = input.get_int("limit", 250);
    if (offset < 1) return tool_error("offset is 1-based and must be at least 1");
    if (limit < 0) return tool_error("limit must not be negative");
    if (limit == 0) return tool_ok("");

    std::istringstream stream(bytes.value());
    std::string line;
    std::string output;
    size_t line_number = 0;
    size_t emitted = 0;
    bool truncated = false;
    const std::string marker = "\n... [read output truncated] ...\n";

    while (std::getline(stream, line)) {
        ++line_number;
        if (line_number < static_cast<size_t>(offset)) continue;
        if (emitted >= static_cast<size_t>(limit)) {
            truncated = true;
            break;
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string formatted = std::to_string(line_number) + ": " + line + "\n";
        if (output.size() + formatted.size() > kReadCap) {
            output = cap_end(output + formatted, kReadCap, marker);
            truncated = true;
            break;
        }
        output += formatted;
        ++emitted;
    }

    if (truncated && output.size() + marker.size() <= kReadCap &&
        output.find("[read output truncated]") == std::string::npos) {
        output += marker;
    } else if (truncated && output.find("[read output truncated]") == std::string::npos) {
        output = cap_end(output, kReadCap, marker);
    }
    return tool_ok(std::move(output));
}

ToolOutput write_file(const Json& input, ToolContext& ctx) {
    const auto raw_path = required_string(input, {"path", "file_path", "file"});
    if (!raw_path) return tool_error("write requires a non-empty path");
    if (!input["content"].is_string()) return tool_error("write requires content as a string");
    const fs::path path = resolve_path(ctx, *raw_path);
    const std::string& content = input["content"].as_string();
    auto written = write_bytes(path, content);
    if (!written) return tool_error(written.err);
    return tool_ok("Wrote " + std::to_string(content.size()) + " bytes and " +
        std::to_string(line_count(content)) + " lines to " + path.string());
}

ToolOutput edit_file(const Json& input, ToolContext& ctx) {
    const auto raw_path = required_string(input, {"path", "file_path", "file"});
    if (!raw_path) return tool_error("edit requires a non-empty path");
    if (!input["old_string"].is_string() || !input["new_string"].is_string()) {
        return tool_error("edit requires old_string and new_string strings");
    }
    EditSpec edit{resolve_path(ctx, *raw_path), input["old_string"].as_string(),
        input["new_string"].as_string(), input.get_bool("replace_all", false)};
    auto original = read_bytes(edit.path);
    if (!original) return tool_error(original.err);
    if (binary_bytes(original.value())) return tool_error("Cannot edit a binary file: " + edit.path.string());
    std::string updated = original.value();
    std::string error;
    if (!apply_edit(updated, edit, error)) return tool_error(error);
    auto written = write_bytes(edit.path, updated, false);
    if (!written) return tool_error(written.err);
    return tool_ok("Applied 1 edit to " + edit.path.string() + " (" +
        std::to_string(updated.size()) + " bytes written)");
}

ToolOutput multi_edit_file(const Json& input, ToolContext& ctx) {
    const Json& edit_list = input["edits"];
    if (!edit_list.is_array() || edit_list.as_array().empty()) {
        return tool_error("multi_edit requires a non-empty edits array");
    }
    if (edit_list.as_array().size() > 512) return tool_error("multi_edit accepts at most 512 edits");

    const std::string default_path = first_string(input, {"path", "file_path", "file"});
    std::vector<EditSpec> edits;
    edits.reserve(edit_list.as_array().size());
    for (const Json& value : edit_list.as_array()) {
        if (!value.is_object()) return tool_error("Each multi_edit entry must be an object");
        std::string raw_path = first_string(value, {"path", "file_path", "file"});
        if (raw_path.empty()) raw_path = default_path;
        if (raw_path.empty()) return tool_error("Each multi_edit entry needs a path or a top-level path");
        if (!value["old_string"].is_string() || !value["new_string"].is_string()) {
            return tool_error("Each multi_edit entry requires old_string and new_string strings");
        }
        edits.push_back(EditSpec{resolve_path(ctx, raw_path), value["old_string"].as_string(),
            value["new_string"].as_string(), value.get_bool("replace_all", false)});
    }

    std::map<fs::path, std::string> originals;
    std::map<fs::path, std::string> updated;
    for (const auto& edit : edits) {
        if (originals.find(edit.path) != originals.end()) continue;
        auto bytes = read_bytes(edit.path);
        if (!bytes) return tool_error(bytes.err);
        if (binary_bytes(bytes.value())) return tool_error("Cannot edit a binary file: " + edit.path.string());
        originals.emplace(edit.path, bytes.value());
        updated.emplace(edit.path, std::move(bytes.value()));
    }

    // All matching and replacement happens in memory first. No file is touched if
    // any edit is missing, ambiguous, or otherwise invalid.
    for (const auto& edit : edits) {
        std::string error;
        if (!apply_edit(updated[edit.path], edit, error)) return tool_error(error);
    }

    std::vector<fs::path> written_paths;
    size_t changed_files = 0;
    for (const auto& entry : updated) {
        if (entry.second == originals[entry.first]) continue;
        auto result = write_bytes(entry.first, entry.second, false);
        if (!result) {
            std::string rollback_error;
            for (const auto& path : written_paths) {
                auto rollback = write_bytes(path, originals[path], false);
                if (!rollback) rollback_error += "; rollback failed for " + path.string() + ": " + rollback.err;
            }
            return tool_error(result.err + rollback_error);
        }
        written_paths.push_back(entry.first);
        ++changed_files;
    }
    return tool_ok("Applied " + std::to_string(edits.size()) + " edits across " +
        std::to_string(changed_files) + " files");
}

ToolOutput list_directory(const Json& input, ToolContext& ctx) {
    const std::string raw_path = first_string(input, {"path", "file_path", "file"});
    const fs::path path = raw_path.empty() ? context_cwd(ctx) : resolve_path(ctx, raw_path);
    std::error_code ec;
    if (!fs::is_directory(path, ec) || ec) return tool_error("Not a readable directory: " + path.string());

    std::vector<fs::directory_entry> entries;
    fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator end;
    if (ec) return tool_error("Unable to list " + path.string() + ": " + ec.message());
    while (it != end) {
        entries.push_back(*it);
        it.increment(ec);
        if (ec) return tool_error("Unable to list " + path.string() + ": " + ec.message());
    }
    std::sort(entries.begin(), entries.end(), [](const auto& left, const auto& right) {
        return left.path().filename().generic_string() < right.path().filename().generic_string();
    });

    std::string output;
    for (const auto& entry : entries) {
        std::error_code type_ec;
        const bool directory = entry.is_directory(type_ec) && !type_ec;
        std::string name = entry.path().filename().generic_string();
        if (directory) {
            output += name + "/\n";
        } else {
            std::error_code size_ec;
            const uintmax_t size = entry.file_size(size_ec);
            output += name + "\t";
            if (size_ec) output += "unknown size";
            else output += std::to_string(size) + " bytes";
            output += "\n";
        }
        if (output.size() > kOutputCap) return tool_ok(cap_end(output, kOutputCap, "\n... [listing truncated] ...\n"));
    }
    return tool_ok(std::move(output));
}

}  // namespace

std::unique_ptr<ITool> make_read_tool() {
    ToolDef def{"read", "Read a UTF-8 text file with 1-based line numbers. offset is the first line and limit defaults to 250 lines.",
        make_schema({{"path", string_schema()}, {"offset", integer_schema()}, {"limit", integer_schema()}}, {"path"})};
    return std::make_unique<BasicTool>(std::move(def), false, read_file,
        [](const Json& input) { return "read " + path_summary(input); });
}

std::unique_ptr<ITool> make_write_tool() {
    ToolDef def{"write", "Create or overwrite a file, creating parent directories as needed.",
        make_schema({{"path", string_schema()}, {"content", string_schema()}}, {"path", "content"})};
    return std::make_unique<BasicTool>(std::move(def), true, write_file,
        [](const Json& input) { return "write " + path_summary(input); });
}

std::unique_ptr<ITool> make_edit_tool() {
    ToolDef def{"edit", "Replace an exact unique old_string with new_string; optionally replace_all.",
        make_schema({{"path", string_schema()}, {"old_string", string_schema()},
            {"new_string", string_schema()}, {"replace_all", boolean_schema()}},
            {"path", "old_string", "new_string"})};
    return std::make_unique<BasicTool>(std::move(def), true, edit_file,
        [](const Json& input) { return "edit " + path_summary(input); });
}

std::unique_ptr<ITool> make_multi_edit_tool() {
    ToolDef def{"multi_edit", "Atomically validate and apply a list of exact string edits.",
        make_schema({{"path", string_schema()}, {"edits", make_object({{"type", Json("array")}})}}, {"edits"})};
    return std::make_unique<BasicTool>(std::move(def), true, multi_edit_file,
        [](const Json& input) { return "multi_edit " + path_summary(input); });
}

std::unique_ptr<ITool> make_ls_tool() {
    ToolDef def{"ls", "List directory entries sorted by name, with directory suffixes and file sizes.",
        make_schema({{"path", string_schema()}})};
    return std::make_unique<BasicTool>(std::move(def), false, list_directory,
        [](const Json& input) { return "ls " + path_summary(input); });
}

}  // namespace greencode::tools_internal
