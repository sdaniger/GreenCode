#include "internal.hpp"
#include "../routes/settings_logic.hpp"

#include <cctype>
#include <cstdio>
#include <unordered_set>

namespace greencode::ui::chat {
namespace {

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

bool is_blank_line(std::string_view s) {
    for (char c : s) {
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

std::string_view strip_cr(std::string_view s) {
    if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
    return s;
}

std::string_view trim_view(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Matches a fence opening line: ```lang or ~~~lang. Returns falsy optional-like.
struct FenceOpen {
    bool ok = false;
    char ch = '`';
    size_t len = 3;
    std::string_view rest;
};

FenceOpen match_fence_open(std::string_view line) {
    std::string_view t = trim_view(line);
    if (t.size() < 3) return {};
    char ch = t[0];
    if (ch != '`' && ch != '~') return {};
    size_t n = 0;
    while (n < t.size() && t[n] == ch) ++n;
    if (n < 3) return {};
    FenceOpen f;
    f.ok = true;
    f.ch = ch;
    f.len = n;
    f.rest = trim_view(t.substr(n));
    return f;
}

bool is_fence_close(std::string_view line, char ch, size_t min_len) {
    std::string_view t = trim_view(line);
    size_t n = 0;
    while (n < t.size() && t[n] == ch) ++n;
    if (n < min_len) return false;
    for (size_t i = n; i < t.size(); ++i) {
        if (t[i] != ' ') return false;
    }
    return true;
}

bool is_hr_line(std::string_view line) {
    std::string_view t = trim_view(line);
    if (t.size() < 3) return false;
    char ch = t[0];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    size_t count = 0;
    for (char c : t) {
        if (c == ch) ++count;
        else if (c != ' ') return false;
    }
    return count >= 3;
}

int heading_level(std::string_view line, std::string_view& rest) {
    size_t n = 0;
    while (n < line.size() && line[n] == '#') ++n;
    if (n == 0 || n > 4) return 0;
    if (n < line.size() && line[n] != ' ') return 0;
    rest = trim_view(line.substr(n));
    return static_cast<int>(n);
}

// Matches "- item", "* item", "+ item", "1. item", "2) item" with indent.
struct ListMatch {
    bool ok = false;
    bool numbered = false;
    int number = 0;
    int indent = 0;  // indent level (2 spaces each)
    std::string_view rest;
};

ListMatch match_list_item(std::string_view line) {
    size_t spaces = 0;
    while (spaces < line.size() && line[spaces] == ' ') ++spaces;
    if (spaces >= line.size()) return {};
    std::string_view t = line.substr(spaces);
    ListMatch m;
    m.indent = static_cast<int>(spaces / 2);
    if (t[0] == '-' || t[0] == '*' || t[0] == '+') {
        if (t.size() > 1 && t[1] != ' ') return {};
        m.ok = true;
        m.rest = t.size() > 1 ? trim_view(t.substr(1)) : std::string_view{};
        return m;
    }
    if (std::isdigit(static_cast<unsigned char>(t[0]))) {
        size_t i = 0;
        int num = 0;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
            num = num * 10 + (t[i] - '0');
            ++i;
        }
        if (i < t.size() && (t[i] == '.' || t[i] == ')') && i + 1 < t.size() && t[i + 1] == ' ') {
            m.ok = true;
            m.numbered = true;
            m.number = num;
            m.rest = trim_view(t.substr(i + 1));
            return m;
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Inline span parser: **bold**, *italic*, _italic_, `code`, [label](url), bare URLs
// ---------------------------------------------------------------------------

// Length of the http(s) URL starting at s[i], or 0. Stops at non-ASCII so that
// Japanese text following a URL without a space stays out of it.
size_t bare_url_len(std::string_view s, size_t i) {
    const std::string_view rest = s.substr(i);
    const size_t scheme = rest.rfind("https://", 0) == 0 ? 8 : rest.rfind("http://", 0) == 0 ? 7 : 0;
    if (scheme == 0 || (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1])))) return 0;
    size_t n = scheme;
    while (n < rest.size() && static_cast<unsigned char>(rest[n]) > ' ' &&
           static_cast<unsigned char>(rest[n]) < 0x7F &&
           std::string_view("<>\"`|").find(rest[n]) == std::string_view::npos) {
        ++n;
    }
    while (n > scheme) {
        const char last = rest[n - 1];
        const bool open_paren = rest.substr(0, n).find('(') != std::string_view::npos;
        if (std::string_view(".,;:!?'*_]").find(last) == std::string_view::npos &&
            !(last == ')' && !open_paren)) {
            break;
        }
        --n;
    }
    return n > scheme ? n : 0;
}

// Closing `mark` for emphasis opened at s[i], or npos. '_' never opens or
// closes inside a word, so identifiers like read_file keep their underscores.
size_t emphasis_close(std::string_view s, size_t i, std::string_view mark) {
    auto word = [&](size_t k) { return k < s.size() && std::isalnum(static_cast<unsigned char>(s[k])); };
    auto space = [&](size_t k) { return k >= s.size() || s[k] == ' '; };
    const size_t start = i + mark.size();
    const bool under = mark[0] == '_';
    if (space(start) || (under && i > 0 && word(i - 1))) return std::string_view::npos;
    for (size_t c = s.find(mark, start + 1); c != std::string_view::npos; c = s.find(mark, c + 1)) {
        if (space(c - 1) || (under && word(c + mark.size()))) continue;
        if (mark.size() == 1 && c + 1 < s.size() && s[c + 1] == mark[0]) {
            ++c;  // a doubled marker belongs to bold text
            continue;
        }
        return c;
    }
    return std::string_view::npos;
}

// Emphasised text; `code` inside it, as in **`file.py`**, stays code.
void push_emphasis(MdSpanKind kind, std::string_view s, std::vector<MdSpan>& out) {
    while (!s.empty()) {
        const size_t open = s.find('`');
        const size_t close = open == std::string_view::npos ? open : s.find('`', open + 1);
        if (close == std::string_view::npos) break;
        if (open > 0) out.push_back(MdSpan{kind, std::string(s.substr(0, open)), {}});
        out.push_back(MdSpan{MdSpanKind::InlineCode, std::string(s.substr(open + 1, close - open - 1)), {}});
        s.remove_prefix(close + 1);
    }
    if (!s.empty()) out.push_back(MdSpan{kind, std::string(s), {}});
}

void parse_inline_into(std::string_view s, std::vector<MdSpan>& out) {
    std::string plain;
    auto flush_plain = [&]() {
        if (!plain.empty()) {
            out.push_back(MdSpan{MdSpanKind::Plain, std::move(plain), {}});
            plain.clear();
        }
    };
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        char c = s[i];
        if (c == '\\' && i + 1 < n && std::ispunct(static_cast<unsigned char>(s[i + 1]))) {
            plain += s[i + 1];
            i += 2;
            continue;
        }
        if (c == '`') {
            size_t close = s.find('`', i + 1);
            if (close != std::string_view::npos) {
                flush_plain();
                out.push_back(MdSpan{MdSpanKind::InlineCode, std::string(s.substr(i + 1, close - i - 1)), {}});
                i = close + 1;
                continue;
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == '*' || c == '_') {
            // Bold: **text** or __text__
            if (i + 1 < n && s[i + 1] == c) {
                size_t close = emphasis_close(s, i, s.substr(i, 2));
                if (close != std::string_view::npos) {
                    flush_plain();
                    push_emphasis(MdSpanKind::Bold, s.substr(i + 2, close - i - 2), out);
                    i = close + 2;
                    continue;
                }
            }
            // Italic: *text* or _text_
            size_t close = emphasis_close(s, i, s.substr(i, 1));
            if (close != std::string_view::npos) {
                flush_plain();
                push_emphasis(MdSpanKind::Italic, s.substr(i + 1, close - i - 1), out);
                i = close + 1;
                continue;
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == '!' && i + 1 < n && s[i + 1] == '[') {
            size_t mid = s.find("](", i + 2);
            if (mid != std::string_view::npos) {
                size_t close = s.find(')', mid + 2);
                if (close != std::string_view::npos) {
                    flush_plain();
                    MdSpan sp;
                    sp.kind = MdSpanKind::Link;
                    sp.text = std::string(s.substr(i + 2, mid - i - 2));
                    if (sp.text.empty()) sp.text = "image";
                    sp.url = "gc-missing-img://" + std::string(s.substr(mid + 2, close - mid - 2));
                    out.push_back(std::move(sp));
                    i = close + 1;
                    continue;
                }
            }
        }
        if (c == '[') {
            size_t mid = s.find("](", i + 1);
            if (mid != std::string_view::npos) {
                size_t close = s.find(')', mid + 2);
                if (close != std::string_view::npos) {
                    flush_plain();
                    MdSpan sp;
                    sp.kind = MdSpanKind::Link;
                    sp.text = std::string(s.substr(i + 1, mid - i - 1));
                    sp.url = std::string(s.substr(mid + 2, close - mid - 2));
                    out.push_back(std::move(sp));
                    i = close + 1;
                    continue;
                }
            }
            plain += c;
            ++i;
            continue;
        }
        if (c == 'h' || (c == '<' && i + 1 < n)) {
            const size_t at = c == '<' ? i + 1 : i;
            const size_t len = bare_url_len(s, at);
            const bool closed = c != '<' || (at + len < n && s[at + len] == '>');
            if (len > 0 && closed) {
                flush_plain();
                const std::string url(s.substr(at, len));
                out.push_back(MdSpan{MdSpanKind::Link, url, url});
                i = at + len + (c == '<' ? 1 : 0);
                continue;
            }
        }
        plain += c;
        ++i;
    }
    flush_plain();
}

// Cells of a "| a | b |" row; '|' inside `code` or escaped as \| is content.
std::vector<std::string> split_table_row(std::string_view line) {
    line = trim_view(line);
    if (!line.empty() && line.front() == '|') line.remove_prefix(1);
    std::vector<std::string> cells;
    std::string cur;
    bool code = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '|') {
            cur += line[++i];
        } else if (line[i] == '|' && !code) {
            cells.emplace_back(trim_view(cur));
            cur.clear();
        } else {
            if (line[i] == '`') code = !code;
            cur += line[i];
        }
    }
    if (!trim_view(cur).empty()) cells.emplace_back(trim_view(cur));
    return cells;
}

// The "|---|:--:|" line under a table header.
bool is_table_rule(std::string_view line) {
    return line.find('|') != std::string_view::npos && line.find("--") != std::string_view::npos &&
           line.find_first_not_of(" \t|:-") == std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Syntax highlighting
// ---------------------------------------------------------------------------

struct SynState {
    bool in_block_comment = false;
};

const std::unordered_set<std::string_view>& keyword_set_for(std::string_view lang) {
    static const std::unordered_set<std::string_view> kCxx = {
        "alignas", "alignof", "auto", "bool", "break", "case", "catch", "char", "class",
        "concept", "const", "constexpr", "consteval", "continue", "decltype", "default",
        "delete", "do", "double", "else", "enum", "explicit", "extern", "false", "float",
        "for", "friend", "goto", "if", "inline", "int", "long", "namespace", "new",
        "noexcept", "nullptr", "operator", "private", "protected", "public", "register",
        "requires", "return", "short", "signed", "sizeof", "static", "static_assert",
        "struct", "switch", "template", "this", "throw", "true", "try", "typedef",
        "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
        "while", "char8_t", "char16_t", "char32_t", "wchar_t", "int64_t", "uint64_t",
        "int32_t", "uint32_t", "size_t", "ssize_t", "include", "define", "ifdef", "ifndef",
        "endif", "pragma", "std", "string", "vector", "map", "optional", "move", "forward",
    };
    static const std::unordered_set<std::string_view> kRust = {
        "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else",
        "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match",
        "mod", "move", "mut", "pub", "ref", "return", "self", "Self", "static", "struct",
        "super", "trait", "true", "type", "unsafe", "use", "where", "while", "Some",
        "None", "Ok", "Err", "Vec", "String", "Option", "Result", "Box", "macro_rules",
    };
    static const std::unordered_set<std::string_view> kPy = {
        "and", "as", "assert", "async", "await", "break", "class", "continue", "def",
        "del", "elif", "else", "except", "False", "finally", "for", "from", "global",
        "if", "import", "in", "is", "lambda", "None", "nonlocal", "not", "or", "pass",
        "raise", "return", "True", "try", "while", "with", "yield", "self", "print",
        "len", "range", "str", "int", "float", "list", "dict", "set", "tuple", "open",
    };
    static const std::unordered_set<std::string_view> kJs = {
        "abstract", "any", "as", "async", "await", "boolean", "break", "case", "catch",
        "class", "const", "continue", "declare", "default", "delete", "do", "else",
        "enum", "export", "extends", "false", "finally", "for", "from", "function",
        "get", "if", "implements", "import", "in", "instanceof", "interface", "let",
        "new", "null", "number", "of", "private", "protected", "public", "readonly",
        "return", "set", "static", "string", "switch", "this", "throw", "true", "try",
        "type", "typeof", "undefined", "var", "void", "while", "yield", "console",
        "require", "module", "Promise", "Array", "Object", "JSON", "Math",
    };
    static const std::unordered_set<std::string_view> kJson = {
        "true", "false", "null",
    };
    static const std::unordered_set<std::string_view> kShell = {
        "if", "then", "else", "elif", "fi", "for", "in", "do", "done", "while", "until",
        "case", "esac", "function", "echo", "printf", "cd", "pwd", "ls", "cp", "mv",
        "rm", "mkdir", "cat", "grep", "sed", "awk", "find", "xargs", "export", "local",
        "return", "exit", "set", "unset", "shift", "source", "alias", "read", "test",
        "sudo", "git", "cmake", "make", "cargo", "npm", "pip", "python", "python3",
        "clang", "clang++", "gcc", "g++", "rustc", "curl", "jq", "true", "false",
    };
    static const std::unordered_set<std::string_view> kNone = {};

    if (lang == "c" || lang == "h" || lang == "cpp" || lang == "cxx" || lang == "cc" ||
        lang == "hpp" || lang == "hh" || lang == "c++" || lang == "hxx" || lang == "objc" ||
        lang == "m" || lang == "mm")
        return kCxx;
    if (lang == "rust" || lang == "rs") return kRust;
    if (lang == "py" || lang == "python" || lang == "pyw") return kPy;
    if (lang == "js" || lang == "jsx" || lang == "mjs" || lang == "cjs" || lang == "ts" ||
        lang == "tsx" || lang == "typescript" || lang == "javascript")
        return kJs;
    if (lang == "json" || lang == "jsonc") return kJson;
    if (lang == "sh" || lang == "bash" || lang == "shell" || lang == "zsh" || lang == "console" ||
        lang == "shellscript")
        return kShell;
    return kNone;
}

bool lang_uses_hash_comment(std::string_view lang) {
    return lang == "py" || lang == "python" || lang == "pyw" || lang == "sh" || lang == "bash" ||
           lang == "shell" || lang == "zsh" || lang == "console" || lang == "shellscript" ||
           lang == "toml" || lang == "yaml" || lang == "yml" || lang == "rb" || lang == "ruby";
}

bool lang_uses_slash_comment(std::string_view lang) {
    return lang == "c" || lang == "h" || lang == "cpp" || lang == "cxx" || lang == "cc" ||
           lang == "hpp" || lang == "hh" || lang == "c++" || lang == "hxx" || lang == "objc" ||
           lang == "m" || lang == "mm" || lang == "rust" || lang == "rs" || lang == "js" ||
           lang == "jsx" || lang == "mjs" || lang == "cjs" || lang == "ts" || lang == "tsx" ||
           lang == "typescript" || lang == "javascript" || lang == "go" || lang == "java" ||
           lang == "kt" || lang == "swift" || lang == "css" || lang == "scss";
}

bool is_ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}

// Emits only non-plain spans; the renderer fills gaps with the plain color.
std::vector<SynSpan> highlight_code_line(std::string_view lang, std::string_view line, SynState& st) {
    std::vector<SynSpan> out;
    if (line.empty()) return out;

    const bool is_json = (lang == "json" || lang == "jsonc");
    const bool hash_comment = lang_uses_hash_comment(lang);
    const bool slash_comment = lang_uses_slash_comment(lang);
    const bool template_string = (lang == "js" || lang == "jsx" || lang == "mjs" || lang == "cjs" ||
                                  lang == "ts" || lang == "tsx" || lang == "typescript" ||
                                  lang == "javascript");
    const auto& keywords = keyword_set_for(lang);
    const bool highlight = !keywords.empty() || hash_comment || slash_comment || is_json;

    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        if (st.in_block_comment) {
            size_t close = line.find("*/", i);
            if (close == std::string_view::npos) {
                out.push_back(SynSpan{i, n, SynKind::Comment});
                return out;
            }
            out.push_back(SynSpan{i, close + 2, SynKind::Comment});
            i = close + 2;
            st.in_block_comment = false;
            continue;
        }
        char c = line[i];
        // Comments
        if (slash_comment && c == '/' && i + 1 < n && line[i + 1] == '/') {
            out.push_back(SynSpan{i, n, SynKind::Comment});
            return out;
        }
        if (slash_comment && c == '/' && i + 1 < n && line[i + 1] == '*') {
            size_t close = line.find("*/", i + 2);
            if (close == std::string_view::npos) {
                out.push_back(SynSpan{i, n, SynKind::Comment});
                st.in_block_comment = true;
                return out;
            }
            out.push_back(SynSpan{i, close + 2, SynKind::Comment});
            i = close + 2;
            continue;
        }
        if (hash_comment && c == '#') {
            out.push_back(SynSpan{i, n, SynKind::Comment});
            return out;
        }
        // Strings
        if (c == '"' || c == '\'' || (c == '`' && template_string)) {
            char quote = c;
            size_t j = i + 1;
            while (j < n) {
                if (line[j] == '\\') { j += 2; continue; }
                if (line[j] == quote) break;
                ++j;
            }
            size_t end = (j < n) ? j + 1 : n;
            SynKind kind = SynKind::String;
            if (is_json && quote == '"') {
                // JSON object key: string followed by ':'
                size_t k = end;
                while (k < n && line[k] == ' ') ++k;
                if (k < n && line[k] == ':') kind = SynKind::Type;
            }
            out.push_back(SynSpan{i, end, kind});
            i = end;
            continue;
        }
        // Shell variables
        if ((lang == "sh" || lang == "bash" || lang == "shell" || lang == "zsh") && c == '$') {
            size_t j = i + 1;
            if (j < n && line[j] == '{') {
                size_t close = line.find('}', j + 1);
                j = (close == std::string_view::npos) ? n : close + 1;
            } else {
                while (j < n && (is_ident_char(line[j]) || line[j] == '?')) ++j;
            }
            if (j > i + 1) {
                out.push_back(SynSpan{i, j, SynKind::Type});
                i = j;
                continue;
            }
        }
        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t j = i + 1;
            while (j < n) {
                char d = line[j];
                if (std::isalnum(static_cast<unsigned char>(d)) || d == '.' || d == '_' || d == '\'')
                    ++j;
                else
                    break;
            }
            out.push_back(SynSpan{i, j, SynKind::Number});
            i = j;
            continue;
        }
        // Identifiers / keywords
        if (is_ident_start(c)) {
            size_t j = i + 1;
            while (j < n && is_ident_char(line[j])) ++j;
            if (highlight) {
                std::string_view word = line.substr(i, j - i);
                if (keywords.count(word) != 0) {
                    out.push_back(SynSpan{i, j, SynKind::Keyword});
                } else if (word.size() > 1 && std::isupper(static_cast<unsigned char>(word[0]))) {
                    out.push_back(SynSpan{i, j, SynKind::Type});
                }
            }
            i = j;
            continue;
        }
        ++i;
    }
    return out;
}

