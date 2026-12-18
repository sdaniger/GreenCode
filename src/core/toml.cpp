#include "greencode/core/toml.hpp"

#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace greencode::toml {

// ---------------------------------------------------------------------------
// TOML Parser
// ---------------------------------------------------------------------------

namespace {

struct TomlParser {
    std::string_view input;
    size_t pos = 0;
    size_t line = 1;
    std::string* error = nullptr;

    void set_error(const std::string& msg) {
        if (error && error->empty()) {
            *error = msg + " at line " + std::to_string(line);
        }
    }

    char peek() const { return pos < input.size() ? input[pos] : '\0'; }
    char peek_at(size_t offset) const { return pos + offset < input.size() ? input[pos + offset] : '\0'; }

    char get() {
        if (pos >= input.size()) return '\0';
        char c = input[pos++];
        if (c == '\n') ++line;
        return c;
    }

    void skip_ws() {
        while (pos < input.size() && (input[pos] == ' ' || input[pos] == '\t')) ++pos;
    }

    void skip_ws_and_newlines() {
        while (pos < input.size()) {
            char c = input[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (c == '\n') ++line;
                ++pos;
            } else {
                break;
            }
        }
    }

    bool skip_comment() {
        if (peek() == '#') {
            while (pos < input.size() && input[pos] != '\n') ++pos;
            return true;
        }
        return false;
    }

    void skip_ws_comment_newline() {
        while (true) {
            skip_ws();
            if (skip_comment()) continue;
            if (peek() == '\n' || peek() == '\r') { get(); continue; }
            break;
        }
    }

    // Parse a bare key (A-Za-z0-9_-)
    bool parse_bare_key(std::string& out) {
        out.clear();
        while (pos < input.size()) {
            char c = input[pos];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-') {
                out += c;
                ++pos;
            } else {
                break;
            }
        }
        return !out.empty();
    }

    // Parse a key (bare, quoted, or dotted)
    bool parse_key(std::vector<std::string>& parts) {
        parts.clear();
        while (true) {
            skip_ws();
            std::string part;
            char c = peek();
            if (c == '"') {
                // Basic quoted key
                ++pos;
                while (pos < input.size() && input[pos] != '"') {
                    if (input[pos] == '\\') {
                        ++pos;
                        if (pos >= input.size()) { set_error("truncated escape in key"); return false; }
                        char esc = input[pos++];
                        switch (esc) {
                            case '"': part += '"'; break;
                            case '\\': part += '\\'; break;
                            case 'n': part += '\n'; break;
                            case 't': part += '\t'; break;
                            case 'r': part += '\r'; break;
                            default: part += esc; break;
                        }
                    } else {
                        part += input[pos++];
                    }
                }
                if (peek() != '"') { set_error("unterminated quoted key"); return false; }
                ++pos;
            } else if (c == '\'') {
                // Literal quoted key
                ++pos;
                while (pos < input.size() && input[pos] != '\'') {
                    part += input[pos++];
                }
                if (peek() != '\'') { set_error("unterminated literal key"); return false; }
                ++pos;
            } else {
                if (!parse_bare_key(part)) {
                    set_error("expected key");
                    return false;
                }
            }
            parts.push_back(std::move(part));
            skip_ws();
            if (peek() == '.') {
                ++pos;
                continue;
            }
            break;
        }
        return !parts.empty();
    }

