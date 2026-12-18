#include "greencode/core/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include "greencode/core/types.hpp"

namespace greencode {

// ---------------------------------------------------------------------------
// JSON dumper
// ---------------------------------------------------------------------------

namespace {

void dump_string(const std::string& s, std::string& out) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void dump_value(const Json& j, std::string& out, int indent, int depth) {
    switch (j.type()) {
        case Json::Type::Null:
            out += "null";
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
                out += "null";
                break;
            }
            char buf[32];
            // Use shortest round-trip representation
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
            if (ec == std::errc{}) {
                out.append(buf, ptr);
            } else {
                std::snprintf(buf, sizeof(buf), "%.17g", d);
                out += buf;
            }
            break;
        }
        case Json::Type::String:
            dump_string(j.as_string(), out);
            break;
        case Json::Type::Array: {
            const auto& arr = j.as_array();
            if (arr.empty()) {
                out += "[]";
                break;
            }
            out += '[';
            bool first = true;
            for (const auto& item : arr) {
                if (!first) out += ',';
                first = false;
                if (indent >= 0) {
                    out += '\n';
                    out.append(static_cast<size_t>((depth + 1) * indent), ' ');
                }
                dump_value(item, out, indent, depth + 1);
            }
            if (indent >= 0) {
                out += '\n';
                out.append(static_cast<size_t>(depth * indent), ' ');
            }
            out += ']';
            break;
        }
        case Json::Type::Object: {
            const auto& obj = j.as_object();
            if (obj.empty()) {
                out += "{}";
                break;
            }
            out += '{';
            bool first = true;
            for (const auto& [key, val] : obj) {
                if (!first) out += ',';
                first = false;
                if (indent >= 0) {
                    out += '\n';
                    out.append(static_cast<size_t>((depth + 1) * indent), ' ');
                }
                dump_string(key, out);
                out += ':';
                if (indent >= 0) out += ' ';
                dump_value(val, out, indent, depth + 1);
            }
            if (indent >= 0) {
                out += '\n';
                out.append(static_cast<size_t>(depth * indent), ' ');
            }
            out += '}';
            break;
        }
    }
}

}  // namespace

std::string Json::dump(int indent) const {
    std::string out;
    out.reserve(256);
    dump_value(*this, out, indent, 0);
    return out;
}

// ---------------------------------------------------------------------------
// JSON parser (RFC 8259)
// ---------------------------------------------------------------------------

namespace {

struct Parser {
    std::string_view input;
    size_t pos = 0;
    std::string* error = nullptr;

    void set_error(const std::string& msg) {
        if (error && error->empty()) {
            *error = msg + " at offset " + std::to_string(pos);
        }
    }

    char peek() const {
        return pos < input.size() ? input[pos] : '\0';
    }

    char get() {
        return pos < input.size() ? input[pos++] : '\0';
    }

    void skip_ws() {
        while (pos < input.size()) {
            char c = input[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos;
            } else {
                break;
            }
        }
    }

    bool expect(char c) {
        skip_ws();
        if (peek() != c) {
            set_error(std::string("expected '") + c + "'");
            return false;
        }
        ++pos;
        return true;
    }

    bool consume_literal(std::string_view lit) {
        if (input.substr(pos, lit.size()) == lit) {
            pos += lit.size();
            return true;
        }
        set_error("invalid literal");
        return false;
    }

    // Parse a hex digit, returns -1 on failure
    int hex_digit(char c) const {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos + 4 > input.size()) {
            set_error("truncated \\u escape");
            return false;
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            int d = hex_digit(input[pos + i]);
            if (d < 0) {
                set_error("invalid hex digit in \\u escape");
                return false;
            }
            val = (val << 4) | static_cast<uint32_t>(d);
        }
        pos += 4;
        out = val;
        return true;
    }