// Diff lines are classified whole-line by their first column.
SynKind diff_line_kind(std::string_view line) {
    if (line.empty()) return SynKind::Comment;  // unused; caller special-cases
    switch (line[0]) {
        case '+': return SynKind::String;   // mapped to green by renderer
        case '-': return SynKind::Keyword;  // mapped to red by renderer
        case '@': return SynKind::Type;     // hunk header
        default: break;
    }
    return SynKind::Comment;
}

// ---------------------------------------------------------------------------
// Style mapping for inline spans and syntax kinds
// ---------------------------------------------------------------------------

struct SpanStyle {
    FontStyle font = FontStyle::Ui;
    Color color;
    bool chip = false;      // inline code background pill
    bool underline = false; // links
};

float heading_size(int level) {
    switch (level) {
        case 1: return metrics::TEXT_CHAT_DISPLAY;
        case 2: return metrics::TEXT_UI_XL;
        case 3: return 15.5f;
        default: return metrics::TEXT_UI_LG;
    }
}

FontStyle heading_font(int level) {
    return level <= 2 ? FontStyle::UiBold : FontStyle::UiSemiBold;
}

float block_extra_leading(MdBlockKind kind) {
    switch (kind) {
        case MdBlockKind::Paragraph: return 7.f;
        case MdBlockKind::BulletItem:
        case MdBlockKind::NumberedItem: return 7.f;
        case MdBlockKind::BlockQuote: return 3.5f;
        case MdBlockKind::Heading: return 3.f;
        default: return 0.f;
    }
}