    // Parse basic string "..."
    bool parse_basic_string(std::string& out) {
        if (peek() != '"') { set_error("expected basic string"); return false; }
        ++pos;
        out.clear();
        while (pos < input.size()) {
            char c = get();
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= input.size()) { set_error("truncated escape"); return false; }
                char esc = get();
                switch (esc) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = get();
                            int d = -1;
                            if (h >= '0' && h <= '9') d = h - '0';
                            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                            if (d < 0) { set_error("invalid \\u escape"); return false; }
                            cp = (cp << 4) | static_cast<uint32_t>(d);
                        }
                        // UTF-8 encode
                        if (cp < 0x80) {
                            out += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else if (cp < 0x10000) {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xF0 | (cp >> 18));
                            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    case 'U': {
                        uint32_t cp = 0;
                        for (int i = 0; i < 8; ++i) {
                            char h = get();
                            int d = -1;
                            if (h >= '0' && h <= '9') d = h - '0';
                            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                            if (d < 0) { set_error("invalid \\U escape"); return false; }
                            cp = (cp << 4) | static_cast<uint32_t>(d);
                        }
                        if (cp < 0x80) {
                            out += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else if (cp < 0x10000) {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xF0 | (cp >> 18));
                            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default:
                        set_error(std::string("invalid escape '\\") + esc + "'");
                        return false;
                }
            } else {
                out += c;
            }
        }
        set_error("unterminated basic string");
        return false;
    }

    // Parse literal string '...'
    bool parse_literal_string(std::string& out) {
        if (peek() != '\'') { set_error("expected literal string"); return false; }
        ++pos;
        out.clear();
        while (pos < input.size()) {
            char c = get();
            if (c == '\'') return true;
            out += c;
        }
        set_error("unterminated literal string");
        return false;
    }

    // Parse multiline basic string """..."""
    bool parse_multiline_basic_string(std::string& out) {
        // Consume """
        pos += 3;
        // Skip immediate newline
        if (peek() == '\n') { get(); }
        else if (peek() == '\r' && peek_at(1) == '\n') { get(); get(); }
        out.clear();
        while (pos < input.size()) {
            // Check for closing """
            if (peek() == '"' && peek_at(1) == '"' && peek_at(2) == '"') {
                pos += 3;
                return true;
            }
            char c = get();
            if (c == '\\') {
                // Line-ending backslash: trim whitespace including newline
                if (peek() == '\n' || peek() == '\r' || peek() == ' ' || peek() == '\t') {
                    // Skip whitespace until non-ws char
                    while (pos < input.size()) {
                        char n = input[pos];
                        if (n == ' ' || n == '\t' || n == '\n' || n == '\r') {
                            if (n == '\n') ++line;
                            ++pos;
                        } else {
                            break;
                        }
                    }
                    continue;
                }
                if (pos >= input.size()) { set_error("truncated escape"); return false; }
                char esc = get();
                switch (esc) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = get();
                            int d = -1;
                            if (h >= '0' && h <= '9') d = h - '0';
                            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                            if (d < 0) { set_error("invalid \\u escape"); return false; }
                            cp = (cp << 4) | static_cast<uint32_t>(d);
                        }
                        if (cp < 0x80) out += static_cast<char>(cp);
                        else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else if (cp < 0x10000) {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xF0 | (cp >> 18));
                            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    case 'U': {
                        uint32_t cp = 0;
                        for (int i = 0; i < 8; ++i) {
                            char h = get();
                            int d = -1;
                            if (h >= '0' && h <= '9') d = h - '0';
                            else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                            else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                            if (d < 0) { set_error("invalid \\U escape"); return false; }
                            cp = (cp << 4) | static_cast<uint32_t>(d);
                        }
                        if (cp < 0x80) out += static_cast<char>(cp);
                        else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else if (cp < 0x10000) {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xF0 | (cp >> 18));
                            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default:
                        set_error(std::string("invalid escape '\\") + esc + "'");
                        return false;
                }
            } else {
                out += c;
            }
        }
        set_error("unterminated multiline basic string");
        return false;
    }

    // Parse multiline literal string '''...'''
    bool parse_multiline_literal_string(std::string& out) {
        pos += 3;
        if (peek() == '\n') { get(); }
        else if (peek() == '\r' && peek_at(1) == '\n') { get(); get(); }
        out.clear();
        while (pos < input.size()) {
            if (peek() == '\'' && peek_at(1) == '\'' && peek_at(2) == '\'') {
                pos += 3;
                return true;
            }
            out += get();
        }
        set_error("unterminated multiline literal string");
        return false;
    }

    // Parse a number (int or float, with _ separators, hex/oct/bin)
    bool parse_number(Json& out) {
        size_t start = pos;
        bool is_float = false;
        bool is_neg = false;

        if (peek() == '+') { ++pos; }
        else if (peek() == '-') { ++pos; is_neg = true; }

        // Check for hex/oct/bin
        if (peek() == '0' && pos + 1 < input.size()) {
            char next = input[pos + 1];
            if (next == 'x' || next == 'o' || next == 'b') {
                ++pos;  // consume '0'
                char base_ch = get();  // x, o, or b
                int base = base_ch == 'x' ? 16 : (base_ch == 'o' ? 8 : 2);
                uint64_t val = 0;
                bool any = false;
                while (pos < input.size()) {
                    char c = input[pos];
                    if (c == '_') { ++pos; continue; }
                    int d = -1;
                    if (c >= '0' && c <= '9') d = c - '0';
                    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                    if (d < 0 || d >= base) break;
                    val = val * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
                    any = true;
                    ++pos;
                }
                if (!any) { set_error("invalid number"); return false; }
                out = Json(static_cast<int64_t>(is_neg ? -static_cast<int64_t>(val) : static_cast<int64_t>(val)));
                return true;
            }
        }

        // Decimal integer or float
        bool any_digits = false;
        while (pos < input.size()) {
            char c = input[pos];
            if (c >= '0' && c <= '9') { any_digits = true; ++pos; }
            else if (c == '_') { ++pos; }
            else break;
        }
        if (!any_digits) { set_error("invalid number"); return false; }

        // Fraction
        if (peek() == '.') {
            is_float = true;
            ++pos;
            bool frac_digits = false;
            while (pos < input.size()) {
                char c = input[pos];
                if (c >= '0' && c <= '9') { frac_digits = true; ++pos; }
                else if (c == '_') { ++pos; }
                else break;
            }
            if (!frac_digits) { set_error("invalid fraction"); return false; }
        }

        // Exponent
        if (peek() == 'e' || peek() == 'E') {
            is_float = true;
            ++pos;
            if (peek() == '+' || peek() == '-') ++pos;
            bool exp_digits = false;
            while (pos < input.size()) {
                char c = input[pos];
                if (c >= '0' && c <= '9') { exp_digits = true; ++pos; }
                else if (c == '_') { ++pos; }
                else break;
            }
            if (!exp_digits) { set_error("invalid exponent"); return false; }
        }

        // Build clean number string (remove _)
        std::string clean;
        clean.reserve(pos - start);
        for (size_t i = start; i < pos; ++i) {
            if (input[i] != '_') clean += input[i];
        }

        if (is_float) {
            double d;
            auto [ptr, ec] = std::from_chars(clean.data(), clean.data() + clean.size(), d);
            if (ec != std::errc{}) { set_error("invalid float"); return false; }
            out = Json(d);
        } else {
            int64_t i;
            auto [ptr, ec] = std::from_chars(clean.data(), clean.data() + clean.size(), i);
            if (ec != std::errc{}) {
                // Try as double for very large integers
                double d;
                auto [ptr2, ec2] = std::from_chars(clean.data(), clean.data() + clean.size(), d);
                if (ec2 != std::errc{}) { set_error("invalid integer"); return false; }
                out = Json(d);
            } else {
                out = Json(i);
            }
        }
        return true;
    }

    // Parse a date/time (stored as string)
    bool parse_datetime(Json& out) {
        size_t start = pos;
        // Simple validation: YYYY-MM-DD or full RFC 3339
        while (pos < input.size()) {
            char c = input[pos];
            if ((c >= '0' && c <= '9') || c == '-' || c == ':' || c == 'T' || c == 't' ||
                c == 'Z' || c == 'z' || c == '+' || c == '.' || c == ' ') {
                ++pos;
            } else {
                break;
            }
        }
        if (pos == start) { set_error("invalid datetime"); return false; }
        out = Json(std::string(input.substr(start, pos - start)));
        return true;
    }

    // Parse an array [...]
    bool parse_array(Json& out) {
        if (peek() != '[') { set_error("expected array"); return false; }
        ++pos;
        Json::Array arr;
        skip_ws_comment_newline();
        if (peek() == ']') { ++pos; out = Json(std::move(arr)); return true; }
        while (true) {
            Json item;
            if (!parse_value(item)) return false;
            arr.push_back(std::move(item));
            skip_ws_comment_newline();
            if (peek() == ',') { ++pos; skip_ws_comment_newline(); continue; }
            if (peek() == ']') { ++pos; break; }
            set_error("expected ',' or ']' in array");
            return false;
        }
        out = Json(std::move(arr));
        return true;
    }

    // Parse an inline table {...}
    bool parse_inline_table(Json& out) {
        if (peek() != '{') { set_error("expected inline table"); return false; }
        ++pos;
        Json result = Json::object();
        skip_ws();
        if (peek() == '}') { ++pos; out = std::move(result); return true; }
        while (true) {
            skip_ws();
            std::vector<std::string> key_parts;
            if (!parse_key(key_parts)) return false;
            skip_ws();
            if (peek() != '=') { set_error("expected '=' in inline table"); return false; }
            ++pos;
            skip_ws();
            Json val;
            if (!parse_value(val)) return false;
            // Navigate/create nested objects for dotted keys
            Json* target = &result;
            for (size_t i = 0; i + 1 < key_parts.size(); ++i) {
                Json& next = (*target)[key_parts[i]];
                if (!next.is_object()) next = Json::object();
                target = &next;
            }
            (*target)[key_parts.back()] = std::move(val);
            skip_ws();
            if (peek() == ',') { ++pos; skip_ws(); continue; }
            if (peek() == '}') { ++pos; break; }
            set_error("expected ',' or '}' in inline table");
            return false;
        }
        out = std::move(result);
        return true;
    }

    bool parse_bool(Json& out) {
        if (input.substr(pos, 4) == "true") {
            pos += 4;
            out = Json(true);
            return true;
        }
        if (input.substr(pos, 5) == "false") {
            pos += 5;
            out = Json(false);
            return true;
        }
        set_error("invalid boolean");
        return false;
    }

    bool parse_value(Json& out) {
        skip_ws();
        char c = peek();
        if (c == '"') {
            // Check for multiline
            if (peek_at(1) == '"' && peek_at(2) == '"') {
                std::string s;
                if (!parse_multiline_basic_string(s)) return false;
                out = Json(std::move(s));
                return true;
            }
            std::string s;
            if (!parse_basic_string(s)) return false;
            out = Json(std::move(s));
            return true;
        }
        if (c == '\'') {
            if (peek_at(1) == '\'' && peek_at(2) == '\'') {
                std::string s;
                if (!parse_multiline_literal_string(s)) return false;
                out = Json(std::move(s));
                return true;
            }
            std::string s;
            if (!parse_literal_string(s)) return false;
            out = Json(std::move(s));
            return true;
        }
        if (c == '[') return parse_array(out);
        if (c == '{') return parse_inline_table(out);
        if (c == 't' || c == 'f') return parse_bool(out);
        if (c == '+' || c == '-' || (c >= '0' && c <= '9')) {
            // Could be number or datetime
            // Check for datetime pattern: YYYY-MM-DD
            if (c >= '0' && c <= '9' && pos + 4 < input.size()) {
                // Look ahead for date pattern
                bool looks_like_date = true;
                for (int i = 0; i < 4; ++i) {
                    char d = input[pos + i];
                    if (d < '0' || d > '9') { looks_like_date = false; break; }
                }
                if (looks_like_date && input[pos + 4] == '-') {
                    return parse_datetime(out);
                }
            }
            return parse_number(out);
        }
        set_error("unexpected character in value");
        return false;
    }

    // Set a value at a dotted key path in the root object
    void set_dotted(Json& root, const std::vector<std::string>& path, Json value) {
        Json* target = &root;
        for (size_t i = 0; i + 1 < path.size(); ++i) {
            Json& next = (*target)[path[i]];
            if (!next.is_object()) next = Json::object();
            target = &next;
        }
        (*target)[path.back()] = std::move(value);
    }

    // Navigate to a table path, creating intermediate objects
    Json& navigate_table(Json& root, const std::vector<std::string>& path) {
        Json* target = &root;
        for (const auto& part : path) {
            Json& next = (*target)[part];
            if (!next.is_object()) next = Json::object();
            target = &next;
        }
        return *target;
    }

    // Navigate to array-of-tables path, appending a new element
    Json& navigate_array_table(Json& root, const std::vector<std::string>& path) {
        Json* target = &root;
        for (size_t i = 0; i + 1 < path.size(); ++i) {
            Json& next = (*target)[path[i]];
            if (!next.is_object()) next = Json::object();
            target = &next;
        }
        Json& arr = (*target)[path.back()];
        if (!arr.is_array()) arr = Json::array();
        arr.push_back(Json::object());
        return arr.as_array_mut().back();
    }

    bool parse_document(Json& root) {
        std::vector<std::string> current_table;
        bool in_array_table = false;

        while (pos < input.size()) {
            skip_ws_comment_newline();
            if (pos >= input.size()) break;

            char c = peek();
            if (c == '[') {
                // Table header
                ++pos;
                bool is_array = false;
                if (peek() == '[') { is_array = true; ++pos; }
                skip_ws();
                std::vector<std::string> table_path;
                if (!parse_key(table_path)) return false;
                skip_ws();
                if (peek() != ']') { set_error("expected ']' after table name"); return false; }
                ++pos;
                if (is_array) {
                    if (peek() != ']') { set_error("expected ']]' after array table name"); return false; }
                    ++pos;
                }
                // Skip to end of line
                skip_ws();
                skip_comment();
                if (peek() == '\n' || peek() == '\r') get();

                current_table = table_path;
                in_array_table = is_array;
                // Pre-create the table structure
                if (is_array) {
                    navigate_array_table(root, table_path);
                } else {
                    navigate_table(root, table_path);
                }
                continue;
            }

            // Key-value pair
            std::vector<std::string> key_parts;
            if (!parse_key(key_parts)) return false;
            skip_ws();
            if (peek() != '=') { set_error("expected '=' after key"); return false; }
            ++pos;
            skip_ws();
            Json val;
            if (!parse_value(val)) return false;
            // Skip to end of line
            skip_ws();
            skip_comment();
            if (pos < input.size() && peek() != '\n' && peek() != '\r') {
                set_error("unexpected characters after value");
                return false;
            }

            // Build full path: current_table + key_parts
            std::vector<std::string> full_path = current_table;
            full_path.insert(full_path.end(), key_parts.begin(), key_parts.end());

            if (in_array_table && !current_table.empty()) {
                // Value goes into the last element of the array-of-tables
                Json* target = &root;
                for (size_t i = 0; i + 1 < current_table.size(); ++i) {
                    Json& next = (*target)[current_table[i]];
                    if (!next.is_object()) next = Json::object();
                    target = &next;
                }
                Json& arr = (*target)[current_table.back()];
                if (!arr.is_array() || arr.as_array().empty()) {
                    set_error("array table not initialized");
                    return false;
                }
                Json& last = arr.as_array_mut().back();
                set_dotted(last, key_parts, std::move(val));
            } else {
                set_dotted(root, full_path, std::move(val));
            }
        }
        return true;
    }
};

}  // namespace

