#pragma once

#include "greencode/core/tools.hpp"
#include "greencode/core/workspace_meta.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace greencode::tools_internal {

namespace fs = std::filesystem;

constexpr size_t kReadCap = 48 * 1024;
constexpr size_t kOutputCap = 32 * 1024;

inline ToolOutput tool_ok(std::string content) {
    return ToolOutput{std::move(content), false, {}};
}

inline ToolOutput tool_error(std::string content) {
    return ToolOutput{std::move(content), true, {}};
}

inline Json make_object(std::initializer_list<std::pair<std::string, Json>> fields) {
    Json::Object object;
    for (const auto& field : fields) object.emplace(field.first, field.second);
    return Json(std::move(object));
}

inline Json string_schema() {
    return make_object({{"type", Json("string")}});
}

inline Json integer_schema() {
    return make_object({{"type", Json("integer")}});
}

inline Json boolean_schema() {
    return make_object({{"type", Json("boolean")}});
}

inline Json string_array(const std::vector<std::string>& values) {
    Json::Array array;
    array.reserve(values.size());
    for (const auto& value : values) array.emplace_back(value);
    return Json(std::move(array));
}

inline Json make_schema(
    std::initializer_list<std::pair<std::string, Json>> properties,
    const std::vector<std::string>& required = {}) {
    Json::Object props;
    for (const auto& property : properties) props.emplace(property.first, property.second);
    return make_object({
        {"type", Json("object")},
        {"properties", Json(std::move(props))},
        {"required", string_array(required)},
    });
}

inline std::string first_string(const Json& input, std::initializer_list<std::string_view> keys) {
    for (const auto key : keys) {
        const Json& value = input[key];
        if (value.is_string()) return value.as_string();
    }
    return {};
}

inline std::optional<std::string> required_string(
    const Json& input,
    std::initializer_list<std::string_view> keys) {
    for (const auto key : keys) {
        const Json& value = input[key];
        if (value.is_string() && !value.as_string().empty()) return value.as_string();
    }
    return std::nullopt;
}

inline fs::path context_cwd(const ToolContext& ctx) {
    if (!ctx.cwd.empty()) return ctx.cwd;
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    return ec ? fs::path(".") : cwd;
}

inline fs::path resolve_path(const ToolContext& ctx, std::string_view raw) {
    std::string value(raw);
    fs::path path;
    if (value == "~" || value.rfind("~/", 0) == 0) {
        fs::path home = user_home_dir();
        if (home.empty()) {
            if (const char* env = std::getenv("HOME")) home = env;
        }
        path = home;
        if (value.size() > 2) path /= value.substr(2);
    } else {
        path = fs::path(value);
    }
    if (path.is_relative()) path = context_cwd(ctx) / path;
    return path.lexically_normal();
}

inline fs::path input_path(const Json& input, const ToolContext& ctx) {
    return resolve_path(ctx, first_string(input, {"path", "file_path", "file"}));
}

inline std::string display_path(const fs::path& path, const fs::path& cwd) {
    const fs::path relative = path.lexically_relative(cwd);
    if (relative.empty()) return path.generic_string();
    for (const auto& component : relative) {
        if (component == "..") return path.generic_string();
    }
    return relative.generic_string();
}

inline bool cancelled(const ToolContext& ctx) {
    return ctx.cancel_flag != nullptr && ctx.cancel_flag->load(std::memory_order_acquire);
}

inline bool binary_bytes(std::string_view bytes) {
    size_t i = 0;
    while (i < bytes.size()) {
        const unsigned char c = static_cast<unsigned char>(bytes[i]);
        if (c <= 0x7f) {
            if (c == 0 || c < 0x09 || (c > 0x0d && c < 0x20)) return true;
            ++i;
            continue;
        }

        size_t length = 0;
        if (c >= 0xc2 && c <= 0xdf) length = 2;
        else if (c >= 0xe0 && c <= 0xef) length = 3;
        else if (c >= 0xf0 && c <= 0xf4) length = 4;
        else return true;
        if (length > bytes.size() - i) return true;
        for (size_t offset = 1; offset < length; ++offset) {
            if ((static_cast<unsigned char>(bytes[i + offset]) & 0xc0) != 0x80) return true;
        }
        const unsigned char second = static_cast<unsigned char>(bytes[i + 1]);
        if ((c == 0xe0 && second < 0xa0) || (c == 0xed && second > 0x9f) ||
            (c == 0xf0 && second < 0x90) || (c == 0xf4 && second > 0x8f)) return true;
        i += length;
    }
    return false;
}