constexpr float kFileChipIconSize = 11.5f;
constexpr float kFileChipIconAdvance = 15.f;

bool looks_like_file_path(std::string_view s) {
    if (s.size() < 3) return false;
    if (s.front() == '-') return false;
    if (s.find("://") != std::string_view::npos) return false;
    if (s.find('/') == std::string_view::npos) return false;
    for (char c : s) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'' ||
            c == '<' || c == '>') {
            return false;
        }
    }
    if (s.front() == '/' || s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0 ||
        s.rfind("~/", 0) == 0) {
        return true;
    }
    // Strip optional trailing :line[:col] before checking file extension.
    std::string_view core = s;
    for (int pass = 0; pass < 2; ++pass) {
        const size_t colon = core.rfind(':');
        if (colon == std::string_view::npos || colon == 0) break;
        bool all_digits = colon + 1 < core.size();
        for (size_t i = colon + 1; i < core.size() && all_digits; ++i) {
            all_digits = std::isdigit(static_cast<unsigned char>(core[i])) != 0;
        }
        if (!all_digits) break;
        core = core.substr(0, colon);
    }
    const size_t slash = core.rfind('/');
    const std::string_view tail = (slash == std::string_view::npos) ? core : core.substr(slash + 1);
    const size_t dot = tail.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= tail.size()) return false;
    const std::string_view ext = tail.substr(dot + 1);
    if (ext.empty() || ext.size() > 8) return false;
    for (char c : ext) {
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool is_file_chip_span(const MdSpan& sp, std::string& out_target) {
    if (sp.kind == MdSpanKind::Link) {
        if (sp.url.rfind("gc-missing-img://", 0) == 0) return false;
        const bool is_local = (sp.url.rfind("file://", 0) == 0) ||
                              (!sp.url.empty() && sp.url.find("://") == std::string::npos &&
                               (sp.url.front() == '/' || sp.url.find('/') != std::string::npos));
        if (!is_local) return false;
        out_target = sp.url;
        return true;
    }
    if (sp.kind == MdSpanKind::InlineCode && looks_like_file_path(sp.text)) {
        out_target = sp.text;
        return true;
    }
    return false;
}

Color syn_color(const Theme& tk, SynKind k) {
    switch (k) {
        case SynKind::Keyword: return tk.purple;
        case SynKind::String: return Color::mix(tk.success, tk.foreground, 0.30f);
        case SynKind::Comment: return tk.text_tertiary;
        case SynKind::Number: return Color::mix(tk.warning, tk.foreground, 0.25f);
        case SynKind::Type: return Color::mix(tk.blue, tk.foreground, 0.15f);
    }
    return tk.foreground;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public formatting helpers
// ---------------------------------------------------------------------------

float block_gap_after(MdBlockKind kind) {
    switch (kind) {
        case MdBlockKind::Paragraph: return 11.f;
        case MdBlockKind::Heading: return 11.f;
        case MdBlockKind::BulletItem:
        case MdBlockKind::NumberedItem: return 5.f;
        case MdBlockKind::CodeBlock:
        case MdBlockKind::Table: return 13.f;
        case MdBlockKind::BlockQuote: return 8.f;
        case MdBlockKind::HorizontalRule: return 16.f;
    }
    return 9.f;
}

std::string format_duration_ms(uint64_t ms) {
    uint64_t total_s = ms / 1000;
    uint64_t h = total_s / 3600;
    uint64_t m = (total_s % 3600) / 60;
    uint64_t s = total_s % 60;
    char buf[64];
    if (h > 0) {
        std::snprintf(buf, sizeof buf, "%lluh %llum", (unsigned long long)h, (unsigned long long)m);
    } else if (m > 0) {
        std::snprintf(buf, sizeof buf, "%llum %llus", (unsigned long long)m, (unsigned long long)s);
    } else {
        std::snprintf(buf, sizeof buf, "%llus", (unsigned long long)s);
    }
    return buf;
}

std::string format_count(uint64_t n) {
    char buf[32];
    if (n >= 1000000 && (n % 1000000) == 0) {
        std::snprintf(buf, sizeof buf, "%lluM", static_cast<unsigned long long>(n / 1000000));
    } else if (n >= 10000000) {
        std::snprintf(buf, sizeof buf, "%.0fM", static_cast<double>(n) / 1000000.0);
    } else if (n >= 1000000) {
        std::snprintf(buf, sizeof buf, "%.1fM", static_cast<double>(n) / 1000000.0);
    } else if (n >= 100000) {
        std::snprintf(buf, sizeof buf, "%.0fK", static_cast<double>(n) / 1000.0);
    } else if (n >= 1000) {
        std::snprintf(buf, sizeof buf, "%.1fK", static_cast<double>(n) / 1000.0);
    } else {
        std::snprintf(buf, sizeof buf, "%llu", (unsigned long long)n);
    }
    return buf;
}

std::string model_provider(std::string_view spec) {
    size_t slash = spec.find('/');
    if (slash != std::string_view::npos) return std::string(spec.substr(0, slash));
    const std::string low = lower_copy(spec);
    if (low.find("claude") != std::string::npos) return "anthropic";
    if (low.rfind("gpt-", 0) == 0 || low.rfind("o1", 0) == 0 || low.rfind("o3", 0) == 0 ||
        low.rfind("o4", 0) == 0 || low.find("codex") != std::string::npos) {
        return "openai";
    }
    if (low.find("mistral") != std::string::npos || low.find("devstral") != std::string::npos ||
        low.find("codestral") != std::string::npos || low.find("magistral") != std::string::npos ||
        low.find("ministral") != std::string::npos || low.find("pixtral") != std::string::npos) {
        return "mistral";
    }
    if (low.find("gemini") != std::string::npos) return "google";
    if (low.find("grok") != std::string::npos) return "xai";
    return {};
}

std::string humanize_model(std::string_view spec) {
    std::string_view name = spec;
    size_t slash = spec.rfind('/');
    if (slash != std::string_view::npos) name = spec.substr(slash + 1);
    // Split on '-' and '_'; join consecutive digit tokens with '.' (5-5 -> 5.5).
    std::string out;
    size_t i = 0;
    bool prev_digit = false;
    while (i < name.size()) {
        size_t j = i;
        while (j < name.size() && name[j] != '-' && name[j] != '_' && name[j] != '.') ++j;
        std::string_view tok = name.substr(i, j - i);
        bool digit = !tok.empty() &&
                     std::all_of(tok.begin(), tok.end(), [](char c) {
                         return std::isdigit(static_cast<unsigned char>(c));
                     });
        if (!out.empty()) {
            if (digit && prev_digit)
                out += '.';
            else
                out += ' ';
        }
        if (digit) {
            out.append(tok);
        } else {
            std::string w(tok);
            std::string low = lower_copy(w);
            if (low == "gpt" || low == "llm" || low == "ai" || low == "api" || low == "ui") {
                for (char& c : w) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            } else if (!w.empty()) {
                w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
            }
            out += w;
        }
        prev_digit = digit;
        i = (j < name.size()) ? j + 1 : j;
    }
    return out.empty() ? std::string(spec) : out;
}

std::string effort_label(const std::optional<std::string>& effort) {
    if (!effort || effort->empty()) return {};
    return settings::effort_display_name(lower_copy(*effort));
}

std::string trim_copy(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string truncate_to_width(IRenderer& r, std::string_view s, float size, FontStyle st, float max_w) {
    if (max_w <= 0.f) return {};
    if (text_width(r, s, size, st) <= max_w) return std::string(s);
    std::string out;
    size_t i = 0;
    const float ell_w = text_width(r, "...", size, st);
    while (i < s.size()) {
        size_t next = i + utf8_cp_size(static_cast<unsigned char>(s[i]));
        if (next > s.size()) next = s.size();
        std::string_view cp = s.substr(i, next - i);
        if (text_width(r, out, size, st) + text_width(r, cp, size, st) + ell_w > max_w) break;
        out.append(cp);
        i = next;
    }
    out += "...";
    return out;
}

// ---------------------------------------------------------------------------
// Markdown block parser
// ---------------------------------------------------------------------------

std::vector<MdBlock> parse_markdown(std::string_view text) {
    std::vector<MdBlock> out;
    if (text.empty()) return out;

    std::vector<std::string_view> lines;
    size_t i = 0;
    while (i < text.size()) {
        size_t j = text.find('\n', i);
        if (j == std::string_view::npos) {
            lines.push_back(text.substr(i));
            break;
        }
        lines.push_back(text.substr(i, j - i));
        i = j + 1;
    }
    if (lines.empty()) lines.push_back(text);

    bool in_fence = false;
    char fence_ch = '`';
    size_t fence_len = 3;
    std::string fence_lang;
    std::string fence_code;
    bool fence_diff = false;

    auto flush_code = [&](bool unclosed) {
        MdBlock b;
        b.kind = MdBlockKind::CodeBlock;
        b.lang = fence_lang;
        b.code = std::move(fence_code);
        b.is_diff = fence_diff;
        b.fence_unclosed = unclosed;
        out.push_back(std::move(b));
        fence_code.clear();
        fence_lang.clear();
        fence_diff = false;
    };

    // Paragraph / quote accumulation.
    std::string para;
    auto flush_para = [&]() {
        if (para.empty()) return;
        MdBlock b;
        b.kind = MdBlockKind::Paragraph;
        parse_inline_into(para, b.spans);
        out.push_back(std::move(b));
        para.clear();
    };

    std::string quote;
    auto flush_quote = [&]() {
        if (quote.empty()) return;
        MdBlock b;
        b.kind = MdBlockKind::BlockQuote;
        parse_inline_into(quote, b.spans);
        out.push_back(std::move(b));
        quote.clear();
    };

    for (size_t li = 0; li < lines.size(); ++li) {
        std::string_view line = strip_cr(lines[li]);

        if (in_fence) {
            if (is_fence_close(line, fence_ch, fence_len)) {
                flush_code(false);
                in_fence = false;
            } else {
                fence_code.append(line);
                fence_code += '\n';
            }
            continue;
        }

        FenceOpen fo = match_fence_open(line);
        if (fo.ok) {
            flush_para();
            flush_quote();
            in_fence = true;
            fence_ch = fo.ch;
            fence_len = fo.len;
            fence_lang = lower_copy(fo.rest);
            // Strip an optional " title" style suffix: keep first token only.
            size_t sp = fence_lang.find(' ');
            if (sp != std::string::npos) fence_lang.resize(sp);
            fence_diff = (fence_lang == "diff");
            fence_code.clear();
            continue;
        }

        if (is_blank_line(line)) {
            flush_para();
            flush_quote();
            continue;
        }

        std::string_view heading_rest;
        int hlevel = heading_level(line, heading_rest);
        if (hlevel > 0) {
            flush_para();
            flush_quote();
            MdBlock b;
            b.kind = MdBlockKind::Heading;
            b.level = hlevel;
            parse_inline_into(heading_rest, b.spans);
            out.push_back(std::move(b));
            continue;
        }

        if (is_hr_line(line)) {
            flush_para();
            flush_quote();
            MdBlock b;
            b.kind = MdBlockKind::HorizontalRule;
            out.push_back(std::move(b));
            continue;
        }

        if (line[0] == '>') {
            flush_para();
            std::string_view q = line.substr(1);
            if (!q.empty() && q[0] == ' ') q.remove_prefix(1);
            if (!quote.empty()) quote += ' ';
            quote.append(trim_view(q));
            continue;
        }
        flush_quote();

        if (line.find('|') != std::string_view::npos && li + 1 < lines.size() &&
            is_table_rule(strip_cr(lines[li + 1]))) {
            flush_para();
            MdBlock b;
            b.kind = MdBlockKind::Table;
            size_t cols = 0;
            for (size_t row = li; row < lines.size(); ++row) {
                const std::string_view text_row = strip_cr(lines[row]);
                if (row == li + 1) continue;
                if (is_blank_line(text_row) || text_row.find('|') == std::string_view::npos) break;
                auto cells = split_table_row(text_row);
                if (row == li) cols = cells.size();
                cells.resize(cols);
                std::vector<MdBlock> parsed(cols);
                for (size_t k = 0; k < cols; ++k) {
                    parse_inline_into(cells[k], parsed[k].spans);
                    if (row != li) continue;
                    for (MdSpan& sp : parsed[k].spans)
                        if (sp.kind == MdSpanKind::Plain) sp.kind = MdSpanKind::Bold;
                }
                b.rows.push_back(std::move(parsed));
            }
            li += b.rows.size();  // header + rule + body, minus the loop's own ++li
            if (cols > 0) out.push_back(std::move(b));
            continue;
        }

        ListMatch lm = match_list_item(line);
        if (lm.ok) {
            flush_para();
            MdBlock b;
            if (lm.rest.size() >= 3 && lm.rest[0] == '[' && lm.rest[2] == ']' &&
                (lm.rest.size() == 3 || lm.rest[3] == ' ') &&
                (lm.rest[1] == ' ' || lm.rest[1] == 'x' || lm.rest[1] == 'X')) {
                b.task = lm.rest[1] != ' ';
                lm.rest = trim_view(lm.rest.substr(3));
            }
            b.kind = lm.numbered ? MdBlockKind::NumberedItem : MdBlockKind::BulletItem;
            b.level = lm.indent;
            b.number = lm.number;
            parse_inline_into(lm.rest, b.spans);
            out.push_back(std::move(b));
            continue;
        }

        // Indented continuation of the previous block (hard-wrapped lists).
        if ((line[0] == ' ' || line[0] == '\t') && !out.empty()) {
            MdBlock& prev = out.back();
            if (prev.kind == MdBlockKind::BulletItem || prev.kind == MdBlockKind::NumberedItem ||
                prev.kind == MdBlockKind::Paragraph) {
                std::string_view cont = trim_view(line);
                if (!cont.empty()) {
                    if (!prev.spans.empty() && prev.spans.back().kind == MdSpanKind::Plain) {
                        prev.spans.back().text += ' ';
                        prev.spans.back().text.append(cont);
                    } else {
                        prev.spans.push_back(MdSpan{MdSpanKind::Plain, std::string(cont), {}});
                    }
                }
                continue;
            }
        }

        if (!para.empty()) para += ' ';
        para.append(trim_view(line));
    }

    flush_para();
    flush_quote();
    if (in_fence) flush_code(true);  // graceful: unclosed fence while streaming
    return out;
}

const std::vector<MdBlock>& parse_markdown_cached(MdParseCache& cache, const std::string& text) {
    uint64_t h = fnv1a(text);
    if (h != cache.hash) {
        cache.hash = h;
        cache.blocks = parse_markdown(text);
    }
    return cache.blocks;
}

// ---------------------------------------------------------------------------
// Block layout
// ---------------------------------------------------------------------------

BlockGeom layout_block(IRenderer& r, const MdBlock& b, float col_w) {
    BlockGeom g;
    g.card_w = col_w;

    if (b.kind == MdBlockKind::HorizontalRule) {
        g.h = 17.f;
        return g;
    }

    if (b.kind == MdBlockKind::CodeBlock) {
        g.pad = 10.f;
        g.header_h = 26.f;
        g.font_size = metrics::TEXT_CHAT_CODE;
        g.line_h = nat_line_h(r, g.font_size, FontStyle::Mono) + 2.5f;
        g.text_x = g.pad + 2.f;

        // Split code into lines (ranges into b.code).
        size_t i = 0;
        const std::string& code = b.code;
        while (i < code.size()) {
            size_t j = code.find('\n', i);
            if (j == std::string::npos) j = code.size();
            g.code_lines.push_back(LineGeom{0.f, g.line_h, i, j});
            i = j + 1;
        }
        if (g.code_lines.empty()) g.code_lines.push_back(LineGeom{0.f, g.line_h, 0, 0});

        // Syntax highlight all lines once (cached in the geom).
        SynState st;
        g.code_syn.reserve(g.code_lines.size());
        for (const LineGeom& cl : g.code_lines) {
            std::string_view line(code.data() + cl.start, cl.end - cl.start);
            if (b.is_diff) {
                std::vector<SynSpan> spans;
                if (!line.empty()) {
                    SynKind k = diff_line_kind(line);
                    if (line.size() >= 3 && (line.substr(0, 3) == "+++" || line.substr(0, 3) == "---")) {
                        spans.push_back(SynSpan{0, line.size(), SynKind::Type});
                    } else {
                        spans.push_back(SynSpan{0, line.size(), k});
                    }
                }
                g.code_syn.push_back(std::move(spans));
            } else {
                g.code_syn.push_back(highlight_code_line(b.lang, line, st));
            }
        }

        float y = g.header_h + g.pad * 0.5f;
        for (LineGeom& cl : g.code_lines) {
            cl.y = y;
            y += g.line_h;
        }
        g.h = y + g.pad * 0.5f;
        return g;
    }

    if (b.kind == MdBlockKind::Table) {
        constexpr float kPad = 9.f;
        const size_t cols = b.rows.empty() ? 0 : b.rows[0].size();
        // Natural column widths; when they do not fit, columns narrower than an
        // equal share keep their width and the wide ones split what is left.
        std::vector<float> w(cols, 0.f);
        for (const auto& row : b.rows) {
            for (size_t c = 0; c < cols; ++c) {
                float cell_w = 2.f * kPad + 6.f;
                for (const MdSpan& sp : row[c].spans) {
                    cell_w += text_width(r, sp.text, metrics::TEXT_CHAT,
                                         sp.kind == MdSpanKind::Bold ? FontStyle::UiBold : FontStyle::Ui) +
                              (sp.kind == MdSpanKind::InlineCode ? 8.f : 0.f);
                }
                w[c] = std::max(w[c], cell_w);
            }
        }
        std::vector<size_t> order(cols);
        for (size_t c = 0; c < cols; ++c) order[c] = c;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t c) { return w[a] < w[c]; });
        float left = col_w;
        for (size_t k = 0; k < cols; ++k) {
            float& cw = w[order[k]];
            cw = std::min(cw, left / static_cast<float>(cols - k));
            left -= cw;
        }
        g.col_x.push_back(0.f);
        for (float cw : w) g.col_x.push_back(g.col_x.back() + cw);
        g.card_w = g.col_x.back();
        g.row_y.push_back(0.f);
        for (const auto& row : b.rows) {
            float h = 0.f;
            auto& cells = g.cells.emplace_back();
            for (size_t c = 0; c < cols; ++c) {
                cells.push_back(layout_block(r, row[c], w[c] - 2.f * kPad));
                h = std::max(h, cells.back().h);
            }
            g.row_y.push_back(g.row_y.back() + h + 10.f);
        }
        g.pad = kPad;
        g.h = g.row_y.back();
        return g;
    }

    // Text-ish blocks: build the plain string + span ranges.
    for (const MdSpan& sp : b.spans) {
        size_t start = g.plain.size();
        g.plain += sp.text;
        g.span_ranges.emplace_back(start, g.plain.size());
    }

    float size = metrics::TEXT_CHAT;
    FontStyle style = FontStyle::Ui;
    float indent = 0.f;
    float gutter = 0.f;
    switch (b.kind) {
        case MdBlockKind::Heading:
            size = heading_size(b.level);
            style = heading_font(b.level);
            break;
        case MdBlockKind::BulletItem:
        case MdBlockKind::NumberedItem:
            indent = static_cast<float>(b.level) * 16.f;
            gutter = 16.f;
            break;
        case MdBlockKind::BlockQuote:
            indent = 12.f;
            size = metrics::TEXT_CHAT;
            break;
        default:
            break;
    }
    g.font_size = size;
    g.line_h = nat_line_h(r, size, style) + block_extra_leading(b.kind);
    g.text_x = indent + gutter;

    float text_w = col_w - g.text_x;
    if (text_w < 40.f) text_w = 40.f;
    // Code, bold text and file icons are wider than the body font: measure each
    // line as it will be drawn and wrap again, tighter, where it would overflow.
    auto drawn_width = [&](size_t from, size_t to) {
        float w = 0.f;
        std::string target;
        for (size_t si = 0; si < b.spans.size(); ++si) {
            const auto [ss, se] = g.span_ranges[si];
            const size_t a = std::max(from, ss), e = std::min(to, se);
            if (a >= e) continue;
            const MdSpan& sp = b.spans[si];
            const std::string_view piece = std::string_view(g.plain).substr(a, e - a);
            if (is_file_chip_span(sp, target)) {
                w += text_width(r, piece, size, style) + (a == ss ? kFileChipIconAdvance : 0.f);
            } else if (sp.kind == MdSpanKind::InlineCode) {
                w += text_width(r, piece, metrics::TEXT_CHAT_CODE, FontStyle::Mono);
            } else {
                w += text_width(r, piece, size, sp.kind == MdSpanKind::Bold ? FontStyle::UiBold : style);
            }
        }
        return w;
    };
    wrap_text_block(r, g.plain, text_w, size, style, g.line_h, 0.f, g.lines);
    const bool mixed = std::any_of(b.spans.begin(), b.spans.end(),
                                   [](const MdSpan& sp) { return sp.kind != MdSpanKind::Plain; });
    for (size_t li = 0; mixed && li < g.lines.size(); ++li) {
        for (int tries = 0; tries < 6; ++tries) {
            const LineGeom line = g.lines[li];
            const float w = drawn_width(line.start, line.end);
            if (w <= text_w) break;
            // Start from the width this line was measured at, so every try drops something.
            const float measured = text_width(r, std::string_view(g.plain).substr(line.start, line.end - line.start), size, style);
            const float limit = std::max(40.f, std::min(measured * text_w / w, measured - 1.f));
            // Only this line gets the tighter limit; the rest of the text wraps normally again.
            std::vector<LineGeom> again;
            wrap_text_block(r, std::string_view(g.plain).substr(line.start), limit, size, style, g.line_h, 0.f, again);
            if (again.size() < 2) break;
            const size_t next = line.start + again[1].start;
            g.lines.resize(li);
            g.lines.push_back(LineGeom{line.y, line.h, line.start, line.start + again[0].end});
            const float y = line.y + g.line_h;
            std::vector<LineGeom> rest;
            wrap_text_block(r, std::string_view(g.plain).substr(next), text_w, size, style, g.line_h, y, rest);
            for (LineGeom& l : rest) {
                l.start += next;
                l.end += next;
                g.lines.push_back(l);
            }
        }
    }
    g.h = g.lines.empty() ? g.line_h : g.lines.back().y + g.line_h;
    return g;
}

// ---------------------------------------------------------------------------
// Block rendering (line-level culling against `view`)
// ---------------------------------------------------------------------------

namespace {

SpanStyle span_style(const Theme& tk, MdSpanKind kind) {
    SpanStyle s;
    switch (kind) {
        case MdSpanKind::Plain:
            s.color = tk.foreground;
            break;
        case MdSpanKind::Bold:
            s.font = FontStyle::UiBold;
            s.color = tk.foreground;
            break;
        case MdSpanKind::Italic:
            // No italic face in FontStyle; distinguish with a muted tint.
            s.color = Color::mix(tk.foreground, tk.text_secondary, 0.45f);
            break;
        case MdSpanKind::InlineCode:
            s.font = FontStyle::Mono;
            s.color = tk.foreground.with_alpha(0.92f);
            s.chip = true;
            break;
        case MdSpanKind::Link:
            s.color = tk.blue;
            s.underline = true;
            break;
    }
    return s;
}

void render_text_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                       Rect view) {
    const Theme& tk = r.theme();
    const float base_size = g.font_size;
    FontStyle base_font = FontStyle::Ui;
    Color base_color = tk.foreground;
    if (b.kind == MdBlockKind::Heading) {
        base_font = heading_font(b.level);
        base_color = tk.foreground;
    } else if (b.kind == MdBlockKind::BlockQuote) {
        base_color = tk.text_secondary;
    }
    const float nat_h = nat_line_h(r, base_size, base_font);

    // Block decorations.
    if (b.kind == MdBlockKind::BlockQuote) {
        r.push_quad(Rect{origin.x + 2.f, origin.y + 2.f, 2.5f, std::max(0.f, g.h - 4.f)},
                    tk.border_heavy, 1.25f);
    }

    for (size_t li = 0; li < g.lines.size(); ++li) {
        const LineGeom& ln = g.lines[li];
        float sy = origin.y + ln.y;
        if (sy + ln.h < view.y || sy > view.y + view.h) continue;
        float ty = sy + (ln.h - nat_h) * 0.5f;

        // Bullet / number gutter only on the first wrapped line (li == 0).
        if (li == 0) {
            if (b.task) {
                const Rect box{origin.x + static_cast<float>(b.level) * 16.f, sy + (ln.h - 12.f) * 0.5f,
                               12.f, 12.f};
                r.push_quad(box, *b.task ? tk.accent.with_alpha(0.25f) : Color{}, 3.f, 1.f,
                            *b.task ? tk.accent : tk.text_tertiary);
                if (*b.task) r.draw_icon(IconId::Check, box.inset(1.5f), tk.accent);
            } else if (b.kind == MdBlockKind::BulletItem) {
                float bx = origin.x + static_cast<float>(b.level) * 16.f;
                // Level 0: solid dot (• U+2022). Level 1+: hollow circle (◦ U+25E6).
                const char* bullet = (b.level == 0) ? "\xE2\x80\xA2" : "\xE2\x97\xA6";
                draw_text(r, bullet, bx + 3.f, ty, base_size,
                          Color::mix(tk.foreground, tk.text_tertiary, 0.35f), base_font);
            } else if (b.kind == MdBlockKind::NumberedItem) {
                std::string num = std::to_string(b.number) + ".";
                float bx = origin.x + static_cast<float>(b.level) * 16.f;
                float nw = text_width(r, num, base_size, base_font);
                draw_text(r, num, bx + 14.f - nw, ty, base_size, tk.text_tertiary, base_font);
            }
        }

        // Walk spans intersecting this line.
        float x = origin.x + g.text_x;
        const size_t ls = ln.start;
        const size_t le = ln.end;
        for (size_t si = 0; si < b.spans.size(); ++si) {
            size_t ss = g.span_ranges[si].first;
            size_t se = g.span_ranges[si].second;
            if (se <= ls || ss >= le) continue;
            size_t ps = std::max(ss, ls);
            size_t pe = std::min(se, le);
            if (pe <= ps) continue;
            std::string_view piece(g.plain.data() + ps, pe - ps);
            SpanStyle ss_style = span_style(tk, b.spans[si].kind);
            const std::string& url = b.spans[si].url;
            const bool is_missing_img = b.spans[si].kind == MdSpanKind::Link &&
                                        url.rfind("gc-missing-img://", 0) == 0;
            std::string file_target;
            const bool is_file_chip = !is_missing_img && is_file_chip_span(b.spans[si], file_target);
            if (is_missing_img) {
                const std::string target = url.substr(17);
                const float card_w = std::min(300.f, std::max(160.f, text_width(r, piece, metrics::TEXT_UI_SM, FontStyle::Ui) + 120.f));
                Rect card{x, sy, card_w, ln.h + 18.f};
                r.push_quad(card, tk.code_block_bg, 8.f, 1.f, tk.border);
                r.draw_icon(IconId::Image, Rect{card.x + 8.f, card.y + 8.f, 14.f, 14.f}, tk.text_tertiary);
                draw_text(r, tr(ctx.state, "Couldn't open this image", "画像を開けませんでした"),
                          card.x + 28.f, card.y + 7.f, metrics::TEXT_UI_XS, tk.text_secondary, FontStyle::UiMedium);
                const char* retry_lbl = tr(ctx.state, "Retry", "再試行");
                const char* dl_lbl = tr(ctx.state, "Download", "開く");
                const float rw = text_width(r, retry_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 12.f;
                const float dw = text_width(r, dl_lbl, metrics::TEXT_UI_XS, FontStyle::UiMedium) + 12.f;
                Rect rbtn{card.right() - 8.f - rw - 6.f - dw, card.y + 5.f, rw, 18.f};
                Rect dbtn{card.right() - 8.f - dw, card.y + 5.f, dw, 18.f};
                r.push_quad(rbtn, tk.btn_secondary_bg, 5.f);
                draw_text(r, retry_lbl, rbtn.x + 6.f, rbtn.y + 2.f, metrics::TEXT_UI_XS, tk.foreground, FontStyle::UiMedium);
                ctx.add_hit_clipped(rbtn, view, HitKind::MissingImageRetry, 0, target);
                r.push_quad(dbtn, tk.btn_secondary_bg, 5.f);
                draw_text(r, dl_lbl, dbtn.x + 6.f, dbtn.y + 2.f, metrics::TEXT_UI_XS, tk.foreground, FontStyle::UiMedium);
                ctx.add_hit_clipped(dbtn, view, HitKind::MissingImageDownload, 0, target);
                x += card_w + 6.f;
                continue;
            }
            FontStyle f = ss_style.font;
            Color col = ss_style.color;
            float piece_size = (b.spans[si].kind == MdSpanKind::InlineCode) ? metrics::TEXT_CHAT_CODE
                                                                            : base_size;
            if (is_file_chip) {
                f = (b.kind == MdBlockKind::Heading) ? base_font : FontStyle::Ui;
                piece_size = base_size;
                col = (tk.variant == ThemeVariant::Dark)
                          ? tk.claude_accent
                          : Color::mix(tk.claude_accent, tk.accent, 0.25f);
                ss_style.chip = false;
                ss_style.underline = false;
            } else {
                // Headings set the base font for their text spans (matches the
                // font used during wrap measurement in layout_block).
                if (b.kind == MdBlockKind::Heading && b.spans[si].kind != MdSpanKind::InlineCode &&
                    b.spans[si].kind != MdSpanKind::Bold) {
                    f = base_font;
                }
                if (b.kind == MdBlockKind::BlockQuote && b.spans[si].kind == MdSpanKind::Plain) {
                    col = base_color;
                }
            }
            const float chip_start_x = x;
            if (is_file_chip && ps == ss) {
                r.draw_icon(IconId::Code,
                            Rect{x, sy + (ln.h - kFileChipIconSize) * 0.5f,
                                 kFileChipIconSize, kFileChipIconSize},
                            Color::mix(col, tk.text_tertiary, 0.35f));
                x += kFileChipIconAdvance;
            }
            float w = text_width(r, piece, piece_size, f);
            if (ss_style.chip) {
                // Soft borderless inline code pill (Synara style).
                const bool dark = tk.variant == ThemeVariant::Dark;
                float chip_h = nat_line_h(r, piece_size, f) + 3.f;
                Rect chip_rect{x - 2.5f, sy + (ln.h - chip_h) * 0.5f, w + 5.f, chip_h};
                r.push_quad(chip_rect, tk.foreground.with_alpha(dark ? 0.075f : 0.06f), 4.f);
            }
            if (ctx.sel_render_turn != std::string::npos) {
                size_t hs, he;
                if (sel_subrange(ctx, ctx.sel_render_turn, SelSection::Block, ctx.sel_render_block,
                                 ps, pe, hs, he)) {
                    const float hx0 = x + text_width(r, piece.substr(0, hs - ps), piece_size, f);
                    const float hx1 = x + text_width(r, piece.substr(0, he - ps), piece_size, f);
                    r.push_quad(Rect{hx0, sy + 1.f, hx1 - hx0, ln.h - 2.f},
                                tk.accent.with_alpha(0.25f), 3.f);
                }
            }
            draw_text(r, piece, x, ty + (nat_h - nat_line_h(r, piece_size, f)) * 0.5f, piece_size, col, f);
            if (is_file_chip) {
                const Rect chip_rc{chip_start_x, sy, (x + w) - chip_start_x, ln.h};
                if (chip_rc.intersect(view).contains(ctx.mouse)) {
                    float uy = ty + nat_h - 1.5f;
                    r.push_line(Point{x, uy}, Point{x + w, uy}, 1.f, col.with_alpha(0.85f));
                }
                ctx.add_hit_clipped(chip_rc, view, HitKind::OpenLink, 0, file_target);
            } else if (ss_style.underline) {
                float uy = ty + nat_h - 1.5f;
                r.push_line(Point{x, uy}, Point{x + w, uy}, 1.f, col.with_alpha(0.6f));
                ctx.add_hit_clipped(Rect{x, sy, w, ln.h}, view, HitKind::OpenLink, 0, b.spans[si].url);
            }
            x += w;
        }
    }
}

void render_code_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                       Rect view) {
    const Theme& tk = r.theme();
    const bool dark = tk.variant == ThemeVariant::Dark;
    Rect card{origin.x, origin.y, g.card_w, g.h};
    r.push_quad(card, tk.code_block_bg, metrics::RADIUS_LG, 1.f, tk.border);

    // Subtle full-width header band + full-width hairline seam.
    r.push_quad_radii(Rect{origin.x + 1.f, origin.y + 1.f, g.card_w - 2.f, g.header_h - 1.f},
                      tk.foreground.with_alpha(dark ? 0.032f : 0.025f),
                      Radii{metrics::RADIUS_LG - 1.f, metrics::RADIUS_LG - 1.f, 0.f, 0.f});

    // Header: language label (left) + Copy button (right).
    float header_cy = origin.y + g.header_h * 0.5f;
    std::string lang_label = b.lang.empty() ? "code" : b.lang;
    if (b.fence_unclosed) lang_label += " \xE2\x80\xA2";  // streaming dot
    float label_size = metrics::TEXT_UI_XS;
    draw_text(r, lang_label, origin.x + g.pad + 2.f, header_cy - nat_line_h(r, label_size, FontStyle::Mono) * 0.5f,
              label_size, tk.text_tertiary, FontStyle::Mono);

    const bool is_copied = ctx.anim_t < ctx.copied_until_t && ctx.copied_hash == fnv1a(b.code);
    if (is_copied) r.request_animation_tick();
    const char* copy_lbl = is_copied ? tr(ctx.state, "Copied", "コピー済み")
                                     : tr(ctx.state, "Copy", "コピー");
    const float copy_size = metrics::TEXT_UI_XS;
    const float copy_icon = 11.f;
    float copy_text_w = text_width(r, copy_lbl, copy_size, FontStyle::UiMedium);
    float copy_w = copy_icon + 5.f + copy_text_w + 12.f;
    Rect copy_rect{origin.x + g.card_w - g.pad - copy_w, origin.y + 3.f, copy_w, g.header_h - 6.f};
    const bool copy_hov = copy_rect.intersect(view).contains(ctx.mouse);
    const float cht = r.animate_value(0xC0910000ull ^ fnv1a(b.code), copy_hov ? 1.f : 0.f, 22.f);
    if (cht > 0.01f) {
        r.push_quad(copy_rect, tk.list_hover.mul_alpha(cht), 6.f);
    }
    const Color copy_fg = is_copied ? tk.success : Color::mix(tk.text_tertiary, tk.foreground, cht);
    r.draw_icon(is_copied ? IconId::Check : IconId::Copy,
                Rect{copy_rect.x + 5.f, copy_rect.y + (copy_rect.h - copy_icon) * 0.5f, copy_icon, copy_icon},
                copy_fg);
    draw_text(r, copy_lbl, copy_rect.x + 5.f + copy_icon + 5.f,
              copy_rect.y + (copy_rect.h - nat_line_h(r, copy_size, FontStyle::UiMedium)) * 0.5f, copy_size,
              copy_fg, FontStyle::UiMedium);
    ctx.add_hit_clipped(copy_rect, view, HitKind::CopyCode, 0, b.code);

    // Full-width hairline under the header.
    r.push_quad(Rect{origin.x, origin.y + g.header_h, g.card_w, 1.f}, tk.border);

    // Code lines with culling.
    r.push_clip(Rect{origin.x + 1.f, origin.y + g.header_h, g.card_w - 2.f, g.h - g.header_h - 1.f});
    for (size_t li = 0; li < g.code_lines.size(); ++li) {
        const LineGeom& cl = g.code_lines[li];
        float sy = origin.y + cl.y;
        if (sy + cl.h < view.y || sy > view.y + view.h) continue;
        std::string_view line(b.code.data() + cl.start, cl.end - cl.start);

        // Unified diff background strips.
        if (b.is_diff && !line.empty()) {
            Color strip;
            if (line[0] == '+' && line.substr(0, 3) != "+++") strip = tk.diff_added_bg;
            else if (line[0] == '-' && line.substr(0, 3) != "---") strip = tk.diff_deleted_bg;
            if (strip.a > 0.f) {
                r.push_quad(Rect{origin.x + 1.f, sy, g.card_w - 2.f, cl.h}, strip, 0.f);
            }
        }

        // Syntax spans (gaps render in the plain color).
        float x = origin.x + g.text_x;
        float ty = sy + (cl.h - nat_line_h(r, g.font_size, FontStyle::Mono)) * 0.5f;
        size_t cursor = 0;
        auto draw_range = [&](size_t s, size_t e, Color col) {
            if (e <= s) return;
            std::string_view piece = line.substr(s, e - s);
            float w = text_width(r, piece, g.font_size, FontStyle::Mono);
            if (ctx.sel_render_turn != std::string::npos) {
                size_t hs, he;
                if (sel_subrange(ctx, ctx.sel_render_turn, SelSection::Block, ctx.sel_render_block,
                                 cl.start + s, cl.start + e, hs, he)) {
                    const float hx0 = x + text_width(r, line.substr(s, hs - cl.start - s),
                                                     g.font_size, FontStyle::Mono);
                    const float hx1 = x + text_width(r, line.substr(s, he - cl.start - s),
                                                     g.font_size, FontStyle::Mono);
                    r.push_quad(Rect{hx0, sy + 1.f, hx1 - hx0, cl.h - 2.f},
                                tk.accent.with_alpha(0.25f), 3.f);
                }
            }
            draw_text(r, piece, x, ty, g.font_size, col, FontStyle::Mono);
            x += w;
        };
        Color plain_col = tk.foreground.with_alpha(0.92f);
        if (b.is_diff && !line.empty()) {
            if (line[0] == '+') plain_col = Color::mix(tk.success, tk.foreground, 0.25f);
            else if (line[0] == '-') plain_col = Color::mix(tk.destructive, tk.foreground, 0.25f);
            else if (line[0] == '@') plain_col = tk.purple;
        }
        for (const SynSpan& sp : g.code_syn[li]) {
            if (sp.start > cursor) draw_range(cursor, sp.start, plain_col);
            Color col = syn_color(tk, sp.kind);
            if (b.is_diff) {
                if (sp.kind == SynKind::String) col = Color::mix(tk.success, tk.foreground, 0.25f);
                else if (sp.kind == SynKind::Keyword) col = Color::mix(tk.destructive, tk.foreground, 0.25f);
                else if (sp.kind == SynKind::Type) col = tk.purple;
            }
            draw_range(sp.start, sp.end, col);
            cursor = sp.end;
        }
        if (cursor < line.size()) draw_range(cursor, line.size(), plain_col);
    }
    r.pop_clip();
}

}  // namespace