std::optional<Json> parse(std::string_view input, std::string* error_out) {
    if (error_out) error_out->clear();
    TomlParser p{input, 0, 1, error_out};
    Json root = Json::object();
    if (!p.parse_document(root)) {
        return std::nullopt;
    }
    return root;
}

// ---------------------------------------------------------------------------
// TOML Dumper
// ---------------------------------------------------------------------------

namespace {

bool is_bare_key(const std::string& key) {
    if (key.empty()) return false;
    for (char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

void dump_key(const std::string& key, std::string& out) {
    if (is_bare_key(key)) {
        out += key;
    } else {
        out += '"';
        for (char c : key) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\t': out += "\\t"; break;
                case '\r': out += "\\r"; break;
                default: out += c; break;
            }
        }
        out += '"';
    }
}

void dump_string_value(const std::string& s, std::string& out) {
    // Use basic string with escapes
    out += '"';
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}

void dump_value(const Json& j, std::string& out, int depth);

void dump_array(const Json::Array& arr, std::string& out, int depth) {
    out += '[';
    bool first = true;
    for (const auto& item : arr) {
        if (!first) out += ", ";
        first = false;
        dump_value(item, out, depth);
    }
    out += ']';
}

void dump_inline_table(const Json::Object& obj, std::string& out, int depth) {
    out += '{';
    bool first = true;
    for (const auto& [key, val] : obj) {
        if (!first) out += ", ";
        first = false;
        dump_key(key, out);
        out += " = ";
        dump_value(val, out, depth);
    }
    out += '}';
}

void dump_value(const Json& j, std::string& out, int depth) {
    switch (j.type()) {
        case Json::Type::Null:
            out += "\"\"";
            break;
        case Json::Type::Bool:
            out += j.as_bool() ? "true" : "false";
            break;
        case Json::Type::Int: {
            char buf[24];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), j.as_int());
            out.append(buf, ptr);
            break;
        }
        case Json::Type::Double: {
            double d = j.as_double();
            if (std::isnan(d) || std::isinf(d)) {
                out += "0.0";
                break;
            }
            char buf[32];
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
            if (ec == std::errc{}) {
                out.append(buf, ptr);
                // Ensure it looks like a float (has . or e)
                std::string_view sv(buf, ptr - buf);
                if (sv.find('.') == std::string_view::npos &&
                    sv.find('e') == std::string_view::npos &&
                    sv.find('E') == std::string_view::npos) {
                    out += ".0";
                }
            } else {
                std::snprintf(buf, sizeof(buf), "%.17g", d);
                out += buf;
            }
            break;
        }
        case Json::Type::String:
            dump_string_value(j.as_string(), out);
            break;
        case Json::Type::Array:
            dump_array(j.as_array(), out, depth);
            break;
        case Json::Type::Object:
            dump_inline_table(j.as_object(), out, depth);
            break;
    }
}