inline size_t utf8_floor(std::string_view text, size_t max_bytes) {
    if (max_bytes >= text.size()) return text.size();
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xc0) == 0x80) --cut;
    return cut;
}

inline size_t utf8_ceiling(std::string_view text, size_t min_byte) {
    if (min_byte >= text.size()) return text.size();
    size_t start = min_byte;
    while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80) ++start;
    return start;
}

inline std::string utf8_prefix(std::string_view text, size_t max_bytes) {
    return std::string(text.substr(0, utf8_floor(text, max_bytes)));
}

inline std::string cap_end(std::string_view text, size_t cap, std::string_view marker) {
    if (text.size() <= cap) return std::string(text);
    if (cap == 0) return {};
    if (marker.size() >= cap) return utf8_prefix(marker, cap);
    const size_t keep = cap - marker.size();
    std::string out = utf8_prefix(text, keep);
    out.append(marker);
    return out;
}

inline std::string cap_head_tail(std::string_view text, size_t cap = kOutputCap) {
    if (text.size() <= cap) return std::string(text);
    if (cap == 0) return {};
    const std::string marker = "\n... [" + std::to_string(text.size()) + " bytes truncated] ...\n";
    if (marker.size() >= cap) return utf8_prefix(marker, cap);
    const size_t available = cap - marker.size();
    size_t head = available / 2;
    size_t tail = available - head;
    head = utf8_floor(text, head);
    size_t tail_start = text.size() - std::min(tail, text.size());
    tail_start = utf8_ceiling(text, tail_start);
    std::string out = std::string(text.substr(0, head));
    out += marker;
    out.append(text.substr(tail_start));
    if (out.size() > cap) out = utf8_prefix(out, cap);
    return out;
}

inline Result<std::string> read_bytes(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return Result<std::string>::failure("Unable to open " + path.string() + ": " + std::strerror(errno));
    std::ostringstream contents;
    contents << stream.rdbuf();
    if (stream.bad()) return Result<std::string>::failure("Unable to read " + path.string());
    return Result<std::string>::success(contents.str());
}

inline Result<void> write_bytes(const fs::path& path, std::string_view bytes, bool create_parents = true) {
    std::error_code ec;
    if (create_parents && !path.parent_path().empty()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) return Result<void>::failure("Unable to create " + path.parent_path().string() + ": " + ec.message());
    }
    errno = 0;
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) return Result<void>::failure("Unable to open " + path.string() + ": " + std::strerror(errno));
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    if (!stream) return Result<void>::failure("Unable to write " + path.string() + ": " + std::strerror(errno));
    return Result<void>::success();
}

inline size_t line_count(std::string_view text) {
    if (text.empty()) return 0;
    size_t lines = 1;
    for (const char c : text) {
        if (c == '\n') ++lines;
    }
    if (text.back() == '\n') --lines;
    return lines;
}

class BasicTool final : public ITool {
public:
    using ExecuteFn = std::function<ToolOutput(const Json&, ToolContext&)>;
    using SummaryFn = std::function<std::string(const Json&)>;

    BasicTool(ToolDef def, bool mutating, ExecuteFn execute, SummaryFn summarize = {})
        : def_(std::move(def)), mutating_(mutating), execute_(std::move(execute)), summarize_(std::move(summarize)) {}

    ToolDef definition() const override { return def_; }
    bool is_mutating() const noexcept override { return mutating_; }

    std::string summarize_call(const Json& input) const override {
        if (summarize_) return summarize_(input);
        return def_.name;
    }

    ToolOutput execute(const Json& input, ToolContext& ctx) override {
        return execute_(input, ctx);
    }

private:
    ToolDef def_;
    bool mutating_ = false;
    ExecuteFn execute_;
    SummaryFn summarize_;
};

std::unique_ptr<ITool> make_read_tool();
std::unique_ptr<ITool> make_write_tool();
std::unique_ptr<ITool> make_edit_tool();
std::unique_ptr<ITool> make_multi_edit_tool();
std::unique_ptr<ITool> make_ls_tool();
std::unique_ptr<ITool> make_bash_tool();
std::unique_ptr<ITool> make_glob_tool();
std::unique_ptr<ITool> make_grep_tool();
std::unique_ptr<ITool> make_git_status_tool();
std::unique_ptr<ITool> make_git_diff_tool();
std::unique_ptr<ITool> make_todo_write_tool();
std::unique_ptr<ITool> make_ask_user_tool();
std::unique_ptr<ITool> make_web_fetch_tool();

}  // namespace greencode::tools_internal
