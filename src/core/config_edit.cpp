#include "greencode/core/config.hpp"

#include <fstream>
#include <sstream>

#include "greencode/core/toml.hpp"

namespace greencode {
namespace {

struct KeyPath {
    std::string table;  // "" for root keys, otherwise the dotted table path
    std::string key;
};

Result<KeyPath> split_dotted_key(const std::string& dotted) {
    if (dotted.empty()) return Result<KeyPath>::failure("empty key");
    const size_t last_dot = dotted.rfind('.');
    KeyPath out;
    if (last_dot == std::string::npos) {
        out.key = dotted;
    } else {
        out.table = dotted.substr(0, last_dot);
        out.key = dotted.substr(last_dot + 1);
    }
    if (out.key.empty()) return Result<KeyPath>::failure("empty key in '" + dotted + "'");
    for (char c : out.key) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) {
            return Result<KeyPath>::failure("unsupported character in key '" + out.key +
                                            "' (bare keys only)");
        }
    }
    return Result<KeyPath>::success(out);
}

std::string trim(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

// A table header line: [table] or [[array-table]], optionally followed by a comment.
// Returns the inner name; `array` flags the [[...]] form. Lines that merely start
// with '[' (e.g. a nested array inside a multiline value) are not headers.
bool parse_header(const std::string& line, std::string* name, bool* array) {
    const std::string t = trim(line);
    if (t.size() < 3 || t.front() != '[') return false;
    size_t close = std::string::npos;
    if (t[1] == '[') {
        close = t.find("]]");
        if (close == std::string::npos) return false;
        *array = true;
    } else {
        close = t.find(']');
        if (close == std::string::npos) return false;
        *array = false;
    }
    // Nothing but whitespace or a comment may follow the closing bracket.
    const size_t rest_begin = close + (*array ? 2 : 1);
    if (rest_begin < t.size()) {
        const std::string rest = trim(std::string_view(t).substr(rest_begin));
        if (!rest.empty() && rest.front() != '#') return false;
    }
    *name = trim(std::string_view(t).substr(*array ? 2 : 1, close - (*array ? 2 : 1)));
    // Table names are dotted bare/quoted keys; reject anything array-like.
    for (char c : *name) {
        if (c == ',' || c == '[' || c == ']') return false;
    }
    if (name->empty()) return false;
    return true;
}

// Matches a bare `key = value` line; returns the key and the offsets of the
// value span (after '=') within the line.
bool parse_key_line(const std::string& line, std::string* key, size_t* value_begin) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t key_begin = i;
    while (i < line.size() &&
           (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_' || line[i] == '-')) {
        ++i;
    }
    if (i == key_begin) return false;
    const size_t key_end = i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != '=') return false;
    ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    *key = line.substr(key_begin, key_end - key_begin);
    *value_begin = i;
    return true;
}

// Finds a " #..." trailing comment that is outside any string literal.
size_t trailing_comment_start(const std::string& text) {
    bool in_basic = false;
    bool in_literal = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_basic) {
            if (c == '\\') {
                ++i;  // skip the escaped character
            } else if (c == '"') {
                in_basic = false;
            }
        } else if (in_literal) {
            if (c == '\'') in_literal = false;
        } else if (c == '"') {
            in_basic = true;
        } else if (c == '\'') {
            in_literal = true;
        } else if (c == '#' && i > 0 && (text[i - 1] == ' ' || text[i - 1] == '\t')) {
            return i - 1;  // include the separating whitespace in the comment span
        }
    }
    return std::string::npos;
}

std::string read_document(const std::filesystem::path& path, bool* exists) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        *exists = false;
        return {};
    }
    *exists = true;
    std::stringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

Result<void> write_document(const std::filesystem::path& path, const std::string& content) {
    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return Result<void>::failure("cannot write " + path.string());
    file << content;
    if (!file.good()) return Result<void>::failure("write failed on " + path.string());
    return Result<void>::success();
}

std::vector<std::string> split_lines(const std::string& content) {
    std::vector<std::string> lines;
    size_t begin = 0;
    while (begin < content.size()) {
        const size_t nl = content.find('\n', begin);
        if (nl == std::string::npos) {
            lines.push_back(content.substr(begin));
            break;
        }
        lines.push_back(content.substr(begin, nl - begin));
        begin = nl + 1;
    }
    return lines;
}

std::string join_lines(const std::vector<std::string>& lines, bool trailing_newline) {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || trailing_newline) out += '\n';
    }
    return out;
}

// Locates the line index of `key` inside the section of `table`, and the
// section's insertion point (the line before which a new key would be added).
struct SectionScan {
    int key_line = -1;
    size_t value_begin = 0;
    size_t insert_at = 0;  // line index where a new key line would go
    bool table_found = false;
    bool in_array_table = false;  // the target table is an [[array]] element
};

SectionScan scan_section(const std::vector<std::string>& lines, const KeyPath& path) {
    SectionScan scan;
    std::string current_table;
    bool current_array = false;
    scan.insert_at = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string name;
        bool array = false;
        if (parse_header(lines[i], &name, &array)) {
            // Leaving the previous section: it ends here. Walk back over blank
            // lines so a new key lands directly after the section's last entry.
            if (current_table == path.table && !current_array && scan.key_line < 0) {
                size_t at = i;
                while (at > 0 && trim(lines[at - 1]).empty()) --at;
                scan.insert_at = at;
            }
            current_table = name;
            current_array = array;
            if (name == path.table) {
                scan.table_found = true;
                scan.in_array_table = array;
            }
            continue;
        }
        if (current_table != path.table) continue;
        if (current_array) {
            scan.in_array_table = true;
            continue;
        }
        std::string key;
        size_t value_begin = 0;
        if (parse_key_line(lines[i], &key, &value_begin) && key == path.key) {
            scan.key_line = static_cast<int>(i);
            scan.value_begin = value_begin;
        }
    }
    if (current_table == path.table && !current_array && scan.key_line < 0) {
        size_t at = lines.size();
        while (at > 0 && trim(lines[at - 1]).empty()) --at;
        scan.insert_at = at;
    }
    return scan;
}

}  // namespace