    void append_utf8(uint32_t cp, std::string& out) {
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
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (peek() != '"') {
            set_error("expected string");
            return false;
        }
        ++pos;  // consume opening quote
        out.clear();
        while (pos < input.size()) {
            char c = input[pos++];
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
                if (pos >= input.size()) {
                    set_error("truncated escape sequence");
                    return false;
                }
                char esc = input[pos++];
                switch (esc) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t cp;
                        if (!parse_hex4(cp)) return false;
                        // Handle UTF-16 surrogate pairs
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // High surrogate; expect \uDC00-\uDFFF
                            if (pos + 6 <= input.size() && input[pos] == '\\' && input[pos + 1] == 'u') {
                                pos += 2;
                                uint32_t low;
                                if (!parse_hex4(low)) return false;
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                                } else {
                                    set_error("invalid low surrogate");
                                    return false;
                                }
                            } else {
                                set_error("unpaired high surrogate");
                                return false;
                            }
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            set_error("unpaired low surrogate");
                            return false;
                        }
                        append_utf8(cp, out);
                        break;
                    }
                    default:
                        set_error(std::string("invalid escape '\\") + esc + "'");
                        return false;
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                set_error("unescaped control character in string");
                return false;
            } else {
                out += c;
            }
        }
        set_error("unterminated string");
        return false;
    }

    bool parse_number(Json& out) {
        skip_ws();
        size_t start = pos;
        bool is_double = false;

        if (peek() == '-') ++pos;

        // Integer part
        if (peek() == '0') {
            ++pos;
        } else if (peek() >= '1' && peek() <= '9') {
            while (peek() >= '0' && peek() <= '9') ++pos;
        } else {
            set_error("invalid number");
            return false;
        }

        // Fraction
        if (peek() == '.') {
            is_double = true;
            ++pos;
            if (peek() < '0' || peek() > '9') {
                set_error("invalid fraction");
                return false;
            }
            while (peek() >= '0' && peek() <= '9') ++pos;
        }

        // Exponent
        if (peek() == 'e' || peek() == 'E') {
            is_double = true;
            ++pos;
            if (peek() == '+' || peek() == '-') ++pos;
            if (peek() < '0' || peek() > '9') {
                set_error("invalid exponent");
                return false;
            }
            while (peek() >= '0' && peek() <= '9') ++pos;
        }

        std::string_view num = input.substr(start, pos - start);
        if (is_double) {
            double d;
            auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), d);
            if (ec != std::errc{} || ptr != num.data() + num.size()) {
                set_error("invalid double");
                return false;
            }
            out = Json(d);
        } else {
            int64_t i;
            auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), i);
            if (ec != std::errc{} || ptr != num.data() + num.size()) {
                // Fallback: try as double (e.g. very large integers)
                double d;
                auto [ptr2, ec2] = std::from_chars(num.data(), num.data() + num.size(), d);
                if (ec2 != std::errc{}) {
                    set_error("invalid integer");
                    return false;
                }
                out = Json(d);
            } else {
                out = Json(i);
            }
        }
        return true;
    }

    bool parse_value(Json& out, int depth) {
        if (depth > 200) {
            set_error("maximum nesting depth exceeded");
            return false;
        }
        skip_ws();
        char c = peek();
        switch (c) {
            case 'n':
                if (consume_literal("null")) { out = Json(nullptr); return true; }
                return false;
            case 't':
                if (consume_literal("true")) { out = Json(true); return true; }
                return false;
            case 'f':
                if (consume_literal("false")) { out = Json(false); return true; }
                return false;
            case '"': {
                std::string s;
                if (!parse_string(s)) return false;
                out = Json(std::move(s));
                return true;
            }
            case '[': {
                ++pos;
                Json::Array arr;
                skip_ws();
                if (peek() == ']') { ++pos; out = Json(std::move(arr)); return true; }
                while (true) {
                    Json item;
                    if (!parse_value(item, depth + 1)) return false;
                    arr.push_back(std::move(item));
                    skip_ws();
                    if (peek() == ',') { ++pos; continue; }
                    if (peek() == ']') { ++pos; break; }
                    set_error("expected ',' or ']' in array");
                    return false;
                }
                out = Json(std::move(arr));
                return true;
            }
            case '{': {
                ++pos;
                Json::Object obj;
                skip_ws();
                if (peek() == '}') { ++pos; out = Json(std::move(obj)); return true; }
                while (true) {
                    std::string key;
                    if (!parse_string(key)) return false;
                    if (!expect(':')) return false;
                    Json val;
                    if (!parse_value(val, depth + 1)) return false;
                    obj[std::move(key)] = std::move(val);
                    skip_ws();
                    if (peek() == ',') { ++pos; continue; }
                    if (peek() == '}') { ++pos; break; }
                    set_error("expected ',' or '}' in object");
                    return false;
                }
                out = Json(std::move(obj));
                return true;
            }
            default:
                if (c == '-' || (c >= '0' && c <= '9')) {
                    return parse_number(out);
                }
                set_error("unexpected character");
                return false;
        }
    }
};

}  // namespace

std::optional<Json> Json::parse(std::string_view input, std::string* error_out) {
    if (error_out) error_out->clear();
    Parser p{input, 0, error_out};
    Json result;
    if (!p.parse_value(result, 0)) {
        return std::nullopt;
    }
    p.skip_ws();
    if (p.pos < input.size()) {
        if (error_out && error_out->empty()) {
            *error_out = "trailing characters after JSON value at offset " + std::to_string(p.pos);
        }
        return std::nullopt;
    }
    return result;
}