void render_block(IRenderer& r, ChatCtx& ctx, const MdBlock& b, const BlockGeom& g, Point origin,
                  Rect view) {
    // Whole-block cull.
    if (origin.y + g.h < view.y || origin.y > view.y + view.h) return;

    if (b.kind == MdBlockKind::HorizontalRule) {
        float cy = origin.y + g.h * 0.5f;
        r.push_line(Point{origin.x, cy}, Point{origin.x + g.card_w, cy}, 1.f, r.theme().border);
        return;
    }
    if (b.kind == MdBlockKind::CodeBlock) {
        render_code_block(r, ctx, b, g, origin, view);
        return;
    }
    if (b.kind == MdBlockKind::Table) {
        const Theme& tk = r.theme();
        // Table cells lay out their own plain-text spaces; suppress selection
        // highlights inside them (tables are not selection targets in v1).
        const size_t saved_turn = ctx.sel_render_turn;
        const size_t saved_block = ctx.sel_render_block;
        ctx.sel_render_turn = std::string::npos;
        const Rect card{origin.x, origin.y, g.card_w, g.h};
        const bool dark = tk.variant == ThemeVariant::Dark;
        if (g.row_y.size() >= 2) {
            r.push_quad_radii(Rect{card.x, card.y, card.w, g.row_y[1] - g.row_y[0]},
                              tk.foreground.with_alpha(dark ? 0.035f : 0.028f),
                              Radii{metrics::RADIUS_SM, metrics::RADIUS_SM, 0.f, 0.f});
        }
        r.push_quad(card, Color{}, metrics::RADIUS_SM, 1.f, tk.border);
        for (size_t row = 0; row < g.cells.size(); ++row) {
            const float ry = origin.y + g.row_y[row];
            if (row > 0) r.push_line({card.x, ry}, {card.right(), ry}, 1.f, tk.border);
            for (size_t c = 0; c < g.cells[row].size(); ++c) {
                if (c > 0) {
                    r.push_quad(Rect{origin.x + g.col_x[c], ry, 1.f, g.row_y[row + 1] - g.row_y[row]},
                                tk.border.with_alpha(0.45f));
                }
                const Rect cell{origin.x + g.col_x[c], ry, g.col_x[c + 1] - g.col_x[c],
                                g.row_y[row + 1] - g.row_y[row]};
                r.push_clip(cell);  // a long word must not run into the next column
                render_text_block(r, ctx, b.rows[row][c], g.cells[row][c], {cell.x + g.pad, ry + 5.f}, view);
                r.pop_clip();
            }
        }
        ctx.sel_render_turn = saved_turn;
        ctx.sel_render_block = saved_block;
        return;
    }
    render_text_block(r, ctx, b, g, origin, view);
}