std::string toml_literal_from_text(const std::string& text) {
    const std::string t = trim(text);
    if (t == "true" || t == "false") return t;
    if (!t.empty()) {
        bool digits = true;
        size_t i = (t[0] == '-' || t[0] == '+') ? 1 : 0;
        if (i >= t.size()) digits = false;
        for (; i < t.size() && digits; ++i) {
            if (!std::isdigit(static_cast<unsigned char>(t[i]))) digits = false;
        }
        if (digits) return t;
    }
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return t;
    if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') return t;
    // Quote as a TOML basic string.
    std::string out = "\"";
    for (char c : t) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    out += '"';
    return out;
}

Result<std::string> toml_document_get(const std::filesystem::path& path, const std::string& dotted_key) {
    const auto split = split_dotted_key(dotted_key);
    if (!split) return Result<std::string>::failure(split.err);

    bool exists = false;
    const std::string content = read_document(path, &exists);
    if (!exists || trim(content).empty()) {
        return Result<std::string>::failure("key not set: " + dotted_key);
    }
    std::string error;
    const auto parsed = toml::parse(content, &error);
    if (!parsed.has_value()) {
        return Result<std::string>::failure("cannot parse " + path.string() + ": " + error);
    }
    const Json* node = &*parsed;
    size_t begin = 0;
    while (true) {
        const size_t dot = dotted_key.find('.', begin);
        const std::string part = dotted_key.substr(begin, dot == std::string::npos
                                                              ? std::string::npos
                                                              : dot - begin);
        if (!node->is_object() || !node->contains(part)) {
            return Result<std::string>::failure("key not set: " + dotted_key);
        }
        node = &(*node)[part];
        if (dot == std::string::npos) break;
        begin = dot + 1;
    }
    if (node->is_string()) return Result<std::string>::success(node->as_string());
    if (node->is_object() || node->is_array()) return Result<std::string>::success(node->dump(2));
    return Result<std::string>::success(node->dump());
}

Result<void> toml_document_set(const std::filesystem::path& path, const std::string& dotted_key,
                               const std::string& value_toml) {
    const auto split = split_dotted_key(dotted_key);
    if (!split) return Result<void>::failure(split.err);
    const KeyPath key_path = split.value();

    bool exists = false;
    const std::string content = read_document(path, &exists);
    const bool trailing_newline = !content.empty() && content.back() == '\n';
    std::vector<std::string> lines = split_lines(content);
    SectionScan scan = scan_section(lines, key_path);

    if (scan.in_array_table) {
        return Result<void>::failure("key '" + dotted_key +
                                     "' lives in an [[array-of-tables]]; edit the file directly");
    }

    const std::string new_line_value = value_toml;
    if (scan.key_line >= 0) {
        // Replace the value in place, keeping indentation and any trailing comment.
        std::string& line = lines[static_cast<size_t>(scan.key_line)];
        const size_t comment = trailing_comment_start(line.substr(scan.value_begin));
        std::string replaced = line.substr(0, scan.value_begin) + new_line_value;
        if (comment != std::string::npos) {
            replaced += line.substr(scan.value_begin + comment);  // starts at the separating space
        }
        lines[static_cast<size_t>(scan.key_line)] = replaced;
        return write_document(path, join_lines(lines, trailing_newline));
    }

    // New key: append to the table section.
    const std::string key_line = key_path.key + " = " + new_line_value;
    if (scan.table_found || key_path.table.empty()) {
        const size_t at = scan.insert_at;
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), key_line);
        // Keep one blank line between the section and a following header.
        if (at + 1 < lines.size()) {
            std::string name;
            bool array = false;
            if (parse_header(lines[at + 1], &name, &array)) {
                lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at + 1), "");
            }
        }
        return write_document(path, join_lines(lines, true));
    }
    // Missing table: create the header at EOF.
    if (!lines.empty() && !trim(lines.back()).empty()) lines.push_back("");
    lines.push_back("[" + key_path.table + "]");
    lines.push_back(key_line);
    return write_document(path, join_lines(lines, true));
}

Result<void> toml_document_reset(const std::filesystem::path& path, const std::string& dotted_key) {
    const auto split = split_dotted_key(dotted_key);
    if (!split) return Result<void>::failure(split.err);
    const KeyPath key_path = split.value();

    bool exists = false;
    const std::string content = read_document(path, &exists);
    if (!exists) return Result<void>::failure("key not set: " + dotted_key);
    const bool trailing_newline = !content.empty() && content.back() == '\n';
    std::vector<std::string> lines = split_lines(content);
    SectionScan scan = scan_section(lines, key_path);
    if (scan.key_line < 0) return Result<void>::failure("key not set: " + dotted_key);
    lines.erase(lines.begin() + scan.key_line);
    return write_document(path, join_lines(lines, trailing_newline));
}

}  // namespace greencode