// ---------------------------------------------------------------------------
// Block serialization (Anthropic-compatible)
// ---------------------------------------------------------------------------

Json Block::to_json() const {
    Json j = Json::object();
    switch (kind) {
        case Kind::Text:
            j["type"] = "text";
            j["text"] = text;
            break;
        case Kind::Thinking:
            j["type"] = "thinking";
            j["thinking"] = text;
            break;
        case Kind::ToolUse:
            j["type"] = "tool_use";
            j["id"] = id;
            j["name"] = name;
            j["input"] = input;
            break;
        case Kind::ToolResult:
            j["type"] = "tool_result";
            j["tool_use_id"] = tool_use_id;
            if (!images.empty()) {
                // Content as an array of blocks: text first, then images.
                Json content_arr = Json::array();
                Json text_block = Json::object();
                text_block["type"] = "text";
                text_block["text"] = text;
                content_arr.push_back(std::move(text_block));
                for (const auto& [mime, data] : images) {
                    Json img = Json::object();
                    img["type"] = "image";
                    Json src = Json::object();
                    src["type"] = "base64";
                    src["media_type"] = mime;
                    src["data"] = data;
                    img["source"] = std::move(src);
                    content_arr.push_back(std::move(img));
                }
                j["content"] = std::move(content_arr);
            } else {
                j["content"] = text;
            }
            if (is_error) j["is_error"] = true;
            break;
        case Kind::Image:
            j["type"] = "image";
            j["source"] = Json::object();
            j["source"]["type"] = "base64";
            j["source"]["media_type"] = mime_type;
            j["source"]["data"] = data_base64;
            break;
        case Kind::Other:
            // Verbatim wire payload
            return raw;
    }
    return j;
}

Block Block::from_json(const Json& j) {
    Block b;
    std::string type = j.get_str("type");
    if (type == "text") {
        b.kind = Kind::Text;
        b.text = j.get_str("text");
    } else if (type == "thinking") {
        b.kind = Kind::Thinking;
        b.text = j.get_str("thinking");
        if (b.text.empty()) b.text = j.get_str("text");
    } else if (type == "tool_use") {
        b.kind = Kind::ToolUse;
        b.id = j.get_str("id");
        b.name = j.get_str("name");
        b.input = j["input"];
    } else if (type == "tool_result") {
        b.kind = Kind::ToolResult;
        b.tool_use_id = j.get_str("tool_use_id");
        // Content can be a string or an array of blocks
        const Json& content = j["content"];
        if (content.is_string()) {
            b.text = content.as_string();
        } else if (content.is_array()) {
            // Concatenate text from nested blocks; collect images
            for (const auto& item : content.as_array()) {
                const std::string item_type = item.get_str("type");
                if (item_type == "text") {
                    if (!b.text.empty()) b.text += '\n';
                    b.text += item.get_str("text");
                } else if (item_type == "image") {
                    const Json& src = item["source"];
                    b.images.emplace_back(src.get_str("media_type"), src.get_str("data"));
                }
            }
        }
        b.is_error = j.get_bool("is_error", false);
    } else if (type == "image") {
        b.kind = Kind::Image;
        const Json& src = j["source"];
        b.mime_type = src.get_str("media_type");
        b.data_base64 = src.get_str("data");
    } else {
        // Unknown type: preserve verbatim
        b.kind = Kind::Other;
        b.raw = j;
    }
    return b;
}

// ---------------------------------------------------------------------------
// Message serialization
// ---------------------------------------------------------------------------

Json Message::to_json() const {
    Json j = Json::object();
    j["role"] = role_to_str(role);
    Json content_arr = Json::array();
    for (const auto& block : content) {
        content_arr.push_back(block.to_json());
    }
    j["content"] = std::move(content_arr);
    if (timestamp_ms != 0) {
        j["timestamp_ms"] = static_cast<int64_t>(timestamp_ms);
    }
    if (!error.empty()) {
        j["error"] = error;
    }
    return j;
}

Message Message::from_json(const Json& j) {
    Message m;
    m.role = role_from_str(j.get_str("role", "user"));
    m.error = j.get_str("error");
    const Json& content = j["content"];
    if (content.is_string()) {
        // Simple string content -> single text block
        m.content.push_back(Block::make_text(content.as_string()));
    } else if (content.is_array()) {
        for (const auto& item : content.as_array()) {
            m.content.push_back(Block::from_json(item));
        }
    }
    m.timestamp_ms = static_cast<uint64_t>(j.get_int("timestamp_ms", 0));
    return m;
}

}  // namespace greencode