// Check if all array elements are objects (array of tables)
bool is_array_of_tables(const Json::Array& arr) {
    if (arr.empty()) return false;
    for (const auto& item : arr) {
        if (!item.is_object()) return false;
    }
    return true;
}

void dump_table(const Json::Object& obj, const std::string& prefix, std::string& out, int depth) {
    // First pass: scalar values and arrays (non-table)
    for (const auto& [key, val] : obj) {
        if (val.is_object()) continue;
        if (val.is_array() && is_array_of_tables(val.as_array())) continue;
        dump_key(key, out);
        out += " = ";
        dump_value(val, out, depth);
        out += '\n';
    }

    // Second pass: sub-tables
    for (const auto& [key, val] : obj) {
        if (val.is_object()) {
            std::string new_prefix = prefix.empty() ? key : prefix + "." + key;
            out += '\n';
            out += '[';
            // Dump dotted key path
            bool first = true;
            size_t start = 0;
            for (size_t i = 0; i <= new_prefix.size(); ++i) {
                if (i == new_prefix.size() || new_prefix[i] == '.') {
                    if (!first) out += '.';
                    first = false;
                    dump_key(new_prefix.substr(start, i - start), out);
                    start = i + 1;
                }
            }
            out += "]\n";
            dump_table(val.as_object(), new_prefix, out, depth + 1);
        } else if (val.is_array() && is_array_of_tables(val.as_array())) {
            std::string new_prefix = prefix.empty() ? key : prefix + "." + key;
            for (const auto& item : val.as_array()) {
                out += '\n';
                out += "[[";
                bool first = true;
                size_t start = 0;
                for (size_t i = 0; i <= new_prefix.size(); ++i) {
                    if (i == new_prefix.size() || new_prefix[i] == '.') {
                        if (!first) out += '.';
                        first = false;
                        dump_key(new_prefix.substr(start, i - start), out);
                        start = i + 1;
                    }
                }
                out += "]]\n";
                dump_table(item.as_object(), new_prefix, out, depth + 1);
            }
        }
    }
}

}  // namespace

std::string dump(const Json& root) {
    std::string out;
    if (!root.is_object()) {
        return out;
    }
    dump_table(root.as_object(), "", out, 0);
    return out;
}

}  // namespace greencode::toml