size_t text_block_hit_offset(IRenderer& r, const MdBlock& b, const BlockGeom& g, const LineGeom& ln,
                             float x_rel) {
    const float base_size = g.font_size;
    FontStyle base_font = FontStyle::Ui;
    if (b.kind == MdBlockKind::Heading) base_font = heading_font(b.level);
    float x = 0.f;
    const size_t ls = ln.start;
    const size_t le = ln.end;
    for (size_t si = 0; si < b.spans.size() && si < g.span_ranges.size(); ++si) {
        const size_t ss = g.span_ranges[si].first;
        const size_t se = g.span_ranges[si].second;
        if (se <= ls || ss >= le) continue;
        const size_t ps = std::max(ss, ls);
        const size_t pe = std::min(se, le);
        if (pe <= ps) continue;
        const std::string_view piece(g.plain.data() + ps, pe - ps);
        // Mirror render_text_block's per-span font choices.
        std::string file_target;
        const bool is_file_chip = is_file_chip_span(b.spans[si], file_target);
        FontStyle f = FontStyle::Ui;
        float piece_size = base_size;
        if (is_file_chip) {
            f = (b.kind == MdBlockKind::Heading) ? base_font : FontStyle::Ui;
            if (ps == ss) {
                if (x_rel < x + kFileChipIconAdvance) return ps;
                x += kFileChipIconAdvance;
            }
        } else {
            if (b.spans[si].kind == MdSpanKind::Bold) f = FontStyle::UiBold;
            else if (b.spans[si].kind == MdSpanKind::InlineCode) f = FontStyle::Mono;
            if (b.kind == MdBlockKind::Heading && b.spans[si].kind != MdSpanKind::InlineCode &&
                b.spans[si].kind != MdSpanKind::Bold) {
                f = base_font;
            }
            if (b.spans[si].kind == MdSpanKind::InlineCode) {
                piece_size = metrics::TEXT_CHAT_CODE;
            }
        }
        const float w = text_width(r, piece, piece_size, f);
        if (x_rel < x + w) {
            return ps + r.char_offset_at_x(piece, piece_size, f, x_rel - x);
        }
        x += w;
    }
    return le;
}

}  // namespace greencode::ui::chat
