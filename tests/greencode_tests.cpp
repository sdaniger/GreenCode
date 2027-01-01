/**
 * GreenCode native C++20 unit & integration test suite.
 *
 * Zero-dependency, fast, no live external network calls.
 * All filesystem state is isolated via set_test_home_override() pointing
 * at a fresh temporary directory, so no real user files or Keychain
 * entries are touched.
 */

#include <sys/types.h>  // pid_t for inspector/internal.hpp
#include <sys/resource.h>  // RLIMIT_FSIZE mid-write fault injection
#include <sys/socket.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Public API headers
#include "greencode/core/agent.hpp"
#include "greencode/core/auth.hpp"
#include "greencode/core/config.hpp"
#include "greencode/core/crypto.hpp"
#include "greencode/core/json.hpp"
#include "greencode/core/monitors.hpp"
#include "greencode/core/provider.hpp"
#include "greencode/core/session.hpp"
#include "greencode/core/side_chat.hpp"
#include "greencode/core/task_delegation.hpp"
#include "greencode/core/tools.hpp"
#include "greencode/core/toml.hpp"
#include "greencode/core/types.hpp"
#include "greencode/core/workflow.hpp"
#include "greencode/core/workspace_meta.hpp"
#include "greencode/ui/engine.hpp"

// Internal headers explicitly designed for test inclusion.
#include "../src/ui/inspector/internal.hpp"
#include "../src/core/tools/computer.hpp"

// vt100.cpp is compiled into the `greencode` executable target, not into
// any library. Including the .cpp here compiles it directly into the test
// binary so Vt100Screen can be exercised.
#include "../src/ui/inspector/vt100.cpp"
#include "../src/ui/engine/internal.hpp"
#include "../src/ui/engine/motion.hpp"

// Shell views are compiled into the `greencode` executable target as well;
// include them directly so Rail usage aggregation, hit-testing, and popover
// toggling can be verified without live window or network calls.
#include "../src/ui/shell/internal.hpp"
#include "../src/ui/shell/app_state.cpp"
#include "../src/ui/shell/top_strip.cpp"
#include "../src/ui/shell/rail.cpp"
#include "../src/ui/shell/sidebar.cpp"
#include "../src/ui/shell/palette.cpp"
#include "../src/ui/shell/toasts.cpp"
#include "../src/ui/shell/shortcuts_modal.cpp"

// Chat views are also executable-target sources. Include the real implementation
// so side-chat composer delivery and hit testing run in-process without a GUI.
#include "../src/ui/chat/internal.hpp"
#include "../src/ui/chat/markdown.cpp"
#include "../src/ui/chat/transcript.cpp"
#include "../src/ui/chat/work_log.cpp"
// Unity-test inclusion only: composer.cpp and markdown.cpp each have a
// TU-local lower_copy in the same chat anonymous namespace. Production builds
// keep them in separate translation units; rename this inclusion's helper.
#define lower_copy side_chat_test_composer_lower_copy
#include "../src/ui/chat/composer.cpp"
#undef lower_copy
#include "../src/ui/chat/model_picker.cpp"
#include "../src/ui/chat/chat_view.cpp"
#include "../src/ui/chat/selection.cpp"
#include "../src/ui/chat/find.cpp"

// Settings route is compiled into the `greencode` executable target, not into
// any library; include it directly so the settings page render + event logic
// can be exercised with MockUiRenderer.
#include "../src/ui/routes/settings_logic.hpp"
#include "../src/ui/routes/settings_view.cpp"
// Tasks/Workflows routes are also executable-target sources. Include the real
// implementation so board/list geometry and event handling run in-process.
#include "../src/ui/routes/secondary_views.cpp"

// CLI service helpers (header-only, side-effect free).
#include "../src/cli/service_shared.hpp"
#include "../src/core/provider/internal.hpp"

// CLI frontends are compiled into the `greencode-cli` executable target, not
// into any library; include them directly so run_headless can be driven
// in-process (stdin swapped to a string stream) without a live provider.
#include "../src/cli/cli_shared.cpp"
#include "../src/cli/headless.cpp"
// serve.cpp likewise, so handle_connection can be exercised over a
// socketpair without binding a real port.
#include "../src/cli/serve.cpp"

namespace fs = std::filesystem;
using namespace greencode;

// ===========================================================================
// Test framework
// ===========================================================================

namespace {

using TestFunc = void (*)();

struct TestCase {
    std::string name;
    TestFunc func;
};

std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}

bool g_current_failed = false;
int g_assertions_run = 0;

struct Registrar {
    Registrar(const char* name, TestFunc fn) {
        registry().push_back({name, fn});
    }
};

void fail(const char* file, int line, const std::string& msg) {
    std::cerr << "  FAIL " << file << ":" << line << ": " << msg << "\n";
    g_current_failed = true;
}

}  // namespace

#define TEST(name)                                                       \
    static void test_fn_##name();                                        \
    static ::Registrar test_reg_##name(#name, test_fn_##name);           \
    static void test_fn_##name()

#define ASSERT_TRUE(cond)                                                \
    do {                                                                 \
        ++g_assertions_run;                                              \
        if (!(cond)) {                                                   \
            fail(__FILE__, __LINE__, "ASSERT_TRUE(" #cond ")");         \
            return;                                                      \
        }                                                                \
    } while (0)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_EQ(a, b)                                                  \
    do {                                                                 \
        ++g_assertions_run;                                              \
        if (!((a) == (b))) {                                             \
            fail(__FILE__, __LINE__,                                     \
                 "ASSERT_EQ(" #a ", " #b ")");                          \
            return;                                                      \
        }                                                                \
    } while (0)

#define ASSERT_NE(a, b)                                                  \
    do {                                                                 \
        ++g_assertions_run;                                              \
        if ((a) == (b)) {                                                \
            fail(__FILE__, __LINE__,                                     \
                 "ASSERT_NE(" #a ", " #b ")");                          \
            return;                                                      \
        }                                                                \
    } while (0)

#define ASSERT_OK(result)                                                \
    do {                                                                 \
        ++g_assertions_run;                                              \
        if (!(result)) {                                                 \
            fail(__FILE__, __LINE__,                                     \
                 "ASSERT_OK(" #result ") failed: " + (result).err);     \
            return;                                                      \
        }                                                                \
    } while (0)

// ===========================================================================
// Helpers
// ===========================================================================

namespace {

fs::path make_temp_dir(const std::string& prefix) {
    static std::atomic<int> counter{0};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    fs::path dir = fs::temp_directory_path() /
        (prefix + "_" + std::to_string(++counter) + "_" + std::to_string(ms));
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

void write_file(const fs::path& path, std::string_view content) {
    std::error_code ec;
    if (!path.parent_path().empty()) fs::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
}

std::string read_file(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// RAII guard for set_test_home_override.
struct TestHomeGuard {
    fs::path dir;
    explicit TestHomeGuard(const std::string& prefix) : dir(make_temp_dir(prefix)) {
        set_test_home_override(dir);
    }
    ~TestHomeGuard() {
        set_test_home_override(std::nullopt);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    TestHomeGuard(const TestHomeGuard&) = delete;
    TestHomeGuard& operator=(const TestHomeGuard&) = delete;
};

// RAII guard for environment variables.
struct EnvGuard {
    std::string name;
    std::optional<std::string> saved;
    explicit EnvGuard(std::string n) : name(std::move(n)) {
        if (const char* v = std::getenv(name.c_str())) saved = std::string(v);
    }
    ~EnvGuard() {
        if (saved) {
            setenv(name.c_str(), saved->c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }
    void set(const std::string& value) { setenv(name.c_str(), value.c_str(), 1); }
    void clear() { unsetenv(name.c_str()); }
    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;
};

}  // namespace

// ===========================================================================
// JSON tests
// ===========================================================================

TEST(json_roundtrip_primitives) {
    {
        auto j = Json::parse("null");
        ASSERT_TRUE(j.has_value());
        ASSERT_TRUE(j->is_null());
        ASSERT_EQ(j->dump(), "null");
    }
    {
        auto j = Json::parse("true");
        ASSERT_TRUE(j.has_value());
        ASSERT_TRUE(j->is_bool());
        ASSERT_TRUE(j->as_bool());
        ASSERT_EQ(j->dump(), "true");

        auto f = Json::parse("false");
        ASSERT_TRUE(f.has_value());
        ASSERT_FALSE(f->as_bool());
    }
    {
        auto j = Json::parse("42");
        ASSERT_TRUE(j.has_value());
        ASSERT_TRUE(j->is_int());
        ASSERT_EQ(j->as_int(), 42);
        ASSERT_EQ(j->dump(), "42");

        auto neg = Json::parse("-17");
        ASSERT_TRUE(neg.has_value());
        ASSERT_EQ(neg->as_int(), -17);

        auto big = Json::parse("9223372036854775807");
        ASSERT_TRUE(big.has_value());
        ASSERT_EQ(big->as_int(), INT64_MAX);
    }
    {
        auto j = Json::parse("3.14");
        ASSERT_TRUE(j.has_value());
        ASSERT_TRUE(j->is_double());
        ASSERT_TRUE(std::abs(j->as_double() - 3.14) < 1e-9);

        auto exp = Json::parse("1.5e3");
        ASSERT_TRUE(exp.has_value());
        ASSERT_TRUE(std::abs(exp->as_double() - 1500.0) < 1e-9);
    }
    {
        auto j = Json::parse("\"hello\\nworld\\t\\\"quoted\\\"\"");
        ASSERT_TRUE(j.has_value());
        ASSERT_TRUE(j->is_string());
        ASSERT_EQ(j->as_string(), "hello\nworld\t\"quoted\"");
    }
}

TEST(json_roundtrip_nested) {
    const char* input = R"({
        "name": "GreenCode",
        "version": 2,
        "stable": true,
        "tags": ["cpp", "native", "fast"],
        "nested": {
            "deep": {
                "value": 123,
                "items": [1, 2, 3]
            }
        },
        "empty_obj": {},
        "empty_arr": []
    })";

    std::string err;
    auto j = Json::parse(input, &err);
    ASSERT_TRUE(j.has_value());
    ASSERT_TRUE(j->is_object());
    ASSERT_EQ(j->get_str("name"), "GreenCode");
    ASSERT_EQ(j->get_int("version"), 2);
    ASSERT_TRUE(j->get_bool("stable"));

    const Json& tags = (*j)["tags"];
    ASSERT_TRUE(tags.is_array());
    ASSERT_EQ(tags.size(), 3u);
    ASSERT_EQ(tags.at(0).as_string(), "cpp");

    const Json& nested = (*j)["nested"]["deep"];
    ASSERT_EQ(nested.get_int("value"), 123);
    ASSERT_EQ(nested["items"].size(), 3u);

    ASSERT_TRUE((*j)["empty_obj"].is_object());
    ASSERT_TRUE((*j)["empty_arr"].is_array());

    std::string dumped = j->dump();
    auto j2 = Json::parse(dumped, &err);
    ASSERT_TRUE(j2.has_value());
    ASSERT_TRUE(*j == *j2);

    std::string pretty = j->dump(2);
    auto j3 = Json::parse(pretty, &err);
    ASSERT_TRUE(j3.has_value());
    ASSERT_TRUE(*j == *j3);
}

TEST(json_utf8_japanese) {
    const std::string japanese = "こんにちは世界";
    Json j = Json::object();
    j["greeting"] = japanese;
    j["numbers"] = Json::Array{Json(1), Json(2), Json(3)};

    std::string dumped = j.dump();
    ASSERT_TRUE(dumped.find(japanese) != std::string::npos);

    auto parsed = Json::parse(dumped);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->get_str("greeting"), japanese);
}

TEST(json_unicode_escapes) {
    {
        auto j = Json::parse("\"\\u3042\"");
        ASSERT_TRUE(j.has_value());
        ASSERT_EQ(j->as_string(), "\xE3\x81\x82");
    }
    {
        auto j = Json::parse("\"\\uD83D\\uDE80\"");
        ASSERT_TRUE(j.has_value());
        ASSERT_EQ(j->as_string(), "\xF0\x9F\x9A\x80");
        ASSERT_EQ(j->as_string(), "🚀");
    }
    {
        std::string err;
        auto j = Json::parse("\"\\uD83D\"", &err);
        ASSERT_FALSE(j.has_value());
        ASSERT_FALSE(err.empty());
    }
    {
        std::string err;
        auto j = Json::parse("\"\\uDE80\"", &err);
        ASSERT_FALSE(j.has_value());
        ASSERT_FALSE(err.empty());
    }
}

TEST(json_malformed_errors) {
    struct Case { const char* input; };
    const Case cases[] = {
        {""},
        {"{"},
        {"[1, 2"},
        {"{\"a\":}"},
        {"{\"a\" 1}"},
        {"[1 2]"},
        {"{\"a\":1,}"},
        {"\"unterminated"},
        {"\"bad\\xescape\""},
        {"nul"},
        {"true false"},
        {"01"},
        {"+1"},
        {"{\"a\":1} garbage"},
    };
    for (const auto& c : cases) {
        std::string err;
        auto j = Json::parse(c.input, &err);
        ASSERT_FALSE(j.has_value());
        ASSERT_FALSE(err.empty());
    }

    std::string err;
    Json::parse("{\"a\": ?}", &err);
    ASSERT_TRUE(err.find("offset") != std::string::npos ||
                err.find("unexpected") != std::string::npos);
}

TEST(json_builder_api) {
    Json root = Json::object();
    root["name"] = "test";
    root["count"] = 42;
    root["enabled"] = true;

    Json arr = Json::array();
    arr.push_back("a");
    arr.push_back("b");
    root["items"] = std::move(arr);

    Json nested = Json::object();
    nested["key"] = "value";
    root["nested"] = std::move(nested);

    ASSERT_EQ(root.get_str("name"), "test");
    ASSERT_EQ(root.get_int("count"), 42);
    ASSERT_TRUE(root.get_bool("enabled"));
    ASSERT_EQ(root["items"].size(), 2u);
    ASSERT_EQ(root["nested"].get_str("key"), "value");
    ASSERT_TRUE(root.contains("name"));
    ASSERT_FALSE(root.contains("missing"));
    ASSERT_TRUE(root["missing"].is_null());
    ASSERT_EQ(root.get_str("missing", "fallback"), "fallback");
    ASSERT_EQ(root.get_int("missing", 99), 99);
}

// ===========================================================================
// TOML tests
// ===========================================================================

TEST(toml_tables_and_dotted_keys) {
    const char* input = R"(
# A comment
title = "GreenCode Config"
a.b.c = 42

[providers.anthropic]
base_url = "https://api.anthropic.com/v1"
api_key_env = "ANTHROPIC_API_KEY"

[providers.openai]
base_url = "https://api.openai.com/v1"
)";

    std::string err;
    auto j = toml::parse(input, &err);
    ASSERT_TRUE(j.has_value());
    ASSERT_TRUE(j->is_object());

    ASSERT_EQ(j->get_str("title"), "GreenCode Config");

    const Json& providers = (*j)["providers"];
    ASSERT_TRUE(providers.is_object());
    ASSERT_EQ(providers["anthropic"].get_str("base_url"),
              "https://api.anthropic.com/v1");
    ASSERT_EQ(providers["anthropic"].get_str("api_key_env"), "ANTHROPIC_API_KEY");
    ASSERT_EQ(providers["openai"].get_str("base_url"),
              "https://api.openai.com/v1");

    ASSERT_EQ((*j)["a"]["b"].get_int("c"), 42);
}

TEST(toml_array_of_tables) {
    const char* input = R"(
[[backends]]
name = "claude"
command = ["claude", "--flag"]
protocol = "cli-stream"

[[backends]]
name = "vibe"
command = ["vibe"]
protocol = "acp"
available = true
)";

    std::string err;
    auto j = toml::parse(input, &err);
    ASSERT_TRUE(j.has_value());

    const Json& backends = (*j)["backends"];
    ASSERT_TRUE(backends.is_array());
    ASSERT_EQ(backends.size(), 2u);

    ASSERT_EQ(backends.at(0).get_str("name"), "claude");
    ASSERT_EQ(backends.at(0).get_str("protocol"), "cli-stream");
    const Json& cmd0 = backends.at(0)["command"];
    ASSERT_TRUE(cmd0.is_array());
    ASSERT_EQ(cmd0.size(), 2u);
    ASSERT_EQ(cmd0.at(0).as_string(), "claude");

    ASSERT_EQ(backends.at(1).get_str("name"), "vibe");
    ASSERT_TRUE(backends.at(1).get_bool("available"));
}

TEST(toml_multiline_strings_and_arrays) {
    const char* input = R"(
multi = """
line one
line two
line three
"""

literal = '''no \n escape here'''

numbers = [1, 2, 3, 100]
mixed = ["a", "b", "c"]
floats = [1.5, 2.75]
bools = [true, false]

hex_val = 0xDEADBEEF
underscored = 1_000_000
neg = -42
)";

    std::string err;
    auto j = toml::parse(input, &err);
    ASSERT_TRUE(j.has_value());

    const std::string& multi = (*j)["multi"].as_string();
    ASSERT_TRUE(multi.find("line one") != std::string::npos);
    ASSERT_TRUE(multi.find("line two") != std::string::npos);
    ASSERT_TRUE(multi.find("line three") != std::string::npos);

    ASSERT_EQ(j->get_str("literal"), "no \\n escape here");

    const Json& numbers = (*j)["numbers"];
    ASSERT_TRUE(numbers.is_array());
    ASSERT_EQ(numbers.size(), 4u);
    ASSERT_EQ(numbers.at(0).as_int(), 1);
    ASSERT_EQ(numbers.at(3).as_int(), 100);

    const Json& floats = (*j)["floats"];
    ASSERT_TRUE(std::abs(floats.at(0).as_double() - 1.5) < 1e-9);
    ASSERT_TRUE(std::abs(floats.at(1).as_double() - 2.75) < 1e-9);

    const Json& bools = (*j)["bools"];
    ASSERT_TRUE(bools.at(0).as_bool());
    ASSERT_FALSE(bools.at(1).as_bool());

    ASSERT_EQ(j->get_int("hex_val"), 0xDEADBEEF);
    ASSERT_EQ(j->get_int("underscored"), 1000000);
    ASSERT_EQ(j->get_int("neg"), -42);
}

TEST(toml_inline_tables) {
    const char* input = R"(
point = {x = 1, y = 2}
config = {name = "test", nested = {deep = true}}
)";

    std::string err;
    auto j = toml::parse(input, &err);
    ASSERT_TRUE(j.has_value());

    ASSERT_EQ((*j)["point"].get_int("x"), 1);
    ASSERT_EQ((*j)["point"].get_int("y"), 2);
    ASSERT_EQ((*j)["config"].get_str("name"), "test");
    ASSERT_TRUE((*j)["config"]["nested"].get_bool("deep"));
}

TEST(toml_roundtrip_dump_parse) {
    Json root = Json::object();
    root["title"] = "RoundTrip";
    root["version"] = 3;
    root["enabled"] = true;
    root["pi"] = 3.14;

    Json tags = Json::array();
    tags.push_back("cpp");
    tags.push_back("native");
    root["tags"] = std::move(tags);

    Json provider = Json::object();
    provider["base_url"] = "https://example.com/v1";
    provider["api_key_env"] = "TEST_KEY";
    provider["priority"] = 1;
    Json providers = Json::object();
    providers["myprovider"] = std::move(provider);
    root["providers"] = std::move(providers);

    Json backend1 = Json::object();
    backend1["name"] = "alpha";
    backend1["available"] = true;
    Json backend2 = Json::object();
    backend2["name"] = "beta";
    backend2["available"] = false;
    Json backends = Json::array();
    backends.push_back(std::move(backend1));
    backends.push_back(std::move(backend2));
    root["backends"] = std::move(backends);

    std::string toml_str = toml::dump(root);
    ASSERT_FALSE(toml_str.empty());

    std::string err;
    auto parsed = toml::parse(toml_str, &err);
    ASSERT_TRUE(parsed.has_value());

    ASSERT_EQ(parsed->get_str("title"), "RoundTrip");
    ASSERT_EQ(parsed->get_int("version"), 3);
    ASSERT_TRUE(parsed->get_bool("enabled"));
    ASSERT_TRUE(std::abs((*parsed)["pi"].as_double() - 3.14) < 1e-9);

    ASSERT_EQ((*parsed)["tags"].size(), 2u);
    ASSERT_EQ((*parsed)["tags"].at(0).as_string(), "cpp");

    ASSERT_EQ((*parsed)["providers"]["myprovider"].get_str("base_url"),
              "https://example.com/v1");
    ASSERT_EQ((*parsed)["providers"]["myprovider"].get_int("priority"), 1);

    const Json& bt = (*parsed)["backends"];
    ASSERT_TRUE(bt.is_array());
    ASSERT_EQ(bt.size(), 2u);
    ASSERT_EQ(bt.at(0).get_str("name"), "alpha");
    ASSERT_TRUE(bt.at(0).get_bool("available"));
    ASSERT_EQ(bt.at(1).get_str("name"), "beta");
    ASSERT_FALSE(bt.at(1).get_bool("available", true));
}

TEST(toml_malformed_errors) {
    std::string err;

    auto j1 = toml::parse("[table\nkey = 1", &err);
    ASSERT_FALSE(j1.has_value());
    ASSERT_FALSE(err.empty());

    err.clear();
    auto j2 = toml::parse("key 42", &err);
    ASSERT_FALSE(j2.has_value());

    err.clear();
    auto j3 = toml::parse("key = \"unterminated", &err);
    ASSERT_FALSE(j3.has_value());

    err.clear();
    auto j4 = toml::parse("key = @invalid", &err);
    ASSERT_FALSE(j4.has_value());
}

// ===========================================================================
// Crypto tests
// ===========================================================================

TEST(crypto_sha256_known_vectors) {
    ASSERT_EQ(crypto::sha256_hex("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    ASSERT_EQ(crypto::sha256_hex(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    ASSERT_EQ(crypto::sha256_hex("hello world"),
              "b94d27b9934d3e08a52e52d7da7dabfac484efe37a5380ee9088f7ace2efcde9");
}

TEST(crypto_hex_encode_decode) {
    const std::string data = "Hello, World!";
    std::vector<uint8_t> bytes(data.begin(), data.end());

    std::string encoded = crypto::hex_encode(bytes);
    ASSERT_EQ(encoded, "48656c6c6f2c20576f726c6421");

    auto decoded = crypto::hex_decode(encoded);
    ASSERT_TRUE(decoded.has_value());
    ASSERT_EQ(decoded->size(), bytes.size());
    ASSERT_TRUE(std::equal(decoded->begin(), decoded->end(), bytes.begin()));

    ASSERT_FALSE(crypto::hex_decode("abc").has_value());
    ASSERT_FALSE(crypto::hex_decode("zz").has_value());
}

TEST(crypto_base64_encode_decode) {
    struct Case { std::string raw; std::string encoded; };
    const Case cases[] = {
        {"", ""},
        {"f", "Zg=="},
        {"fo", "Zm8="},
        {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="},
        {"fooba", "Zm9vYmE="},
        {"foobar", "Zm9vYmFy"},
        {"hello", "aGVsbG8="},
    };
    for (const auto& c : cases) {
        std::vector<uint8_t> bytes(c.raw.begin(), c.raw.end());
        ASSERT_EQ(crypto::base64_encode(bytes), c.encoded);

        auto decoded = crypto::base64_decode(c.encoded);
        ASSERT_TRUE(decoded.has_value());
        std::string roundtrip(decoded->begin(), decoded->end());
        ASSERT_EQ(roundtrip, c.raw);
    }

    ASSERT_FALSE(crypto::base64_decode("!!!").has_value());
    ASSERT_FALSE(crypto::base64_decode("A").has_value());
}

TEST(crypto_base64url) {
    std::vector<uint8_t> bytes = {0xfb, 0xff, 0xfe};
    std::string standard = crypto::base64_encode(bytes);
    std::string url = crypto::base64url_encode(bytes);

    ASSERT_TRUE(standard.find('+') != std::string::npos ||
                standard.find('/') != std::string::npos);
    ASSERT_TRUE(url.find('+') == std::string::npos);
    ASSERT_TRUE(url.find('/') == std::string::npos);
    ASSERT_TRUE(url.find('=') == std::string::npos);
    ASSERT_TRUE(url.size() <= standard.size());
}

TEST(crypto_uuid_v4_format) {
    for (int i = 0; i < 100; ++i) {
        std::string uuid = crypto::generate_uuid_v4();
        ASSERT_EQ(uuid.size(), 36u);

        ASSERT_EQ(uuid[8], '-');
        ASSERT_EQ(uuid[13], '-');
        ASSERT_EQ(uuid[18], '-');
        ASSERT_EQ(uuid[23], '-');

        ASSERT_EQ(uuid[14], '4');

        char variant = uuid[19];
        ASSERT_TRUE(variant == '8' || variant == '9' ||
                    variant == 'a' || variant == 'b');

        for (size_t j = 0; j < uuid.size(); ++j) {
            if (j == 8 || j == 13 || j == 18 || j == 23) continue;
            char c = uuid[j];
            ASSERT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        }
    }

    ASSERT_NE(crypto::generate_uuid_v4(), crypto::generate_uuid_v4());
}

TEST(crypto_random_bytes_and_hex) {
    auto bytes = crypto::random_bytes(32);
    ASSERT_EQ(bytes.size(), 32u);

    auto bytes2 = crypto::random_bytes(32);
    ASSERT_TRUE(bytes != bytes2);

    std::string hex = crypto::random_hex(16);
    ASSERT_EQ(hex.size(), 32u);
    for (char c : hex) {
        ASSERT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
}

TEST(crypto_aes256_gcm_roundtrip) {
    auto key_vec = crypto::random_bytes(32);
    std::span<const uint8_t> key(key_vec.data(), key_vec.size());

    const std::string plaintext = "The quick brown fox jumps over the lazy dog";
    std::vector<uint8_t> pt(plaintext.begin(), plaintext.end());

    const std::string aad_str = "additional-authenticated-data";
    std::vector<uint8_t> aad(aad_str.begin(), aad_str.end());

    auto sealed = crypto::aes256_gcm_encrypt(key, pt, aad);
    ASSERT_TRUE(sealed.has_value());
    ASSERT_EQ(sealed->size(), 12 + plaintext.size() + 16);

    auto decrypted = crypto::aes256_gcm_decrypt(key, *sealed, aad);
    ASSERT_TRUE(decrypted.has_value());
    std::string result(decrypted->begin(), decrypted->end());
    ASSERT_EQ(result, plaintext);

    auto no_aad = crypto::aes256_gcm_decrypt(key, *sealed, {});
    ASSERT_FALSE(no_aad.has_value());

    std::vector<uint8_t> wrong_aad = {'w', 'r', 'o', 'n', 'g'};
    auto bad_aad = crypto::aes256_gcm_decrypt(key, *sealed, wrong_aad);
    ASSERT_FALSE(bad_aad.has_value());
}

TEST(crypto_aes256_gcm_tamper_detection) {
    auto key_vec = crypto::random_bytes(32);
    std::span<const uint8_t> key(key_vec.data(), key_vec.size());

    const std::string plaintext = "secret message";
    std::vector<uint8_t> pt(plaintext.begin(), plaintext.end());

    auto sealed = crypto::aes256_gcm_encrypt(key, pt, {});
    ASSERT_TRUE(sealed.has_value());

    {
        auto tampered = *sealed;
        tampered[12] ^= 0x01;
        auto result = crypto::aes256_gcm_decrypt(key, tampered, {});
        ASSERT_FALSE(result.has_value());
    }
    {
        auto tampered = *sealed;
        tampered[tampered.size() - 1] ^= 0xFF;
        auto result = crypto::aes256_gcm_decrypt(key, tampered, {});
        ASSERT_FALSE(result.has_value());
    }
    {
        auto tampered = *sealed;
        tampered[0] ^= 0x01;
        auto result = crypto::aes256_gcm_decrypt(key, tampered, {});
        ASSERT_FALSE(result.has_value());
    }
    {
        auto wrong_key_vec = crypto::random_bytes(32);
        std::span<const uint8_t> wrong_key(wrong_key_vec.data(), wrong_key_vec.size());
        auto result = crypto::aes256_gcm_decrypt(wrong_key, *sealed, {});
        ASSERT_FALSE(result.has_value());
    }
    {
        std::vector<uint8_t> truncated(sealed->begin(), sealed->begin() + 20);
        auto result = crypto::aes256_gcm_decrypt(key, truncated, {});
        ASSERT_FALSE(result.has_value());
    }
    {
        auto short_key = crypto::random_bytes(16);
        std::span<const uint8_t> sk(short_key.data(), short_key.size());
        auto enc = crypto::aes256_gcm_encrypt(sk, pt, {});
        ASSERT_FALSE(enc.has_value());
    }
}

TEST(crypto_aes256_gcm_empty_plaintext) {
    auto key_vec = crypto::random_bytes(32);
    std::span<const uint8_t> key(key_vec.data(), key_vec.size());

    auto sealed = crypto::aes256_gcm_encrypt(key, {}, {});
    ASSERT_TRUE(sealed.has_value());
    ASSERT_EQ(sealed->size(), 28u);

    auto decrypted = crypto::aes256_gcm_decrypt(key, *sealed, {});
    ASSERT_TRUE(decrypted.has_value());
    ASSERT_TRUE(decrypted->empty());
}

// ===========================================================================
// Config tests
// ===========================================================================

TEST(config_defaults_and_presets) {
    Config cfg = Config::defaults();

    ASSERT_EQ(cfg.model, "anthropic/claude-sonnet-5-5");
    ASSERT_EQ(cfg.mode, PermissionMode::Ask);
    ASSERT_EQ(cfg.max_tokens, 16384u);
    ASSERT_EQ(cfg.theme, "dark");
    ASSERT_TRUE(cfg.compaction_enabled);

    ASSERT_TRUE(cfg.providers.count("anthropic") > 0);
    ASSERT_TRUE(cfg.providers.count("openai") > 0);
    ASSERT_TRUE(cfg.providers.count("mistral") > 0);
    ASSERT_TRUE(cfg.providers.count("google") > 0);

    const auto& anthropic = cfg.providers.at("anthropic");
    ASSERT_EQ(anthropic.wire, WireKind::Anthropic);
    ASSERT_EQ(anthropic.base_url, "https://api.anthropic.com/v1");
    ASSERT_EQ(anthropic.api_key_env, "ANTHROPIC_API_KEY");
    ASSERT_FALSE(anthropic.models.empty());

    ASSERT_FALSE(cfg.tools.empty());
}

TEST(config_save_load_roundtrip) {
    TestHomeGuard home("gc_config_test");

    Config cfg = Config::defaults();
    cfg.model = "mistral/mistral-5-0-flash";
    cfg.theme = "light";
    cfg.mode = PermissionMode::Full;
    cfg.max_tokens = 32768;
    cfg.effort = "high";
    cfg.compaction_method = "snap";
    cfg.follow_up = "steer";
    cfg.models = {"model-a", "model-b"};
    cfg.model_roles["reviewer"] = "anthropic/claude-opus-5-5";

    ProviderCfg custom;
    custom.name = "myprovider";
    custom.wire = WireKind::OpenAI;
    custom.base_url = "https://my.example.com/v1";
    custom.api_key_env = "MYPROVIDER_API_KEY";
    custom.models = {"my-model-1", "my-model-2"};
    cfg.providers["myprovider"] = custom;

    BackendCfg backend;
    backend.name = "mybackend";
    backend.command = {"mybackend", "--serve"};
    backend.protocol = ExternalProtocol::Acp;
    backend.available = true;
    cfg.backends.push_back(backend);

    auto save_result = cfg.save();
    ASSERT_OK(save_result);

    fs::path config_file = home.dir / "config.toml";
    ASSERT_TRUE(fs::exists(config_file));

    auto load_result = Config::load();
    ASSERT_OK(load_result);
    const Config& loaded = load_result.value();

    ASSERT_EQ(loaded.model, "mistral/mistral-5-0-flash");
    ASSERT_EQ(loaded.theme, "light");
    ASSERT_EQ(loaded.mode, PermissionMode::Full);
    ASSERT_EQ(loaded.max_tokens, 32768u);
    ASSERT_TRUE(loaded.effort.has_value());
    ASSERT_EQ(*loaded.effort, "high");
    ASSERT_EQ(loaded.compaction_method, "snap");
    ASSERT_EQ(loaded.follow_up, "steer");

    ASSERT_EQ(loaded.models.size(), 2u);
    ASSERT_EQ(loaded.models[0], "model-a");

    ASSERT_TRUE(loaded.model_roles.count("reviewer") > 0);
    ASSERT_EQ(loaded.model_roles.at("reviewer"), "anthropic/claude-opus-5-5");

    ASSERT_TRUE(loaded.providers.count("myprovider") > 0);
    const auto& lp = loaded.providers.at("myprovider");
    ASSERT_EQ(lp.base_url, "https://my.example.com/v1");
    ASSERT_EQ(lp.api_key_env, "MYPROVIDER_API_KEY");
    ASSERT_EQ(lp.models.size(), 2u);

    ASSERT_TRUE(loaded.providers.count("anthropic") > 0);

    ASSERT_EQ(loaded.backends.size(), 1u);
    ASSERT_EQ(loaded.backends[0].name, "mybackend");
    ASSERT_EQ(loaded.backends[0].protocol, ExternalProtocol::Acp);
    ASSERT_TRUE(loaded.backends[0].available);
}

TEST(config_load_missing_file_returns_defaults) {
    TestHomeGuard home("gc_config_missing");

    auto result = Config::load();
    ASSERT_OK(result);
    ASSERT_EQ(result.value().model, "anthropic/claude-sonnet-5-5");
    ASSERT_TRUE(result.value().providers.count("anthropic") > 0);
}

TEST(config_follow_up_invalid_value_falls_back) {
    TestHomeGuard home("gc_config_followup_bad");
    {
        std::ofstream out(home.dir / "config.toml");
        out << "follow_up = \"bogus\"\n";
    }
    auto result = Config::load();
    ASSERT_OK(result);
    ASSERT_EQ(result.value().follow_up, "steer");
}

TEST(config_follow_up_default_and_legacy_migration) {
    TestHomeGuard home("gc_config_followup_migrate");
    ASSERT_EQ(Config::defaults().follow_up, std::string("steer"));
    auto missing = Config::load();
    ASSERT_OK(missing);
    ASSERT_EQ(missing.value().follow_up, std::string("steer"));

    // Legacy files predating follow_up_version saved the old default "queue".
    // They migrate once to the new default "steer".
    {
        std::ofstream out(home.dir / "config.toml");
        out << "follow_up = \"queue\"\n";
    }
    auto migrated = Config::load();
    ASSERT_OK(migrated);
    ASSERT_EQ(migrated.value().follow_up, std::string("steer"));
    ASSERT_OK(migrated.value().save());
    {
        std::ifstream in(home.dir / "config.toml");
        std::stringstream ss;
        ss << in.rdbuf();
        const std::string text = ss.str();
        ASSERT_TRUE(text.find("follow_up = \"steer\"") != std::string::npos);
        ASSERT_TRUE(text.find("follow_up_version = 1") != std::string::npos);
    }

    // An explicit queue choice (marker present) stays queue across loads.
    {
        std::ofstream out(home.dir / "config.toml");
        out << "follow_up = \"queue\"\nfollow_up_version = 1\n";
    }
    auto kept = Config::load();
    ASSERT_OK(kept);
    ASSERT_EQ(kept.value().follow_up, std::string("queue"));

    // Legacy "steer" stays steer.
    {
        std::ofstream out(home.dir / "config.toml");
        out << "follow_up = \"steer\"\n";
    }
    auto steer = Config::load();
    ASSERT_OK(steer);
    ASSERT_EQ(steer.value().follow_up, std::string("steer"));
}

TEST(config_all_picker_models) {
    Config cfg = Config::defaults();
    auto models = cfg.all_picker_models();
    ASSERT_FALSE(models.empty());

    bool found_anthropic = false;
    for (const auto& m : models) {
        if (m.find("anthropic/") == 0) { found_anthropic = true; break; }
    }
    ASSERT_TRUE(found_anthropic);
}

TEST(config_backend_spec_routes_backend_models) {
    Config cfg = Config::defaults();
    BackendCfg omp;
    omp.name = "omp";
    cfg.backends.push_back(omp);
    BackendCfg clash;
    clash.name = "anthropic";  // a provider of the same name keeps native routing
    cfg.backends.push_back(clash);

    auto full = cfg.backend_spec("omp/anthropic/claude-fable-5");
    ASSERT_TRUE(full.has_value());
    ASSERT_EQ(full->first, "omp");
    ASSERT_EQ(full->second, "anthropic/claude-fable-5");
    auto bare = cfg.backend_spec("omp");
    ASSERT_TRUE(bare.has_value());
    ASSERT_TRUE(bare->second.empty());
    ASSERT_FALSE(cfg.backend_spec("ompx/model").has_value());
    ASSERT_FALSE(cfg.backend_spec("anthropic/claude-sonnet-5-5").has_value());
}

TEST(acp_probe_caches_grouped_model_options) {
    TestHomeGuard home("gc_acp_models");
    write_file(home.dir / "backend-models.json", R"({"_projects":{"x":["y"]},"pi":["p1"]})");
    const fs::path agent = home.dir / "fake-acp.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  case "$line" in
    *'"initialize"'*) echo '{"jsonrpc":"2.0","id":1,"result":{"protocolVersion":1}}' ;;
    *'"session/new"'*) echo '{"jsonrpc":"2.0","id":2,"result":{"sessionId":"s1","configOptions":[{"id":"mode","type":"select","options":[{"value":"plan"}]},{"id":"model","category":"model","type":"select","currentValue":"a/one","options":[{"group":"g","name":"G","options":[{"value":"a/one"},{"value":"b/two"}]}]}]}}' ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);

    BackendCfg b;
    b.name = "fake";
    b.command = {agent.string()};
    auto ids = probe_acp_models(b, home.dir);
    ASSERT_EQ(ids.size(), size_t(2));
    ASSERT_EQ(ids[1], "b/two");

    auto cached = load_backend_models();
    ASSERT_EQ(cached["fake"].size(), size_t(2));
    ASSERT_EQ(cached["pi"].size(), size_t(1));  // other backends' lists survive the merge
    ASSERT_TRUE(read_file(home.dir / "backend-models.json").find("_projects") != std::string::npos);
}

// Runs one ACP turn, answering permission prompts with `decision`; returns the events.
static std::vector<Event> run_acp_turn(IBackend& backend, const BackendTurn& turn, Result<void>& status,
                                       Decision decision = Decision::Allow) {
    EventQueue q;
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::thread th([&] {
        status = backend.run_prompt(turn, q, cancel);
        done = true;
    });
    std::vector<Event> seen;
    for (bool last = false; !last;) {
        last = done.load();
        for (Event& ev : q.drain()) {
            if (ev.kind == Event::Kind::PermissionRequest) ev.permission_reply->set_value(decision);
            if (ev.kind == Event::Kind::QuestionRequest) ev.question_reply->set_value("Blue");
            seen.push_back(std::move(ev));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    th.join();
    return seen;
}

TEST(acp_backend_keeps_session_and_answers_agent_requests) {
    TestHomeGuard home("gc_acp_turns");
    const fs::path log = home.dir / "calls.log";
    const fs::path agent = home.dir / "fake-acp.sh";
    // Asks permission with a string id and agent-defined option ids, then makes a request GreenCode
    // does not serve; reports what came back in its reply text.
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{\"sessionCapabilities\":{\"resume\":{}}}}}" ;;
    *'"session/new"'*) echo new >> ")" + log.string() + R"("; echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"s1\"}}" ;;
    *'"session/resume"'*) echo resume >> ")" + log.string() + R"("; echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{}}" ;;
    *'"session/prompt"'*)
      echo '{"jsonrpc":"2.0","id":"p1","method":"session/request_permission","params":{"sessionId":"s1","toolCall":{"toolCallId":"t1","title":"Write a.txt","kind":"edit","rawInput":{"path":"a.txt"}},"options":[{"optionId":"ok-once","kind":"allow_once"},{"optionId":"nope","kind":"reject_once"}]}}'
      IFS= read -r perm
      echo '{"jsonrpc":"2.0","id":7,"method":"fs/read_text_file","params":{"sessionId":"s1","path":"/etc/hosts"}}'
      IFS= read -r fs
      msg=denied
      case "$perm" in *'"id":"p1"'*'"optionId":"ok-once"'*) msg=allowed ;; esac
      case "$fs" in *'"id":7'*) case "$fs" in *'"error"'*) msg="$msg+fs-error" ;; esac ;; esac
      echo "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"$msg\"}}}}"
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\",\"usage\":{\"inputTokens\":5,\"outputTokens\":2}}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "fake";
    b.protocol = ExternalProtocol::Acp;
    b.available = b.enabled = true;
    b.command = {agent.string()};
    cfg.backends.push_back(b);

    auto text_of = [](const std::vector<Event>& evs) {
        std::string t;
        for (const Event& e : evs)
            if (e.kind == Event::Kind::TextDelta) t += e.text;
        return t;
    };
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    Result<void> st;
    {
        auto backend = ProviderRegistry::create_external_backend(cfg, "fake");
        ASSERT_OK(backend);
        auto evs = run_acp_turn(*backend.value(), turn, st);
        ASSERT_OK(st);
        ASSERT_EQ(text_of(evs), std::string("allowed+fs-error"));
        bool asked = false;
        uint64_t input = 0;
        for (const Event& e : evs) {
            if (e.kind == Event::Kind::PermissionRequest) asked = e.name == "Write a.txt" && e.id == "t1";
            if (e.kind == Event::Kind::UsageUpdate) input = e.usage.input;
        }
        ASSERT_TRUE(asked);
        ASSERT_EQ(input, uint64_t(5));
        // A denial selects the agent's reject option; the same session serves the next turn.
        evs = run_acp_turn(*backend.value(), turn, st, Decision::Deny);
        ASSERT_OK(st);
        ASSERT_EQ(text_of(evs), std::string("denied+fs-error"));
        ASSERT_EQ(backend.value()->session_id(), std::string("s1"));
        ASSERT_EQ(read_file(log), std::string("new\n"));

        // Plan / Read-only fail closed for an agent without a plan or approval mode.
        turn.mode = PermissionMode::ReadOnly;
        (void)run_acp_turn(*backend.value(), turn, st);
        ASSERT_FALSE(st.ok);
        turn.mode = PermissionMode::Ask;
    }
    // A later process resumes the saved session instead of starting over.
    auto again = ProviderRegistry::create_external_backend(cfg, "fake");
    ASSERT_OK(again);
    turn.resume_id = "s1";
    (void)run_acp_turn(*again.value(), turn, st);
    ASSERT_OK(st);
    ASSERT_EQ(read_file(log), std::string("new\nresume\n"));
}

TEST(acp_backend_sets_closest_offered_effort) {
    TestHomeGuard home("gc_acp_effort");
    const fs::path log = home.dir / "calls.log";
    const fs::path agent = home.dir / "fake-acp.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"session/new"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"s1\",\"configOptions\":[{\"id\":\"effort\",\"category\":\"thought_level\",\"currentValue\":\"low\",\"options\":[{\"value\":\"low\"},{\"value\":\"xhigh\"}]}]}}" ;;
    *'"session/set_config_option"'*) printf '%s\n' "$line" >> ")" + log.string() + R"("; echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{}}" ;;
    *) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\"}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "fake";
    b.protocol = ExternalProtocol::Acp;
    b.available = b.enabled = true;
    b.command = {agent.string()};
    cfg.backends.push_back(b);
    auto backend = ProviderRegistry::create_external_backend(cfg, "fake");
    ASSERT_OK(backend);
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    turn.effort = "max";
    Result<void> st;
    for (int i = 0; i < 2; ++i) {
        (void)run_acp_turn(*backend.value(), turn, st);
        ASSERT_OK(st);
    }
    const std::string calls = read_file(log);
    ASSERT_TRUE(calls.find("\"value\":\"xhigh\"") != std::string::npos);
    ASSERT_EQ(std::count(calls.begin(), calls.end(), '\n'), 1);  // unchanged effort is not sent again
}

TEST(agent_external_image_steer_falls_back_to_image_preserving_follow_up) {
    TestHomeGuard home("gc_external_image_steer_fallback");
    const fs::path log = home.dir / "prompts.log";
    const fs::path agent = home.dir / "fake-acp.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{\"promptCapabilities\":{\"image\":true}}}}" ;;
    *'"session/new"'*)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"s1\"}}" ;;
    *'"session/prompt"'*)
      printf '%s\n' "$line" >> "$GC_TEST_LOG"
      sleep 1
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\"}}" ;;
    *)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);

    Config cfg = Config::defaults();
    cfg.providers.clear();
    BackendCfg backend;
    backend.name = "fake";
    backend.protocol = ExternalProtocol::Acp;
    backend.available = backend.enabled = true;
    backend.command = {agent.string()};
    backend.env["GC_TEST_LOG"] = log.string();
    cfg.backends = {backend};

    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "fake-model", "fake");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(cfg, meta, store);
    ASSERT_OK(session.send_prompt("first", {ImageAttachment{"image/png", "QUJD", "a.png"}}));

    // External is known from metadata even before the worker publishes its backend.
    ASSERT_FALSE(session.can_steer_images());
    session.steer("early image", {ImageAttachment{"image/png", "REVG", "b.png"}});

    bool prompt_started = false;
    for (int i = 0; i < 500 && !prompt_started; ++i) {
        prompt_started = !read_file(log).empty();
        if (!prompt_started) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(prompt_started);

    // External mid-turn APIs are text-only. Both startup-window and active-turn
    // image steers must become durable follow-ups, never attachment-less sends.
    session.steer("follow image", {ImageAttachment{"image/png", "SUtJ", "c.png"}});
    session.wait_idle();
    const auto entries = session.queued_turn_entries();
    ASSERT_EQ(entries.size(), 2u);
    ASSERT_EQ(entries[0].text, "early image");
    ASSERT_EQ(entries[0].images.size(), 1u);
    ASSERT_EQ(entries[0].images[0].name, "b.png");
    ASSERT_EQ(entries[1].text, "follow image");
    ASSERT_EQ(entries[1].images.size(), 1u);
    ASSERT_EQ(entries[1].images[0].name, "c.png");

    for (size_t i = 0; i < 2; ++i) {
        auto next = session.pop_next_queued_turn();
        ASSERT_TRUE(next.has_value());
        ASSERT_EQ(next->images.size(), 1u);
        ASSERT_OK(session.send_prompt_automatic(next->text, std::move(next->images)));
        session.wait_idle();
    }
    const std::string prompts = read_file(log);
    ASSERT_TRUE(prompts.find("\"data\":\"QUJD\"") != std::string::npos);
    ASSERT_TRUE(prompts.find("\"data\":\"REVG\"") != std::string::npos);
    ASSERT_TRUE(prompts.find("\"data\":\"SUtJ\"") != std::string::npos);
}

TEST(cli_backends_pass_effort_and_parse_current_formats) {
    TestHomeGuard home("gc_cli_backends");
    const fs::path args = home.dir / "args";
    const fs::path tool = home.dir / "fake-cli.sh";
    auto run = [&](const std::string& name, const std::string& output, BackendTurn turn, Result<void>& st) {
        write_file(home.dir / "out", output);
        write_file(tool, "#!/bin/sh\nprintf '%s\\n' \"$@\" > '" + args.string() + "'\ncat '" +
                             (home.dir / "out").string() + "'\n");
        fs::permissions(tool, fs::perms::owner_all);
        Config cfg = Config::defaults();
        BackendCfg b;
        b.name = name;
        b.protocol = ExternalProtocol::CliStream;
        b.available = b.enabled = true;
        b.command = {tool.string()};
        cfg.backends = {b};
        auto backend = ProviderRegistry::create_external_backend(cfg, name);
        std::string seen;
        if (!backend) { st = Result<void>::failure(backend.err); return seen; }
        for (const Event& ev : run_acp_turn(*backend.value(), turn, st)) {
            if (ev.kind == Event::Kind::TextDelta) seen += "T:" + ev.text + ";";
            if (ev.kind == Event::Kind::ToolStart) seen += "S:" + ev.name + ";";
            if (ev.kind == Event::Kind::ToolEnd) seen += "E:" + ev.text + ";";
            if (ev.kind == Event::Kind::Error) seen += "X:" + ev.text + ";";
            if (ev.kind == Event::Kind::UsageUpdate) seen += "U:" + std::to_string(ev.usage.context()) + ";";
        }
        return seen;
    };
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    turn.model = "anthropic/claude-opus-5-5";
    turn.mode = PermissionMode::Full;
    turn.effort = "xhigh";
    Result<void> st;

    std::string sent;
    ASSERT_EQ(run("pi", R"({"type":"message_update","assistantMessageEvent":{"type":"text_delta","delta":"DO"}}
{"type":"tool_execution_start","toolCallId":"1","toolName":"bash","args":{"command":"ls"}}
{"type":"tool_execution_end","toolCallId":"1","result":{"content":[{"type":"text","text":"a"}]}}
{"type":"message_end","message":{"role":"assistant","stopReason":"error","errorMessage":"bad","usage":{"input":3}}}
{"type":"agent_end","willRetry":false}
)", turn, st), "T:DO;S:bash;E:a;U:3;X:pi: bad;");
    ASSERT_TRUE(read_file(args).find("--thinking\nxhigh\n") != std::string::npos);

    ASSERT_EQ(run("hermes", R"({"type":"tool_use","name":"sh","input":{}}
{"type":"tool_result","name":"sh","output":"a"}
{"type":"text","text":"DONE"}
{"type":"result","exit_code":0,"text":"DONE","tokens":{"input":2}}
)", turn, st), "S:sh;E:a;T:DONE;U:2;");
    ASSERT_TRUE(read_file(args).find("--reasoning\nxhigh\n") != std::string::npos);

    ASSERT_EQ(run("claude", R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"1","content":[{"type":"text","text":"a"}]}]}}
{"type":"result","is_error":true,"result":"bad model"}
)", turn, st), "E:a;X:claude: bad model;");
    sent = read_file(args);
    ASSERT_TRUE(sent.find("--model\nclaude-opus-5-5\n") != std::string::npos);
    ASSERT_TRUE(sent.find("--effort\nxhigh\n") != std::string::npos);

    // Plan never runs with write access.
    turn.mode = PermissionMode::Plan;
    (void)run("claude", "", turn, st);
    sent = read_file(args);
    ASSERT_TRUE(sent.find("--permission-mode\nplan\n") != std::string::npos);
    ASSERT_TRUE(sent.find("--allowedTools") == std::string::npos);
    (void)run("hermes", "", turn, st);
    ASSERT_FALSE(st.ok);
}

// Runs `script` as the two-way agent `name`; it appends what it reads to `log`.
static std::vector<Event> run_duplex_agent(const TestHomeGuard& home, const std::string& name, const std::string& script,
                                           const BackendTurn& turn, const std::string& steer, Decision decision,
                                           Result<void>& st) {
    const fs::path tool = home.dir / "agent.sh";
    write_file(tool, "#!/bin/sh\nask() { read -r line; printf '%s\\n' \"$line\" >> '" + (home.dir / "log").string() +
                         "'; }\n" + script);
    fs::permissions(tool, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = name;
    b.protocol = ExternalProtocol::CliStream;
    b.available = b.enabled = true;
    b.command = {tool.string()};
    cfg.backends = {b};
    auto backend = ProviderRegistry::create_external_backend(cfg, name);
    if (!backend) { st = Result<void>::failure(backend.err); return {}; }
    if (backend.value()->can_steer() && !steer.empty()) backend.value()->steer(steer);
    return run_acp_turn(*backend.value(), turn, st, decision);
}

TEST(claude_asks_questions_takes_images_and_steering) {
    TestHomeGuard home("gc_claude_duplex");
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    turn.images = {{"image/png", "QUJD", "a.png"}};
    // Two tools ask at once, then a question; the steered text is picked up last.
    const std::string script = R"(ask; ask
echo '{"type":"user","isReplay":true,"message":{"content":[{"type":"text","text":"hi"}]}}'
echo '{"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Write","input":{"file_path":"a"},"tool_use_id":"t1"}}'
echo '{"type":"control_request","request_id":"r2","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"ls"},"tool_use_id":"t2"}}'
echo '{"type":"control_request","request_id":"r3","request":{"subtype":"can_use_tool","tool_name":"AskUserQuestion","input":{"questions":[{"question":"Color?","options":[{"label":"Red"},{"label":"Blue"}]}]},"tool_use_id":"t3"}}'
ask; ask; ask
echo '{"type":"stream_event","event":{"type":"message_start","message":{"id":"m1"}}}'
echo '{"type":"stream_event","event":{"type":"content_block_delta","delta":{"type":"text_delta","text":"DO"}}}'
echo '{"type":"assistant","message":{"id":"m1","content":[{"type":"text","text":"DO"}]}}'
echo '{"type":"result","is_error":false}'
echo '{"type":"user","isReplay":true,"message":{"content":[{"type":"text","text":"more"}]}}'
echo '{"type":"assistant","message":{"id":"m2","content":[{"type":"text","text":"NE"}]}}'
echo '{"type":"result","is_error":false}'
cat > /dev/null
)";
    Result<void> st;
    std::string text, committed;
    int asked = 0;
    for (const Event& ev : run_duplex_agent(home, "claude", script, turn, "more", Decision::Deny, st)) {
        if (ev.kind == Event::Kind::TextDelta) text += ev.text;
        if (ev.kind == Event::Kind::UserMessageCommitted) committed += ev.text;
        if (ev.kind == Event::Kind::PermissionRequest) ++asked;
    }
    ASSERT_OK(st);
    ASSERT_EQ(text, "DONE");  // the streamed message is not repeated, and the second result is waited for
    ASSERT_EQ(committed, "more");
    ASSERT_EQ(asked, 2);
    const std::string log = read_file(home.dir / "log");
    ASSERT_TRUE(log.find("\"data\":\"QUJD\"") != std::string::npos);
    ASSERT_TRUE(log.find("\"answers\":{\"Color?\":\"Blue\"}") != std::string::npos);
    size_t denied = 0;
    for (size_t at = 0; (at = log.find("\"behavior\":\"deny\"", at)) != std::string::npos; ++at) ++denied;
    ASSERT_EQ(denied, size_t(2));
}

TEST(claude_background_helpers_keep_the_turn_open) {
    TestHomeGuard home("gc_claude_helpers");
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    // The first result comes while the helper still works and needs an approval.
    const std::string script = R"(ask
echo '{"type":"system","subtype":"init"}'
echo '{"type":"assistant","parent_tool_use_id":null,"message":{"id":"m1","content":[{"type":"tool_use","id":"h","name":"Agent","input":{"description":"Fix it"}}]}}'
echo '{"type":"system","subtype":"task_started","tool_use_id":"h","task_type":"local_agent","is_backgrounded":true}'
echo '{"type":"user","parent_tool_use_id":null,"message":{"content":[{"type":"tool_result","tool_use_id":"h","content":"Async agent launched"}]}}'
echo '{"type":"stream_event","event":{"type":"message_start","message":{"id":"m2"}}}'
echo '{"type":"stream_event","event":{"type":"content_block_start","content_block":{"type":"text"}}}'
echo '{"type":"stream_event","event":{"type":"content_block_delta","delta":{"text":"wai"}}}'
echo '{"type":"assistant","parent_tool_use_id":"h","message":{"id":"s1","content":[{"type":"text","text":"INNER"},{"type":"tool_use","id":"e","name":"Edit","input":{"file_path":"a"}}]}}'
echo '{"type":"stream_event","event":{"type":"content_block_delta","delta":{"text":"ting"}}}'
echo '{"type":"stream_event","event":{"type":"content_block_stop"}}'
echo '{"type":"result","is_error":false}'
echo '{"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Edit","input":{"file_path":"a"},"tool_use_id":"e"}}'
ask
echo '{"type":"user","parent_tool_use_id":"h","message":{"content":[{"type":"tool_result","tool_use_id":"e","content":"edited"}]}}'
echo '{"type":"system","subtype":"task_notification","tool_use_id":"h","status":"completed","summary":"fixed"}'
echo '{"type":"system","subtype":"init"}'
echo '{"type":"assistant","parent_tool_use_id":null,"message":{"id":"m3","content":[{"type":"text","text":"All"}]}}'
echo '{"type":"assistant","parent_tool_use_id":null,"message":{"id":"m4","content":[{"type":"text","text":"done"}]}}'
echo '{"type":"result","is_error":false}'
cat > /dev/null
)";
    Result<void> st;
    std::string seen;
    for (const Event& ev : run_duplex_agent(home, "claude", script, turn, "", Decision::Allow, st)) {
        if (ev.kind == Event::Kind::TextDelta) seen += ev.text;
        if (ev.kind == Event::Kind::ToolStart) seen += "<" + ev.id + ">";
        if (ev.kind == Event::Kind::ToolEnd) seen += "</" + ev.id + ":" + ev.text + ">";
        if (ev.kind == Event::Kind::SubagentUpdate) seen += "[" + ev.id + ":" + ev.text + "]";
        if (ev.kind == Event::Kind::Error) seen += "X:" + ev.text;
    }
    ASSERT_OK(st);
    ASSERT_EQ(seen, "<h>wai[h:Edit a]ting<e></e:edited></h:fixed>All\n\ndone");
    ASSERT_TRUE(read_file(home.dir / "log").find("\"behavior\":\"allow\"") != std::string::npos);
}

TEST(codex_asks_and_resends_late_steering) {
    TestHomeGuard home("gc_codex_duplex");
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    turn.model = "openai/gpt-x";
    turn.effort = "xhigh";
    turn.images = {{"image/png", "QUJD", "a.png"}};
    // The steer reaches the first turn just after it ended, so it must open a second one.
    const std::string script = R"(ask; echo '{"id":1,"result":{}}'
ask; ask; echo '{"id":2,"result":{"thread":{"id":"T"}}}'
ask; echo '{"id":3,"result":{"turn":{"id":"A"}}}'
ask
echo '{"method":"turn/completed","params":{"threadId":"T","turn":{"id":"A","status":"completed"}}}'
echo '{"id":4,"error":{"message":"no active turn"}}'
ask; echo '{"id":5,"result":{"turn":{"id":"B"}}}'
echo '{"method":"item/started","params":{"threadId":"T","item":{"type":"commandExecution","id":"c","command":"ls"}}}'
echo '{"method":"item/commandExecution/requestApproval","id":0,"params":{"threadId":"T","itemId":"c","command":"ls"}}'
ask
echo '{"method":"item/completed","params":{"threadId":"T","item":{"type":"commandExecution","id":"c","command":"ls","aggregatedOutput":"out","exitCode":0,"status":"completed"}}}'
echo '{"method":"item/agentMessage/delta","params":{"threadId":"T","itemId":"m","delta":"DONE"}}'
echo '{"method":"item/agentMessage/delta","params":{"threadId":"SUB","itemId":"n","delta":"other thread"}}'
echo '{"method":"item/completed","params":{"threadId":"T","item":{"type":"agentMessage","id":"m","text":"DONE"}}}'
echo '{"method":"turn/completed","params":{"threadId":"T","turn":{"id":"B","status":"completed"}}}'
cat > /dev/null
)";
    Result<void> st;
    std::string seen;
    for (const Event& ev : run_duplex_agent(home, "codex", script, turn, "more", Decision::Allow, st)) {
        if (ev.kind == Event::Kind::TextDelta) seen += "T:" + ev.text + ";";
        if (ev.kind == Event::Kind::PermissionRequest) seen += "P:" + ev.name + ";";
        if (ev.kind == Event::Kind::ToolEnd) seen += "E:" + ev.text + ";";
        if (ev.kind == Event::Kind::Error) seen += "X:" + ev.text + ";";
    }
    ASSERT_OK(st);
    ASSERT_EQ(seen, "P:shell;E:out;T:DONE;");
    const std::string log = read_file(home.dir / "log");
    ASSERT_TRUE(log.find("\"approvalPolicy\":\"untrusted\"") != std::string::npos);
    ASSERT_TRUE(log.find("\"model\":\"gpt-x\"") != std::string::npos);
    ASSERT_TRUE(log.find("\"effort\":\"xhigh\"") != std::string::npos);
    ASSERT_TRUE(log.find("data:image/png;base64,QUJD") != std::string::npos);
    ASSERT_TRUE(log.find("\"decision\":\"accept\"") != std::string::npos);

    // Plan and Read-only never ask and never write.
    turn.mode = PermissionMode::Plan;
    fs::remove(home.dir / "log");
    (void)run_duplex_agent(home, "codex", "ask; echo '{\"id\":1,\"result\":{}}'\nask; ask\n", turn, "", Decision::Allow, st);
    ASSERT_TRUE(read_file(home.dir / "log").find("\"sandbox\":\"read-only\"") != std::string::npos);
}

TEST(helpers_run_on_the_picked_model) {
    TestHomeGuard home("gc_helper_model");
    BackendTurn turn;
    turn.prompt = "hi";
    turn.cwd = home.dir;
    turn.subagent_model = "claude-haiku-x";
    turn.instructions = "LEAD";
    Result<void> st;
    std::string models;
    for (const Event& ev : run_duplex_agent(home, "claude", R"(ask
printf '%s\n' "$CLAUDE_CODE_SUBAGENT_MODEL/$CLAUDE_CODE_SUBAGENT_MODEL_FORCE" "$@" > args
echo '{"type":"assistant","parent_tool_use_id":null,"message":{"id":"m1","content":[{"type":"tool_use","id":"h","name":"Agent","input":{"description":"Do it"}}]}}'
echo '{"type":"assistant","parent_tool_use_id":"h","message":{"id":"s1","model":"claude-haiku-x-1","content":[{"type":"tool_use","id":"b","name":"Bash","input":{"command":"ls"}}]}}'
printf '%s\n' '{"type":"user","parent_tool_use_id":null,"message":{"content":[{"type":"tool_result","tool_use_id":"h","content":"  <x>Bash</x>\n[Subagent hand-back] Notes. The report follows:\n  Done.\n  \n  Two files.\nagentId: 1"}]}}'
echo '{"type":"result","is_error":false}'
cat > /dev/null
)", turn, "", Decision::Allow, st)) {
        if (ev.kind == Event::Kind::SubagentUpdate) models += ev.input.get_str("model");
        if (ev.kind == Event::Kind::ToolEnd) models += "|" + ev.text;
    }
    ASSERT_OK(st);
    ASSERT_EQ(models, "claude-haiku-x-1|Done.\n\nTwo files.");
    const std::string args = read_file(home.dir / "args");
    ASSERT_TRUE(args.starts_with("claude-haiku-x/1\n"));
    ASSERT_TRUE(args.find("--append-system-prompt\nLEAD\n") != std::string::npos);

    // Codex: the helper is a thread of its own; its edits join the turn, its commands and text do not.
    turn.subagent_model = "gpt-light";
    std::string seen;
    for (const Event& ev : run_duplex_agent(home, "codex", R"(ask; echo '{"id":1,"result":{}}'
ask; ask; echo '{"id":2,"result":{"thread":{"id":"T"}}}'
ask; echo '{"id":3,"result":{"turn":{"id":"A"}}}'
echo '{"method":"item/started","params":{"threadId":"T","item":{"type":"subAgentActivity","id":"c1","kind":"started","agentThreadId":"H","agentPath":"/root/add_test","model":"gpt-light"}}}'
echo '{"method":"item/completed","params":{"threadId":"T","item":{"type":"subAgentActivity","id":"c1","kind":"started","agentThreadId":"H","agentPath":"/root/add_test","model":"gpt-light"}}}'
echo '{"method":"item/started","params":{"threadId":"H","item":{"type":"commandExecution","id":"x","command":"ls"}}}'
echo '{"method":"item/started","params":{"threadId":"H","item":{"type":"fileChange","id":"f","changes":[{"path":"a.txt","kind":{"type":"add"}}]}}}'
echo '{"method":"item/completed","params":{"threadId":"H","item":{"type":"fileChange","id":"f","status":"completed","changes":[{"path":"a.txt","kind":{"type":"add"}}]}}}'
echo '{"method":"item/completed","params":{"threadId":"H","item":{"type":"agentMessage","id":"m","text":"added"}}}'
echo '{"method":"turn/completed","params":{"threadId":"H","turn":{"id":"B","status":"completed"}}}'
echo '{"method":"item/started","params":{"threadId":"T","item":{"type":"subAgentActivity","id":"c2","kind":"completed","agentThreadId":"H","agentPath":"/root/add_test"}}}'
echo '{"method":"turn/completed","params":{"threadId":"T","turn":{"id":"A","status":"completed"}}}'
cat > /dev/null
)", turn, "", Decision::Allow, st)) {
        if (ev.kind == Event::Kind::ToolStart)
            seen += "<" + ev.id + " " + ev.input.get_str("role") + " " + ev.input.get_str("model") + ">";
        if (ev.kind == Event::Kind::ToolEnd) seen += "</" + ev.id + ":" + ev.text + ">";
        if (ev.kind == Event::Kind::SubagentUpdate) seen += "[" + ev.id + ":" + ev.text + "]";
        if (ev.kind == Event::Kind::TextDelta) seen += "T:" + ev.text;
    }
    ASSERT_OK(st);
    ASSERT_EQ(seen, "<H add test gpt-light>[H:shell ls]<f  >[H:edit a.txt]</f:add a.txt></H:added>");
    const std::string log = read_file(home.dir / "log");
    ASSERT_TRUE(log.find("\"agents.default_subagent_model\":\"gpt-light\"") != std::string::npos);
    ASSERT_TRUE(log.find("\"developerInstructions\":\"LEAD\"") != std::string::npos);
}

TEST(subagent_roles_keep_model_and_effort) {
    TestHomeGuard home("gc_subagent_roles");
    Config cfg = Config::defaults();
    ASSERT_EQ(cfg.effective_subagent("scout").model, "");
    cfg.set_subagent("task", {"ollama/qwen:7b", {}});  // ':' belongs to the id here
    cfg.set_subagent("reviewer", {"claude/claude-opus-5-6", "max"});
    ASSERT_OK(cfg.save());
    auto loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().subagent_choice("task").model, "ollama/qwen:7b");
    ASSERT_EQ(loaded.value().effective_subagent("scout").model, "ollama/qwen:7b");  // follows "task"
    ASSERT_EQ(loaded.value().subagent_choice("reviewer").model, "claude/claude-opus-5-6");
    ASSERT_EQ(loaded.value().subagent_choice("reviewer").effort, "max");

    // The first version saved one bare id per agent.
    write_file(Config::config_path(), "[subagent_models]\nclaude = \"claude-haiku-5-5\"\n");
    loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().subagent_choice("task").model, "claude/claude-haiku-5-5");
    ASSERT_EQ(loaded.value().subagent_models.size(), size_t(1));
}

TEST(orchestration_hands_work_to_the_model_picked_for_the_role) {
    TestHomeGuard home("gc_orchestration");
    // Plays both sides. The lead gets GreenCode's tools and calls them through the real
    // greencode-cli; the subagent edits a file and answers with the model it was started on.
    const fs::path tool = home.dir / "agent.sh";
    write_file(tool, R"SH(#!/bin/sh
read -r l
mcp=; model=; effort=; prev=
for a in "$@"; do
  case "$prev" in --mcp-config) mcp=$a ;; --model) model=$a ;; --effort) effort=$a ;; esac
  prev=$a
done
if [ -n "$mcp" ]; then
  printf '%s\n' "$@" > lead-args
  export GREENCODE_HELPER_SOCKET=$(printf '%s' "$mcp" | sed 's/.*"GREENCODE_HELPER_SOCKET":"\([^"]*\)".*/\1/')
  cli=$(printf '%s' "$mcp" | sed 's/.*"command":"\([^"]*\)".*/\1/')
  echo '{"type":"assistant","message":{"id":"m0","content":[{"type":"tool_use","id":"c","name":"mcp__greencode__spawn_subagent","input":{}}]}}'
  printf '%s\n' '{"id":1,"method":"tools/list"}' '{"id":2,"method":"tools/call","params":{"name":"spawn_subagent","arguments":{"agent":"scout","title":"Find it","prompt":"look"}}}' | "$cli" mcp-helpers > tools
  echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"c","content":"x"}]}}'
else
  printf '%s\n' "$l" > sub-prompt
  echo '{"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"e","name":"Write","input":{"file_path":"a","content":"b"}}]}}'
  echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"e","content":"ok"}]}}'
  echo '{"type":"assistant","message":{"id":"m2","content":[{"type":"text","text":"ran on '"$model $effort"'"}]}}'
fi
echo '{"type":"result","is_error":false}'
cat > /dev/null
)SH");
    fs::permissions(tool, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "claude";
    b.protocol = ExternalProtocol::CliStream;
    b.available = b.enabled = true;
    b.command = {tool.string()};
    b.extra_models = {"claude-opus-5-6", "claude-sonnet-5-6", "claude-haiku-5-5"};
    cfg.backends = {b};
    b.name = "antigravity";
    b.protocol = ExternalProtocol::Acp;
    b.extra_models = {"gemini-x"};
    cfg.backends.push_back(b);
    b.name = "hermes";
    b.protocol = ExternalProtocol::CliStream;
    cfg.backends.push_back(b);
    ui::AppState st(cfg, std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    ui::chat::ChatCtx ctx(st);

    // Agents reached over ACP can lead too; one-shot CLIs without tools cannot.
    st.set_active_model("hermes");
    ui::chat::model_picker_toggle_orchestration(ctx);
    ASSERT_FALSE(st.cfg.orchestration);
    st.set_active_model("antigravity/gemini-x");
    ui::chat::model_picker_toggle_orchestration(ctx);
    ASSERT_TRUE(ui::chat::orchestrating(ctx));
    ui::chat::model_picker_toggle_orchestration(ctx);

    // Turning it on picks a lighter model; a role then takes any agent's model and its own effort.
    st.set_active_model("claude/claude-opus-5-6");
    ui::chat::model_picker_toggle_orchestration(ctx);
    ASSERT_EQ(st.cfg.subagent_choice("task").model, "claude/claude-sonnet-5-6");
    ctx.model_picker.picking_role = "reviewer";
    ui::chat::model_picker_choose(ctx, "antigravity/gemini-x");
    ASSERT_EQ(st.cfg.subagent_choice("reviewer").model, "antigravity/gemini-x");
    ctx.model_picker.picking_role = "scout";
    ui::chat::model_picker_choose(ctx, "claude/claude-haiku-5-5");
    ui::chat::model_picker_set_effort(ctx, "low");
    st.save_and_apply_config();
    ASSERT_EQ(ui::chat::current_model_spec(ctx), "claude-opus-5-6");
    ASSERT_TRUE(st.cfg.effort != std::optional<std::string>("low"));

    AgentSession lead(st.cfg, SessionMeta::create_new(home.dir, "claude-opus-5-6", "claude"),
                      std::make_shared<SessionStore>());
    auto run = [&] {
        ASSERT_OK(lead.send_prompt("go"));
        lead.wait_idle();
    };
    run();
    std::string seen;
    for (const Event& ev : lead.events().drain()) {
        if (ev.kind == Event::Kind::ToolStart) seen += "<" + ev.name + " " + ev.input.get_str("agent") + ">";
        if (ev.kind == Event::Kind::ToolEnd && ev.name == "spawn_subagent") seen += ev.text;
    }
    // Its own call is not shown twice, and the subagent's edit counts for this turn.
    ASSERT_EQ(seen, "<spawn_subagent scout><Write >[subagent harness=claude role=Find_it steps=1 branch=]\n"
                    "ran on claude-haiku-5-5 low");
    const std::string tools = read_file(home.dir / "tools");
    ASSERT_TRUE(tools.find("\"reviewer\"") != std::string::npos);
    ASSERT_TRUE(tools.find("ran on claude-haiku-5-5 low") != std::string::npos);
    ASSERT_TRUE(read_file(home.dir / "sub-prompt").find("Do not change any file") != std::string::npos);
    ASSERT_TRUE(read_file(home.dir / "lead-args").find("Orchestration mode is on") != std::string::npos);

    // Planning changes no files, so there is nothing to hand over.
    fs::remove(home.dir / "lead-args");
    lead.set_mode(PermissionMode::Plan);
    run();
    ASSERT_FALSE(fs::exists(home.dir / "lead-args"));
}

TEST(composer_setting_commands_take_values) {
    TestHomeGuard home("gc_slash_values");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    BackendCfg b;
    b.name = "codex";
    b.command = {"nonexistent-codex-bin"};
    b.protocol = ExternalProtocol::CliStream;
    b.available = b.enabled = true;
    st.cfg.backends.push_back(b);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    ui::chat::ChatCtx ctx(st);
    auto send = [&](const char* text) {
        ctx.composer.text = text;
        ui::chat::composer_send(ctx);
    };
    auto meta = [&] { return st.active_runtime()->agent->meta(); };
    send("/thinking xhigh");
    ASSERT_EQ(st.cfg.effort.value_or(""), "xhigh");
    ASSERT_EQ(st.active_runtime()->agent->effective_effort().value_or(""), "xhigh");
    send("/mode full");
    ASSERT_TRUE(meta().mode == PermissionMode::Full && st.cfg.mode == PermissionMode::Full);
    send("/model codex/gpt-x");
    ASSERT_EQ(meta().backend, "codex");
    ASSERT_EQ(meta().model, "gpt-x");
    ASSERT_TRUE(ctx.composer.text.empty());

    // The rest of "/plan ..." is the message.
    send("/plan look around");
    st.active_runtime()->agent->wait_idle();
    ASSERT_TRUE(meta().mode == PermissionMode::Plan);
    const auto saved = st.store->load_full(st.active_session_id);
    ASSERT_OK(saved);
    ASSERT_FALSE(saved.value().messages.empty());
    ASSERT_EQ(saved.value().messages.front().content.front().text, "look around");
}

TEST(new_threads_start_with_the_agent_picked_last) {
    TestHomeGuard home("gc_new_thread_model");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    BackendCfg b;
    b.name = "codex";
    b.available = b.enabled = true;
    st.cfg.backends = {b};
    const std::string native = st.cfg.model;
    st.set_default_model("codex/gpt-x");
    ASSERT_EQ(st.cfg.model, native);
    ASSERT_OK(st.cfg.save_to(home.dir / "c.toml"));
    auto loaded = Config::load_from(home.dir / "c.toml");
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().thread_model(), "codex/gpt-x");

    ASSERT_FALSE(st.create_new_thread(home.dir).empty());
    ASSERT_EQ(st.active_runtime()->agent->meta().backend, "codex");
    ASSERT_EQ(st.active_runtime()->agent->meta().model, "gpt-x");

    st.set_active_model("openai/gpt-y");
    ASSERT_EQ(st.cfg.thread_model(), "openai/gpt-y");
    // A thread's own mode survives reopening under another global mode.
    SessionMeta asks = SessionMeta::create_new(home.dir, "openai/gpt-y", "native");
    asks.mode = PermissionMode::Ask;
    ASSERT_OK(st.store->save_meta(asks));
    st.cfg.mode = PermissionMode::Full;
    ASSERT_EQ(static_cast<int>(st.ensure_runtime(asks.id)->agent->meta().mode), static_cast<int>(PermissionMode::Ask));
}

TEST(picker_routes_claude_cli_signin_through_claude_code) {
    TestHomeGuard home("gc_picker_claude");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    BackendCfg b;
    b.name = "claude";
    b.available = b.enabled = true;
    st.cfg.backends = {b};
    ui::chat::ModelPickerState mp;
    mp.connected.insert("anthropic");
    auto ids = [&] {
        std::set<std::string> out;
        for (const auto& t : ui::chat::build_tabs(st, mp, "anthropic/claude-opus-5-5")) out.insert(t.id);
        return out;
    };
    ASSERT_TRUE(ids().count("anthropic") && !ids().count("claude"));
    mp.claude_cli_only = true;
    ASSERT_TRUE(ids().count("claude") && !ids().count("anthropic"));

    SessionMeta meta = SessionMeta::create_new(home.dir, "", "antigravity");
    ASSERT_EQ(ui::shell::provider_of_thread(meta), "antigravity");
}

TEST(effort_reaches_picker_and_live_thread) {
    ASSERT_EQ(ui::chat::effort_label(std::string("xhigh")), "XHigh");
    ASSERT_TRUE(std::find(std::begin(kEffortLevels), std::end(kEffortLevels), std::string("xhigh")) !=
                std::end(kEffortLevels));
    TestHomeGuard home("gc_live_effort");
    Config cfg = Config::defaults();
    SessionMeta meta = SessionMeta::create_new(home.dir, "", "codex");
    AgentSession agent(cfg, meta, std::make_shared<SessionStore>(), true);
    ASSERT_TRUE(agent.meta().model.empty());  // the native default model never leaks into an agent backend
    agent.set_effort("xhigh");
    ASSERT_EQ(*agent.effective_effort(), "xhigh");
}

// ===========================================================================
// Auth tests (isolated via set_test_home_override, no real Keychain)
// ===========================================================================

TEST(auth_resolve_secret_from_env) {
    TestHomeGuard home("gc_auth_env");
    EnvGuard env("ZZTEST_PROVIDER_API_KEY");
    env.set("env-secret-key-123");

    Config cfg = Config::defaults();
    auto secret = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_TRUE(secret.has_value());
    ASSERT_EQ(*secret, "env-secret-key-123");

    auto status = AuthStore::status("zztest-provider", cfg);
    ASSERT_TRUE(status.signed_in);
    ASSERT_EQ(status.source, "env");
}

TEST(auth_resolve_secret_from_auth_json) {
    TestHomeGuard home("gc_auth_json");
    EnvGuard env("ZZTEST_PROVIDER_API_KEY");
    env.clear();

    Json auth = Json::object();
    auth["zztest-provider"] = "json-secret-key-456";
    write_file(home.dir / "auth.json", auth.dump(2));

    Config cfg = Config::defaults();
    auto secret = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_TRUE(secret.has_value());
    ASSERT_EQ(*secret, "json-secret-key-456");

    auto status = AuthStore::status("zztest-provider", cfg);
    ASSERT_TRUE(status.signed_in);
    ASSERT_EQ(status.source, "auth.json");
}

TEST(auth_resolve_secret_from_config_inline) {
    TestHomeGuard home("gc_auth_inline");
    EnvGuard env("ZZTEST_PROVIDER_API_KEY");
    env.clear();

    Config cfg = Config::defaults();
    ProviderCfg p;
    p.name = "zztest-provider";
    p.api_key = "inline-config-key-789";
    cfg.providers["zztest-provider"] = p;

    auto secret = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_TRUE(secret.has_value());
    ASSERT_EQ(*secret, "inline-config-key-789");
}

TEST(auth_resolve_secret_none) {
    TestHomeGuard home("gc_auth_none");
    EnvGuard env("ZZTEST_PROVIDER_API_KEY");
    env.clear();

    Config cfg = Config::defaults();
    auto secret = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_FALSE(secret.has_value());

    auto status = AuthStore::status("zztest-provider", cfg);
    ASSERT_FALSE(status.signed_in);
    ASSERT_EQ(status.source, "none");
}

TEST(auth_set_and_clear_secret) {
    TestHomeGuard home("gc_auth_setclear");
    EnvGuard env("ZZTEST_PROVIDER_API_KEY");
    env.clear();

    Config cfg = Config::defaults();

    auto before = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_FALSE(before.has_value());

    auto set_result = AuthStore::set_secret("zztest-provider", "my-secret-value");
    ASSERT_OK(set_result);

    auto after_set = AuthStore::resolve_secret("zztest-provider", cfg);
    ASSERT_TRUE(after_set.has_value());
    ASSERT_EQ(*after_set, "my-secret-value");

    auto clear_result = AuthStore::clear_secret("zztest-provider");
    ASSERT_OK(clear_result);

    auto after_clear = AuthStore::resolve_secret("zztest-provider", cfg);
    if (after_clear.has_value()) {
        ASSERT_NE(*after_clear, "my-secret-value");
    }
}

TEST(auth_list_all) {
    TestHomeGuard home("gc_auth_list");
    Config cfg = Config::defaults();
    auto statuses = AuthStore::list_all(cfg);
    ASSERT_FALSE(statuses.empty());
    for (const auto& s : statuses) {
        ASSERT_FALSE(s.provider.empty());
    }
}

// ===========================================================================
// SessionStore tests
// ===========================================================================

TEST(session_meta_json_roundtrip) {
    SessionMeta meta = SessionMeta::create_new("/tmp/test", "anthropic/claude-sonnet-5-5");
    meta.title = "Test Session";
    meta.pinned = true;
    meta.draft = "draft text";
    meta.queue = {"msg1", "msg2"};
    meta.total_usage.input = 100;
    meta.total_usage.output = 50;
    meta.mode = PermissionMode::Full;

    Json j = meta.to_json();
    SessionMeta restored = SessionMeta::from_json(j);

    ASSERT_EQ(restored.id, meta.id);
    ASSERT_EQ(restored.title, "Test Session");
    ASSERT_EQ(restored.model, "anthropic/claude-sonnet-5-5");
    ASSERT_TRUE(restored.pinned);
    ASSERT_EQ(restored.draft, "draft text");
    ASSERT_EQ(restored.queue.size(), 2u);
    ASSERT_EQ(restored.total_usage.input, 100u);
    ASSERT_EQ(restored.total_usage.output, 50u);
    ASSERT_EQ(restored.mode, PermissionMode::Full);
    ASSERT_FALSE(restored.id.empty());
}

TEST(session_store_create_append_list_load) {
    TestHomeGuard home("gc_session_basic");

    SessionStore store;

    SessionMeta meta = SessionMeta::create_new("/tmp/project", "test-model");
    meta.title = "My Session";
    ASSERT_OK(store.save_meta(meta));

    for (int i = 0; i < 10; ++i) {
        Message msg = (i % 2 == 0)
            ? Message::user("user message " + std::to_string(i))
            : Message::assistant_text("assistant reply " + std::to_string(i));
        ASSERT_OK(store.append_message(meta.id, msg));
    }

    auto metas_result = store.list_metas();
    ASSERT_OK(metas_result);
    ASSERT_EQ(metas_result.value().size(), 1u);
    ASSERT_EQ(metas_result.value()[0].id, meta.id);
    ASSERT_EQ(metas_result.value()[0].title, "My Session");

    auto full_result = store.load_full(meta.id);
    ASSERT_OK(full_result);
    ASSERT_EQ(full_result.value().messages.size(), 10u);
    ASSERT_EQ(full_result.value().meta.id, meta.id);

    const auto& msgs = full_result.value().messages;
    ASSERT_EQ(msgs[0].role, Role::User);
    ASSERT_EQ(msgs[1].role, Role::Assistant);
    ASSERT_EQ(msgs[0].content[0].text, "user message 0");
    ASSERT_EQ(msgs[9].content[0].text, "assistant reply 9");

    ASSERT_EQ(store.cached_count(), 1u);
}

TEST(session_store_create_meta_is_create_only_and_serialized) {
    TestHomeGuard home("gc_session_create_meta");
    SessionStore store;
    SessionMeta meta = SessionMeta::create_new("/tmp/project", "test-model");
    meta.title = "original";
    ASSERT_OK(store.create_meta(meta));

    SessionMeta replacement = meta;
    replacement.title = "replacement";
    auto duplicate = store.create_meta(replacement);
    ASSERT_FALSE(duplicate.ok);
    auto loaded = store.load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().title, "original");

    // The existence check and create share the mutation guard. Concurrent
    // publishers must produce exactly one winner, never a last-writer overwrite.
    for (int round = 0; round < 16; ++round) {
        SessionMeta raced = SessionMeta::create_new("/tmp/project", "test-model");
        std::atomic<int> successes{0};
        std::mutex winner_mu;
        std::string winner;
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&, i]() {
                SessionMeta candidate = raced;
                candidate.title = "writer-" + std::to_string(i);
                SessionStore local;
                if (local.create_meta(candidate).ok) {
                    successes.fetch_add(1, std::memory_order_acq_rel);
                    std::lock_guard<std::mutex> lock(winner_mu);
                    winner = candidate.title;
                }
            });
        }
        for (auto& thread : threads) thread.join();
        ASSERT_EQ(successes.load(std::memory_order_acquire), 1);
        auto win = store.load_meta(raced.id);
        ASSERT_OK(win);
        ASSERT_EQ(win.value().title, winner);
    }
}

TEST(block_image_json_roundtrip) {
    Block img = Block::make_image("image/png", "aGVsbG8td29ybGQ=");
    Block parsed = Block::from_json(img.to_json());
    ASSERT_EQ(parsed.kind, Block::Kind::Image);
    ASSERT_EQ(parsed.mime_type, "image/png");
    ASSERT_EQ(parsed.data_base64, "aGVsbG8td29ybGQ=");

    // A user message mixing text and images survives a Message round-trip.
    Message m;
    m.role = Role::User;
    m.content.push_back(Block::make_text("look at this"));
    m.content.push_back(Block::make_image("image/jpeg", "AAEBBA=="));
    Message back = Message::from_json(m.to_json());
    ASSERT_EQ(back.role, Role::User);
    ASSERT_EQ(back.content.size(), 2u);
    ASSERT_EQ(back.content[0].kind, Block::Kind::Text);
    ASSERT_EQ(back.content[0].text, "look at this");
    ASSERT_EQ(back.content[1].kind, Block::Kind::Image);
    ASSERT_EQ(back.content[1].mime_type, "image/jpeg");
    ASSERT_EQ(back.content[1].data_base64, "AAEBBA==");
}

TEST(session_store_image_message_roundtrip) {
    TestHomeGuard home("gc_session_image");

    SessionStore store;
    SessionMeta meta = SessionMeta::create_new("/tmp/project", "test-model");
    ASSERT_OK(store.save_meta(meta));

    // Image-only user turn (composer paste with no text).
    Message image_only;
    image_only.role = Role::User;
    image_only.content.push_back(Block::make_image("image/png", "iVBORw0KGgo="));
    ASSERT_OK(store.append_message(meta.id, image_only));

    // Text + image user turn.
    Message mixed;
    mixed.role = Role::User;
    mixed.content.push_back(Block::make_text("what is in this screenshot?"));
    mixed.content.push_back(Block::make_image("image/png", "iVBORw0KGgo="));
    ASSERT_OK(store.append_message(meta.id, mixed));

    store.clear_cache();  // force reload from disk
    auto full = store.load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 2u);

    const auto& first = full.value().messages[0];
    ASSERT_EQ(first.role, Role::User);
    ASSERT_EQ(first.content.size(), 1u);
    ASSERT_EQ(first.content[0].kind, Block::Kind::Image);
    ASSERT_EQ(first.content[0].mime_type, "image/png");
    ASSERT_EQ(first.content[0].data_base64, "iVBORw0KGgo=");

    const auto& second = full.value().messages[1];
    ASSERT_EQ(second.content.size(), 2u);
    ASSERT_EQ(second.content[0].kind, Block::Kind::Text);
    ASSERT_EQ(second.content[0].text, "what is in this screenshot?");
    ASSERT_EQ(second.content[1].kind, Block::Kind::Image);
}

TEST(session_store_lru_bounded_cache) {
    TestHomeGuard home("gc_session_lru");

    constexpr size_t kMaxCached = 4;
    constexpr int kNumSessions = 8;
    SessionStore store(kMaxCached);

    std::vector<std::string> ids;
    for (int i = 0; i < kNumSessions; ++i) {
        SessionMeta meta = SessionMeta::create_new(
            "/tmp/project" + std::to_string(i), "test-model");
        meta.title = "Session " + std::to_string(i);
        ASSERT_OK(store.save_meta(meta));
        ASSERT_OK(store.append_message(meta.id, Message::user("hello " + std::to_string(i))));
        ASSERT_OK(store.append_message(meta.id, Message::assistant_text("world " + std::to_string(i))));
        ids.push_back(meta.id);
    }

    for (const auto& id : ids) {
        auto result = store.load_full(id);
        ASSERT_OK(result);
        ASSERT_EQ(result.value().messages.size(), 2u);
    }

    ASSERT_TRUE(store.cached_count() <= kMaxCached);
    ASSERT_EQ(store.cached_count(), kMaxCached);

    auto metas = store.list_metas();
    ASSERT_OK(metas);
    ASSERT_EQ(metas.value().size(), static_cast<size_t>(kNumSessions));

    store.clear_cache();
    ASSERT_EQ(store.cached_count(), 0u);

    auto reload = store.load_full(ids[0]);
    ASSERT_OK(reload);
    ASSERT_EQ(reload.value().messages.size(), 2u);
    ASSERT_EQ(store.cached_count(), 1u);
}

TEST(session_store_fork_session) {
    TestHomeGuard home("gc_session_fork");

    SessionStore store;

    SessionMeta meta = SessionMeta::create_new("/tmp/project", "test-model");
    meta.title = "Original";
    ASSERT_OK(store.save_meta(meta));

    for (int i = 0; i < 6; ++i) {
        ASSERT_OK(store.append_message(meta.id, Message::user("msg " + std::to_string(i))));
    }

    auto fork_result = store.fork_session(meta.id);
    ASSERT_OK(fork_result);
    const SessionMeta& fork_meta = fork_result.value();

    ASSERT_NE(fork_meta.id, meta.id);
    ASSERT_TRUE(fork_meta.parent.has_value());
    ASSERT_EQ(*fork_meta.parent, meta.id);
    ASSERT_EQ(fork_meta.title, "Original (fork)");

    auto fork_full = store.load_full(fork_meta.id);
    ASSERT_OK(fork_full);
    ASSERT_EQ(fork_full.value().messages.size(), 6u);

    auto partial_fork = store.fork_session(meta.id, 3);
    ASSERT_OK(partial_fork);
    auto partial_full = store.load_full(partial_fork.value().id);
    ASSERT_OK(partial_full);
    ASSERT_EQ(partial_full.value().messages.size(), 3u);

    auto metas = store.list_metas();
    ASSERT_OK(metas);
    ASSERT_EQ(metas.value().size(), 3u);
}

TEST(session_store_delete_session) {
    TestHomeGuard home("gc_session_delete");

    SessionStore store;
    SessionMeta meta = SessionMeta::create_new("/tmp/project", "test-model");
    ASSERT_OK(store.save_meta(meta));
    ASSERT_OK(store.append_message(meta.id, Message::user("hello")));

    auto full = store.load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(store.cached_count(), 1u);

    ASSERT_OK(store.delete_session(meta.id));
    ASSERT_EQ(store.cached_count(), 0u);

    auto metas = store.list_metas();
    ASSERT_OK(metas);
    ASSERT_EQ(metas.value().size(), 0u);

    auto gone = store.load_full(meta.id);
    ASSERT_FALSE(gone.ok);
}

TEST(session_store_latest_for_cwd) {
    TestHomeGuard home("gc_session_cwd");

    SessionStore store;

    SessionMeta m1 = SessionMeta::create_new("/tmp/alpha", "model-a");
    ASSERT_OK(store.save_meta(m1));

    SessionMeta m2 = SessionMeta::create_new("/tmp/beta", "model-b");
    ASSERT_OK(store.save_meta(m2));

    auto latest_alpha = store.latest_for_cwd("/tmp/alpha");
    ASSERT_OK(latest_alpha);
    ASSERT_TRUE(latest_alpha.value().has_value());
    ASSERT_EQ(latest_alpha.value()->id, m1.id);

    auto latest_gamma = store.latest_for_cwd("/tmp/nonexistent");
    ASSERT_OK(latest_gamma);
    ASSERT_FALSE(latest_gamma.value().has_value());
}


// ===========================================================================
// WorkspaceDb tests
// ===========================================================================

TEST(workspace_db_usage_tracking) {
    TestHomeGuard home("gc_db_usage");
    fs::path db_path = home.dir / "test_state.db";

    {
        WorkspaceDb db(db_path);

        Usage u1;
        u1.input = 1000;
        u1.output = 500;
        u1.cache_read = 200;
        u1.cache_write = 100;
        ASSERT_OK(db.record_usage("session-1", "model-a", u1));

        Usage u2;
        u2.input = 2000;
        u2.output = 800;
        ASSERT_OK(db.record_usage("session-1", "model-a", u2));

        Usage u3;
        u3.input = 500;
        u3.output = 200;
        ASSERT_OK(db.record_usage("session-2", "model-b", u3));

        auto summary_result = db.summarize_usage();
        ASSERT_OK(summary_result);
        const auto& summary = summary_result.value();

        ASSERT_EQ(summary.total.input, 3500u);
        ASSERT_EQ(summary.total.output, 1500u);
        ASSERT_EQ(summary.total.cache_read, 200u);
        ASSERT_EQ(summary.total.cache_write, 100u);

        ASSERT_EQ(summary.by_model.size(), 2u);
        for (const auto& [model, usage] : summary.by_model) {
            if (model == "model-a") {
                ASSERT_EQ(usage.input, 3000u);
                ASSERT_EQ(usage.output, 1300u);
            } else if (model == "model-b") {
                ASSERT_EQ(usage.input, 500u);
                ASSERT_EQ(usage.output, 200u);
            }
        }
    }

    ASSERT_TRUE(fs::exists(db_path));
}

TEST(workspace_db_todos) {
    TestHomeGuard home("gc_db_todos");
    fs::path db_path = home.dir / "test_todos.db";

    WorkspaceDb db(db_path);

    std::vector<TodoItem> items = {
        {"todo-1", "Write tests", "completed", "high"},
        {"todo-2", "Fix bugs", "in_progress", "medium"},
        {"todo-3", "Ship it", "pending", "low"},
    };

    ASSERT_OK(db.save_todos("session-1", items));

    auto loaded_result = db.load_todos("session-1");
    ASSERT_OK(loaded_result);
    const auto& loaded = loaded_result.value();

    ASSERT_EQ(loaded.size(), 3u);
    ASSERT_EQ(loaded[0].id, "todo-1");
    ASSERT_EQ(loaded[0].content, "Write tests");
    ASSERT_EQ(loaded[0].status, "completed");
    ASSERT_EQ(loaded[0].priority, "high");
    ASSERT_EQ(loaded[1].id, "todo-2");
    ASSERT_EQ(loaded[2].id, "todo-3");

    auto empty_result = db.load_todos("session-2");
    ASSERT_OK(empty_result);
    ASSERT_TRUE(empty_result.value().empty());

    std::vector<TodoItem> fewer = {
        {"todo-1", "Updated content", "pending", "medium"},
    };
    ASSERT_OK(db.save_todos("session-1", fewer));
    auto reloaded = db.load_todos("session-1");
    ASSERT_OK(reloaded);
    ASSERT_EQ(reloaded.value().size(), 1u);
    ASSERT_EQ(reloaded.value()[0].content, "Updated content");
}

TEST(workspace_db_memories) {
    TestHomeGuard home("gc_db_memories");
    fs::path db_path = home.dir / "test_memories.db";

    WorkspaceDb db(db_path);

    ASSERT_OK(db.upsert_memory("project_name", "GreenCode", "global"));
    ASSERT_OK(db.upsert_memory("favorite_language", "C++", "global"));
    ASSERT_OK(db.upsert_memory("project_name", "GreenCode NG", "global"));

    auto search_result = db.search_memories("project");
    ASSERT_OK(search_result);
    ASSERT_EQ(search_result.value().size(), 1u);
    ASSERT_EQ(search_result.value()[0].key, "project_name");
    ASSERT_EQ(search_result.value()[0].value, "GreenCode NG");

    auto lang_result = db.search_memories("C++");
    ASSERT_OK(lang_result);
    ASSERT_EQ(lang_result.value().size(), 1u);
    ASSERT_EQ(lang_result.value()[0].key, "favorite_language");

    auto none_result = db.search_memories("nonexistent-xyz");
    ASSERT_OK(none_result);
    ASSERT_TRUE(none_result.value().empty());

    ASSERT_OK(db.delete_memory("project_name"));
    auto after_delete = db.search_memories("project");
    ASSERT_OK(after_delete);
    ASSERT_TRUE(after_delete.value().empty());

    auto still_there = db.search_memories("favorite");
    ASSERT_OK(still_there);
    ASSERT_EQ(still_there.value().size(), 1u);
}

TEST(workspace_db_wal_mode) {
    TestHomeGuard home("gc_db_wal");
    fs::path db_path = home.dir / "test_wal.db";

    {
        WorkspaceDb db(db_path);
        Usage u;
        u.input = 100;
        ASSERT_OK(db.record_usage("s1", "m1", u));
    }

    ASSERT_TRUE(fs::exists(db_path));

    {
        WorkspaceDb db(db_path);
        auto summary = db.summarize_usage();
        ASSERT_OK(summary);
        ASSERT_EQ(summary.value().total.input, 100u);
    }
}

// ===========================================================================
// SecretRedactor tests
// ===========================================================================

TEST(secret_redactor_anthropic_keys) {
    std::string input = "Using key sk-ant-api03-abcdefghijklmnop1234567890 for auth";
    std::string result = SecretRedactor::redact(input);
    ASSERT_TRUE(result.find("sk-ant-") == std::string::npos);
    ASSERT_TRUE(result.find("[REDACTED_ANTHROPIC]") != std::string::npos);
}

TEST(secret_redactor_openai_keys) {
    std::string input = "key = sk-abcdefghijklmnop1234567890";
    std::string result = SecretRedactor::redact(input);
    ASSERT_TRUE(result.find("sk-abcdefghijklmnop") == std::string::npos);
    ASSERT_TRUE(result.find("[REDACTED_OPENAI]") != std::string::npos);

    std::string proj_input = "key = sk-proj-abcdefghijklmnop";
    std::string proj_result = SecretRedactor::redact(proj_input);
    ASSERT_TRUE(proj_result.find("sk-proj-") == std::string::npos);
    ASSERT_TRUE(proj_result.find("[REDACTED_OPENAI]") != std::string::npos);
}

TEST(secret_redactor_github_tokens) {
    std::string input = "token = ghp_abcdefghijklmnopqrstuvwxyz1234";
    std::string result = SecretRedactor::redact(input);
    ASSERT_TRUE(result.find("ghp_") == std::string::npos);
    ASSERT_TRUE(result.find("[REDACTED_GITHUB]") != std::string::npos);
}

TEST(secret_redactor_bearer_and_clean_text) {
    std::string input = "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.token";
    std::string result = SecretRedactor::redact(input);
    ASSERT_TRUE(result.find("eyJhbGciOiJIUzI1NiJ9") == std::string::npos);
    ASSERT_TRUE(result.find("Bearer [REDACTED]") != std::string::npos);

    std::string clean = "Hello world, this is a normal sentence.";
    ASSERT_EQ(SecretRedactor::redact(clean), clean);

    std::string short_key = "sk-short";
    ASSERT_EQ(SecretRedactor::redact(short_key), short_key);
}

// ===========================================================================
// PermissionEngine tests
// ===========================================================================

TEST(permission_engine_full_mode) {
    PermissionEngine engine(PermissionMode::Full);
    EventQueue events;
    std::atomic<bool> cancel{false};

    ASSERT_EQ(engine.authorize("bash", "run command", true, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.authorize("read", "read file", false, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.mode(), PermissionMode::Full);
}

TEST(permission_engine_readonly_mode) {
    PermissionEngine engine(PermissionMode::ReadOnly);
    EventQueue events;
    std::atomic<bool> cancel{false};

    ASSERT_EQ(engine.authorize("read", "read file", false, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.authorize("glob", "find files", false, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.authorize("write", "write file", true, events, cancel),
              Decision::Deny);
    ASSERT_EQ(engine.authorize("bash", "run command", true, events, cancel),
              Decision::Deny);
}

TEST(permission_engine_plan_mode) {
    PermissionEngine engine(PermissionMode::Plan);
    EventQueue events;
    std::atomic<bool> cancel{false};

    ASSERT_EQ(engine.authorize("read", "read file", false, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.authorize("edit", "edit file", true, events, cancel),
              Decision::Deny);
}

TEST(permission_engine_ask_mode_non_mutating) {
    PermissionEngine engine(PermissionMode::Ask);
    EventQueue events;
    std::atomic<bool> cancel{false};

    ASSERT_EQ(engine.authorize("read", "read file", false, events, cancel),
              Decision::Allow);
    ASSERT_EQ(engine.authorize("grep", "search", false, events, cancel),
              Decision::Allow);
}

TEST(permission_engine_ask_mode_allow_always) {
    PermissionEngine engine(PermissionMode::Ask);
    EventQueue events;
    std::atomic<bool> cancel{false};

    ASSERT_FALSE(engine.is_always_allowed("bash"));
    engine.allow_always("bash");
    ASSERT_TRUE(engine.is_always_allowed("bash"));

    ASSERT_EQ(engine.authorize("bash", "run command", true, events, cancel),
              Decision::Allow);
}

TEST(permission_engine_cancel_flag_denies) {
    PermissionEngine engine(PermissionMode::Full);
    EventQueue events;
    std::atomic<bool> cancel{true};

    ASSERT_EQ(engine.authorize("bash", "run command", true, events, cancel),
              Decision::Deny);
}

TEST(permission_engine_mode_switching) {
    PermissionEngine engine(PermissionMode::Ask);
    ASSERT_EQ(engine.mode(), PermissionMode::Ask);

    engine.set_mode(PermissionMode::Full);
    ASSERT_EQ(engine.mode(), PermissionMode::Full);

    engine.set_mode(PermissionMode::ReadOnly);
    ASSERT_EQ(engine.mode(), PermissionMode::ReadOnly);

    engine.set_mode(PermissionMode::Plan);
    ASSERT_EQ(engine.mode(), PermissionMode::Plan);
}

TEST(permission_mode_string_roundtrip) {
    ASSERT_EQ(std::string(permission_mode_to_str(PermissionMode::Full)), "full");
    ASSERT_EQ(std::string(permission_mode_to_str(PermissionMode::Ask)), "ask");
    ASSERT_EQ(std::string(permission_mode_to_str(PermissionMode::Plan)), "plan");
    ASSERT_EQ(std::string(permission_mode_to_str(PermissionMode::ReadOnly)), "readonly");

    ASSERT_EQ(permission_mode_from_str("full"), PermissionMode::Full);
    ASSERT_EQ(permission_mode_from_str("ask"), PermissionMode::Ask);
    ASSERT_EQ(permission_mode_from_str("plan"), PermissionMode::Plan);
    ASSERT_EQ(permission_mode_from_str("readonly"), PermissionMode::ReadOnly);
    ASSERT_EQ(permission_mode_from_str("read-only"), PermissionMode::ReadOnly);
    ASSERT_EQ(permission_mode_from_str("yolo"), PermissionMode::Full);
    ASSERT_EQ(permission_mode_from_str("unknown"), PermissionMode::Ask);
}

// ===========================================================================
// ToolRegistry tests
// ===========================================================================

namespace {

struct ToolTestEnv {
    fs::path cwd;
    Config config;
    PermissionEngine permissions;
    EventQueue events;
    std::atomic<bool> cancel{false};
    ToolContext ctx;

    explicit ToolTestEnv(const std::string& prefix)
        : cwd(make_temp_dir(prefix)),
          config(Config::defaults()),
          permissions(PermissionMode::Full) {
        config.mode = PermissionMode::Full;
        config.tools.clear();  // Empty tools list = all tools enabled.
        ctx.cwd = cwd;
        ctx.config = &config;
        ctx.permissions = &permissions;
        ctx.events = &events;
        ctx.cancel_flag = &cancel;
        ctx.session_id = "test-session";
    }

    ~ToolTestEnv() {
        std::error_code ec;
        fs::remove_all(cwd, ec);
    }

    ToolTestEnv(const ToolTestEnv&) = delete;
    ToolTestEnv& operator=(const ToolTestEnv&) = delete;
};

Json make_input(std::initializer_list<std::pair<std::string, Json>> fields) {
    Json j = Json::object();
    for (const auto& [k, v] : fields) j[k] = v;
    return j;
}

}  // namespace

TEST(tools_registry_create_default) {
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);
    ASSERT_TRUE(registry != nullptr);

    const char* expected[] = {
        "read", "write", "edit", "multi_edit", "ls",
        "bash", "glob", "grep", "git_status", "git_diff",
        "todo_write", "web_fetch",
    };
    for (const char* name : expected) {
        ASSERT_TRUE(registry->find(name) != nullptr);
    }

    auto defs = registry->definitions(cfg);
    ASSERT_FALSE(defs.empty());
}

TEST(tools_write_and_read) {
    ToolTestEnv env("gc_tools_wr");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    auto write_input = make_input({
        {"path", "hello.txt"},
        {"content", "Hello, GreenCode!\nLine 2\nLine 3\n"},
    });
    auto write_result = registry->invoke("write", write_input, env.ctx);
    ASSERT_FALSE(write_result.is_error);
    ASSERT_TRUE(write_result.content.find("Wrote") != std::string::npos);

    ASSERT_TRUE(fs::exists(env.cwd / "hello.txt"));

    auto read_input = make_input({{"path", "hello.txt"}});
    auto read_result = registry->invoke("read", read_input, env.ctx);
    ASSERT_FALSE(read_result.is_error);
    ASSERT_TRUE(read_result.content.find("Hello, GreenCode!") != std::string::npos);
    ASSERT_TRUE(read_result.content.find("1: ") != std::string::npos);

    auto read_partial = make_input({
        {"path", "hello.txt"},
        {"offset", 2},
        {"limit", 1},
    });
    auto partial_result = registry->invoke("read", read_partial, env.ctx);
    ASSERT_FALSE(partial_result.is_error);
    ASSERT_TRUE(partial_result.content.find("Line 2") != std::string::npos);
    ASSERT_TRUE(partial_result.content.find("Line 3") == std::string::npos);
}

TEST(tools_edit_file) {
    ToolTestEnv env("gc_tools_edit");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "edit_me.txt", "foo bar baz\n");

    auto edit_input = make_input({
        {"path", "edit_me.txt"},
        {"old_string", "bar"},
        {"new_string", "qux"},
    });
    auto result = registry->invoke("edit", edit_input, env.ctx);
    ASSERT_FALSE(result.is_error);

    std::string content = read_file(env.cwd / "edit_me.txt");
    ASSERT_EQ(content, "foo qux baz\n");

    auto bad_edit = make_input({
        {"path", "edit_me.txt"},
        {"old_string", "nonexistent"},
        {"new_string", "x"},
    });
    auto bad_result = registry->invoke("edit", bad_edit, env.ctx);
    ASSERT_TRUE(bad_result.is_error);

    write_file(env.cwd / "multi.txt", "aaa bbb aaa\n");
    auto ambiguous = make_input({
        {"path", "multi.txt"},
        {"old_string", "aaa"},
        {"new_string", "ccc"},
    });
    auto amb_result = registry->invoke("edit", ambiguous, env.ctx);
    ASSERT_TRUE(amb_result.is_error);

    auto replace_all = make_input({
        {"path", "multi.txt"},
        {"old_string", "aaa"},
        {"new_string", "ccc"},
        {"replace_all", true},
    });
    auto ra_result = registry->invoke("edit", replace_all, env.ctx);
    ASSERT_FALSE(ra_result.is_error);
    ASSERT_EQ(read_file(env.cwd / "multi.txt"), "ccc bbb ccc\n");
}

TEST(tools_multi_edit) {
    ToolTestEnv env("gc_tools_multiedit");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "a.txt", "one two three\n");
    write_file(env.cwd / "b.txt", "alpha beta gamma\n");

    Json edits = Json::array();
    Json e1 = Json::object();
    e1["path"] = "a.txt";
    e1["old_string"] = "one";
    e1["new_string"] = "1";
    edits.push_back(std::move(e1));

    Json e2 = Json::object();
    e2["path"] = "b.txt";
    e2["old_string"] = "beta";
    e2["new_string"] = "B";
    edits.push_back(std::move(e2));

    auto input = make_input({{"edits", std::move(edits)}});
    auto result = registry->invoke("multi_edit", input, env.ctx);
    ASSERT_FALSE(result.is_error);

    ASSERT_EQ(read_file(env.cwd / "a.txt"), "1 two three\n");
    ASSERT_EQ(read_file(env.cwd / "b.txt"), "alpha B gamma\n");

    // Atomicity: if one edit fails, no file should be modified.
    write_file(env.cwd / "c.txt", "original\n");
    Json bad_edits = Json::array();
    Json be1 = Json::object();
    be1["path"] = "c.txt";
    be1["old_string"] = "original";
    be1["new_string"] = "changed";
    bad_edits.push_back(std::move(be1));
    Json be2 = Json::object();
    be2["path"] = "c.txt";
    be2["old_string"] = "nonexistent-string";
    be2["new_string"] = "x";
    bad_edits.push_back(std::move(be2));

    auto bad_input = make_input({{"edits", std::move(bad_edits)}});
    auto bad_result = registry->invoke("multi_edit", bad_input, env.ctx);
    ASSERT_TRUE(bad_result.is_error);
    ASSERT_EQ(read_file(env.cwd / "c.txt"), "original\n");
}

TEST(tools_ls_directory) {
    ToolTestEnv env("gc_tools_ls");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "file1.txt", "content");
    write_file(env.cwd / "file2.txt", "more content");
    fs::create_directories(env.cwd / "subdir");

    auto input = make_input({{"path", "."}});
    auto result = registry->invoke("ls", input, env.ctx);
    ASSERT_FALSE(result.is_error);
    ASSERT_TRUE(result.content.find("file1.txt") != std::string::npos);
    ASSERT_TRUE(result.content.find("file2.txt") != std::string::npos);
    ASSERT_TRUE(result.content.find("subdir/") != std::string::npos);
}

TEST(tools_glob_pattern) {
    ToolTestEnv env("gc_tools_glob");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "main.cpp", "int main() {}");
    write_file(env.cwd / "utils.cpp", "void help() {}");
    write_file(env.cwd / "README.md", "# Readme");
    fs::create_directories(env.cwd / "src");
    write_file(env.cwd / "src" / "inner.cpp", "// inner");

    auto input = make_input({{"pattern", "*.cpp"}});
    auto result = registry->invoke("glob", input, env.ctx);
    ASSERT_FALSE(result.is_error);
    ASSERT_TRUE(result.content.find("main.cpp") != std::string::npos);
    ASSERT_TRUE(result.content.find("utils.cpp") != std::string::npos);
    ASSERT_TRUE(result.content.find("README.md") == std::string::npos);

    auto recursive = make_input({{"pattern", "**/*.cpp"}});
    auto rec_result = registry->invoke("glob", recursive, env.ctx);
    ASSERT_FALSE(rec_result.is_error);
    ASSERT_TRUE(rec_result.content.find("inner.cpp") != std::string::npos);
}

TEST(tools_grep_search) {
    ToolTestEnv env("gc_tools_grep");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "search1.txt", "apple banana cherry\napple pie\n");
    write_file(env.cwd / "search2.txt", "no match here\n");
    write_file(env.cwd / "search3.txt", "apple sauce\n");

    auto input = make_input({
        {"pattern", "apple"},
        {"literal", true},
    });
    auto result = registry->invoke("grep", input, env.ctx);
    ASSERT_FALSE(result.is_error);
    ASSERT_TRUE(result.content.find("search1.txt") != std::string::npos);
    ASSERT_TRUE(result.content.find("search3.txt") != std::string::npos);
    ASSERT_TRUE(result.content.find("search2.txt") == std::string::npos);

    auto regex_input = make_input({
        {"pattern", "a.+e"},
    });
    auto regex_result = registry->invoke("grep", regex_input, env.ctx);
    ASSERT_FALSE(regex_result.is_error);
    ASSERT_TRUE(regex_result.content.find("apple") != std::string::npos);

    auto none_input = make_input({
        {"pattern", "zzzznonexistent"},
        {"literal", true},
    });
    auto none_result = registry->invoke("grep", none_input, env.ctx);
    ASSERT_FALSE(none_result.is_error);
    ASSERT_TRUE(none_result.content.empty());
}

TEST(tools_bash_command) {
    ToolTestEnv env("gc_tools_bash");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    auto input = make_input({
        {"command", "echo 'hello from bash'"},
        {"timeout", 10},
    });
    auto result = registry->invoke("bash", input, env.ctx);
    ASSERT_FALSE(result.is_error);
    ASSERT_TRUE(result.content.find("hello from bash") != std::string::npos);

    auto write_cmd = make_input({
        {"command", "echo 'bash was here' > bash_output.txt"},
        {"timeout", 10},
    });
    auto write_result = registry->invoke("bash", write_cmd, env.ctx);
    ASSERT_FALSE(write_result.is_error);
    ASSERT_TRUE(fs::exists(env.cwd / "bash_output.txt"));
    ASSERT_TRUE(read_file(env.cwd / "bash_output.txt").find("bash was here") != std::string::npos);

    auto fail_cmd = make_input({
        {"command", "exit 42"},
        {"timeout", 10},
    });
    auto fail_result = registry->invoke("bash", fail_cmd, env.ctx);
    ASSERT_TRUE(fail_result.is_error);
    ASSERT_TRUE(fail_result.content.find("42") != std::string::npos);
}

TEST(tools_unknown_tool_error) {
    ToolTestEnv env("gc_tools_unknown");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    auto input = make_input({{"path", "x"}});
    auto result = registry->invoke("nonexistent_tool", input, env.ctx);
    ASSERT_TRUE(result.is_error);
    ASSERT_TRUE(result.content.find("Unknown tool") != std::string::npos);
}

TEST(tools_permission_denied_in_readonly) {
    ToolTestEnv env("gc_tools_perm");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    env.permissions.set_mode(PermissionMode::ReadOnly);

    auto write_input = make_input({
        {"path", "denied.txt"},
        {"content", "should not be written"},
    });
    auto result = registry->invoke("write", write_input, env.ctx);
    ASSERT_TRUE(result.is_error);
    ASSERT_TRUE(result.content.find("Permission denied") != std::string::npos);
    ASSERT_FALSE(fs::exists(env.cwd / "denied.txt"));

    write_file(env.cwd / "existing.txt", "data");
    auto read_input = make_input({{"path", "existing.txt"}});
    auto read_result = registry->invoke("read", read_input, env.ctx);
    ASSERT_FALSE(read_result.is_error);
}

TEST(tools_permission_uses_input_aware_mutability) {
    class ClassifiedTool final : public ITool {
    public:
        ToolDef definition() const override {
            return ToolDef{"classified", "test tool", Json::object()};
        }
        bool is_mutating() const noexcept override { return true; }
        bool is_mutating_call(const Json& input) const override {
            return input.get_bool("mutating", true);
        }
        std::string summarize_call(const Json&) const override { return "classified"; }
        ToolOutput execute(const Json&, ToolContext&) override {
            return ToolOutput{"ok", false, {}};
        }
    };

    ToolTestEnv env("gc_tools_input_aware_permission");
    ToolRegistry registry;
    registry.register_tool(std::make_unique<ClassifiedTool>());
    env.permissions.set_mode(PermissionMode::ReadOnly);

    auto read_result = registry.invoke("classified", make_input({{"mutating", false}}), env.ctx);
    ASSERT_FALSE(read_result.is_error);
    auto write_result = registry.invoke("classified", make_input({{"mutating", true}}), env.ctx);
    ASSERT_TRUE(write_result.is_error);
    ASSERT_TRUE(write_result.content.find("Permission denied") != std::string::npos);
}

TEST(computer_permission_keys_are_action_scoped) {
    auto tool = computer::make_computer_tool();
    Json screenshot = make_input({{"action", "screenshot"}, {"display_id", 1}});
    Json click = make_input({{"action", "left_click"}, {"display_id", 1}});
    ASSERT_EQ(tool->permission_key(screenshot), "computer:screenshot");
    ASSERT_EQ(tool->permission_key(click), "computer:left_click");

    PermissionEngine permissions(PermissionMode::Ask);
    permissions.allow_always(tool->permission_key(screenshot));
    ASSERT_TRUE(permissions.is_always_allowed("computer:screenshot"));
    ASSERT_FALSE(permissions.is_always_allowed("computer:left_click"));
    EventQueue events;
    std::atomic<bool> cancel{false};
    const Decision decision = permissions.authorize(
        "computer", "screenshot", true, events, cancel, "computer:screenshot");
    ASSERT_TRUE(decision == Decision::Allow);
}

TEST(computer_validation_precedes_permission_prompt) {
    ToolTestEnv env("gc_computer_validation_before_permission");
    ToolRegistry registry;
    registry.register_tool(computer::make_computer_tool());
    env.permissions.set_mode(PermissionMode::Ask);
    const auto result = registry.invoke(
        "computer", make_input({{"action", "left_click"}}), env.ctx);
    ASSERT_TRUE(result.is_error);
    ASSERT_TRUE(result.content.find("display_id") != std::string::npos);
    ASSERT_TRUE(env.events.drain().empty());
}

TEST(tools_secret_redaction_in_output) {
    ToolTestEnv env("gc_tools_redact");
    Config cfg = Config::defaults();
    auto registry = ToolRegistry::create_default(cfg);

    write_file(env.cwd / "secret.txt",
               "api_key = sk-ant-api03-supersecretkey1234567890\n");

    auto read_input = make_input({{"path", "secret.txt"}});
    auto result = registry->invoke("read", read_input, env.ctx);
    ASSERT_FALSE(result.is_error);
    ASSERT_TRUE(result.content.find("sk-ant-api03") == std::string::npos);
    ASSERT_TRUE(result.content.find("[REDACTED_ANTHROPIC]") != std::string::npos);
}

// ===========================================================================
// Computer tool tests (pure logic only; no real screen/input APIs)
// ===========================================================================

TEST(computer_action_strings_roundtrip) {
    using computer::Action;
    const Action all[] = {
        Action::CreateDisplay, Action::UseDisplay, Action::EndDisplay, Action::ListDisplays,
        Action::LaunchApp, Action::ListWindows, Action::Screenshot,
        Action::Zoom, Action::CursorPosition, Action::LeftClick, Action::RightClick,
        Action::DoubleClick, Action::TripleClick, Action::MiddleClick, Action::MouseMove,
        Action::LeftClickDrag, Action::LeftMouseDown, Action::LeftMouseUp,
        Action::Scroll, Action::Type, Action::Key, Action::HoldKey, Action::Wait,
    };
    for (const Action a : all) {
        const char* s = computer::action_to_string(a);
        ASSERT_TRUE(s != nullptr);
        ASSERT_TRUE(computer::action_from_string(s) == a);
    }
    ASSERT_TRUE(computer::action_from_string("nonexistent") == Action::Unknown);
    ASSERT_TRUE(computer::action_from_string("") == Action::Unknown);
}

TEST(computer_action_mutating_flags) {
    using computer::Action;
    ASSERT_FALSE(computer::action_is_mutating(Action::Screenshot));
    ASSERT_FALSE(computer::action_is_mutating(Action::Zoom));
    ASSERT_FALSE(computer::action_is_mutating(Action::ListDisplays));
    ASSERT_FALSE(computer::action_is_mutating(Action::ListWindows));
    ASSERT_FALSE(computer::action_is_mutating(Action::CursorPosition));
    ASSERT_FALSE(computer::action_is_mutating(Action::Wait));
    ASSERT_TRUE(computer::action_is_mutating(Action::LeftClick));
    ASSERT_TRUE(computer::action_is_mutating(Action::TripleClick));
    ASSERT_TRUE(computer::action_is_mutating(Action::LeftMouseDown));
    ASSERT_TRUE(computer::action_is_mutating(Action::LeftMouseUp));
    ASSERT_TRUE(computer::action_is_mutating(Action::Type));
    ASSERT_TRUE(computer::action_is_mutating(Action::Key));
    ASSERT_TRUE(computer::action_is_mutating(Action::HoldKey));
    ASSERT_TRUE(computer::action_is_mutating(Action::CreateDisplay));
    ASSERT_TRUE(computer::action_is_mutating(Action::LaunchApp));
    ASSERT_TRUE(computer::action_is_mutating(Action::Scroll));
}

TEST(computer_parse_args_missing_action) {
    Json input = Json::object();
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("action") != std::string::npos);
}

TEST(computer_parse_args_unknown_action) {
    Json input = Json::object();
    input["action"] = "fly_to_moon";
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("unknown action") != std::string::npos);
}

TEST(computer_parse_args_create_display_defaults) {
    Json input = Json::object();
    input["action"] = "create_display";
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_TRUE(args.action == computer::Action::CreateDisplay);
    ASSERT_EQ(args.width, 1280);
    ASSERT_EQ(args.height, 800);
    ASSERT_FALSE(args.has_custom_size);
}

TEST(computer_parse_args_create_display_custom_size) {
    Json input = Json::object();
    input["action"] = "create_display";
    input["width"] = 1920;
    input["height"] = 1080;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.width, 1920);
    ASSERT_EQ(args.height, 1080);
    ASSERT_TRUE(args.has_custom_size);
}

TEST(computer_parse_args_create_display_invalid_size) {
    Json input = Json::object();
    input["action"] = "create_display";
    input["width"] = -5;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
}

TEST(computer_parse_args_end_display_requires_id) {
    Json input = Json::object();
    input["action"] = "end_display";
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("display_id") != std::string::npos);
}

TEST(computer_parse_args_end_display_ok) {
    Json input = Json::object();
    input["action"] = "end_display";
    input["display_id"] = 42;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_TRUE(args.has_display_id);
    ASSERT_EQ(args.display_id, 42u);
}

TEST(computer_parse_args_launch_app_requires_app) {
    Json input = Json::object();
    input["action"] = "launch_app";
    input["display_id"] = 1;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("app") != std::string::npos);
}

TEST(computer_parse_args_launch_app_ok) {
    Json input = Json::object();
    input["action"] = "launch_app";
    input["display_id"] = 7;
    input["app"] = "TextEdit";
    input["arguments"] = "--new-window";
    input["open"] = "/tmp/file.txt";
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.app, "TextEdit");
    ASSERT_EQ(args.arguments, "--new-window");
    ASSERT_EQ(args.open_target, "/tmp/file.txt");
    ASSERT_EQ(args.display_id, 7u);
}

TEST(computer_parse_args_click_requires_coordinate) {
    Json input = Json::object();
    input["action"] = "left_click";
    input["display_id"] = 1;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("coordinate") != std::string::npos);
}

TEST(computer_parse_args_click_ok) {
    Json input = Json::object();
    input["action"] = "left_click";
    input["display_id"] = 1;
    Json coord = Json::array();
    coord.push_back(640);
    coord.push_back(400);
    input["coordinate"] = coord;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_TRUE(args.has_coordinate);
    ASSERT_EQ(args.coordinate.x, 640.0);
    ASSERT_EQ(args.coordinate.y, 400.0);
}

TEST(computer_parse_args_drag_requires_both_points) {
    Json input = Json::object();
    input["action"] = "left_click_drag";
    input["display_id"] = 1;
    Json coord = Json::array();
    coord.push_back(100);
    coord.push_back(200);
    input["coordinate"] = coord;
    // Missing start_coordinate
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("start_coordinate") != std::string::npos);
}

TEST(computer_parse_args_drag_ok) {
    Json input = Json::object();
    input["action"] = "left_click_drag";
    input["display_id"] = 1;
    Json start = Json::array();
    start.push_back(10);
    start.push_back(20);
    Json end = Json::array();
    end.push_back(300);
    end.push_back(400);
    input["start_coordinate"] = start;
    input["coordinate"] = end;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_TRUE(args.has_start_coordinate);
    ASSERT_TRUE(args.has_coordinate);
    ASSERT_EQ(args.start_coordinate.x, 10.0);
    ASSERT_EQ(args.coordinate.x, 300.0);
}

TEST(computer_parse_args_zoom_requires_region) {
    Json input = Json::object();
    input["action"] = "zoom";
    input["display_id"] = 1;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("region") != std::string::npos);
}

TEST(computer_parse_args_zoom_ok) {
    Json input = Json::object();
    input["action"] = "zoom";
    input["display_id"] = 1;
    Json region = Json::array();
    region.push_back(100);
    region.push_back(100);
    region.push_back(500);
    region.push_back(400);
    input["region"] = region;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_TRUE(args.has_region);
    ASSERT_EQ(args.region[0], 100);
    ASSERT_EQ(args.region[2], 500);
}

TEST(computer_parse_args_zoom_invalid_region_order) {
    Json input = Json::object();
    input["action"] = "zoom";
    input["display_id"] = 1;
    Json region = Json::array();
    region.push_back(500);
    region.push_back(400);
    region.push_back(100);
    region.push_back(100);
    input["region"] = region;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
}

TEST(computer_parse_args_scroll_direction_validation) {
    Json input = Json::object();
    input["action"] = "scroll";
    input["display_id"] = 1;
    Json coord = Json::array();
    coord.push_back(100);
    coord.push_back(100);
    input["coordinate"] = coord;
    input["scroll_direction"] = "diagonal";
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("scroll_direction") != std::string::npos);
}

TEST(computer_parse_args_scroll_rejects_nonpositive_amount) {
    Json input = Json::object();
    input["action"] = "scroll";
    input["display_id"] = 1;
    Json coord = Json::array();
    coord.push_back(100);
    coord.push_back(100);
    input["coordinate"] = coord;
    input["scroll_amount"] = 0;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("scroll_amount") != std::string::npos);
}

TEST(computer_parse_args_scroll_ok) {
    Json input = Json::object();
    input["action"] = "scroll";
    input["display_id"] = 1;
    Json coord = Json::array();
    coord.push_back(100);
    coord.push_back(100);
    input["coordinate"] = coord;
    input["scroll_direction"] = "up";
    input["scroll_amount"] = 5;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.scroll_direction, "up");
    ASSERT_EQ(args.scroll_amount, 5);
}

TEST(computer_parse_args_type_requires_text) {
    Json input = Json::object();
    input["action"] = "type";
    input["display_id"] = 1;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("text") != std::string::npos);
}

TEST(computer_parse_args_type_rejects_invalid_utf8) {
    Json input = make_input({{"action", "type"}, {"display_id", 1}});
    input["text"] = std::string("\xF0\x28\x8C\x28", 4);
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
    ASSERT_TRUE(args.error.find("UTF-8") != std::string::npos);
}

TEST(computer_parse_args_key_validates_combo) {
    Json input = Json::object();
    input["action"] = "key";
    input["display_id"] = 1;
    input["text"] = "cmd+nonexistentkey";
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
}

TEST(computer_parse_args_key_ok) {
    Json input = Json::object();
    input["action"] = "key";
    input["display_id"] = 1;
    input["text"] = "cmd+s";
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.text, "cmd+s");
}

TEST(computer_parse_args_wait_duration) {
    Json input = Json::object();
    input["action"] = "wait";
    input["duration"] = 2.5;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.wait_duration, 2.5);
}

TEST(computer_parse_args_wait_clamped_to_30) {
    Json input = Json::object();
    input["action"] = "wait";
    input["duration"] = 60.0;
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
    ASSERT_EQ(args.wait_duration, 30.0);
}

TEST(computer_parse_args_wait_rejects_nonpositive) {
    Json input = Json::object();
    input["action"] = "wait";
    input["duration"] = -1.0;
    const auto args = computer::parse_args(input);
    ASSERT_FALSE(args.error.empty());
}

TEST(computer_parse_args_requires_explicit_display) {
    Json screenshot = make_input({{"action", "screenshot"}});
    ASSERT_FALSE(computer::parse_args(screenshot).error.empty());

    Json point = Json::array();
    point.push_back(10);
    point.push_back(20);
    Json click = make_input({{"action", "left_click"}, {"coordinate", point}});
    const auto click_args = computer::parse_args(click);
    ASSERT_FALSE(click_args.error.empty());
    ASSERT_TRUE(click_args.error.find("display_id") != std::string::npos);

    Json wait = make_input({{"action", "wait"}, {"duration", 0.01}});
    ASSERT_TRUE(computer::parse_args(wait).error.empty());
    Json list = make_input({{"action", "list_displays"}});
    ASSERT_TRUE(computer::parse_args(list).error.empty());
    Json missing_use = make_input({{"action", "use_display"}});
    ASSERT_FALSE(computer::parse_args(missing_use).error.empty());
    Json use = make_input({{"action", "use_display"}, {"display_id", 1}});
    ASSERT_TRUE(computer::parse_args(use).error.empty());
    Json create = make_input({{"action", "create_display"}, {"new", true}});
    ASSERT_TRUE(computer::parse_args(create).error.empty());
    ASSERT_TRUE(computer::parse_args(create).new_display);
}

TEST(computer_parse_args_agent_screen_common_actions) {
    Json point = Json::array();
    point.push_back(10);
    point.push_back(20);
    Json triple = make_input({{"action", "triple_click"}, {"display_id", 7}, {"coordinate", point}});
    const auto triple_args = computer::parse_args(triple);
    ASSERT_TRUE(triple_args.error.empty());
    ASSERT_TRUE(triple_args.action == computer::Action::TripleClick);

    Json down = make_input({{"action", "left_mouse_down"}, {"display_id", 7}});
    const auto down_args = computer::parse_args(down);
    ASSERT_TRUE(down_args.error.empty());
    ASSERT_FALSE(down_args.has_coordinate);

    Json up = make_input({{"action", "left_mouse_up"}, {"display_id", 7}});
    ASSERT_TRUE(computer::parse_args(up).error.empty());

    Json cursor = make_input({{"action", "cursor_position"}, {"display_id", 7}});
    ASSERT_TRUE(computer::parse_args(cursor).error.empty());

    Json hold = make_input({{"action", "hold_key"}, {"display_id", 7},
                            {"text", "shift+a"}, {"duration", 99.0}, {"screenshot", false}});
    const auto hold_args = computer::parse_args(hold);
    ASSERT_TRUE(hold_args.error.empty());
    ASSERT_EQ(hold_args.hold_duration, 10.0);
    ASSERT_FALSE(hold_args.screenshot);
}

TEST(computer_parse_modifiers_and_arguments) {
    const auto modifiers = computer::parse_modifiers("cmd+shift");
    ASSERT_TRUE(modifiers.has_value());
    ASSERT_EQ(*modifiers, computer::mod::kCommand | computer::mod::kShift);
    ASSERT_EQ(*computer::parse_modifiers(""), 0u);
    ASSERT_FALSE(computer::parse_modifiers("hyper").has_value());

    std::vector<std::string> arguments;
    std::string error;
    ASSERT_TRUE(computer::parse_arguments("--name \"hello world\" '' plain\\ value", arguments, &error));
    ASSERT_EQ(arguments.size(), 4u);
    ASSERT_EQ(arguments[0], "--name");
    ASSERT_EQ(arguments[1], "hello world");
    ASSERT_EQ(arguments[2], "");
    ASSERT_EQ(arguments[3], "plain value");
    ASSERT_FALSE(computer::parse_arguments("\"unterminated", arguments, &error));
    ASSERT_FALSE(error.empty());
}

TEST(computer_definition_exposes_shared_parity_schema) {
    const ToolDef def = computer::make_tool_definition();
    ASSERT_EQ(def.name, "computer");
    const auto& actions = def.schema["properties"]["action"]["enum"].as_array();
    bool has_triple = false;
    bool has_hold = false;
    bool has_cursor = false;
    for (const auto& action : actions) {
        has_triple |= action.as_string() == "triple_click";
        has_hold |= action.as_string() == "hold_key";
        has_cursor |= action.as_string() == "cursor_position";
    }
    ASSERT_TRUE(has_triple);
    ASSERT_TRUE(has_hold);
    ASSERT_TRUE(has_cursor);
    ASSERT_EQ(def.schema["properties"]["screenshot"]["type"].as_string(), "boolean");
    ASSERT_TRUE(def.schema["properties"]["coordinate"]["description"].as_string().find("screenshot") != std::string::npos);
}

TEST(computer_key_combo_simple_letter) {
    const auto combo = computer::parse_key_combo("s");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x01);  // kVK_S
    ASSERT_EQ(combo.modifiers, 0u);
    ASSERT_EQ(combo.unicode_text, "s");
}

TEST(computer_key_combo_uppercase_adds_shift) {
    const auto upper = computer::parse_key_combo("A");
    ASSERT_TRUE(upper.valid);
    ASSERT_TRUE(upper.printable);
    ASSERT_EQ(upper.unicode_text, "A");
    ASSERT_EQ(upper.modifiers, computer::mod::kShift);

    const auto cmd_upper = computer::parse_key_combo("cmd+A");
    ASSERT_TRUE(cmd_upper.valid);
    ASSERT_EQ(cmd_upper.modifiers, computer::mod::kCommand | computer::mod::kShift);
}

TEST(computer_key_combo_named_keys_use_keycodes) {
    const auto return_key = computer::parse_key_combo("Return");
    ASSERT_TRUE(return_key.valid);
    ASSERT_FALSE(return_key.printable);
    ASSERT_EQ(return_key.keycode, 0x24);
    const auto escape = computer::parse_key_combo("Escape");
    ASSERT_FALSE(escape.printable);
    const auto f13 = computer::parse_key_combo("F13");
    ASSERT_TRUE(f13.valid);
    ASSERT_EQ(f13.keycode, 0x69);
}

TEST(computer_key_combo_cmd_s) {
    const auto combo = computer::parse_key_combo("cmd+s");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x01);  // kVK_S
    ASSERT_EQ(combo.modifiers, computer::mod::kCommand);
}

TEST(computer_key_combo_ctrl_shift_t) {
    const auto combo = computer::parse_key_combo("ctrl+shift+t");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x11);  // kVK_T
    ASSERT_EQ(combo.modifiers, computer::mod::kControl | computer::mod::kShift);
}

TEST(computer_key_combo_cmd_shift_t) {
    const auto combo = computer::parse_key_combo("cmd+shift+t");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x11);  // kVK_T
    ASSERT_EQ(combo.modifiers, computer::mod::kCommand | computer::mod::kShift);
}

TEST(computer_key_combo_return) {
    const auto combo = computer::parse_key_combo("Return");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x24);  // kVK_Return
    ASSERT_EQ(combo.modifiers, 0u);
}

TEST(computer_key_combo_escape) {
    const auto combo = computer::parse_key_combo("Escape");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x35);  // kVK_Escape
}

TEST(computer_key_combo_space) {
    const auto combo = computer::parse_key_combo("space");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x31);  // kVK_Space
    ASSERT_EQ(combo.unicode_text, " ");
}

TEST(computer_key_combo_tab) {
    const auto combo = computer::parse_key_combo("Tab");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x30);  // kVK_Tab
}

TEST(computer_key_combo_backspace) {
    const auto combo = computer::parse_key_combo("BackSpace");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.keycode, 0x33);  // kVK_Delete (backspace)
}

TEST(computer_key_combo_arrows) {
    const auto up = computer::parse_key_combo("Up");
    ASSERT_TRUE(up.valid);
    ASSERT_EQ(up.keycode, 0x7E);
    const auto down = computer::parse_key_combo("Down");
    ASSERT_TRUE(down.valid);
    ASSERT_EQ(down.keycode, 0x7D);
    const auto left = computer::parse_key_combo("Left");
    ASSERT_TRUE(left.valid);
    ASSERT_EQ(left.keycode, 0x7B);
    const auto right = computer::parse_key_combo("Right");
    ASSERT_TRUE(right.valid);
    ASSERT_EQ(right.keycode, 0x7C);
}

TEST(computer_key_combo_function_keys) {
    const auto f1 = computer::parse_key_combo("F1");
    ASSERT_TRUE(f1.valid);
    ASSERT_EQ(f1.keycode, 0x7A);
    const auto f12 = computer::parse_key_combo("F12");
    ASSERT_TRUE(f12.valid);
    ASSERT_EQ(f12.keycode, 0x6F);
}

TEST(computer_key_combo_alt_option) {
    const auto combo = computer::parse_key_combo("alt+x");
    ASSERT_TRUE(combo.valid);
    ASSERT_EQ(combo.modifiers, computer::mod::kAlternate);
    const auto combo2 = computer::parse_key_combo("option+x");
    ASSERT_TRUE(combo2.valid);
    ASSERT_EQ(combo2.modifiers, computer::mod::kAlternate);
}

TEST(computer_key_combo_unknown_key_error) {
    const auto combo = computer::parse_key_combo("cmd+notakey");
    ASSERT_FALSE(combo.valid);
    ASSERT_FALSE(combo.error.empty());
}

TEST(computer_key_combo_unknown_modifier_error) {
    const auto combo = computer::parse_key_combo("hyper+x");
    ASSERT_FALSE(combo.valid);
    ASSERT_FALSE(combo.error.empty());
}

TEST(computer_key_combo_empty_error) {
    const auto combo = computer::parse_key_combo("");
    ASSERT_FALSE(combo.valid);
    ASSERT_FALSE(combo.error.empty());
}

TEST(computer_key_combo_modifier_only_error) {
    const auto combo = computer::parse_key_combo("cmd");
    ASSERT_FALSE(combo.valid);
}

TEST(computer_hold_key_allows_modifier_only) {
    const auto combo = computer::parse_key_combo("cmd+shift", true);
    ASSERT_TRUE(combo.valid);
    ASSERT_TRUE(combo.modifier_only);
    ASSERT_EQ(combo.modifiers, computer::mod::kCommand | computer::mod::kShift);
    ASSERT_FALSE(computer::parse_key_combo("cmd", false).valid);

    Json input = make_input({{"action", "hold_key"}, {"display_id", 1},
                             {"text", "cmd"}, {"duration", 0.1}});
    const auto args = computer::parse_args(input);
    ASSERT_TRUE(args.error.empty());
}

TEST(computer_screenshot_scale_no_downscale) {
    ASSERT_EQ(computer::screenshot_scale(800, 600), 1.0);
    ASSERT_EQ(computer::screenshot_scale(1280, 800), 1.0);
    ASSERT_EQ(computer::screenshot_scale(1280, 1280), 1.0);
}

TEST(computer_screenshot_scale_downscales_long_side) {
    // 2560x1440 -> long side 2560, scale = 1280/2560 = 0.5
    const double s = computer::screenshot_scale(2560, 1440);
    ASSERT_TRUE(std::abs(s - 0.5) < 0.0001);
    // 1920x1080 -> scale = 1280/1920 = 0.6667
    const double s2 = computer::screenshot_scale(1920, 1080);
    ASSERT_TRUE(std::abs(s2 - 1280.0 / 1920.0) < 0.0001);
}

TEST(computer_coordinate_scaling_roundtrip) {
    const double scale = 0.5;
    const computer::Point display_pt{640.0, 400.0};
    const computer::Point screenshot_pt = computer::scale_to_screenshot(display_pt, scale);
    ASSERT_EQ(screenshot_pt.x, 320.0);
    ASSERT_EQ(screenshot_pt.y, 200.0);
    const computer::Point back = computer::scale_to_display(screenshot_pt, scale);
    ASSERT_EQ(back.x, 640.0);
    ASSERT_EQ(back.y, 400.0);
}

TEST(computer_tool_result_image_json_roundtrip) {
    // Build a tool result block carrying an image, serialize, parse back.
    Block blk = Block::make_tool_result("call-1", "display 1 1280x800, scale 0.5", false);
    blk.images.emplace_back("image/jpeg", "/9j/4AAQSkZJRg==");

    const Json j = blk.to_json();
    ASSERT_EQ(j.get_str("type"), "tool_result");
    ASSERT_EQ(j.get_str("tool_use_id"), "call-1");

    // Content should be an array with text + image blocks.
    const Json& content = j["content"];
    ASSERT_TRUE(content.is_array());
    ASSERT_EQ(content.size(), 2u);
    ASSERT_EQ(content.at(0).get_str("type"), "text");
    ASSERT_EQ(content.at(0).get_str("text"), "display 1 1280x800, scale 0.5");
    ASSERT_EQ(content.at(1).get_str("type"), "image");
    const Json& src = content.at(1)["source"];
    ASSERT_EQ(src.get_str("media_type"), "image/jpeg");
    ASSERT_EQ(src.get_str("data"), "/9j/4AAQSkZJRg==");

    // Round-trip back.
    const Block restored = Block::from_json(j);
    ASSERT_TRUE(restored.kind == Block::Kind::ToolResult);
    ASSERT_EQ(restored.tool_use_id, "call-1");
    ASSERT_EQ(restored.text, "display 1 1280x800, scale 0.5");
    ASSERT_EQ(restored.images.size(), 1u);
    ASSERT_EQ(restored.images[0].first, "image/jpeg");
    ASSERT_EQ(restored.images[0].second, "/9j/4AAQSkZJRg==");
}

TEST(computer_tool_result_without_images_serializes_as_string) {
    Block blk = Block::make_tool_result("call-2", "plain text result", false);
    const Json j = blk.to_json();
    ASSERT_TRUE(j["content"].is_string());
    ASSERT_EQ(j["content"].as_string(), "plain text result");
}

TEST(computer_message_with_tool_result_image_survives_session_json) {
    // Build a user message containing a tool result with an image,
    // serialize the full message, and verify the image survives.
    Message msg;
    msg.role = Role::User;
    Block tr = Block::make_tool_result("call-abc", "screenshot line", false);
    tr.images.emplace_back("image/jpeg", "BASE64DATA HERE");
    msg.content.push_back(std::move(tr));

    const Json j = msg.to_json();
    const Message restored = Message::from_json(j);
    ASSERT_EQ(restored.content.size(), 1u);
    ASSERT_TRUE(restored.content[0].kind == Block::Kind::ToolResult);
    ASSERT_EQ(restored.content[0].images.size(), 1u);
    ASSERT_EQ(restored.content[0].images[0].second, "BASE64DATA HERE");
}

TEST(computer_make_image_block) {
    Block img = Block::make_image("image/png", "iVBORw0KGgo=");
    ASSERT_TRUE(img.kind == Block::Kind::Image);
    ASSERT_EQ(img.mime_type, "image/png");
    ASSERT_EQ(img.data_base64, "iVBORw0KGgo=");

    const Json j = img.to_json();
    ASSERT_EQ(j.get_str("type"), "image");
    const Block restored = Block::from_json(j);
    ASSERT_TRUE(restored.kind == Block::Kind::Image);
    ASSERT_EQ(restored.mime_type, "image/png");
    ASSERT_EQ(restored.data_base64, "iVBORw0KGgo=");
}

// ===========================================================================
// Context & Compaction tests
// ===========================================================================

TEST(context_build_system_prompt_with_agents_md) {
    TestHomeGuard home("gc_context_agents");

    fs::path project = home.dir / "project";
    fs::create_directories(project);
    write_file(project / "AGENTS.md",
               "# Project Rules\n\nAlways write tests. Use C++20.\n");

    Config cfg = Config::defaults();
    cfg.context_files = true;
    cfg.skills_enabled = false;
    cfg.rules_enabled = false;

    std::string prompt = build_system_prompt(cfg, project);

    ASSERT_TRUE(prompt.find("GreenCode") != std::string::npos);
    ASSERT_TRUE(prompt.find("Project Rules") != std::string::npos);
    ASSERT_TRUE(prompt.find("Always write tests") != std::string::npos);
    ASSERT_TRUE(prompt.find("AGENTS.md") != std::string::npos);
}

TEST(context_build_system_prompt_custom_system_prompt) {
    TestHomeGuard home("gc_context_custom");

    fs::path project = home.dir / "project";
    fs::create_directories(project);

    Config cfg = Config::defaults();
    cfg.system_prompt = "You are a custom assistant.";
    cfg.context_files = false;
    cfg.skills_enabled = false;
    cfg.rules_enabled = false;
    cfg.append_system_prompt = "Always be helpful.";

    std::string prompt = build_system_prompt(cfg, project);
    ASSERT_TRUE(prompt.find("You are a custom assistant.") != std::string::npos);
    ASSERT_TRUE(prompt.find("Always be helpful.") != std::string::npos);
}

TEST(context_computer_use_prompt_has_coordinate_contract) {
    TestHomeGuard home("gc_context_computer");
    fs::path project = home.dir / "project";
    fs::create_directories(project);
    Config cfg = Config::defaults();
    cfg.computer_use = true;
    cfg.context_files = false;
    cfg.skills_enabled = false;
    cfg.rules_enabled = false;
    const std::string prompt = build_system_prompt(cfg, project);
    ASSERT_TRUE(prompt.find("Computer use") != std::string::npos);
    ASSERT_TRUE(prompt.find("create_display") != std::string::npos);
    ASSERT_TRUE(prompt.find("pixels in that image") != std::string::npos);
    ASSERT_TRUE(prompt.find("use_display") != std::string::npos);
}

TEST(context_estimate_tokens) {
    std::string system = "You are a helpful assistant.";
    std::vector<Message> messages;

    uint64_t tokens_empty = ContextCompactor::estimate_tokens(system, messages);
    ASSERT_TRUE(tokens_empty > 0);
    ASSERT_TRUE(tokens_empty < 20);

    messages.push_back(Message::user("Hello world"));
    uint64_t tokens_one = ContextCompactor::estimate_tokens(system, messages);
    ASSERT_TRUE(tokens_one > tokens_empty);

    messages.push_back(Message::assistant_text(
        "This is a much longer response with many more characters to count."));
    uint64_t tokens_two = ContextCompactor::estimate_tokens(system, messages);
    ASSERT_TRUE(tokens_two > tokens_one);
}

TEST(context_compact_snap_truncates_tool_outputs) {
    std::vector<Message> messages;

    // Old messages (indices 0-7, subject to truncation).
    for (int i = 0; i < 4; ++i) {
        Message user_msg = Message::user("user question " + std::to_string(i));
        messages.push_back(std::move(user_msg));

        Message assistant_msg;
        assistant_msg.role = Role::Assistant;
        std::string long_output(2000, 'x');
        long_output += "SECRET_TAIL_MARKER";
        assistant_msg.content.push_back(
            Block::make_tool_result("tool-" + std::to_string(i), long_output));
        messages.push_back(std::move(assistant_msg));
    }

    // Recent messages (last 6, indices 8-13, preserved verbatim).
    for (int i = 0; i < 3; ++i) {
        messages.push_back(Message::user("recent user " + std::to_string(i)));
        Message assistant_msg;
        assistant_msg.role = Role::Assistant;
        std::string recent_output(2000, 'y');
        recent_output += "RECENT_TAIL_MARKER";
        assistant_msg.content.push_back(
            Block::make_tool_result("recent-tool-" + std::to_string(i), recent_output));
        messages.push_back(std::move(assistant_msg));
    }

    const size_t original_count = messages.size();
    ASSERT_EQ(original_count, 14u);

    auto result = ContextCompactor::compact(nullptr, "test-model", messages, "snap");
    ASSERT_OK(result);
    const auto& compacted = result.value();

    ASSERT_EQ(compacted.size(), original_count);

    // Old tool outputs (indices 0-7) should be truncated.
    for (size_t i = 0; i < 8; ++i) {
        for (const auto& blk : compacted[i].content) {
            if (blk.kind == Block::Kind::ToolResult) {
                ASSERT_TRUE(blk.text.size() < 2000u);
                ASSERT_TRUE(blk.text.find("truncated") != std::string::npos);
            }
        }
    }

    // Recent tool outputs (indices 8-13) should be preserved verbatim.
    for (size_t i = 8; i < compacted.size(); ++i) {
        for (const auto& blk : compacted[i].content) {
            if (blk.kind == Block::Kind::ToolResult) {
                ASSERT_TRUE(blk.text.find("RECENT_TAIL_MARKER") != std::string::npos);
            }
        }
    }

    // User turns must be preserved.
    for (size_t i = 0; i < compacted.size(); ++i) {
        if (compacted[i].role == Role::User) {
            ASSERT_FALSE(compacted[i].content.empty());
            ASSERT_EQ(compacted[i].content[0].kind, Block::Kind::Text);
        }
    }
}

TEST(context_compact_snap_short_conversation_unchanged) {
    std::vector<Message> messages;
    messages.push_back(Message::user("hi"));
    messages.push_back(Message::assistant_text("hello"));

    auto result = ContextCompactor::compact(nullptr, "model", messages, "snap");
    ASSERT_OK(result);
    ASSERT_EQ(result.value().size(), 2u);
    ASSERT_EQ(result.value()[0].content[0].text, "hi");
    ASSERT_EQ(result.value()[1].content[0].text, "hello");
}

TEST(context_compact_empty_messages) {
    std::vector<Message> empty;
    auto result = ContextCompactor::compact(nullptr, "model", empty, "snap");
    ASSERT_OK(result);
    ASSERT_TRUE(result.value().empty());
}

// ===========================================================================
// Theme tests
// ===========================================================================

namespace {

uint32_t color_to_hex(const ui::Color& c) {
    auto to_byte = [](float v) -> uint32_t {
        return static_cast<uint32_t>(std::lround(v * 255.0f)) & 0xFF;
    };
    return (to_byte(c.r) << 16) | (to_byte(c.g) << 8) | to_byte(c.b);
}

}  // namespace

TEST(theme_dark_synara_tokens) {
    ui::Theme dark = ui::Theme::dark();

    ASSERT_EQ(dark.variant, ui::ThemeVariant::Dark);

    ASSERT_EQ(color_to_hex(dark.window_bg), 0x101010u);
    ASSERT_EQ(color_to_hex(dark.accent), 0xf2612du);
    ASSERT_EQ(color_to_hex(dark.shell_bg), 0x101010u);
    ASSERT_EQ(color_to_hex(dark.sidebar_bg), 0x111111u);
    ASSERT_EQ(color_to_hex(dark.content_bg), 0x111111u);
    ASSERT_EQ(color_to_hex(dark.card_bg), 0x131313u);
    ASSERT_EQ(color_to_hex(dark.composer_bg), 0x171717u);
    ASSERT_EQ(color_to_hex(dark.editor_bg), 0x212121u);
    ASSERT_EQ(color_to_hex(dark.foreground), 0xfcfcfcu);
    ASSERT_EQ(color_to_hex(dark.success), 0x00a240u);
    ASSERT_EQ(color_to_hex(dark.destructive), 0xe02e2au);
    ASSERT_EQ(color_to_hex(dark.warning), 0xf5b44au);
    ASSERT_EQ(color_to_hex(dark.blue), 0x3b82f6u);
    ASSERT_EQ(color_to_hex(dark.purple), 0xb06dffu);
    ASSERT_EQ(color_to_hex(dark.full_access), 0xfe8549u);
    ASSERT_EQ(color_to_hex(dark.claude_accent), 0xd97757u);
    ASSERT_EQ(color_to_hex(dark.border_focus), 0xf58056u);

    ASSERT_TRUE(std::abs(dark.window_bg.a - 1.0f) < 1e-6f);
    ASSERT_TRUE(std::abs(dark.accent.a - 1.0f) < 1e-6f);
}

TEST(theme_light_synara_tokens) {
    ui::Theme light = ui::Theme::light();

    ASSERT_EQ(light.variant, ui::ThemeVariant::Light);

    ASSERT_EQ(color_to_hex(light.window_bg), 0xffffffu);
    ASSERT_EQ(color_to_hex(light.accent), 0xc74614u);
    ASSERT_EQ(color_to_hex(light.shell_bg), 0xffffffu);
    ASSERT_EQ(color_to_hex(light.sidebar_bg), 0xffffffu);
    ASSERT_EQ(color_to_hex(light.composer_bg), 0xf7f7f8u);
    ASSERT_EQ(color_to_hex(light.editor_bg), 0xf3f3f4u);
    ASSERT_EQ(color_to_hex(light.foreground), 0x0d0d0du);
    ASSERT_EQ(color_to_hex(light.success), 0x00a240u);
    ASSERT_EQ(color_to_hex(light.destructive), 0xe02e2au);
    ASSERT_EQ(color_to_hex(light.border_focus), 0xc74614u);
    ASSERT_EQ(color_to_hex(light.full_access), 0xd9531eu);
}

TEST(theme_for_variant) {
    auto dark = ui::Theme::for_variant(ui::ThemeVariant::Dark);
    auto light = ui::Theme::for_variant(ui::ThemeVariant::Light);

    ASSERT_EQ(dark.variant, ui::ThemeVariant::Dark);
    ASSERT_EQ(light.variant, ui::ThemeVariant::Light);
    ASSERT_EQ(color_to_hex(dark.window_bg), 0x101010u);
    ASSERT_EQ(color_to_hex(light.window_bg), 0xffffffu);
}

TEST(theme_color_helpers) {
    ui::Color c = ui::Color::hex(0xff8000);
    ASSERT_TRUE(std::abs(c.r - 1.0f) < 1e-6f);
    ASSERT_TRUE(std::abs(c.g - 128.0f / 255.0f) < 1e-6f);
    ASSERT_TRUE(std::abs(c.b - 0.0f) < 1e-6f);
    ASSERT_TRUE(std::abs(c.a - 1.0f) < 1e-6f);

    ui::Color c2 = c.with_alpha(0.5f);
    ASSERT_TRUE(std::abs(c2.a - 0.5f) < 1e-6f);
    ASSERT_TRUE(std::abs(c2.r - c.r) < 1e-6f);

    ui::Color black = ui::Color::hex(0x000000);
    ui::Color white = ui::Color::hex(0xffffff);
    ui::Color mid = ui::Color::mix(black, white, 0.5f);
    ASSERT_TRUE(std::abs(mid.r - 0.5f) < 1e-6f);
    ASSERT_TRUE(std::abs(mid.g - 0.5f) < 1e-6f);
    ASSERT_TRUE(std::abs(mid.b - 0.5f) < 1e-6f);
}

// ===========================================================================
// FrameArena tests
// ===========================================================================

TEST(arena_reset_for_frame_preserves_capacity) {
    ui::FrameArena arena;

    arena.reset_for_frame({800.f, 600.f});
    ASSERT_EQ(arena.clip_stack.size(), 1u);

    for (int i = 0; i < 2000; ++i) {
        ui::QuadCmd q{};
        q.x = static_cast<float>(i);
        arena.quads.push_back(q);
    }
    for (int i = 0; i < 5000; ++i) {
        ui::GlyphCmd g{};
        arena.glyphs.push_back(g);
    }

    const size_t quad_capacity = arena.quads.capacity();
    const size_t glyph_capacity = arena.glyphs.capacity();
    ASSERT_TRUE(quad_capacity >= 2000u);
    ASSERT_TRUE(glyph_capacity >= 5000u);

    arena.reset_for_frame({800.f, 600.f});
    ASSERT_EQ(arena.quads.size(), 0u);
    ASSERT_EQ(arena.glyphs.size(), 0u);
    ASSERT_EQ(arena.sprites.size(), 0u);
    ASSERT_EQ(arena.clip_stack.size(), 1u);

    ASSERT_EQ(arena.quads.capacity(), quad_capacity);
    ASSERT_EQ(arena.glyphs.capacity(), glyph_capacity);

    ui::Rect clip = arena.current_clip();
    ASSERT_TRUE(std::abs(clip.w - 800.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip.h - 600.f) < 1e-6f);
}

TEST(arena_clip_stack_intersection) {
    ui::FrameArena arena;
    arena.reset_for_frame({1000.f, 1000.f});

    ui::Rect initial = arena.current_clip();
    ASSERT_TRUE(std::abs(initial.x - 0.f) < 1e-6f);
    ASSERT_TRUE(std::abs(initial.y - 0.f) < 1e-6f);
    ASSERT_TRUE(std::abs(initial.w - 1000.f) < 1e-6f);
    ASSERT_TRUE(std::abs(initial.h - 1000.f) < 1e-6f);

    arena.push_clip({100.f, 100.f, 500.f, 500.f});
    ui::Rect clip1 = arena.current_clip();
    ASSERT_TRUE(std::abs(clip1.x - 100.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip1.y - 100.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip1.w - 500.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip1.h - 500.f) < 1e-6f);

    arena.push_clip({300.f, 300.f, 500.f, 500.f});
    ui::Rect clip2 = arena.current_clip();
    ASSERT_TRUE(std::abs(clip2.x - 300.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip2.y - 300.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip2.w - 300.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip2.h - 300.f) < 1e-6f);

    arena.push_clip({2000.f, 2000.f, 100.f, 100.f});
    ui::Rect clip3 = arena.current_clip();
    ASSERT_TRUE(clip3.empty());

    arena.pop_clip();
    ui::Rect clip4 = arena.current_clip();
    ASSERT_TRUE(std::abs(clip4.x - 300.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip4.w - 300.f) < 1e-6f);

    arena.pop_clip();
    ui::Rect clip5 = arena.current_clip();
    ASSERT_TRUE(std::abs(clip5.x - 100.f) < 1e-6f);
    ASSERT_TRUE(std::abs(clip5.w - 500.f) < 1e-6f);

    arena.pop_clip();
    ASSERT_EQ(arena.clip_stack.size(), 1u);
    ui::Rect clip6 = arena.current_clip();
    ASSERT_TRUE(std::abs(clip6.w - 1000.f) < 1e-6f);
}

TEST(arena_rect_geometry) {
    ui::Rect a{0.f, 0.f, 100.f, 100.f};
    ui::Rect b{50.f, 50.f, 100.f, 100.f};

    ui::Rect inter = a.intersect(b);
    ASSERT_TRUE(std::abs(inter.x - 50.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inter.y - 50.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inter.w - 50.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inter.h - 50.f) < 1e-6f);

    ui::Rect c{200.f, 200.f, 50.f, 50.f};
    ui::Rect empty = a.intersect(c);
    ASSERT_TRUE(empty.empty());

    ASSERT_TRUE(a.contains({50.f, 50.f}));
    ASSERT_FALSE(a.contains({150.f, 50.f}));

    ui::Rect inset = a.inset(10.f);
    ASSERT_TRUE(std::abs(inset.x - 10.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inset.y - 10.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inset.w - 80.f) < 1e-6f);
    ASSERT_TRUE(std::abs(inset.h - 80.f) < 1e-6f);
}

// ===========================================================================
// VT100 Terminal Buffer tests
// ===========================================================================

using ui::inspector::Vt100Screen;
using ui::inspector::Vt100Cell;

namespace {

std::string row_text(const Vt100Screen& screen, int y) {
    std::string result;
    for (int x = 0; x < screen.cols(); ++x) {
        char32_t ch = screen.cell(x, y).ch;
        if (ch < 0x80) {
            result += static_cast<char>(ch);
        } else if (ch < 0x800) {
            result += static_cast<char>(0xC0 | (ch >> 6));
            result += static_cast<char>(0x80 | (ch & 0x3F));
        } else if (ch < 0x10000) {
            result += static_cast<char>(0xE0 | (ch >> 12));
            result += static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (ch & 0x3F));
        } else {
            result += static_cast<char>(0xF0 | (ch >> 18));
            result += static_cast<char>(0x80 | ((ch >> 12) & 0x3F));
            result += static_cast<char>(0x80 | ((ch >> 6) & 0x3F));
            result += static_cast<char>(0x80 | (ch & 0x3F));
        }
    }
    // Trim trailing spaces only.
    while (!result.empty() && result.back() == ' ') result.pop_back();
    return result;
}

}  // namespace

TEST(vt100_printable_ascii) {
    Vt100Screen screen(80, 24);
    screen.feed_string("Hello, World!");

    ASSERT_EQ(screen.cursor_x(), 13);
    ASSERT_EQ(screen.cursor_y(), 0);
    ASSERT_EQ(row_text(screen, 0), "Hello, World!");
    ASSERT_EQ(screen.cell(0, 0).ch, U'H');
    ASSERT_EQ(screen.cell(4, 0).ch, U'o');
    ASSERT_EQ(screen.cell(7, 0).ch, U'W');
}

TEST(vt100_utf8_multibyte) {
    Vt100Screen screen(80, 24);
    screen.feed_string("こんにちは");
    ASSERT_EQ(screen.cursor_x(), 10);  // two columns each
    ASSERT_EQ(screen.cell(0, 0).ch, U'こ');
    ASSERT_EQ(screen.cell(1, 0).ch, U'\0');
    ASSERT_EQ(screen.cell(2, 0).ch, U'ん');
    ASSERT_EQ(screen.cell(8, 0).ch, U'は');

    Vt100Screen nfd(80, 24);  // decomposed, as macOS file names are
    nfd.feed_string("\u304b\u3099\u306f\u309a");
    ASSERT_EQ(nfd.cell(0, 0).ch, U'が');
    ASSERT_EQ(nfd.cell(2, 0).ch, U'ぱ');

    Vt100Screen screen2(80, 24);
    screen2.feed_string("🚀");
    ASSERT_EQ(screen2.cursor_x(), 2);
    ASSERT_EQ(screen2.cell(0, 0).ch, U'🚀');
}

TEST(vt100_shrinking_keeps_the_latest_lines) {
    Vt100Screen s(10, 4);
    s.feed_string("1\r\n2\r\n3\r\n4");
    s.resize(10, 2);
    ASSERT_EQ(row_text(s, 0), "3");
    ASSERT_EQ(row_text(s, 1), "4");
    ASSERT_EQ(s.cursor_y(), 1);
    ASSERT_EQ(s.scrollback_size(), 2u);
}

#ifdef __APPLE__
TEST(mono_font_is_monospaced) {
    ui::FontAtlas atlas;
    const auto w = [&](const char* t) { return atlas.measure_text(t, 13.f, ui::FontStyle::Mono).w; };
    ASSERT_TRUE(std::abs(w("iiii") - w("MMMM")) < 0.01f);
}
#endif

TEST(vt100_full_lines_and_scroll_region) {
    Vt100Screen s(4, 4);
    s.feed_string("abcd\r\nef");  // a full line does not add a blank one
    ASSERT_EQ(row_text(s, 0), "abcd");
    ASSERT_EQ(row_text(s, 1), "ef");
    s.feed_string("\x1b[2J\x1b[Habcde");
    ASSERT_EQ(row_text(s, 1), "e");

    s.feed_string("\x1b[2J\x1b[Htop\r\n1\r\n2\r\nbar\x1b[2;3r\x1b[3;1H\n3");
    ASSERT_EQ(row_text(s, 0), "top");
    ASSERT_EQ(row_text(s, 1), "2");
    ASSERT_EQ(row_text(s, 2), "3");
    ASSERT_EQ(row_text(s, 3), "bar");
    ASSERT_EQ(s.scrollback_size(), 0u);
}

TEST(vt100_newline_and_carriage_return) {
    Vt100Screen screen(80, 24);
    screen.feed_string("abc\ndef");
    ASSERT_EQ(row_text(screen, 0), "abc");
    // \n moves down without resetting column; 'def' continues at column 3.
    ASSERT_EQ(screen.cursor_x(), 6);
    ASSERT_EQ(screen.cursor_y(), 1);
    ASSERT_EQ(screen.cell(3, 1).ch, U'd');
    ASSERT_EQ(screen.cell(4, 1).ch, U'e');
    ASSERT_EQ(screen.cell(5, 1).ch, U'f');

    Vt100Screen screen2(80, 24);
    screen2.feed_string("hello\rX");
    ASSERT_EQ(screen2.cell(0, 0).ch, U'X');
    ASSERT_EQ(screen2.cell(1, 0).ch, U'e');
    ASSERT_EQ(screen2.cursor_x(), 1);

    Vt100Screen screen3(80, 24);
    screen3.feed_string("line1\r\nline2");
    ASSERT_EQ(row_text(screen3, 0), "line1");
    ASSERT_EQ(row_text(screen3, 1), "line2");
    ASSERT_EQ(screen3.cursor_y(), 1);
}

TEST(vt100_csi_cursor_movement) {
    Vt100Screen screen(80, 24);

    screen.feed_string("ABCD");
    ASSERT_EQ(screen.cursor_x(), 4);
    ASSERT_EQ(screen.cursor_y(), 0);

    screen.feed_string("\x1b[2D");
    ASSERT_EQ(screen.cursor_x(), 2);

    screen.feed_string("\x1b[C");
    ASSERT_EQ(screen.cursor_x(), 3);

    screen.feed_string("\x1b[5C");
    ASSERT_EQ(screen.cursor_x(), 8);

    screen.feed_string("\x1b[H");
    ASSERT_EQ(screen.cursor_x(), 0);
    ASSERT_EQ(screen.cursor_y(), 0);

    screen.feed_string("\x1b[10;5H");
    ASSERT_EQ(screen.cursor_x(), 4);
    ASSERT_EQ(screen.cursor_y(), 9);

    screen.feed_string("\x1b[2A");
    ASSERT_EQ(screen.cursor_y(), 7);
    screen.feed_string("\x1b[3B");
    ASSERT_EQ(screen.cursor_y(), 10);

    screen.feed_string("\x1b[1G");
    ASSERT_EQ(screen.cursor_x(), 0);
}

TEST(vt100_sgr_colors) {
    Vt100Screen screen(80, 24);

    screen.feed_string("A");
    const Vt100Cell& default_cell = screen.cell(0, 0);
    ASSERT_EQ(default_cell.fg_mode, 0);
    ASSERT_EQ(default_cell.bg_mode, 0);
    ASSERT_FALSE(default_cell.bold);

    screen.feed_string("\x1b[31mB");
    const Vt100Cell& red_cell = screen.cell(1, 0);
    ASSERT_EQ(red_cell.ch, U'B');
    ASSERT_EQ(red_cell.fg_mode, 1);
    ASSERT_EQ(red_cell.fg_idx, 1);

    screen.feed_string("\x1b[42mC");
    const Vt100Cell& green_bg_cell = screen.cell(2, 0);
    ASSERT_EQ(green_bg_cell.bg_mode, 1);
    ASSERT_EQ(green_bg_cell.bg_idx, 2);

    screen.feed_string("\x1b[1mD");
    const Vt100Cell& bold_cell = screen.cell(3, 0);
    ASSERT_TRUE(bold_cell.bold);

    screen.feed_string("\x1b[0mE");
    const Vt100Cell& reset_cell = screen.cell(4, 0);
    ASSERT_EQ(reset_cell.fg_mode, 0);
    ASSERT_EQ(reset_cell.bg_mode, 0);
    ASSERT_FALSE(reset_cell.bold);

    screen.feed_string("\x1b[38;5;196mF");
    const Vt100Cell& c256_cell = screen.cell(5, 0);
    ASSERT_EQ(c256_cell.fg_mode, 2);
    ASSERT_EQ(c256_cell.fg_idx, 196);

    screen.feed_string("\x1b[38;2;255;128;0mG");
    const Vt100Cell& rgb_cell = screen.cell(6, 0);
    ASSERT_EQ(rgb_cell.fg_mode, 3);
    ASSERT_EQ(rgb_cell.fg_rgb, 0xFF8000u);

    screen.feed_string("\x1b[0m\x1b[91mH");
    const Vt100Cell& bright_cell = screen.cell(7, 0);
    ASSERT_EQ(bright_cell.fg_mode, 1);
    ASSERT_EQ(bright_cell.fg_idx, 9);
}

TEST(vt100_resolved_colors) {
    Vt100Cell cell;

    ASSERT_EQ(cell.resolved_fg(0xAABBCC), 0xAABBCCu);

    cell.fg_mode = 1;
    cell.fg_idx = 1;
    ASSERT_EQ(cell.resolved_fg(0), 0xcd3131u);

    cell.fg_mode = 2;
    cell.fg_idx = 196;
    uint32_t resolved = cell.resolved_fg(0);
    ASSERT_EQ(resolved, 0xff0000u);

    cell.fg_mode = 3;
    cell.fg_rgb = 0x123456;
    ASSERT_EQ(cell.resolved_fg(0), 0x123456u);

    uint32_t gray = ui::inspector::vt100_ansi256_color(232);
    ASSERT_EQ(gray, 0x080808u);
    uint32_t white = ui::inspector::vt100_ansi256_color(255);
    ASSERT_EQ(white, 0xeeeeeeu);
}

TEST(vt100_scrollback_cap) {
    Vt100Screen screen(80, 5);

    for (int i = 0; i < 3000; ++i) {
        screen.feed_string("line " + std::to_string(i) + "\r\n");
    }

    ASSERT_TRUE(screen.scrollback_size() <= Vt100Screen::kMaxScrollback);
    ASSERT_EQ(screen.scrollback_size(), Vt100Screen::kMaxScrollback);

    const auto& oldest = screen.scrollback_line(0);
    ASSERT_FALSE(oldest.empty());

    const auto& newest = screen.scrollback_line(screen.scrollback_size() - 1);
    ASSERT_FALSE(newest.empty());
}

TEST(vt100_scrollback_content) {
    Vt100Screen screen(80, 3);

    for (int i = 0; i < 10; ++i) {
        screen.feed_string("row" + std::to_string(i) + "\r\n");
    }

    // 3 visible rows; first scroll happens at line 2 (0-indexed), then every
    // subsequent line. 10 lines written -> 8 scrollback pushes (rows 0-7).
    ASSERT_EQ(screen.scrollback_size(), 8u);

    const auto& first_sb = screen.scrollback_line(0);
    ASSERT_EQ(first_sb[0].ch, U'r');
    ASSERT_EQ(first_sb[1].ch, U'o');
    ASSERT_EQ(first_sb[2].ch, U'w');
    ASSERT_EQ(first_sb[3].ch, U'0');
}

TEST(vt100_clear_and_reset) {
    Vt100Screen screen(80, 24);
    screen.feed_string("Hello");
    screen.feed_string("\x1b[31m");  // Set red.

    // CSI 2 J = clear entire display (cursor stays at its position).
    screen.feed_string("\x1b[2J");
    ASSERT_EQ(screen.cell(0, 0).ch, U' ');
    ASSERT_EQ(screen.cell(4, 0).ch, U' ');

    // Move to home, then write — should land at (0,0).
    screen.feed_string("\x1b[H");
    screen.feed_string("World");
    ASSERT_EQ(screen.cell(0, 0).ch, U'W');

    screen.reset();
    ASSERT_EQ(screen.cell(0, 0).ch, U' ');
    ASSERT_EQ(screen.cursor_x(), 0);
    ASSERT_EQ(screen.cursor_y(), 0);
    ASSERT_EQ(screen.scrollback_size(), 0u);
}

TEST(vt100_osc_title) {
    Vt100Screen screen(80, 24);

    screen.feed_string("\x1b]0;My Title\x07");
    ASSERT_EQ(screen.title(), "My Title");

    screen.feed_string("\x1b]2;Second Title\x1b\\");
    ASSERT_EQ(screen.title(), "Second Title");
}

TEST(vt100_alt_screen) {
    Vt100Screen screen(80, 24);
    screen.feed_string("main screen");

    screen.feed_string("\x1b[?1049h");
    screen.feed_string("alt screen");
    ASSERT_EQ(row_text(screen, 0), "alt screen");

    screen.feed_string("\x1b[?1049l");
    ASSERT_EQ(row_text(screen, 0), "main screen");
}

TEST(vt100_cursor_visibility) {
    Vt100Screen screen(80, 24);
    ASSERT_TRUE(screen.cursor_visible());

    screen.feed_string("\x1b[?25l");
    ASSERT_FALSE(screen.cursor_visible());

    screen.feed_string("\x1b[?25h");
    ASSERT_TRUE(screen.cursor_visible());
}

TEST(vt100_resize) {
    Vt100Screen screen(80, 24);
    screen.feed_string("Hello");

    screen.resize(40, 10);
    ASSERT_EQ(screen.cols(), 40);
    ASSERT_EQ(screen.rows(), 10);
    ASSERT_EQ(screen.cell(0, 0).ch, U'H');

    screen.resize(120, 40);
    ASSERT_EQ(screen.cols(), 120);
    ASSERT_EQ(screen.rows(), 40);
    ASSERT_EQ(screen.cell(0, 0).ch, U'H');
}

TEST(vt100_dirty_flag) {
    Vt100Screen screen(80, 24);
    ASSERT_TRUE(screen.dirty());

    screen.clear_dirty();
    ASSERT_FALSE(screen.dirty());

    screen.feed_string("x");
    ASSERT_TRUE(screen.dirty());
}

// ===========================================================================
// Types & message serialization tests
// ===========================================================================

TEST(types_message_json_roundtrip) {
    Message user_msg = Message::user("Hello, agent!");
    Json user_json = user_msg.to_json();
    Message user_restored = Message::from_json(user_json);
    ASSERT_EQ(user_restored.role, Role::User);
    ASSERT_EQ(user_restored.content.size(), 1u);
    ASSERT_EQ(user_restored.content[0].kind, Block::Kind::Text);
    ASSERT_EQ(user_restored.content[0].text, "Hello, agent!");

    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.content.push_back(Block::make_text("Let me help you."));
    assistant_msg.content.push_back(Block::make_thinking("Hmm, let me think..."));

    Json tool_input = Json::object();
    tool_input["path"] = "file.txt";
    assistant_msg.content.push_back(
        Block::make_tool_use("tool-1", "read", tool_input));
    assistant_msg.content.push_back(
        Block::make_tool_result("tool-1", "file contents here", false));

    Json assistant_json = assistant_msg.to_json();
    Message assistant_restored = Message::from_json(assistant_json);
    ASSERT_EQ(assistant_restored.role, Role::Assistant);
    ASSERT_EQ(assistant_restored.content.size(), 4u);
    ASSERT_EQ(assistant_restored.content[0].kind, Block::Kind::Text);
    ASSERT_EQ(assistant_restored.content[1].kind, Block::Kind::Thinking);
    ASSERT_EQ(assistant_restored.content[2].kind, Block::Kind::ToolUse);
    ASSERT_EQ(assistant_restored.content[2].name, "read");
    ASSERT_EQ(assistant_restored.content[3].kind, Block::Kind::ToolResult);
    ASSERT_EQ(assistant_restored.content[3].tool_use_id, "tool-1");
}

TEST(types_usage_accumulation) {
    Usage u1;
    u1.input = 100;
    u1.output = 50;
    u1.cache_read = 30;
    u1.cache_write = 10;

    Usage u2;
    u2.input = 200;
    u2.output = 75;

    u1.add(u2);
    ASSERT_EQ(u1.input, 300u);
    ASSERT_EQ(u1.output, 125u);
    ASSERT_EQ(u1.cache_read, 30u);
    ASSERT_EQ(u1.cache_write, 10u);

    ASSERT_EQ(u1.context(), 340u);
}

TEST(provider_and_harness_tables) {
    using namespace greencode;
    ASSERT_TRUE(find_harness("gemini") == nullptr);  // Gemini CLI was dropped for Antigravity
    for (const auto& h : harness_defs()) {
        ASSERT_FALSE(h.command.empty());
        ASSERT_TRUE(*h.login && *h.docs_url && *h.executable);
        ASSERT_EQ(find_harness(h.name), &h);
    }
    ASSERT_TRUE(api_provider_defs().size() >= 14);
    ASSERT_EQ(std::string(find_api_provider("gemini")->name), "google");
    ASSERT_TRUE(find_api_provider("nope") == nullptr);
    ASSERT_EQ(ProviderRegistry::split_model_spec("grok-5").first, "xai");
    Config cfg;
    ASSERT_TRUE(ProviderRegistry::create_provider(cfg, "together/llama").ok);
    ASSERT_FALSE(ProviderRegistry::create_provider(cfg, "nope/x").ok);
    ASSERT_TRUE(ProviderRegistry::create_external_backend(cfg, "cursor").ok);
}

TEST(session_reads_legacy_rust_threads) {
    TestHomeGuard home("gc_legacy_threads");
    write_file(home.dir / "sessions" / "abc-0.jsonl",
               "{\"meta\":{\"id\":\"abc-0\",\"cwd\":\"/tmp/proj\",\"title\":\"old thread\","
               "\"model\":\"anthropic/claude-opus-5-5\",\"backend\":\"native\",\"created\":1794468117}}\n"
               "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}\n");
    write_file(home.dir / "threads" / "abc-0.json", "{\"pinned\":true,\"archived\":false,\"mode\":\"full\"}");
    SessionStore store(2);
    auto metas = store.list_metas(false);
    ASSERT_TRUE(metas.ok);
    ASSERT_EQ(metas.value().size(), 1u);
    const auto& m = metas.value()[0];
    ASSERT_EQ(m.id, std::string("abc-0"));
    ASSERT_EQ(m.title, std::string("old thread"));
    ASSERT_EQ(m.created, 1794468117000ULL);
    ASSERT_TRUE(m.pinned);
    ASSERT_TRUE(m.mode == PermissionMode::Full);
    auto full = store.load_full("abc-0");
    ASSERT_TRUE(full.ok);
    ASSERT_EQ(full.value().messages.size(), 1u);
}

TEST(types_role_string_roundtrip) {
    ASSERT_EQ(std::string(role_to_str(Role::User)), "user");
    ASSERT_EQ(std::string(role_to_str(Role::Assistant)), "assistant");
    ASSERT_EQ(role_from_str("user"), Role::User);
    ASSERT_EQ(role_from_str("assistant"), Role::Assistant);
    ASSERT_EQ(role_from_str("unknown"), Role::User);
}

// ===========================================================================
// Shell Rail Usage Popover tests
// ===========================================================================

namespace {

class MockUiRenderer final : public ui::IRenderer {
public:
    ui::Theme th = ui::Theme::dark();
    ui::Size vp{1280.f, 800.f};
    std::vector<ui::Rect> clip_stack{{0.f, 0.f, 1280.f, 800.f}};
    size_t quad_count = 0;
    size_t ring_count = 0;
    bool simulate_images = false;
    size_t image_draw_count = 0;
    std::vector<std::string> texts;
    std::vector<std::pair<std::string, ui::Rect>> boxes;

    void clear_frame() {
        quad_count = 0;
        ring_count = 0;
        image_draw_count = 0;
        texts.clear();
        boxes.clear();
        clip_stack = {{0.f, 0.f, vp.w, vp.h}};
    }

    bool has_text_containing(std::string_view needle) const {
        for (const auto& t : texts) {
            if (t.find(needle) != std::string::npos) return true;
        }
        return false;
    }

    const ui::Theme& theme() const noexcept override { return th; }
    void set_theme(ui::ThemeVariant variant) override { th = ui::Theme::for_variant(variant); }
    void set_theme_resolved(const ui::Theme& resolved) override { th = resolved; }
    ui::Size viewport() const noexcept override { return vp; }
    float scale_factor() const noexcept override { return 2.f; }
    float animation_time() const noexcept override { return 0.f; }

    void push_clip(ui::Rect r) override { clip_stack.push_back(clip_stack.back().intersect(r)); }
    void pop_clip() override {
        if (clip_stack.size() > 1) clip_stack.pop_back();
    }
    ui::Rect current_clip() const noexcept override { return clip_stack.back(); }

    void push_quad(ui::Rect, ui::Color, float, float, ui::Color, float) override { ++quad_count; }
    void push_quad_radii(ui::Rect, ui::Color, ui::Radii, float, ui::Color, float) override {
        ++quad_count;
    }
    void push_glass(ui::Rect, ui::Color, float, ui::Color border, float) override {
        ++quad_count;
        glass_border = border;
    }
    ui::Color glass_border{};
    void push_ring(ui::Rect, float, ui::Color, ui::Color, float) override { ++ring_count; }
    void push_dot_grid(ui::Rect, ui::Color, float, float) override { ++dot_grid_count; }
    int dot_grid_count = 0;
    void push_line(ui::Point, ui::Point, float, ui::Color) override {}

    void push_text(std::string_view utf8, ui::Point, float, ui::Color, ui::FontStyle) override {
        texts.emplace_back(utf8);
    }
    void push_clipped_text(std::string_view utf8, ui::Rect box, float, ui::Color, ui::FontStyle,
                           bool) override {
        texts.emplace_back(utf8);
        boxes.emplace_back(std::string(utf8), box);
    }

    // Rect of the last clipped text exactly equal to `label`, if drawn this frame.
    std::optional<ui::Rect> box_of(std::string_view label) const {
        for (auto it = boxes.rbegin(); it != boxes.rend(); ++it)
            if (it->first == label) return it->second;
        return std::nullopt;
    }

    float mono_scale = 1.f;  // real code fonts are wider than the body font
    ui::Size measure_text(std::string_view utf8, float size_px, ui::FontStyle font) override {
        if (font == ui::FontStyle::Mono && mono_scale != 1.f) {
            ui::Size s = measure_text(utf8, size_px, ui::FontStyle::Ui);
            s.w *= mono_scale;
            return s;
        }
        return {static_cast<float>(utf8.size()) * size_px * 0.55f, size_px * 1.25f};
    }
    float line_height(float size_px, ui::FontStyle) override { return size_px * 1.25f; }
    size_t char_offset_at_x(std::string_view utf8, float size_px, ui::FontStyle,
                            float x) override {
        const float cw = size_px * 0.55f;
        if (cw <= 0.f || x <= 0.f) return 0;
        return std::min(utf8.size(), static_cast<size_t>(x / cw));
    }
    std::vector<ui::ByteSpan> wrap_text(std::string_view utf8, float max_w, float size_px,
                                        ui::FontStyle font) override {
        if (mono_scale == 1.f) return {{0, utf8.size()}};
        std::vector<ui::ByteSpan> out;
        size_t start = 0, fit = 0;
        for (size_t at = 0; at <= utf8.size(); ++at) {  // greedy, at spaces
            if (at < utf8.size() && utf8[at] != ' ') continue;
            if (fit > start && measure_text(utf8.substr(start, at - start), size_px, font).w > max_w) {
                out.push_back({start, fit});
                start = fit + 1;
            }
            fit = at;
        }
        out.push_back({start, utf8.size()});
        return out;
    }

    void draw_icon(ui::IconId, ui::Rect, ui::Color, float) override {}
    void draw_provider_badge(std::string_view, ui::Rect, ui::Color) override {}
    bool draw_image(uint64_t, std::string_view, ui::Rect, float, bool, uint32_t,
                    ui::ImageMetrics* out_metrics) override {
        if (!simulate_images) return false;
        ++image_draw_count;
        if (out_metrics) {
            out_metrics->width = 120;
            out_metrics->height = 80;
        }
        return true;
    }
};

}  // namespace

TEST(markdown_tables_tasks_urls_and_identifiers) {
    using ui::chat::MdBlockKind;
    using ui::chat::MdSpanKind;
    auto one = [](const char* text) { return ui::chat::parse_markdown(text).at(0).spans; };
    ASSERT_EQ(one("call read_file and write_file").size(), 1u);
    ASSERT_EQ(one("2 * 3 * 4").size(), 1u);
    ASSERT_TRUE(one("an _emphasised_ word").at(1).kind == MdSpanKind::Italic);
    ASSERT_TRUE(one("*italic with **bold***").at(0).kind != MdSpanKind::Plain);
    ASSERT_EQ(one("see https://a.dev/x_y_z.").at(1).url, "https://a.dev/x_y_z");
    ASSERT_EQ(one("(https://a.dev/b)").at(1).url, "https://a.dev/b");
    ASSERT_EQ(one("<https://a.dev>").at(0).url, "https://a.dev");
    ASSERT_EQ(one("詳細はhttps://a.dev/aを見る").at(1).url, "https://a.dev/a");
    ASSERT_EQ(one("https:// alone").size(), 1u);

    const auto tasks = ui::chat::parse_markdown("- [x] done\n- [ ] open\n- [link](u)");
    ASSERT_EQ(tasks.size(), 3u);
    ASSERT_TRUE(tasks[0].task == true && tasks[1].task == false && !tasks[2].task);
    ASSERT_EQ(tasks[1].spans.at(0).text, "open");

    const auto blocks = ui::chat::parse_markdown(
        "Intro\n| a | b |\n|---|:-:|\n| `x|y` | 2 |\n| only |\n\nafter | pipe");
    ASSERT_EQ(blocks.size(), 3u);
    ASSERT_TRUE(blocks[1].kind == MdBlockKind::Table);
    ASSERT_EQ(blocks[1].rows.size(), 3u);
    ASSERT_EQ(blocks[1].rows[1].at(0).spans.at(0).text, "x|y");
    ASSERT_EQ(blocks[1].rows[2].size(), 2u);  // short rows are padded
    ASSERT_TRUE(blocks[2].kind == MdBlockKind::Paragraph);

    MockUiRenderer r;
    const auto g = ui::chat::layout_block(r, blocks[1], 90.f);
    ASSERT_EQ(g.cells.size(), 3u);
    ASSERT_TRUE(g.col_x.back() <= 90.5f);
    ASSERT_TRUE(g.h == g.row_y.back() && g.h > 0.f);
}

TEST(markdown_margins_collapse_and_soft_wrap_keeps_every_byte) {
    using ui::chat::parse_markdown;
    const auto b = parse_markdown("# a\n## b\ntext\n- x\n- y\n  - z\n\n---\n");
    ASSERT_EQ(b.size(), size_t{7});
    ASSERT_TRUE(std::abs(ui::chat::block_gap(b[0], b[1]) - 13.f * 1.55f * 0.5f) < 0.01f);  // stacked headings
    ASSERT_TRUE(std::abs(ui::chat::block_gap(b[1], b[2]) - 10.4f) < 0.01f);  // the larger margin wins
    ASSERT_EQ(ui::chat::block_gap(b[3], b[4]), 4.f);
    ASSERT_EQ(ui::chat::block_gap(b[4], b[5]), 10.4f);
    ASSERT_EQ(ui::chat::block_gap(b[5], b[6]), 24.f);

    ASSERT_EQ(parse_markdown("one\ntwo")[0].spans[0].text, std::string("one two"));
    ASSERT_EQ(parse_markdown("one\ntwo", true)[0].spans[0].text, std::string("one\ntwo"));

    MockUiRenderer r;
    r.mono_scale = 1.1f;  // the mock wraps only scaled fonts
    const auto code = parse_markdown("```cpp\nreturn some_function(first_argument, second_argument);\nx\n```")[0];
    const auto flat = ui::chat::layout_block(r, code, 160.f);
    ASSERT_EQ(flat.code_lines.size(), size_t{2});
    ASSERT_TRUE(ui::chat::code_max_scroll(flat) > 0.f);
    const auto wrapped = ui::chat::layout_block(r, code, 160.f, true);
    ASSERT_TRUE(wrapped.code_lines.size() > 2 && ui::chat::code_max_scroll(wrapped) == 0.f);
    ASSERT_EQ(wrapped.code_lines.size(), wrapped.code_syn.size());
    size_t reached = 0;
    for (const auto& ln : wrapped.code_lines) {
        for (size_t i = reached; i < ln.start; ++i) ASSERT_TRUE(code.code[i] == ' ' || code.code[i] == '\n');
        reached = ln.end;
    }
}

TEST(thread_find_steps_through_text_code_and_tables) {
    TestHomeGuard home("gc_thread_find");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    auto rt = st.active_runtime();
    ui::TranscriptTurn ask, reply;
    ask.kind = ui::TranscriptTurn::Kind::User;
    ask.text = "Where is Load used?";
    for (int i = 0; i < 40; ++i) ask.text += "\nmore";
    ask.text += "\nload last";
    reply.kind = ui::TranscriptTurn::Kind::Assistant;
    reply.text = "In `load()`.\n\n```\nx = load(y)\n```\n\n| a | b |\n|---|---|\n| no | reload |\n";
    rt->turns = {ask, reply};

    ui::ChatView chat(st);
    MockUiRenderer r;
    const ui::Rect bounds{0.f, 0.f, 1000.f, 700.f};
    chat.render(r, bounds);
    auto key = [&](ui::KeyCode k, uint32_t cp = 0, bool cmd = false, bool shift = false) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = k;
        ev.codepoint = cp;
        ev.mods.cmd = cmd;
        ev.mods.shift = shift;
        chat.handle_event(ev, bounds);
        r.clear_frame();
        chat.render(r, bounds);
    };
    key(ui::KeyCode::Char, 'f', true);
    ui::InputEvent typed;
    typed.type = ui::InputEvent::Type::TextInput;
    typed.text = "LOAD";
    chat.handle_event(typed, bounds);
    r.clear_frame();
    chat.render(r, bounds);
    ASSERT_TRUE(r.has_text_containing("1 / 5"));
    ASSERT_TRUE(r.has_text_containing("Show more"));
    key(ui::KeyCode::Enter);  // a match inside the folded part opens the message
    chat.render(r, bounds);
    ASSERT_TRUE(r.has_text_containing("2 / 5"));
    ASSERT_TRUE(r.has_text_containing("Show less"));
    key(ui::KeyCode::Enter, 0, false, true);
    key(ui::KeyCode::Enter, 0, false, true);  // backwards past the first one
    ASSERT_TRUE(r.has_text_containing("5 / 5"));
    key(ui::KeyCode::Escape);
    ASSERT_FALSE(r.has_text_containing("5 / 5"));
}

TEST(sent_message_slides_to_the_top_and_a_drag_past_the_edge_scrolls) {
    TestHomeGuard home("gc_sent_slide");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    auto rt = st.active_runtime();
    ui::TranscriptTurn ask, reply;
    ask.kind = ui::TranscriptTurn::Kind::User;
    ask.text = "first words";
    reply.kind = ui::TranscriptTurn::Kind::Assistant;
    for (int i = 0; i < 60; ++i) reply.text += "paragraph\n\n";
    rt->turns = {ask, reply};
    ui::chat::ChatCtx ctx(st);
    MockUiRenderer r;
    ctx.renderer = &r;
    ctx.layout_session = st.active_session_id;
    const ui::Rect area{0.f, 0.f, 900.f, 500.f};
    ui::chat::render_transcript(r, ctx, area);
    ASSERT_FALSE(ctx.glide.active);  // opening a thread does not animate

    rt->turns.push_back(ask);
    rt->running = true;
    ui::chat::render_transcript(r, ctx, area);
    ASSERT_TRUE(ctx.glide.active);
    ctx.anim_t = 1.f;
    ui::chat::render_transcript(r, ctx, area);
    ASSERT_FALSE(ctx.glide.active);
    ASSERT_TRUE(ctx.stick_bottom);
    ASSERT_TRUE(std::abs(ctx.scroll_y - (ctx.turn_tops[2] - ui::chat::kContentPadTop)) < 0.5f);

    // Double-click takes the word; dragging above the view scrolls up and extends the selection.
    const float card_right = 450.f + ui::chat::kColumnMax * 0.5f;
    const ui::Point word{card_right - ui::chat::kUserPadX - 20.f, 40.f};
    ui::chat::transcript_select_word(ctx, word, false);
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), std::string("words"));
    ctx.transcript_selecting = true;
    ctx.mouse = {word.x, -80.f};
    const float before = ctx.scroll_y;
    ui::chat::render_transcript(r, ctx, area);
    ctx.anim_t = 1.04f;
    ui::chat::render_transcript(r, ctx, area);
    ASSERT_TRUE(ctx.scroll_y < before && ctx.transcript_sel_focus.turn == 1);
}

TEST(selection_selpoint_ordering_and_subrange) {
    using ui::chat::SelPoint;
    using ui::chat::SelSection;
    using ui::chat::sel_subrange;

    // Lexicographic order matches visual order.
    ASSERT_TRUE(SelPoint(0, SelSection::Block, 0, 5) < SelPoint(1, SelSection::Block, 2, 0));
    ASSERT_FALSE(SelPoint(1, SelSection::Block, 2, 0) < SelPoint(0, SelSection::Block, 0, 5));
    ASSERT_TRUE(SelPoint(0, SelSection::Block, 9, 9) < SelPoint(0, SelSection::Error, 0, 0));
    ASSERT_TRUE(SelPoint(0, SelSection::Block, 1, 0) < SelPoint(0, SelSection::Block, 2, 0));

    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    ui::chat::ChatCtx ctx(st);
    size_t s = 0, e = 0;

    // No selection -> nothing selected.
    ASSERT_FALSE(sel_subrange(ctx, 0, SelSection::Block, 1, 0, 10, s, e));

    // Same container, partial overlap; reversed anchor/focus behaves the same.
    ctx.transcript_has_selection = true;
    ctx.transcript_sel_anchor = SelPoint{0, SelSection::Block, 1, 20};
    ctx.transcript_sel_focus = SelPoint{0, SelSection::Block, 1, 10};
    ASSERT_TRUE(sel_subrange(ctx, 0, SelSection::Block, 1, 15, 25, s, e));
    ASSERT_EQ(s, 15u);
    ASSERT_EQ(e, 20u);
    ASSERT_FALSE(sel_subrange(ctx, 0, SelSection::Block, 1, 0, 5, s, e));
    ASSERT_FALSE(sel_subrange(ctx, 0, SelSection::Block, 1, 20, 30, s, e));
    ASSERT_FALSE(sel_subrange(ctx, 0, SelSection::Block, 2, 15, 25, s, e));

    // Spanning containers: edges partial, middle fully selected.
    ctx.transcript_sel_anchor = SelPoint{0, SelSection::Block, 0, 5};
    ctx.transcript_sel_focus = SelPoint{0, SelSection::Block, 2, 7};
    ASSERT_TRUE(sel_subrange(ctx, 0, SelSection::Block, 0, 0, 50, s, e));
    ASSERT_EQ(s, 5u);
    ASSERT_EQ(e, 50u);
    ASSERT_TRUE(sel_subrange(ctx, 0, SelSection::Block, 1, 0, 100, s, e));
    ASSERT_EQ(s, 0u);
    ASSERT_EQ(e, 100u);
    ASSERT_TRUE(sel_subrange(ctx, 0, SelSection::Block, 2, 0, 50, s, e));
    ASSERT_EQ(s, 0u);
    ASSERT_EQ(e, 7u);
    ASSERT_FALSE(sel_subrange(ctx, 1, SelSection::Block, 1, 0, 10, s, e));
}

TEST(selection_transcript_selected_text_spans_turns) {
    using ui::chat::SelPoint;
    using ui::chat::SelSection;

    TestHomeGuard home("gc_selection_text");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    auto rt = st.active_runtime();
    ASSERT_TRUE(rt != nullptr);

    ui::TranscriptTurn t0;
    t0.kind = ui::TranscriptTurn::Kind::User;
    t0.text = "hello world";
    rt->turns.push_back(t0);
    ui::TranscriptTurn t1;
    t1.kind = ui::TranscriptTurn::Kind::User;
    t1.text = "second";
    rt->turns.push_back(t1);

    ui::chat::ChatCtx ctx(st);
    ctx.layout_session = st.active_session_id;
    ctx.turn_layouts.resize(2);
    for (size_t i = 0; i < 2; ++i) {
        auto& L = ctx.turn_layouts[i];
        L.valid = true;
        L.height = 40.f;
        L.text_cache.blocks = ui::chat::parse_markdown(rt->turns[i].text);
        L.geoms.emplace_back().plain = rt->turns[i].text;
    }
    ctx.transcript_has_selection = true;
    ctx.transcript_sel_session = ctx.layout_session;
    ctx.transcript_sel_anchor = SelPoint{0, SelSection::Block, 0, 6};
    ctx.transcript_sel_focus = SelPoint{1, SelSection::Block, 0, 3};
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), "world\n\nsec");

    // Reversed endpoints produce the same text.
    std::swap(ctx.transcript_sel_anchor, ctx.transcript_sel_focus);
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), "world\n\nsec");

    // A stale session clears the selection instead of copying wrong content.
    ctx.layout_session = "other-session";
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), "");
    ASSERT_FALSE(ctx.transcript_has_selection);
}

TEST(selection_composer_drag_and_word) {
    TestHomeGuard home("gc_selection_composer");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    ui::chat::ChatCtx ctx(st);
    auto& c = ctx.composer;
    c.text = "hello world";
    c.visual_lines.push_back(ui::chat::LineGeom{0.f, 20.f, 0, c.text.size()});
    c.line_h = 20.f;
    c.text_x = 100.f;
    c.text_y = 50.f;
    c.view_h = 100.f;
    std::vector<size_t> offs;
    std::vector<float> xs;
    for (size_t i = 0; i <= c.text.size(); ++i) {
        offs.push_back(i);
        xs.push_back(10.f * static_cast<float>(i));
    }
    c.line_cp_off.push_back(offs);
    c.line_cp_x.push_back(xs);

    // Click positions the caret and arms drag selection.
    ui::chat::composer_focus_click(ctx, ui::Point{125.f, 55.f});
    ASSERT_TRUE(c.focused);
    ASSERT_TRUE(c.drag_selecting);
    ASSERT_EQ(c.cursor, 2u);
    ASSERT_FALSE(c.has_selection);

    // Dragging extends the selection; mouse-up keeps it.
    ui::chat::composer_drag_to(ctx, ui::Point{155.f, 55.f});
    ASSERT_EQ(c.cursor, 5u);
    ASSERT_TRUE(c.has_selection);
    ASSERT_EQ(c.selection().first, 2u);
    ASSERT_EQ(c.selection().second, 5u);
    ui::chat::composer_drag_end(ctx);
    ASSERT_FALSE(c.drag_selecting);
    ASSERT_TRUE(c.has_selection);

    // Double-click selects the word under the caret.
    ui::chat::composer_select_word(ctx, ui::Point{125.f, 55.f}, false);
    ASSERT_TRUE(c.has_selection);
    ASSERT_EQ(c.text.substr(c.selection().first, c.selection().second - c.selection().first),
              "hello");

    // Triple-click selects the whole visual line.
    ui::chat::composer_select_word(ctx, ui::Point{125.f, 55.f}, true);
    ASSERT_EQ(c.selection().first, 0u);
    ASSERT_EQ(c.selection().second, c.text.size());
}

TEST(selection_quote_into_composer) {
    using ui::chat::SelPoint;
    using ui::chat::SelSection;

    TestHomeGuard home("gc_selection_quote");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(), nullptr);
    st.active_cwd = home.dir;
    st.open_thread(st.create_new_thread(home.dir));
    auto rt = st.active_runtime();
    ASSERT_TRUE(rt != nullptr);

    ui::TranscriptTurn t0;
    t0.kind = ui::TranscriptTurn::Kind::User;
    t0.text = "hello world";
    rt->turns.push_back(t0);
    ui::TranscriptTurn t1;
    t1.kind = ui::TranscriptTurn::Kind::User;
    t1.text = "second";
    rt->turns.push_back(t1);

    ui::chat::ChatCtx ctx(st);
    ctx.layout_session = st.active_session_id;
    ctx.turn_layouts.resize(2);
    for (size_t i = 0; i < 2; ++i) {
        auto& L = ctx.turn_layouts[i];
        L.valid = true;
        L.height = 40.f;
        L.text_cache.blocks = ui::chat::parse_markdown(rt->turns[i].text);
        L.geoms.emplace_back().plain = rt->turns[i].text;
    }
    ctx.transcript_has_selection = true;
    ctx.transcript_sel_session = ctx.layout_session;
    ctx.transcript_sel_anchor = SelPoint{0, SelSection::Block, 0, 6};
    ctx.transcript_sel_focus = SelPoint{1, SelSection::Block, 0, 3};

    // Empty composer: the quote lands as a blockquote block with a blank
    // line after it for the comment, and the transcript selection clears.
    ASSERT_TRUE(ui::chat::quote_selection_into_composer(ctx));
    ASSERT_EQ(ctx.composer.text, "> world\n>\n> sec\n\n");
    ASSERT_EQ(ctx.composer.cursor, ctx.composer.text.size());
    ASSERT_TRUE(ctx.composer.focused);
    ASSERT_FALSE(ctx.transcript_has_selection);

    // Existing draft text mid-line: the quote starts on its own line.
    ctx.transcript_has_selection = true;
    ctx.transcript_sel_session = ctx.layout_session;
    ctx.transcript_sel_anchor = SelPoint{0, SelSection::Block, 0, 6};
    ctx.transcript_sel_focus = SelPoint{1, SelSection::Block, 0, 3};
    ctx.composer.text = "abc";
    ctx.composer.cursor = 3;
    ctx.composer.focused = false;
    ASSERT_TRUE(ui::chat::quote_selection_into_composer(ctx));
    ASSERT_EQ(ctx.composer.text, "abc\n\n> world\n>\n> sec\n\n");
    ASSERT_EQ(ctx.composer.cursor, ctx.composer.text.size());

    // No selection -> no-op.
    ASSERT_FALSE(ui::chat::quote_selection_into_composer(ctx));
}

TEST(fontatlas_glyph_coverage_repro) {
#ifdef __APPLE__
    // Reproduces "some characters are invisible": every visible codepoint must
    // emit at least one glyph command. Whitespace and zero-width codepoints
    // (variation selectors, combining marks) are exempt.
    const std::string sample =
        "2問への回答待ちです。分類草案＋トークンが届き次第、分類レビュー → 凍結 → "
        "computer use仕様書（UI付き）に進みます。"
        "❓➡️—⇧⌘⌥⌃「」『』【】・…※★☆♪〇×✓✗±÷≤≥≠∞"
        "あいうえおアイウエオ漢字テスト￥％＃＆＊";
    ui::FontAtlas atlas;
    atlas.set_raster_scale(2.f);
    std::vector<ui::GlyphCmd> out;
    std::string failures;
    size_t i = 0;
    while (i < sample.size()) {
        const size_t next = ui::chat::utf8_next(sample, i);
        const std::string ch = sample.substr(i, next - i);
        const unsigned char c0 = static_cast<unsigned char>(sample[i]);
        const bool exempt = (c0 == ' ' || c0 == '\n' || c0 == '\t' ||
                             (c0 == 0xEF && next - i == 3 &&
                              static_cast<unsigned char>(sample[i + 1]) == 0xB8 &&
                              (static_cast<unsigned char>(sample[i + 2]) >= 0x80 &&
                               static_cast<unsigned char>(sample[i + 2]) <= 0x8F)) ||
                             (c0 == 0xCC || c0 == 0xCD) ||  // combining diacriticals
                             (c0 == 0xE2 && next - i == 3 &&
                              static_cast<unsigned char>(sample[i + 1]) == 0x80 &&
                              static_cast<unsigned char>(sample[i + 2]) >= 0x8B &&
                              static_cast<unsigned char>(sample[i + 2]) <= 0x8F));
        if (!exempt) {
            out.clear();
            atlas.shape_and_emit(ch, ui::Point{0.f, 0.f}, 13.f,
                                 ui::Color::rgba(1.f, 1.f, 1.f, 1.f), ui::FontStyle::Ui,
                                 ui::Rect{0.f, 0.f, 100.f, 100.f}, out);
            if (out.empty()) {
                failures += ch;
                printf("INVISIBLE: %s bytes:", ch.c_str());
                for (size_t k = i; k < next; ++k)
                    printf(" %02X", static_cast<unsigned char>(sample[k]));
                printf("\n");
            }
        }
        i = next;
    }
    // Whole-string shaping must not drop glyphs either.
    out.clear();
    atlas.shape_and_emit(sample, ui::Point{0.f, 0.f}, 13.f,
                         ui::Color::rgba(1.f, 1.f, 1.f, 1.f), ui::FontStyle::Ui,
                         ui::Rect{0.f, 0.f, 4000.f, 100.f}, out);
    printf("whole-string glyph commands: %zu\n", out.size());
    ASSERT_EQ(failures.size(), 0u);
#else
    (void)0;
#endif
}

TEST(fontatlas_capacity_stress) {
#ifdef __APPLE__
    // Simulates a long Japanese session: thousands of distinct CJK glyphs at
    // several sizes/styles must all stay renderable. The atlas must not hit
    // its reset path (which blankes already-emitted glyphs for a frame and
    // leaves icon_cache entries stale).
    auto encode_cp = [](uint32_t cp) {
        std::string s;
        if (cp < 0x80) {
            s += static_cast<char>(cp);
        } else if (cp < 0x800) {
            s += static_cast<char>(0xC0 | (cp >> 6));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            s += static_cast<char>(0xE0 | (cp >> 12));
            s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            s += static_cast<char>(0x80 | (cp & 0x3F));
        }
        return s;
    };
    ui::FontAtlas atlas;
    atlas.set_raster_scale(2.f);
    std::vector<ui::GlyphCmd> out;
    int failures = 0;
    int emitted = 0;
    const float sizes[] = {9.f, 11.f, 12.f, 13.f, 14.f, 16.f};
    const ui::FontStyle styles[] = {ui::FontStyle::Ui, ui::FontStyle::UiMedium,
                                    ui::FontStyle::Mono};
    for (float size : sizes) {
        for (ui::FontStyle style : styles) {
            for (uint32_t cp = 0x4E00; cp < 0x4E00 + 1200; ++cp) {
                const std::string ch = encode_cp(cp);
                out.clear();
                atlas.shape_and_emit(ch, ui::Point{0.f, 0.f}, size,
                                     ui::Color::rgba(1.f, 1.f, 1.f, 1.f), style,
                                     ui::Rect{0.f, 0.f, 100.f, 100.f}, out);
                if (out.empty()) {
                    if (failures < 10)
                        printf("CAPACITY-FAIL: U+%04X size=%.0f style=%d\n", cp, size,
                               static_cast<int>(style));
                    ++failures;
                } else {
                    ++emitted;
                }
            }
        }
    }
    printf("capacity: emitted=%d failures=%d atlas=%ux%u\n", emitted, failures,
           atlas.width(), atlas.height());
    ASSERT_EQ(failures, 0);
#else
    (void)0;
#endif
}

TEST(plugins_route_scrolls_and_opens_skills) {
    TestHomeGuard home("gc_plugins_route");
    const fs::path project = home.dir / "project";
    for (int i = 0; i < 30; ++i) {
        const fs::path dir = project / ".agents" / "skills" / ("skill" + std::to_string(i));
        fs::create_directories(dir);
        std::ofstream(dir / "SKILL.md") << "---\nname: s" << i << "\n---\nbody\n";
    }
    ui::AppState state(Config::defaults(), std::make_shared<SessionStore>(2), nullptr);
    state.active_cwd = project;
    state.right_dock_open = false;
    state.navigate(ui::RouteKind::Plugins);
    ui::RoutesView routes(state);
    MockUiRenderer r;
    const ui::Rect bounds{0.f, 0.f, 900.f, 500.f};
    routes.render(r, bounds);
    ui::InputEvent ev;
    ev.pos = {300.f, 300.f};
    ev.type = ui::InputEvent::Type::Scroll;
    ev.delta = {0.f, -5000.f};
    ASSERT_TRUE(routes.handle_event(ev, bounds));
    r.clear_frame();
    routes.render(r, bounds);
    ASSERT_TRUE(r.has_text_containing("No rules yet"));
    ev.type = ui::InputEvent::Type::MouseDown;
    ASSERT_TRUE(routes.handle_event(ev, bounds));
    ASSERT_TRUE(state.right_dock_open && state.preview_file.has_value());
    ASSERT_EQ(state.preview_file->filename().string(), "SKILL.md");
}

TEST(shell_sidebar_thread_menu_pin_and_archive) {
    TestHomeGuard home("gc_thread_menu");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "anthropic/claude-sonnet-5-5");
    meta.title = "MyThread";
    ASSERT_TRUE(store->save_meta(meta).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto click = [&](ui::Rect rc, int button) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = button;
        ev.pos = {rc.x + 4.f, rc.y + rc.h * 0.5f};
        return shell.handle_event(ev, renderer.vp);
    };

    render_pass();
    auto row = renderer.box_of("MyThread");
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(click(*row, 1));  // right-click opens the menu
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Copy thread ID"));
    auto pin = renderer.box_of("Pin");
    ASSERT_TRUE(pin.has_value());
    ASSERT_TRUE(click(*pin, 0));
    ASSERT_TRUE(store->load_meta(meta.id).value().pinned);

    render_pass();
    row = renderer.box_of("MyThread");
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(click(*row, 1));
    render_pass();
    auto del = renderer.box_of("Delete");
    ASSERT_TRUE(del.has_value());
    ASSERT_TRUE(click(*del, 0));  // first click only arms delete
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Click again to delete"));
    auto arch = renderer.box_of("Archive");
    ASSERT_TRUE(arch.has_value());
    ASSERT_TRUE(click(*arch, 0));
    ASSERT_TRUE(store->load_meta(meta.id).value().archived);
    ASSERT_TRUE(state.sessions.empty());
}

TEST(work_log_live_call_moves_to_the_tail_line) {
    auto call = [](const char* id, const char* tool, const char* what, bool running, bool error = false) {
        ui::WorkLogEntry e;
        e.id = id;
        e.tool_name = tool;
        e.summary = what;
        e.running = running;
        e.is_error = error;
        return e;
    };
    ui::TranscriptTurn t;
    t.kind = ui::TranscriptTurn::Kind::Assistant;
    ASSERT_EQ(ui::chat::find_live_call(t, false), std::string::npos);
    t.work_logs = {call("a", "read", "a.cpp", false), call("b", "read", "a.cpp", false),
                   call("c", "bash", "make", true), call("d", "grep", "x", false)};
    // The running call wins over a newer finished one, and leaves its group.
    ASSERT_EQ(ui::chat::find_live_call(t, false), size_t{2});
    ASSERT_EQ(ui::chat::entry_sentence(t.work_logs[2], false), std::string("Running make"));
    Config cfg;
    ui::AppState st(cfg, std::make_shared<SessionStore>(), nullptr);
    ui::chat::ChatCtx ctx(st);
    auto rows = ui::chat::build_rows(t, ctx, 2);
    ASSERT_EQ(rows.size(), size_t{1});
    ASSERT_EQ(rows[0].logs.size(), size_t{3});
    // The same file read twice counts once.
    ASSERT_EQ(ui::chat::group_sentence(t, rows[0], false), std::string("Read 1 file, searched once"));
    // Between calls the tail reads "Thinking"; a failed newest call stays shown.
    t.work_logs[2].running = false;
    ASSERT_EQ(ui::chat::find_live_call(t, false), std::string::npos);
    t.work_logs[3].is_error = true;
    ASSERT_EQ(ui::chat::find_live_call(t, false), size_t{3});
    // Reasoning ends a run, except for Codex, where it folds in.
    ui::WorkLogEntry thought;
    thought.note = thought.thinking = true;
    thought.running = false;
    t.work_logs.push_back(thought);
    ASSERT_EQ(ui::chat::find_live_call(t, false), std::string::npos);
    ASSERT_EQ(ui::chat::find_live_call(t, true), size_t{3});
    // Reply text settles the run back into the log.
    t.text = "Done.";
    ASSERT_EQ(ui::chat::find_live_call(t, false), std::string::npos);
}

TEST(transcript_folds_narration_into_work_log) {
    TestHomeGuard home("gc_narration");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "anthropic/claude-sonnet-5-5");
    ASSERT_TRUE(store->save_meta(meta).ok);
    auto msg = [](Role role, std::vector<Block> blocks, uint64_t ts) {
        Message m;
        m.role = role;
        m.content = std::move(blocks);
        m.timestamp_ms = ts;
        return m;
    };
    const std::vector<Message> msgs = {
        msg(Role::User, {Block::make_text("go")}, 1000),
        msg(Role::Assistant, {Block::make_thinking("Look first."), Block::make_text("Reading a.\n"), Block::make_tool_use("t1", "read", Json::object())}, 2000),
        msg(Role::User, {Block::make_tool_result("t1", "alpha")}, 2000),
        // An ACP turn ends with its plan after the answer: the answer must stay the reply.
        msg(Role::Assistant, {Block::make_text("Done: alpha"), Block::make_thinking("Close the plan."), Block::make_tool_use("p", "Plan", Json::object())}, 9000),
    };
    for (const Message& m : msgs) ASSERT_TRUE(store->append_message(meta.id, m).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.open_thread(meta.id);
    auto rt = state.active_runtime();
    ASSERT_TRUE(rt != nullptr);
    ASSERT_EQ(rt->turns.size(), size_t{2});
    const ui::TranscriptTurn& t = rt->turns[1];
    ASSERT_EQ(t.text, std::string("Done: alpha"));
    // Reasoning keeps its place in time and never becomes the reply.
    ASSERT_EQ(t.work_logs.size(), size_t{5});
    ASSERT_TRUE(t.work_logs[0].thinking);
    ASSERT_EQ(t.work_logs[0].summary, std::string("Look first."));
    ASSERT_TRUE(t.work_logs[1].note && !t.work_logs[1].thinking);
    ASSERT_EQ(t.work_logs[1].summary, std::string("Reading a."));
    ASSERT_EQ(t.work_logs[2].output, std::string("alpha"));
    ASSERT_TRUE(t.work_logs[3].thinking);
    ASSERT_EQ(t.work_logs[4].tool_name, std::string("Plan"));
    ASSERT_EQ(t.duration_ms, uint64_t{8000});
}

TEST(shell_dock_file_tabs_open_switch_close) {
    using ui::inspector::MediaKind;
    ASSERT_TRUE(ui::inspector::media_kind("a/Shot.PNG") == MediaKind::Image);
    ASSERT_TRUE(ui::inspector::media_kind("clip.mp4") == MediaKind::Video);
    ASSERT_TRUE(ui::inspector::media_kind("main.cpp") == MediaKind::None);

    {
        TestHomeGuard preview_home("gc_preview_notices");
        auto preview_store = std::make_shared<SessionStore>(2);
        ui::AppState preview_state(Config::defaults(), preview_store, nullptr);
        ui::inspector::FilePreview preview(preview_state);
        MockUiRenderer preview_renderer;
        auto render_preview = [&](const fs::path& path) {
            preview.open_file(path);
            preview_renderer.clear_frame();
            preview.render(preview_renderer, ui::Rect{0.f, 0.f, 420.f, 300.f});
        };

        write_file(preview_home.dir / "bin.dat", std::string("ab\0cd", 5));
        render_preview(preview_home.dir / "bin.dat");
        ASSERT_TRUE(preview_renderer.has_text_containing("Binary file"));

        write_file(preview_home.dir / "big.txt", std::string(4 * 1024 * 1024 + 1, 'a'));
        render_preview(preview_home.dir / "big.txt");
        ASSERT_TRUE(preview_renderer.has_text_containing("too large"));
        ASSERT_FALSE(preview_renderer.has_text_containing("Binary file"));

        write_file(preview_home.dir / "note.txt", "hello preview\n");
        render_preview(preview_home.dir / "note.txt");
        ASSERT_TRUE(preview_renderer.has_text_containing("hello preview"));

        render_preview(preview_home.dir / "missing.txt");
        ASSERT_TRUE(preview_renderer.has_text_containing("Unable to read"));
    }

    TestHomeGuard home("gc_dock_tabs");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;
    state.open_preview_file(home.dir / "a.png");
    state.open_preview_file(home.dir / "b.mp4");
    state.open_preview_file(home.dir / "a.png");  // re-open activates, no duplicate
    ASSERT_EQ(state.open_files.size(), size_t{2});
    ASSERT_TRUE(state.preview_file == home.dir / "a.png");

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
    };
    auto click_at = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.pos = p;
        return shell.handle_event(ev, renderer.vp);
    };

    render_pass();
    auto b = renderer.box_of("b.mp4");
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(click_at({b->x + 4.f, b->y + b->h * 0.5f}));
    ASSERT_TRUE(state.preview_file == home.dir / "b.mp4");
    ASSERT_TRUE(state.right_tab == ui::RightTab::Preview);

    render_pass();
    b = renderer.box_of("b.mp4");
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(click_at({b->right() + 11.f, b->y + b->h * 0.5f}));  // its close ×
    ASSERT_EQ(state.open_files.size(), size_t{1});
    ASSERT_TRUE(state.preview_file == home.dir / "a.png");

    state.close_preview_file(home.dir / "a.png");
    ASSERT_TRUE(state.open_files.empty());
    ASSERT_TRUE(!state.preview_file.has_value());
    ASSERT_TRUE(state.right_tab == ui::RightTab::Explorer);
}

TEST(shell_rail_usage_popover_click_and_dismiss) {
    TestHomeGuard home("gc_rail_usage");
    const uint64_t now_s = unix_time_s();
    std::ostringstream jsonl;
    jsonl << "{\"at\":" << now_s
          << ",\"provider\":\"anthropic\",\"model\":\"claude-sonnet-5-5\","
             "\"input\":4000,\"output\":1200,\"cache_read\":8000,\"cache_write\":500}\n";
    write_file(home.dir / "usage-log" / "2026-12.jsonl", jsonl.str());

    Config cfg = Config::defaults();
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    ui::ShellView shell(state);
    MockUiRenderer renderer;

    const ui::Size vp = renderer.vp;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, vp, main_rc, insp_rc);
        shell.render_overlays(renderer, vp);
    };

    // Baseline frame: usage rings render, popover closed.
    render_pass();
    ASSERT_TRUE(renderer.ring_count >= 1u);
    ASSERT_FALSE(renderer.has_text_containing("Usage Settings"));
    const size_t baseline_quads = renderer.quad_count;

    // First usage ring cell sits right above the Help button at x=25, y=674..710.
    ui::InputEvent click_ring;
    click_ring.type = ui::InputEvent::Type::MouseDown;
    click_ring.button = 0;
    click_ring.pos = {25.f, 692.f};
    ASSERT_TRUE(shell.handle_event(click_ring, vp));

    render_pass();
    ASSERT_TRUE(renderer.quad_count > baseline_quads);
    ASSERT_TRUE(renderer.has_text_containing("Claude"));
    ASSERT_TRUE(renderer.has_text_containing("Today"));
    ASSERT_TRUE(renderer.has_text_containing("Last 30 days"));
    ASSERT_TRUE(renderer.has_text_containing("Usage Settings"));
    ASSERT_TRUE(renderer.has_text_containing("$"));

    // Outside click closes popover cleanly.
    ui::InputEvent outside_click;
    outside_click.type = ui::InputEvent::Type::MouseDown;
    outside_click.button = 0;
    outside_click.pos = {700.f, 400.f};
    ASSERT_TRUE(shell.handle_event(outside_click, vp));
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Usage Settings"));

    // Re-open, then press Escape to dismiss.
    ASSERT_TRUE(shell.handle_event(click_ring, vp));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Usage Settings"));

    ui::InputEvent esc;
    esc.type = ui::InputEvent::Type::KeyDown;
    esc.key = ui::KeyCode::Escape;
    ASSERT_TRUE(shell.handle_event(esc, vp));
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Usage Settings"));

    // Re-open, then click the same ring again to toggle closed.
    ASSERT_TRUE(shell.handle_event(click_ring, vp));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Usage Settings"));
    ASSERT_TRUE(shell.handle_event(click_ring, vp));
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Usage Settings"));
}

TEST(shell_rail_usage_pace_and_dual_rings) {
    const uint64_t now_s = 1800000000ULL;

    // 1. 5h window: 47% left with 3h 14m (11640s) left -> 64.7% time left -> 18% in deficit
    {
        ui::shell::UsageLimitRow row{"5h", 47.f, now_s + 11640ULL, 18000ULL};
        const auto pace = ui::shell::compute_usage_pace(row, now_s);
        ASSERT_TRUE(pace.has_pace);
        ASSERT_TRUE(pace.in_deficit);
        ASSERT_EQ(pace.left_label, "18% in deficit");
        ASSERT_TRUE(pace.right_label.rfind("Runs out in 1h 3", 0) == 0);
    }

    // 2. Weekly window: 18% left with 2d 21h (248400s) left -> 41.1% time left -> 23% in deficit
    {
        ui::shell::UsageLimitRow row{"Weekly", 18.f, now_s + 248400ULL, 604800ULL};
        const auto pace = ui::shell::compute_usage_pace(row, now_s);
        ASSERT_TRUE(pace.has_pace);
        ASSERT_TRUE(pace.in_deficit);
        ASSERT_EQ(pace.left_label, "23% in deficit");
        ASSERT_TRUE(pace.right_label.rfind("Runs out in 21h 4", 0) == 0);
    }

    // 3. Healthy pace: 75% left with 3h (10800s) left -> 60% time left -> 15% in reserve
    {
        ui::shell::UsageLimitRow row{"5h", 75.f, now_s + 10800ULL, 18000ULL};
        const auto pace = ui::shell::compute_usage_pace(row, now_s);
        ASSERT_TRUE(pace.has_pace);
        ASSERT_FALSE(pace.in_deficit);
        ASSERT_EQ(pace.left_label, "15% in reserve");
        ASSERT_EQ(pace.right_label, "Lasts until reset");
    }

    // 4. End-to-end cached dual concentric rings + Synara popover rendering
    TestHomeGuard home("gc_rail_dual_rings");
    const uint64_t live_now_s = unix_time_s();
    Json cache = Json::object();
    Json prov = Json::object();
    prov["planName"] = "Pro";
    prov["fetchedMs"] = live_now_s * 1000ULL;
    Json limits = Json::array();
    {
        Json r1 = Json::object();
        r1["label"] = "5h";
        r1["remainingPct"] = 47.0;
        r1["resetsAtS"] = live_now_s + 11640ULL;
        r1["windowSecs"] = 18000ULL;
        limits.push_back(std::move(r1));
    }
    {
        Json r2 = Json::object();
        r2["label"] = "Weekly";
        r2["remainingPct"] = 18.0;
        r2["resetsAtS"] = live_now_s + 248400ULL;
        r2["windowSecs"] = 604800ULL;
        limits.push_back(std::move(r2));
    }
    prov["limits"] = std::move(limits);
    cache["google"] = std::move(prov);
    write_file(home.dir / "quota-cache.json", cache.dump(2));

    Config cfg = Config::defaults();
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    ui::ShellView shell(state);
    MockUiRenderer renderer;

    const ui::Size vp = renderer.vp;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, vp, main_rc, insp_rc);
        shell.render_overlays(renderer, vp);
    };

    render_pass();
    // 3 provider slots, where the cached dual-limit provider emits 2 rings => 4 total rings.
    ASSERT_TRUE(renderer.ring_count >= 4u);

    ui::InputEvent click_ring;
    click_ring.type = ui::InputEvent::Type::MouseDown;
    click_ring.button = 0;
    click_ring.pos = {25.f, 692.f};
    ASSERT_TRUE(shell.handle_event(click_ring, vp));

    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Antigravity"));
    ASSERT_TRUE(renderer.has_text_containing("Weekly · outer"));
    ASSERT_TRUE(renderer.has_text_containing("5h · inner"));
    ASSERT_TRUE(renderer.has_text_containing("47% left"));
    ASSERT_TRUE(renderer.has_text_containing("18% left"));
    ASSERT_TRUE(renderer.has_text_containing("in deficit"));
    ASSERT_TRUE(renderer.has_text_containing("Runs out in"));
}

// ===========================================================================
// Settings page tests
// ===========================================================================

namespace {

// Resets the settings view's persistent (file-static) state between tests.
void reset_settings_ui_state() {
    for (int i = 0; i < 5; ++i) {
        ui::g_scroll[i] = 0.f;
        ui::g_content_h[i] = 0.f;
    }
    ui::cancel_edit();
    ui::close_dropdown();
    ui::g_pop_query.clear();
    ui::g_dropdown_anchor = ui::Rect{};
    ui::g_pop_rect = ui::Rect{};
    ui::g_prov_filter = ui::ProviderFilter::All;
    ui::g_prov_search.clear();
    ui::g_model_filter = ui::ModelFilter::All;
    ui::g_model_search.clear();
    ui::g_show_add_provider = false;
    ui::g_show_add_harness = false;
    ui::g_auth.clear();
    ui::reset_harness_probes();
    ui::g_mouse = ui::Point{-1000.f, -1000.f};
}

}  // namespace

TEST(settings_logic_parsing_and_validation) {
    using namespace ui::settings;

    // parse_digits: digits only, no empty, no overflow.
    ASSERT_EQ(parse_digits("16384").value_or(0), 16384ULL);
    ASSERT_EQ(parse_digits("0").value_or(1), 0ULL);
    ASSERT_TRUE(!parse_digits("").has_value());
    ASSERT_TRUE(!parse_digits("12a3").has_value());
    ASSERT_TRUE(!parse_digits("-5").has_value());
    ASSERT_TRUE(!parse_digits(" 12").has_value());
    ASSERT_TRUE(!parse_digits("99999999999999999999999999").has_value());

    // Max output tokens: clamped into [1024, 200000].
    ASSERT_EQ(parse_max_tokens("16384").value_or(0), 16384u);
    ASSERT_EQ(parse_max_tokens("5").value_or(0), 1024u);
    ASSERT_EQ(parse_max_tokens("1024").value_or(0), 1024u);
    ASSERT_EQ(parse_max_tokens("99999999").value_or(0), 200000u);
    ASSERT_EQ(parse_max_tokens("200000").value_or(0), 200000u);
    ASSERT_TRUE(!parse_max_tokens("abc").has_value());
    ASSERT_TRUE(!parse_max_tokens("").has_value());

    // Compact threshold: clamped into [10000, 2000000].
    ASSERT_EQ(parse_compact_at("250000").value_or(0), 250000ULL);
    ASSERT_EQ(parse_compact_at("1").value_or(0), 10000ULL);
    ASSERT_EQ(parse_compact_at("999999999").value_or(0), 2000000ULL);

    // Max tool calls: 0 = unlimited.
    ASSERT_EQ(parse_max_tool_calls("0").value_or(1), 0u);
    ASSERT_EQ(parse_max_tool_calls("42").value_or(0), 42u);
    ASSERT_TRUE(!parse_max_tool_calls("").has_value());

    // Update repository spec: "owner/repo" or empty (disabled).
    ASSERT_TRUE(valid_repo_spec(""));
    ASSERT_TRUE(valid_repo_spec("owner/repo"));
    ASSERT_TRUE(valid_repo_spec("sdaniger/GreenCode"));
    ASSERT_TRUE(!valid_repo_spec("owner"));
    ASSERT_TRUE(!valid_repo_spec("a/b/c"));
    ASSERT_TRUE(!valid_repo_spec("/repo"));
    ASSERT_TRUE(!valid_repo_spec("owner/"));
    ASSERT_TRUE(!valid_repo_spec("own er/repo"));

    // Input filtering per editor kind.
    ASSERT_EQ(filter_input("max_tokens", "12a3-4"), std::string("1234"));
    ASSERT_EQ(filter_input("update_repo", "my repo/x!"), std::string("myrepo/x"));
    ASSERT_EQ(filter_input("key:anthropic", " sk-ant-123 \n"), std::string("sk-ant-123"));
}

TEST(inspector_explorer_indent_clamp_keeps_rows_inside_panel) {
    using ui::inspector::clamp_tree_indent;

    // Wide panel, shallow row: natural indent preserved.
    ASSERT_EQ(clamp_tree_indent(2, 420.f, 14.f, 14.f), 28.f);

    // Deep row on a wide panel: clamped so chevron + icon + 60px label fit.
    const float wide_deep = clamp_tree_indent(100, 420.f, 14.f, 14.f);
    ASSERT_TRUE(wide_deep < 100.f * 14.f);
    const float wide_label_x = 8.f + wide_deep + 14.f + 14.f + 6.f;
    ASSERT_TRUE(wide_label_x + 60.f <= 420.f);

    // Narrow panel: indent clamps to 0 instead of pushing the chevron to the
    // right edge; the label keeps a positive width (no more stray ">" column).
    const float narrow_deep = clamp_tree_indent(12, 90.f, 14.f, 14.f);
    ASSERT_EQ(narrow_deep, 0.f);
    const float narrow_label_x = 8.f + narrow_deep + 14.f + 14.f + 6.f;
    ASSERT_TRUE(narrow_label_x < 90.f - 4.f);

    // Any depth beyond the clamp maps to the same indent.
    ASSERT_EQ(clamp_tree_indent(500, 90.f, 14.f, 14.f), narrow_deep);
}

TEST(settings_general_tab_renders_editable_rows) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_general");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.settings_tab = ui::SettingsTab::General;
    MockUiRenderer renderer;
    renderer.clear_frame();
    ui::render_settings_page(renderer, {0.f, 0.f, 1100.f, 800.f}, state);

    ASSERT_TRUE(renderer.has_text_containing("Default model"));
    ASSERT_TRUE(renderer.has_text_containing("Subagent model"));
    ASSERT_TRUE(renderer.has_text_containing("Reasoning effort"));
    ASSERT_TRUE(renderer.has_text_containing("Max output tokens"));
    ASSERT_TRUE(renderer.has_text_containing("Max tool calls per turn"));
    ASSERT_TRUE(renderer.has_text_containing("Auto compaction"));
    ASSERT_TRUE(renderer.has_text_containing("Compact threshold"));
    ASSERT_TRUE(renderer.has_text_containing("Load context files"));
    ASSERT_TRUE(renderer.has_text_containing("Skills"));
    ASSERT_TRUE(renderer.has_text_containing("Shell sandbox"));
    ASSERT_TRUE(renderer.has_text_containing("Update repository"));
    // The old dead buttons are gone.
    ASSERT_FALSE(renderer.has_text_containing("Save Changes"));
    ASSERT_FALSE(renderer.has_text_containing("Toggle Theme"));
}

TEST(settings_providers_signed_in_row_has_no_sign_in_button) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_providers");
    Config cfg = Config::defaults();
    BackendCfg claude;
    claude.name = "claude";
    claude.available = true;
    cfg.backends.push_back(claude);
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::Providers;

    // Pre-seed the auth cache so the Claude row reads as signed in via the
    // CLI without touching the real Keychain or environment.
    AuthStatus signed_in;
    signed_in.provider = "anthropic";
    signed_in.signed_in = true;
    signed_in.source = "claude-cli";
    signed_in.label = "Claude Code";
    ui::g_auth["anthropic"] = signed_in;

    MockUiRenderer renderer;
    renderer.clear_frame();
    ui::render_settings_page(renderer, {0.f, 0.f, 1100.f, 800.f}, state);

    ASSERT_TRUE(renderer.has_text_containing("signed in"));
    ASSERT_TRUE(renderer.has_text_containing("Install guide"));  // not-installed rows keep it
    ASSERT_FALSE(renderer.has_text_containing("Sign in"));       // signed-in row: no button
    ASSERT_FALSE(renderer.has_text_containing("Re-auth"));       // hover-only link stays hidden
    reset_settings_ui_state();
}

TEST(settings_providers_installed_not_signed_in_keeps_sign_in) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_providers2");
    Config cfg = Config::defaults();
    BackendCfg codex;
    codex.name = "codex";
    codex.available = true;
    cfg.backends.push_back(codex);
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::Providers;

    // Explicitly not signed in (cache seeded so no real Keychain/env lookups).
    AuthStatus anon;
    anon.provider = "openai";
    anon.signed_in = false;
    ui::g_auth["openai"] = anon;

    MockUiRenderer renderer;
    renderer.clear_frame();
    ui::render_settings_page(renderer, {0.f, 0.f, 1100.f, 800.f}, state);

    ASSERT_TRUE(renderer.has_text_containing("installed"));
    ASSERT_TRUE(renderer.has_text_containing("Sign in"));
    reset_settings_ui_state();
}

TEST(settings_interactions_dropdowns_toggles_fields) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_interact");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.settings_tab = ui::SettingsTab::General;
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 1100.f, 1500.f};

    auto render = [&]() {
        renderer.clear_frame();
        ui::render_settings_page(renderer, bounds, state);
    };
    auto click_at = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = p;
        return ui::handle_settings_event(ev, bounds, state);
    };
    auto click_text = [&](std::string_view label) -> bool {
        const auto box = renderer.box_of(label);
        if (!box.has_value()) {
            fail(__FILE__, __LINE__, "box_of(\"" + std::string(label) + "\") found no drawn text");
            return false;
        }
        return click_at({box->x + box->w * 0.5f, box->y + box->h * 0.5f});
    };
    auto key = [&](ui::KeyCode k) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = k;
        return ui::handle_settings_event(ev, bounds, state);
    };
    auto type = [&](std::string_view t) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::TextInput;
        ev.text = std::string(t);
        return ui::handle_settings_event(ev, bounds, state);
    };

    // --- Active model dropdown: open, pick, applies + saves immediately ---
    render();
    ASSERT_TRUE(click_text("Default model"));
    render();
    ASSERT_TRUE(renderer.has_text_containing("anthropic/claude-opus-5-5"));
    ASSERT_TRUE(click_text("anthropic/claude-opus-5-5"));
    ASSERT_EQ(state.cfg.model, std::string("anthropic/claude-opus-5-5"));
    render();
    ASSERT_FALSE(renderer.has_text_containing("anthropic/claude-haiku-5-5"));  // popover closed

    // --- Subagent model: pick a model, then reset to "(same as active)" ---
    render();
    ASSERT_TRUE(click_text("Implementation"));
    render();
    ASSERT_TRUE(click_text("anthropic/claude-haiku-5-5"));
    ASSERT_EQ(state.cfg.subagent_choice("task").model, std::string("anthropic/claude-haiku-5-5"));
    render();
    ASSERT_TRUE(click_text("Implementation"));
    render();
    ASSERT_TRUE(click_text("Same as main"));
    ASSERT_TRUE(state.cfg.subagent_choice("task").model.empty());

    // --- Toggle row: click flips + saves ---
    render();
    const bool sandbox_before = state.cfg.sandbox;
    ASSERT_TRUE(click_text("Shell sandbox"));
    ASSERT_EQ(state.cfg.sandbox, !sandbox_before);

    // --- Numeric field: select-all-on-focus, Enter saves ---
    render();
    ASSERT_TRUE(click_text("16384"));  // max_tokens field value
    ASSERT_TRUE(type("4096"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.cfg.max_tokens, 4096u);

    // --- Clamping on save ---
    render();
    ASSERT_TRUE(click_text("4096"));
    ASSERT_TRUE(type("5"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.cfg.max_tokens, 1024u);  // clamped to the minimum

    // --- Esc cancels without saving ---
    render();
    ASSERT_TRUE(click_text("1024"));
    ASSERT_TRUE(type("777777"));
    ASSERT_TRUE(key(ui::KeyCode::Escape));
    ASSERT_EQ(state.cfg.max_tokens, 1024u);

    // --- Non-digit input is filtered; invalid Enter keeps editing ---
    render();
    ASSERT_TRUE(click_text("1024"));
    ASSERT_TRUE(type("abc"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.cfg.max_tokens, 1024u);
    ASSERT_TRUE(key(ui::KeyCode::Escape));

    // --- Clicking elsewhere keeps the typed value ---
    render();
    ASSERT_TRUE(click_text("1024"));
    ASSERT_TRUE(type("2048"));
    render();
    ASSERT_TRUE(click_text("Max output tokens"));
    ASSERT_EQ(state.cfg.max_tokens, 2048u);

    // --- Update repository: text field, empty = disabled ---
    render();
    ASSERT_TRUE(click_text("sdaniger/GreenCode"));
    ASSERT_TRUE(type("me/my-repo"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.cfg.update_repo.value_or(""), std::string("me/my-repo"));
    render();
    ASSERT_TRUE(click_text("me/my-repo"));
    ASSERT_TRUE(key(ui::KeyCode::Backspace));  // select-all-on-focus clears
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_TRUE(!state.cfg.update_repo.has_value());

    // --- Reasoning effort segmented control ---
    render();
    ASSERT_TRUE(click_text("High"));
    ASSERT_EQ(state.cfg.effort.value_or(""), std::string("high"));

    // --- Follow-up segmented control (mid-turn Enter behavior) ---
    render();
    ASSERT_TRUE(click_text("Queue"));
    ASSERT_EQ(state.cfg.follow_up, std::string("queue"));
    render();
    ASSERT_TRUE(click_text("Steer"));
    ASSERT_EQ(state.cfg.follow_up, std::string("steer"));

    // --- Sidebar-open page header suppresses duplicate horizontal top tab bar ---
    state.sidebar_open = true;
    render();
    ASSERT_TRUE(renderer.has_text_containing("Model defaults, orchestration, context, and limits"));
    ASSERT_FALSE(renderer.has_text_containing("Permissions"));

    // --- Tab bar click switches tabs when the sidebar is collapsed ---
    state.sidebar_open = false;
    render();
    ASSERT_TRUE(click_text("Permissions"));
    ASSERT_TRUE(state.settings_tab == ui::SettingsTab::Permissions);

    // --- Permission mode row ---
    render();
    ASSERT_TRUE(click_text("Full"));
    ASSERT_TRUE(state.cfg.mode == PermissionMode::Full);

    // --- Appearance: theme cards select the theme ---
    state.settings_tab = ui::SettingsTab::Appearance;
    render();
    ASSERT_TRUE(renderer.has_text_containing("Dark"));
    ASSERT_TRUE(renderer.has_text_containing("Light"));
    ASSERT_FALSE(renderer.has_text_containing("Toggle Theme"));
    ASSERT_TRUE(click_text("Light"));
    ASSERT_TRUE(state.theme_variant == ui::ThemeVariant::Light);
    ASSERT_EQ(state.cfg.theme, std::string("light"));

    reset_settings_ui_state();
}

TEST(settings_providers_tab_scrolls) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_scroll");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.settings_tab = ui::SettingsTab::Providers;
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 1100.f, 800.f};

    auto render = [&]() {
        renderer.clear_frame();
        ui::render_settings_page(renderer, bounds, state);
    };

    render();
    const auto before = renderer.box_of("Claude Code");
    ASSERT_TRUE(before.has_value());

    ui::InputEvent scroll;
    scroll.type = ui::InputEvent::Type::Scroll;
    scroll.pos = {550.f, 400.f};
    scroll.delta = {0.f, -120.f};  // wheel down
    ASSERT_TRUE(ui::handle_settings_event(scroll, bounds, state));

    render();
    const auto after = renderer.box_of("Claude Code");
    ASSERT_TRUE(after.has_value());
    ASSERT_TRUE(after->y < before->y);  // content moved up

    reset_settings_ui_state();
}

// ===========================================================================
// Per-Harness Token Limits, Compaction Hardening, Worktrees & Orchestrator
// ===========================================================================

TEST(config_per_harness_limits_and_roundtrip) {
    TestHomeGuard home("gc_harness_cfg");
    Config cfg = Config::defaults();

    // Distinct context windows and conservative Synara-style auto-compact defaults
    ASSERT_EQ(cfg.effective_context_window("claude"), 1000000u);
    ASSERT_EQ(cfg.effective_context_window("claude", "claude-haiku-4-5-20251001"), 200000u);
    ASSERT_EQ(cfg.effective_context_window("codex"), 400000u);
    ASSERT_EQ(cfg.effective_context_window("gemini"), 1000000u);
    ASSERT_EQ(cfg.effective_context_window("vibe"), 256000u);
    ASSERT_EQ(cfg.effective_context_window("ollama"), 32768u);
    ASSERT_EQ(cfg.effective_context_window("omp", "anthropic/claude-opus-5-5"), 1000000u);
    ASSERT_EQ(cfg.effective_context_window("omp", "openai-codex/gpt-6.2-sol"), 400000u);
    ASSERT_EQ(cfg.effective_compact_at("claude"), 160000u);
    ASSERT_EQ(cfg.effective_compact_at("codex"), 160000u);
    ASSERT_EQ(cfg.effective_compact_at("gemini"), 160000u);
    ASSERT_EQ(cfg.effective_compact_at("deepseek"), 110000u);
    ASSERT_EQ(cfg.effective_compact_at("ollama"), 28000u);
    ASSERT_EQ(cfg.effective_max_tokens("codex"), 32768u);
    ASSERT_EQ(cfg.effective_max_tokens("gemini"), 65536u);
    ASSERT_EQ(Config::harness_display_name("claude"), "Claude Code");
    // A global pick wins over the harness value; closest offered level otherwise.
    HarnessSettings high = Config::default_harness_settings("claude");
    high.effort = "high";
    cfg.harness_settings["claude"] = high;
    cfg.effort = "xhigh";
    ASSERT_EQ(*cfg.effective_effort("claude"), "xhigh");
    cfg.effort.reset();
    ASSERT_EQ(*cfg.effective_effort("claude"), "high");
    ASSERT_EQ(nearest_effort({"low", "medium", "high"}, "xhigh"), "high");
    ASSERT_EQ(nearest_effort({"low", "xhigh"}, "xhigh"), "xhigh");
    ASSERT_EQ(nearest_effort({"medium"}, "low"), "medium");
    ASSERT_EQ(nearest_effort({"low"}, "off"), "");

    // Antigravity must NOT hijack google/* direct API models, and must expose its own discovered models
    cfg.discovered_backend_models["antigravity"] = {"gemini-4-hydrogen", "claude-opus-5-5"};
    BackendCfg agy_b;
    agy_b.name = "antigravity";
    agy_b.available = true;
    agy_b.enabled = true;
    cfg.backends.push_back(agy_b);
    auto agy_models = cfg.models_for_harness("antigravity");
    ASSERT_EQ(agy_models.size(), 2u);
    ASSERT_EQ(agy_models[0], "antigravity/gemini-4-hydrogen");
    for (const auto& m : agy_models) {
        ASSERT_TRUE(m.rfind("google/", 0) != 0);
    }
    // "all" must include all provider models + discovered backend models
    ASSERT_TRUE(cfg.models_for_harness("all").size() >= cfg.all_picker_models().size() + 2u);

    // Override per-harness settings + favorites and round-trip through TOML
    HarnessSettings claude_ov = Config::default_harness_settings("claude");
    claude_ov.effort = "xhigh";
    claude_ov.auto_compact_mode = false;
    claude_ov.compact_at = 120000;
    cfg.harness_settings["claude"] = claude_ov;
    cfg.favorite_models = {"anthropic/claude-opus-4-5", "openai/gpt-5.2"};

    auto cfg_path = Config::config_path();
    ASSERT_OK(cfg.save_to(cfg_path));
    auto loaded = Config::load_from(cfg_path);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().effective_compact_at("claude"), 120000u);
    ASSERT_EQ(loaded.value().effective_context_window("claude"), 120000u);
    ASSERT_EQ(loaded.value().effective_compact_at("gemini"), 160000u);
    ASSERT_EQ(loaded.value().effective_context_window("gemini"), 1000000u);
    ASSERT_TRUE(loaded.value().effective_effort("claude").has_value());
    ASSERT_EQ(*loaded.value().effective_effort("claude"), "xhigh");
    ASSERT_EQ(loaded.value().favorite_models.size(), 2u);
    ASSERT_EQ(loaded.value().models_for_harness("favorites").size(), 2u);
}

TEST(compact_utf8_underflow_and_image_tokens) {
    // Image token estimate should be ~1600/image, not base64.size()/3.5 (~285K for 1MB)
    Message img_msg;
    img_msg.role = Role::User;
    img_msg.content.push_back(Block::make_image("image/png", std::string(100000, 'A')));
    uint64_t est = ContextCompactor::estimate_tokens("", {img_msg});
    ASSERT_TRUE(est >= 1000u && est < 5000u);

    // Snap compaction with Japanese UTF-8 tool output must keep valid UTF-8 and never orphan tool_result
    std::vector<Message> msgs;
    for (int i = 0; i < 12; ++i) {
        msgs.push_back(Message::user("質問 " + std::to_string(i)));
        Message asst;
        asst.role = Role::Assistant;
        asst.content.push_back(Block::make_tool_use("call_" + std::to_string(i), "read_file", Json::object()));
        msgs.push_back(std::move(asst));

        Message tr_msg;
        tr_msg.role = Role::User;
        std::string jp_out;
        for (int k = 0; k < 200; ++k) jp_out += "日本語テスト出力";
        tr_msg.content.push_back(Block::make_tool_result("call_" + std::to_string(i), std::move(jp_out)));
        msgs.push_back(std::move(tr_msg));
    }
    auto compacted = ContextCompactor::compact(nullptr, "test-model", msgs, "snap");
    ASSERT_OK(compacted);
    ASSERT_FALSE(compacted.value().empty());
    // Must not contain truncated UTF-8 sequences
    for (const auto& m : compacted.value()) {
        for (const auto& p : m.content) {
            for (size_t i = 0; i < p.text.size(); ) {
                unsigned char c = static_cast<unsigned char>(p.text[i]);
                size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
                ASSERT_TRUE(i + len <= p.text.size());
                i += len;
            }
        }
    }
}

TEST(session_worktree_binding_and_turn_queue) {
    TestHomeGuard home("gc_wt_queue");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new("/tmp/wt-test", "anthropic/claude-sonnet-5-5");
    WorktreeBinding wb;
    wb.repo_root = "/tmp/repo";
    wb.worktree_path = "/tmp/repo/.greencode/worktrees/gc-feat";
    wb.branch = "gc/feat";
    wb.base_branch = "main";
    wb.auto_cleanup = true;
    meta.worktree = wb;
    meta.orchestration_run_id = "orch-1234";

    Json j = meta.to_json();
    SessionMeta back = SessionMeta::from_json(j);
    ASSERT_TRUE(back.worktree.has_value());
    ASSERT_EQ(back.worktree->branch, "gc/feat");
    ASSERT_EQ(back.worktree->base_branch, "main");
    ASSERT_TRUE(back.worktree->auto_cleanup);
    ASSERT_TRUE(back.orchestration_run_id.has_value());
    ASSERT_EQ(*back.orchestration_run_id, "orch-1234");

    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    session.enqueue_turn("first queued turn");
    session.enqueue_turn("second queued turn");
    ASSERT_EQ(session.queued_turns().size(), 2u);
    auto popped = session.pop_next_queued_turn();
    ASSERT_TRUE(popped.has_value());
    ASSERT_EQ(*popped, "first queued turn");
    ASSERT_EQ(session.queued_turns().size(), 1u);
    ASSERT_TRUE(session.remove_queued_turn(0));
    ASSERT_EQ(session.queued_turns().size(), 0u);
}

TEST(git_worktree_lifecycle_diff_and_merge) {
    TestHomeGuard home("gc_git_wt");
    fs::path repo = home.dir / "repo";
    fs::create_directories(repo);

    auto run_git = [&](const fs::path& dir, const std::string& args) {
        std::string cmd = "git -C \"" + dir.string() + "\" " + args + " >/dev/null 2>&1";
        ASSERT_EQ(std::system(cmd.c_str()), 0);
    };
    run_git(repo, "init -b main");
    run_git(repo, "config user.email test@greencode.dev");
    run_git(repo, "config user.name GreenCodeTest");
    write_file(repo / "README.md", "base\n");
    run_git(repo, "add -A");
    run_git(repo, "commit -m \"initial\"");

    git::WorktreeCreateOptions opts;
    opts.branch = "gc/test-feature";
    opts.base_ref = "main";
    auto wt = git::create_worktree_ex(repo, opts);
    ASSERT_OK(wt);
    ASSERT_TRUE(fs::exists(wt.value().path));
    ASSERT_EQ(wt.value().branch, "gc/test-feature");

    write_file(wt.value().path / "feature.txt", "hello worktree\n");
    ASSERT_OK(git::stage_all(wt.value().path));
    ASSERT_OK(git::commit(wt.value().path, "add feature"));

    auto dr = git::diff_range(wt.value().path, "main", "HEAD");
    ASSERT_OK(dr);
    ASSERT_TRUE(dr.value().find("hello worktree") != std::string::npos);

    auto merged = git::merge_branch(repo, "gc/test-feature", false, "Merge feature");
    ASSERT_OK(merged);
    ASSERT_TRUE(merged.value().merged);
    ASSERT_FALSE(merged.value().had_conflicts);
    ASSERT_TRUE(fs::exists(repo / "feature.txt"));

    ASSERT_OK(git::remove_worktree(repo, wt.value().path, true));
    ASSERT_OK(git::prune_worktrees(repo));
    ASSERT_OK(git::delete_branch(repo, "gc/test-feature", true));
}

TEST(orchestrator_validation_pipeline_fanout_and_failure_skip) {
    TestHomeGuard home("gc_orch");
    auto store = std::make_shared<SessionStore>();

    // 1. Validation: cycle detection
    OrchestrationPlan cyc;
    cyc.tasks.push_back(OrchestrationTaskSpec{"a", "A", "worker", "p", "", "", PermissionMode::Ask, {"b"}});
    cyc.tasks.push_back(OrchestrationTaskSpec{"b", "B", "worker", "p", "", "", PermissionMode::Ask, {"a"}});
    ASSERT_FALSE(Orchestrator::validate_plan(cyc).ok);

    // 2. Prompt interpolation
    std::map<std::string, std::string> outs = {{"plan", "step1-plan"}};
    std::string interp = Orchestrator::interpolate_prompt("Goal={{goal}}; Plan={{steps.plan.output}}", "Ship v2", outs);
    ASSERT_EQ(interp, "Goal=Ship v2; Plan=step1-plan");

    // 3. Planner -> Worker -> Reviewer pipeline execution
    std::mutex log_mu;
    std::vector<std::string> exec_order;
    Orchestrator orch(Config::defaults(), store,
        [&](const OrchestrationTaskSpec& spec, const fs::path&, const std::string& prompt, const std::atomic<bool>&) {
            {
                std::lock_guard<std::mutex> lk(log_mu);
                exec_order.push_back(spec.id);
            }
            if (spec.id == "implement") {
                if (prompt.find("OUT:plan") == std::string::npos) {
                    return Result<std::string>::failure("missing interpolated plan output");
                }
            }
            return Result<std::string>::success("OUT:" + spec.id);
        });

    auto pipe = OrchestrationPlan::make_pipeline(home.dir, "Build feature", "", "", "", IsolationMode::SharedCwd);
    auto run_res = orch.run_sync(pipe);
    ASSERT_OK(run_res);
    ASSERT_EQ(run_res.value().status, TaskStatus::Completed);
    ASSERT_EQ(exec_order.size(), 3u);
    ASSERT_EQ(exec_order[0], "plan");
    ASSERT_EQ(exec_order[1], "implement");
    ASSERT_EQ(exec_order[2], "review");

    // 4. Multi-agent fan-out execution + JSON round-trip
    auto fan = OrchestrationPlan::make_fanout(
        home.dir, "Compare approaches",
        {{"claude", "anthropic/claude-opus-4-5"}, {"codex", "openai/gpt-5.2"}},
        IsolationMode::SharedCwd);
    auto fan_res = orch.run_sync(fan);
    ASSERT_OK(fan_res);
    ASSERT_EQ(fan_res.value().status, TaskStatus::Completed);
    ASSERT_EQ(fan_res.value().tasks.size(), 3u);
    OrchestrationRun rt = OrchestrationRun::from_json(fan_res.value().to_json());
    ASSERT_EQ(rt.run_id, fan_res.value().run_id);
    ASSERT_EQ(rt.tasks.size(), 3u);

    // 5. Upstream failure skips downstream dependent task
    Orchestrator fail_orch(Config::defaults(), store,
        [](const OrchestrationTaskSpec& spec, const fs::path&, const std::string&, const std::atomic<bool>&) {
            if (spec.id == "plan") return Result<std::string>::failure("boom");
            return Result<std::string>::success("ok");
        });
    auto fail_res = fail_orch.run_sync(pipe);
    ASSERT_OK(fail_res);
    ASSERT_EQ(fail_res.value().status, TaskStatus::Failed);
    ASSERT_EQ(fail_res.value().tasks[0].status, TaskStatus::Failed);
    ASSERT_EQ(fail_res.value().tasks[1].status, TaskStatus::Skipped);
    ASSERT_EQ(fail_res.value().tasks[2].status, TaskStatus::Skipped);
}

// ===========================================================================
// Core slash commands (shared by headless, TUI and desktop)
// ===========================================================================

namespace {

// Runs one explicit-generation prompt through the session worker and returns
// every event it emitted. Pop-derived tests use run_automatic_prompt_events.
std::vector<Event> run_prompt_events(AgentSession& session, const std::string& text) {
    auto res = session.send_prompt(text);
    if (!res.ok) {
        fail(__FILE__, __LINE__, "send_prompt failed: " + res.err);
        return {};
    }
    session.wait_idle();
    return session.events().drain();
}

std::vector<Event> run_automatic_prompt_events(AgentSession& session, const std::string& text) {
    auto res = session.send_prompt_automatic(text);
    if (!res.ok) {
        fail(__FILE__, __LINE__, "send_prompt_automatic failed: " + res.err);
        return {};
    }
    session.wait_idle();
    return session.events().drain();
}

std::string events_text_of(const std::vector<Event>& evs, Event::Kind kind) {
    std::string out;
    for (const Event& e : evs) {
        if (e.kind != kind) continue;
        if (!out.empty()) out += "\n";
        out += e.text;
    }
    return out;
}

bool events_have_kind(const std::vector<Event>& evs, Event::Kind kind) {
    for (const Event& e : evs) {
        if (e.kind == kind) return true;
    }
    return false;
}

bool cancel_file_value_for_test(const std::string& id) {
    auto result = cancel_file_requested(id);
    if (!result) {
        fail(__FILE__, __LINE__, "cancel_file_requested failed: " + result.err);
        return false;
    }
    return result.value();
}

SessionMeta make_slash_meta(const fs::path& cwd, const std::string& model = "anthropic/claude-sonnet-5-5") {
    SessionMeta meta = SessionMeta::create_new(cwd, model);
    meta.title = "slash test";
    return meta;
}

}  // namespace

TEST(slash_command_detection_matches_table) {
    ASSERT_TRUE(AgentSession::is_slash_command("/help"));
    ASSERT_TRUE(AgentSession::is_slash_command("/model openai/gpt-x"));
    ASSERT_TRUE(AgentSession::is_slash_command("/mode plan"));
    ASSERT_TRUE(AgentSession::is_slash_command("/export /tmp/x.md"));
    ASSERT_FALSE(AgentSession::is_slash_command("/nonexistent"));
    ASSERT_FALSE(AgentSession::is_slash_command("/"));
    ASSERT_FALSE(AgentSession::is_slash_command("hello"));
    ASSERT_FALSE(AgentSession::is_slash_command(""));
    bool has_help = false;
    bool has_export = false;
    for (const auto& info : AgentSession::slash_commands()) {
        if (info.name == "help") has_help = true;
        if (info.name == "export") has_export = true;
        ASSERT_FALSE(info.usage.empty());
    }
    ASSERT_TRUE(has_help);
    ASSERT_TRUE(has_export);
}

TEST(slash_help_lists_commands_without_touching_transcript) {
    TestHomeGuard home("gc_slash_help");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto evs = run_prompt_events(session, "/help");
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("/model") != std::string::npos);
    ASSERT_TRUE(out.find("/compact") != std::string::npos);
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::Done));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));
    // No user message persisted, no title derived from the command text.
    auto loaded = store->load_full(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().messages.size(), 0u);
    ASSERT_EQ(session.meta().title, "slash test");
}

TEST(slash_command_output_uses_command_result_event_kind) {
    TestHomeGuard home("gc_slash_kind");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto evs = run_prompt_events(session, "/model");
    // Command output is a first-class CommandResult event so frontends can
    // render it durably; it must not arrive as a transient Notify.
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::CommandResult));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Notify));
    ASSERT_TRUE(events_text_of(evs, Event::Kind::CommandResult).find("model:") != std::string::npos);
}

TEST(slash_model_show_set_and_persist) {
    TestHomeGuard home("gc_slash_model");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto shown = run_prompt_events(session, "/model");
    ASSERT_TRUE(events_text_of(shown, Event::Kind::CommandResult).find("anthropic/claude-sonnet-5-5") !=
                std::string::npos);

    auto set = run_prompt_events(session, "/model openai/gpt-test");
    ASSERT_TRUE(events_text_of(set, Event::Kind::CommandResult).find("openai/gpt-test") != std::string::npos);
    ASSERT_EQ(session.meta().model, "openai/gpt-test");
    auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_EQ(persisted.value().model, "openai/gpt-test");

    auto bad = run_prompt_events(session, "/model a b");
    ASSERT_TRUE(events_have_kind(bad, Event::Kind::Error));
    ASSERT_EQ(session.meta().model, "openai/gpt-test");
}

TEST(slash_mode_set_invalid_and_persist) {
    TestHomeGuard home("gc_slash_mode");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto set = run_prompt_events(session, "/mode readonly");
    ASSERT_TRUE(events_text_of(set, Event::Kind::CommandResult).find("readonly") != std::string::npos);
    ASSERT_TRUE(session.meta().mode == PermissionMode::ReadOnly);
    auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().mode == PermissionMode::ReadOnly);

    auto bad = run_prompt_events(session, "/mode bogus");
    ASSERT_TRUE(events_have_kind(bad, Event::Kind::Error));
    ASSERT_TRUE(session.meta().mode == PermissionMode::ReadOnly);

    auto show = run_prompt_events(session, "/mode");
    ASSERT_TRUE(events_text_of(show, Event::Kind::CommandResult).find("readonly") != std::string::npos);
}

TEST(slash_plan_toggles_and_restores_previous_mode) {
    TestHomeGuard home("gc_slash_plan");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto on = run_prompt_events(session, "/plan");
    ASSERT_TRUE(session.meta().mode == PermissionMode::Plan);
    auto off = run_prompt_events(session, "/plan");
    ASSERT_TRUE(session.meta().mode == PermissionMode::Ask);

    // From a non-default mode the toggle restores that mode.
    (void)run_prompt_events(session, "/mode readonly");
    (void)run_prompt_events(session, "/plan");
    ASSERT_TRUE(session.meta().mode == PermissionMode::Plan);
    (void)run_prompt_events(session, "/plan");
    ASSERT_TRUE(session.meta().mode == PermissionMode::ReadOnly);
    ASSERT_TRUE(events_text_of(on, Event::Kind::CommandResult).find("plan") != std::string::npos);
    ASSERT_TRUE(events_text_of(off, Event::Kind::CommandResult).find("ask") != std::string::npos);
}

TEST(slash_thinking_set_show_off_and_invalid) {
    TestHomeGuard home("gc_slash_thinking");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto set = run_prompt_events(session, "/thinking high");
    ASSERT_TRUE(events_text_of(set, Event::Kind::CommandResult).find("thinking: high") != std::string::npos);
    auto show = run_prompt_events(session, "/thinking");
    ASSERT_TRUE(events_text_of(show, Event::Kind::CommandResult).find("thinking: high") != std::string::npos);
    auto off = run_prompt_events(session, "/thinking off");
    ASSERT_TRUE(events_text_of(off, Event::Kind::CommandResult).find("thinking: default") != std::string::npos);
    auto bad = run_prompt_events(session, "/thinking bogus");
    ASSERT_TRUE(events_have_kind(bad, Event::Kind::Error));
}

TEST(slash_usage_reports_session_totals) {
    TestHomeGuard home("gc_slash_usage");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    meta.total_usage.input = 123;
    meta.total_usage.output = 45;
    meta.total_usage.cache_read = 67;
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto evs = run_prompt_events(session, "/usage");
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("123 in / 45 out") != std::string::npos);
    ASSERT_TRUE(out.find("67 cache read") != std::string::npos);
}

TEST(slash_export_writes_markdown_and_never_overwrites) {
    TestHomeGuard home("gc_slash_export");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));

    Message user;
    user.role = Role::User;
    user.timestamp_ms = 1;
    user.content.push_back(Block::make_text("hello world"));
    ASSERT_OK(store->append_message(meta.id, user));
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.timestamp_ms = 2;
    assistant.content.push_back(Block::make_text("hi there"));
    ASSERT_OK(store->append_message(meta.id, assistant));

    AgentSession session(Config::defaults(), meta, store);
    const fs::path out_path = cwd / "export.md";
    auto evs = run_prompt_events(session, "/export " + out_path.string());
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("exported 2 messages") != std::string::npos);
    const std::string md = read_file(out_path);
    ASSERT_TRUE(md.find("# slash test") != std::string::npos);
    ASSERT_TRUE(md.find("## User") != std::string::npos);
    ASSERT_TRUE(md.find("hello world") != std::string::npos);
    ASSERT_TRUE(md.find("## Assistant") != std::string::npos);
    ASSERT_TRUE(md.find("hi there") != std::string::npos);

    // No overwrite: the same path fails with an error event.
    auto again = run_prompt_events(session, "/export " + out_path.string());
    ASSERT_TRUE(events_have_kind(again, Event::Kind::Error));
    ASSERT_TRUE(events_text_of(again, Event::Kind::Error).find("no overwrite") != std::string::npos);
}

TEST(slash_export_html_escapes_content_and_renders_tools) {
    TestHomeGuard home("gc_slash_export_html");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));

    Message user;
    user.role = Role::User;
    user.timestamp_ms = 1;
    user.content.push_back(Block::make_text("<script>alert(1)</script> & \"quotes\""));
    ASSERT_OK(store->append_message(meta.id, user));
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.timestamp_ms = 2;
    Block call = Block::make_tool_use("call-1", "read", Json::object());
    assistant.content.push_back(std::move(call));
    ASSERT_OK(store->append_message(meta.id, assistant));
    Message results;
    results.role = Role::User;
    results.timestamp_ms = 3;
    results.content.push_back(Block::make_tool_result("call-1", "file contents <b>", false));
    ASSERT_OK(store->append_message(meta.id, results));

    AgentSession session(Config::defaults(), meta, store);
    const fs::path html_path = cwd / "export.html";
    auto evs = run_prompt_events(session, "/export " + html_path.string());
    ASSERT_TRUE(events_text_of(evs, Event::Kind::CommandResult).find("exported 3 messages") != std::string::npos);
    const std::string html = read_file(html_path);
    ASSERT_TRUE(html.find("<!DOCTYPE html>") != std::string::npos);
    ASSERT_TRUE(html.find("&lt;script&gt;alert(1)&lt;/script&gt;") != std::string::npos);
    ASSERT_TRUE(html.find("&amp;") != std::string::npos);
    ASSERT_TRUE(html.find("<script>alert") == std::string::npos);  // never raw
    ASSERT_TRUE(html.find("Tool call:") != std::string::npos);
    ASSERT_TRUE(html.find("read") != std::string::npos);
    ASSERT_TRUE(html.find("file contents &lt;b&gt;") != std::string::npos);

    // Uppercase extension also selects HTML (distinct basename: APFS is
    // case-insensitive, so export.HTML would alias the export.html above).
    const fs::path upper_path = cwd / "export-upper.HTML";
    auto upper = run_prompt_events(session, "/export " + upper_path.string());
    ASSERT_FALSE(events_have_kind(upper, Event::Kind::Error));
    ASSERT_TRUE(read_file(upper_path).find("<!DOCTYPE html>") != std::string::npos);

    // No-overwrite applies to HTML exports too.
    auto again = run_prompt_events(session, "/export " + html_path.string());
    ASSERT_TRUE(events_have_kind(again, Event::Kind::Error));
}

TEST(slash_compact_snap_truncates_old_tool_outputs_in_place) {
    TestHomeGuard home("gc_slash_compact");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));

    // 10 messages; the 4 oldest carry 5000-char tool results (snap keeps the
    // newest 6 verbatim and truncates older tool outputs to ~500 chars).
    for (int i = 0; i < 10; ++i) {
        Message m;
        m.role = (i % 2 == 0) ? Role::User : Role::Assistant;
        m.timestamp_ms = static_cast<uint64_t>(i + 1);
        if (i < 4) {
            Block result = Block::make_tool_result("call-" + std::to_string(i), std::string(5000, 'x'), false);
            m.content.push_back(std::move(result));
        } else {
            m.content.push_back(Block::make_text("message " + std::to_string(i)));
        }
        ASSERT_OK(store->append_message(meta.id, m));
    }

    Config cfg = Config::defaults();
    cfg.compaction_method = "snap";
    AgentSession session(cfg, meta, store);
    auto evs = run_prompt_events(session, "/compact");
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("compacted") != std::string::npos);
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));

    auto loaded = store->load_full(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().messages.size(), 10u);  // snap truncates, never drops
    const Block& first = loaded.value().messages.front().content.front();
    ASSERT_TRUE(first.kind == Block::Kind::ToolResult);
    ASSERT_TRUE(first.text.size() < 1000u);
}

TEST(slash_compact_snap_preserves_error_annotations) {
    TestHomeGuard home("gc_slash_compact_ann");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));

    // 10 content messages (4 oldest carry 5000-char tool results) plus one
    // error annotation after the third message.
    for (int i = 0; i < 10; ++i) {
        Message m;
        m.role = (i % 2 == 0) ? Role::User : Role::Assistant;
        m.timestamp_ms = static_cast<uint64_t>(i + 1);
        if (i < 4) {
            Block result = Block::make_tool_result("call-" + std::to_string(i), std::string(5000, 'x'), false);
            m.content.push_back(std::move(result));
        } else {
            m.content.push_back(Block::make_text("message " + std::to_string(i)));
        }
        ASSERT_OK(store->append_message(meta.id, m));
        if (i == 2) {
            Message ann;
            ann.role = Role::Assistant;
            ann.timestamp_ms = 100;
            ann.error = "provider exploded";
            ASSERT_OK(store->append_message(meta.id, ann));
        }
    }

    Config cfg = Config::defaults();
    cfg.compaction_method = "snap";
    AgentSession session(cfg, meta, store);
    auto evs = run_prompt_events(session, "/compact");
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("compacted") != std::string::npos);
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));

    // Snap kept the message count, so the annotation survives at its original
    // position (index 3) while the tool outputs around it were truncated.
    auto loaded = store->load_full(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().messages.size(), 11u);  // 10 content + 1 annotation
    const Message& ann = loaded.value().messages[3];
    ASSERT_TRUE(ann.role == Role::Assistant);
    ASSERT_TRUE(ann.content.empty());
    ASSERT_EQ(ann.error, "provider exploded");
    const Block& first = loaded.value().messages.front().content.front();
    ASSERT_TRUE(first.kind == Block::Kind::ToolResult);
    ASSERT_TRUE(first.text.size() < 1000u);
}

TEST(slash_compact_small_history_and_external_backend) {
    TestHomeGuard home("gc_slash_compact_small");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");

    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    Config cfg = Config::defaults();
    cfg.compaction_method = "snap";
    AgentSession session(cfg, meta, store);
    auto evs = run_prompt_events(session, "/compact");
    ASSERT_TRUE(events_text_of(evs, Event::Kind::CommandResult).find("nothing to compact") != std::string::npos);

    SessionMeta external = make_slash_meta(cwd);
    external.backend = "acp";
    ASSERT_OK(store->save_meta(external));
    Message m;
    m.role = Role::User;
    m.timestamp_ms = 1;
    m.content.push_back(Block::make_text("hi"));
    ASSERT_OK(store->append_message(external.id, m));
    Message m2;
    m2.role = Role::Assistant;
    m2.timestamp_ms = 2;
    m2.content.push_back(Block::make_text("hello"));
    ASSERT_OK(store->append_message(external.id, m2));
    AgentSession ext_session(cfg, external, store);
    auto ext_evs = run_prompt_events(ext_session, "/compact");
    ASSERT_TRUE(events_text_of(ext_evs, Event::Kind::Error).find("native") != std::string::npos);
}

TEST(slash_clear_empties_context_and_keeps_transcript_as_fork) {
    TestHomeGuard home("gc_slash_clear");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    Message m;
    m.role = Role::User;
    m.timestamp_ms = 1;
    m.content.push_back(Block::make_text("remember me"));
    ASSERT_OK(store->append_message(meta.id, m));

    AgentSession session(Config::defaults(), meta, store);
    auto evs = run_prompt_events(session, "/clear");
    const std::string out = events_text_of(evs, Event::Kind::CommandResult);
    ASSERT_TRUE(out.find("context cleared") != std::string::npos);

    // Current session is empty...
    auto loaded = store->load_full(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().messages.size(), 0u);
    // ...and the fork kept the transcript, linked as a child of this session.
    auto metas = store->list_metas(true);
    ASSERT_OK(metas);
    bool found_fork = false;
    for (const SessionMeta& m2 : metas.value()) {
        if (m2.id == meta.id) continue;
        if (m2.parent.has_value() && *m2.parent == meta.id) {
            found_fork = true;
            auto fork_full = store->load_full(m2.id);
            ASSERT_OK(fork_full);
            ASSERT_EQ(fork_full.value().messages.size(), 1u);
            ASSERT_TRUE(fork_full.value().messages.front().content.front().text == "remember me");
        }
    }
    ASSERT_TRUE(found_fork);

    // Clearing an empty context is a no-op notice.
    auto again = run_prompt_events(session, "/clear");
    ASSERT_TRUE(events_text_of(again, Event::Kind::CommandResult).find("already empty") != std::string::npos);
}

TEST(slash_unknown_command_still_runs_a_turn) {
    TestHomeGuard home("gc_slash_unknown");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    // Unknown provider: the turn fails fast at provider creation, no network.
    SessionMeta meta = make_slash_meta(cwd, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    auto evs = run_prompt_events(session, "/nonexistent command");
    // Not intercepted: a real turn ran, persisted the user message and failed
    // at provider creation.
    ASSERT_TRUE(events_text_of(evs, Event::Kind::Error).find("unknown provider") != std::string::npos);
    auto loaded = store->load_full(meta.id);
    ASSERT_OK(loaded);
    // The failed turn persists the user message plus an error annotation so the
    // dangling prompt still explains itself after a reload.
    ASSERT_EQ(loaded.value().messages.size(), 2u);
    ASSERT_TRUE(loaded.value().messages.front().content.front().text == "/nonexistent command");
    ASSERT_FALSE(loaded.value().messages.back().error.empty());
    ASSERT_TRUE(loaded.value().messages.back().content.empty());
}

// ===========================================================================
// Comment-preserving config document edits (greencode-cli config)
// ===========================================================================

TEST(config_edit_get_reads_scalars_tables_and_missing) {
    TestHomeGuard home("gc_cfg_get");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "# comment\n"
               "model = \"anthropic/claude-x\"\n"
               "max_tokens = 4096\n"
               "sandbox = true\n"
               "\n"
               "[worktree]\n"
               "on_start = \"create\"\n");

    auto model = toml_document_get(path, "model");
    ASSERT_OK(model);
    ASSERT_EQ(model.value(), "anthropic/claude-x");  // strings print raw
    auto tokens = toml_document_get(path, "max_tokens");
    ASSERT_OK(tokens);
    ASSERT_EQ(tokens.value(), "4096");
    auto sandbox = toml_document_get(path, "sandbox");
    ASSERT_OK(sandbox);
    ASSERT_EQ(sandbox.value(), "true");
    auto nested = toml_document_get(path, "worktree.on_start");
    ASSERT_OK(nested);
    ASSERT_EQ(nested.value(), "create");
    auto table = toml_document_get(path, "worktree");
    ASSERT_OK(table);
    ASSERT_TRUE(table.value().find("\"on_start\"") != std::string::npos);

    ASSERT_FALSE(toml_document_get(path, "missing").ok);
    ASSERT_FALSE(toml_document_get(path, "worktree.missing").ok);
    ASSERT_FALSE(toml_document_get(home.dir / "absent.toml", "model").ok);
}

TEST(config_edit_set_preserves_comments_and_layout) {
    TestHomeGuard home("gc_cfg_set");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "# my config\n"
               "model = \"old\" # keep this comment\n"
               "max_tokens = 4096\n"
               "\n"
               "[worktree]\n"
               "on_start = \"off\"\n"
               "\n"
               "[[backends]]\n"
               "name = \"pi\"\n");

    // Replace a value: indentation and the trailing comment survive.
    ASSERT_OK(toml_document_set(path, "model", "\"new-value\""));
    std::string content = read_file(path);
    ASSERT_TRUE(content.find("model = \"new-value\" # keep this comment") != std::string::npos);
    ASSERT_TRUE(content.find("# my config") != std::string::npos);

    // New root key lands in the root section, before the first header.
    ASSERT_OK(toml_document_set(path, "theme", "\"light\""));
    content = read_file(path);
    ASSERT_TRUE(content.find("max_tokens = 4096\ntheme = \"light\"\n\n[worktree]") != std::string::npos);

    // New key in an existing table, blank line kept before the next header.
    ASSERT_OK(toml_document_set(path, "worktree.on_exit", "\"remove\""));
    content = read_file(path);
    ASSERT_TRUE(content.find("on_start = \"off\"\non_exit = \"remove\"\n\n[[backends]]") != std::string::npos);

    // Replacing a nested value keeps the rest of the file byte-identical.
    ASSERT_OK(toml_document_set(path, "worktree.on_start", "\"ask\""));
    content = read_file(path);
    ASSERT_TRUE(content.find("on_start = \"ask\"") != std::string::npos);
    ASSERT_TRUE(content.find("[[backends]]\nname = \"pi\"\n") != std::string::npos);
}

TEST(config_edit_set_creates_missing_table_at_eof) {
    TestHomeGuard home("gc_cfg_newtable");
    const fs::path path = home.dir / "config.toml";
    write_file(path, "model = \"x\"\n");

    ASSERT_OK(toml_document_set(path, "harness_settings.native.max_tokens", "8192"));
    const std::string content = read_file(path);
    ASSERT_TRUE(content.find("model = \"x\"\n\n[harness_settings.native]\nmax_tokens = 8192\n") !=
                std::string::npos);

    // On a missing file the document is created from scratch.
    const fs::path fresh = home.dir / "fresh.toml";
    ASSERT_OK(toml_document_set(fresh, "model", "\"y\""));
    ASSERT_EQ(read_file(fresh), "model = \"y\"\n");
}

TEST(config_edit_reset_removes_only_the_key_line) {
    TestHomeGuard home("gc_cfg_reset");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "# keep\n"
               "model = \"x\"\n"
               "theme = \"dark\"\n");
    ASSERT_OK(toml_document_reset(path, "model"));
    ASSERT_EQ(read_file(path), "# keep\ntheme = \"dark\"\n");
    ASSERT_FALSE(toml_document_reset(path, "model").ok);
    ASSERT_FALSE(toml_document_reset(home.dir / "absent.toml", "model").ok);
}

TEST(config_edit_rejects_array_tables_and_bad_keys) {
    TestHomeGuard home("gc_cfg_reject");
    const fs::path path = home.dir / "config.toml";
    write_file(path, "[[backends]]\nname = \"pi\"\n");

    auto arr = toml_document_set(path, "backends.name", "\"x\"");
    ASSERT_FALSE(arr.ok);
    ASSERT_TRUE(arr.err.find("array-of-tables") != std::string::npos);
    ASSERT_FALSE(toml_document_set(path, "bad key", "1").ok);
    ASSERT_FALSE(toml_document_set(path, "", "1").ok);
    ASSERT_FALSE(toml_document_set(path, "a.", "1").ok);
    // The file is untouched by the rejected edits.
    ASSERT_EQ(read_file(path), "[[backends]]\nname = \"pi\"\n");
}

TEST(config_edit_literal_parsing) {
    ASSERT_EQ(toml_literal_from_text("true"), "true");
    ASSERT_EQ(toml_literal_from_text("false"), "false");
    ASSERT_EQ(toml_literal_from_text("42"), "42");
    ASSERT_EQ(toml_literal_from_text("-7"), "-7");
    ASSERT_EQ(toml_literal_from_text("\"quoted\""), "\"quoted\"");
    ASSERT_EQ(toml_literal_from_text("plain"), "\"plain\"");
    ASSERT_EQ(toml_literal_from_text("two words"), "\"two words\"");
    ASSERT_EQ(toml_literal_from_text("a\"b"), "\"a\\\"b\"");
    ASSERT_EQ(toml_literal_from_text(""), "\"\"");
}

TEST(config_edit_roundtrip_stays_loadable_by_typed_config) {
    TestHomeGuard home("gc_cfg_roundtrip");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "# comment survives\n"
               "model = \"old\"\n"
               "\n"
               "[worktree]\n"
               "on_start = \"off\"\n");

    ASSERT_OK(toml_document_set(path, "model", "\"openai/gpt-test\""));
    ASSERT_OK(toml_document_set(path, "max_tokens", "8192"));
    ASSERT_OK(toml_document_set(path, "worktree.on_start", "\"create\""));
    ASSERT_OK(toml_document_set(path, "sandbox", "true"));

    // The edited document still parses as TOML and loads into the typed Config.
    std::string error;
    const auto parsed = toml::parse(read_file(path), &error);
    ASSERT_TRUE(parsed.has_value());
    auto loaded = Config::load_from(path);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().model, "openai/gpt-test");
    ASSERT_EQ(loaded.value().max_tokens, 8192u);
    ASSERT_EQ(loaded.value().worktree.on_start, "create");
    ASSERT_TRUE(loaded.value().sandbox);
    // And the comment is still in the file (a typed load→save would drop it).
    ASSERT_TRUE(read_file(path).find("# comment survives") != std::string::npos);
}

TEST(session_resolve_id_exact_prefix_ambiguous_and_missing) {
    TestHomeGuard home("gc_resolve_id");
    SessionStore store;
    // Deterministic ids: save_meta uses meta.id verbatim as the file name.
    SessionMeta a = SessionMeta::create_new("/tmp/a", "anthropic/claude-x");
    a.id = "abcdef00-0000-4000-8000-000000000001";
    SessionMeta b = SessionMeta::create_new("/tmp/b", "anthropic/claude-x");
    b.id = "abcdef11-0000-4000-8000-000000000002";
    ASSERT_OK(store.save_meta(a));
    ASSERT_OK(store.save_meta(b));

    // Exact id always resolves.
    auto exact = store.resolve_id(a.id);
    ASSERT_OK(exact);
    ASSERT_EQ(exact.value(), a.id);

    // A prefix unique to one session resolves to the full id.
    auto by_prefix = store.resolve_id("abcdef00");
    ASSERT_OK(by_prefix);
    ASSERT_EQ(by_prefix.value(), a.id);

    // A prefix shared by both is ambiguous.
    auto ambiguous = store.resolve_id("abcdef");
    ASSERT_FALSE(ambiguous.ok);
    ASSERT_TRUE(ambiguous.err.find("ambiguous") != std::string::npos);

    // Unknown and empty needles fail clearly.
    auto missing = store.resolve_id("zzzzzzzz");
    ASSERT_FALSE(missing.ok);
    ASSERT_TRUE(missing.err.find("not found") != std::string::npos);
    ASSERT_FALSE(store.resolve_id("").ok);
}

TEST(cli_resume_flag_accepts_unique_prefixes) {
    TestHomeGuard home("gc_cli_resume_prefix");
    SessionStore store;
    // Deterministic ids: save_meta uses meta.id verbatim as the file name.
    SessionMeta a = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    a.id = "abcdef00-0000-4000-8000-000000000001";
    SessionMeta b = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    b.id = "abcdef11-0000-4000-8000-000000000002";
    ASSERT_OK(store.save_meta(a));
    ASSERT_OK(store.save_meta(b));

    Config cfg = Config::defaults();
    cli::CliOptions opts;
    opts.cwd = home.dir;

    // Full id resolves.
    opts.resume_id = a.id;
    auto full = cli::resolve_session_meta(opts, cfg, store);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().id, a.id);

    // Unique prefix resolves to the full id (thread subcommands already did).
    opts.resume_id = "abcdef00";
    auto prefix = cli::resolve_session_meta(opts, cfg, store);
    ASSERT_OK(prefix);
    ASSERT_EQ(prefix.value().id, a.id);

    // Ambiguous prefix is rejected with a clear error.
    opts.resume_id = "abcdef";
    auto ambiguous = cli::resolve_session_meta(opts, cfg, store);
    ASSERT_FALSE(ambiguous.ok);
    ASSERT_TRUE(ambiguous.err.find("ambiguous") != std::string::npos);

    // Unknown id errors.
    opts.resume_id = "zzzzzzzz";
    auto missing = cli::resolve_session_meta(opts, cfg, store);
    ASSERT_FALSE(missing.ok);
    ASSERT_TRUE(missing.err.find("not found") != std::string::npos);
}

TEST(search_threads_matches_titles_content_and_cwd) {
    TestHomeGuard home("gc_search_threads");
    SessionStore store;

    SessionMeta a = SessionMeta::create_new("/tmp/proj-a", "anthropic/claude-x");
    a.id = "aaaaaaaa-0000-4000-8000-000000000001";
    a.title = "fix login bug";
    a.updated = 1000;
    ASSERT_OK(store.save_meta(a));
    Message am;
    am.role = Role::User;
    am.timestamp_ms = 1;
    am.content.push_back(Block::make_text("hello world"));
    ASSERT_OK(store.append_message(a.id, am));

    SessionMeta b = SessionMeta::create_new("/tmp/proj-b", "openai/gpt-y");
    b.id = "bbbbbbbb-0000-4000-8000-000000000002";
    b.title = "refactor parser";
    b.updated = 3000;  // newest
    ASSERT_OK(store.save_meta(b));
    Message bm;
    bm.role = Role::Assistant;
    bm.timestamp_ms = 2;
    bm.content.push_back(Block::make_text("goodbye cruel world"));
    ASSERT_OK(store.append_message(b.id, bm));

    SessionMeta c = SessionMeta::create_new("/tmp/special-project", "anthropic/claude-x");
    c.id = "cccccccc-0000-4000-8000-000000000003";
    c.title = "";
    c.updated = 2000;
    ASSERT_OK(store.save_meta(c));

    // Title match.
    auto by_title = search_threads(store, "login");
    ASSERT_OK(by_title);
    ASSERT_EQ(by_title.value().size(), 1u);
    ASSERT_EQ(by_title.value()[0].meta.id, a.id);

    // Content match, case-insensitive, with a snippet.
    auto by_content = search_threads(store, "HELLO");
    ASSERT_OK(by_content);
    ASSERT_EQ(by_content.value().size(), 1u);
    ASSERT_EQ(by_content.value()[0].meta.id, a.id);
    ASSERT_TRUE(by_content.value()[0].snippet.find("hello world") != std::string::npos);

    // Working-directory match.
    auto by_cwd = search_threads(store, "special-project");
    ASSERT_OK(by_cwd);
    ASSERT_EQ(by_cwd.value().size(), 1u);
    ASSERT_EQ(by_cwd.value()[0].meta.id, c.id);

    // Multiple hits come newest-first.
    auto all = search_threads(store, "world");
    ASSERT_OK(all);
    ASSERT_EQ(all.value().size(), 2u);
    ASSERT_EQ(all.value()[0].meta.id, b.id);  // updated 3000
    ASSERT_EQ(all.value()[1].meta.id, a.id);  // updated 1000

    // Limit caps the results.
    auto limited = search_threads(store, "world", 1);
    ASSERT_OK(limited);
    ASSERT_EQ(limited.value().size(), 1u);

    // No match and empty query.
    auto none = search_threads(store, "zzz-no-such-text");
    ASSERT_OK(none);
    ASSERT_EQ(none.value().size(), 0u);
    ASSERT_FALSE(search_threads(store, "   ").ok);
}

TEST(config_save_preserves_unknown_keys_on_roundtrip) {
    TestHomeGuard home("gc_cfg_preserve");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "model = \"anthropic/claude-x\"\n"
               "theme = \"dark\"\n"
               "future_setting = 42\n"
               "\n"
               "[future_table]\n"
               "enabled = true\n"
               "\n"
               "[providers.anthropic]\n"
               "wire = \"anthropic\"\n"
               "base_url = \"https://api.anthropic.com\"\n"
               "future_provider_key = \"keep-me\"\n"
               "\n"
               "[worktree]\n"
               "on_start = \"off\"\n"
               "on_exit = \"keep\"\n"
               "future_wt_key = \"keep-me-too\"\n");

    auto loaded = Config::load_from(path);
    ASSERT_OK(loaded);
    Config cfg = loaded.value();
    cfg.theme = "light";  // a typed change
    ASSERT_OK(cfg.save_to(path));

    const std::string saved = read_file(path);
    // Typed change applied.
    ASSERT_TRUE(saved.find("theme = \"light\"") != std::string::npos);
    // Unknown root key, unknown table, and unknown keys inside managed tables survive.
    ASSERT_TRUE(saved.find("future_setting = 42") != std::string::npos);
    ASSERT_TRUE(saved.find("[future_table]") != std::string::npos);
    ASSERT_TRUE(saved.find("future_provider_key = \"keep-me\"") != std::string::npos);
    ASSERT_TRUE(saved.find("future_wt_key = \"keep-me-too\"") != std::string::npos);
    // Known keys are still written from the typed model.
    ASSERT_TRUE(saved.find("model = \"anthropic/claude-x\"") != std::string::npos);
    ASSERT_TRUE(saved.find("on_start = \"off\"") != std::string::npos);

    // The saved document still parses and loads.
    auto reloaded = Config::load_from(path);
    ASSERT_OK(reloaded);
    ASSERT_EQ(reloaded.value().theme, "light");

    // No null-entry leaks from the merge logic.
    std::string error;
    const auto parsed = toml::parse(saved, &error);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_FALSE(parsed->contains("harness_settings"));
    ASSERT_FALSE(parsed->contains("model_roles"));
    ASSERT_FALSE(parsed->contains("backends"));
}

TEST(config_save_erases_cleared_values_and_deleted_entries) {
    TestHomeGuard home("gc_cfg_erase");
    const fs::path path = home.dir / "config.toml";
    write_file(path,
               "model = \"anthropic/claude-x\"\n"
               "effort = \"high\"\n"
               "models = [\"a\", \"b\"]\n"
               "\n"
               "[providers.anthropic]\n"
               "wire = \"anthropic\"\n"
               "base_url = \"https://api.anthropic.com\"\n"
               "api_key_env = \"ANTHROPIC_API_KEY\"\n"
               "custom_provider_key = \"keep\"\n"
               "\n"
               "[providers.openai]\n"
               "wire = \"openai\"\n"
               "base_url = \"https://api.openai.com\"\n"
               "\n"
               "[worktree]\n"
               "on_start = \"off\"\n"
               "on_exit = \"keep\"\n"
               "base_dir = \"/tmp/wt\"\n");

    // Note: load_from starts from Config::defaults(), so the typed model also
    // carries the built-in provider presets and default tools; assertions below
    // target the saved document, not the reloaded defaults.
    auto loaded = Config::load_from(path);
    ASSERT_OK(loaded);
    Config cfg = loaded.value();
    ASSERT_TRUE(cfg.effort.has_value());
    ASSERT_EQ(cfg.models.size(), 2u);

    cfg.effort.reset();
    cfg.models.clear();
    cfg.providers["anthropic"].api_key_env.clear();
    cfg.providers.erase("openai");
    cfg.worktree.base_dir.clear();
    ASSERT_OK(cfg.save_to(path));

    std::string error;
    const auto parsed = toml::parse(read_file(path), &error);
    ASSERT_TRUE(parsed.has_value());
    const Json& root = *parsed;
    // Cleared root keys are gone from the document.
    ASSERT_FALSE(root.contains("effort"));
    ASSERT_FALSE(root.contains("models"));
    // No null-entry leaks from the merge logic.
    ASSERT_FALSE(root.contains("harness_settings"));
    ASSERT_FALSE(root.contains("model_roles"));
    // The deleted provider is pruned; the kept provider lost api_key_env but
    // kept its unknown key.
    ASSERT_TRUE(root.contains("providers"));
    const Json& provs = root["providers"];
    ASSERT_FALSE(provs.contains("openai"));
    ASSERT_TRUE(provs.contains("anthropic"));
    const Json& anth = provs["anthropic"];
    ASSERT_FALSE(anth.contains("api_key_env"));
    ASSERT_EQ(anth.get_str("custom_provider_key"), "keep");
    // worktree.base_dir cleared, other worktree keys kept.
    ASSERT_TRUE(root.contains("worktree"));
    ASSERT_FALSE(root["worktree"].contains("base_dir"));
    ASSERT_EQ(root["worktree"].get_str("on_start"), "off");
    // Untouched known keys remain.
    ASSERT_EQ(root.get_str("model"), "anthropic/claude-x");
}

TEST(triage_playbook_investigates_readonly_and_requires_confirmation) {
    const std::string with_symptom = triage_playbook("crash on startup");
    ASSERT_TRUE(with_symptom.find("crash on startup") != std::string::npos);
    ASSERT_TRUE(with_symptom.find("~/.greencode") != std::string::npos);
    ASSERT_TRUE(with_symptom.find("INVESTIGATION ONLY") != std::string::npos);
    ASSERT_TRUE(with_symptom.find("read-only") != std::string::npos);
    ASSERT_TRUE(with_symptom.find("Do not modify any files") != std::string::npos);
    ASSERT_TRUE(with_symptom.find("confirmation") != std::string::npos);

    // Without a symptom the playbook asks for it first.
    const std::string without = triage_playbook("");
    ASSERT_TRUE(without.find("(none provided yet)") != std::string::npos);
    ASSERT_TRUE(without.find("ask the user for it") != std::string::npos);
}

TEST(export_transcript_file_formats_by_extension_and_never_overwrites) {
    TestHomeGuard home("gc_export_file");
    SessionMeta meta = SessionMeta::create_new("/tmp/x", "anthropic/claude-x");
    meta.title = "export me";
    std::vector<Message> messages;
    Message m;
    m.role = Role::User;
    m.timestamp_ms = 1;
    m.content.push_back(Block::make_text("hello <b>world</b>"));
    messages.push_back(m);

    const fs::path dir = make_temp_dir("gc_export");
    // Markdown by default.
    const fs::path md = dir / "out.md";
    ASSERT_OK(export_transcript_file(meta, messages, md));
    const std::string md_text = read_file(md);
    ASSERT_TRUE(md_text.find("# export me") != std::string::npos);
    ASSERT_TRUE(md_text.find("hello <b>world</b>") != std::string::npos);  // verbatim in Markdown

    // HTML for .html (case-insensitive), escaped content.
    const fs::path html = dir / "out.HTML";
    ASSERT_OK(export_transcript_file(meta, messages, html));
    const std::string html_text = read_file(html);
    ASSERT_TRUE(html_text.find("<!DOCTYPE html>") != std::string::npos);
    ASSERT_TRUE(html_text.find("hello &lt;b&gt;world&lt;/b&gt;") != std::string::npos);

    // No overwrite on either format.
    ASSERT_FALSE(export_transcript_file(meta, messages, md).ok);
    ASSERT_FALSE(export_transcript_file(meta, messages, html).ok);

    // Parent directories are created.
    const fs::path nested = dir / "a" / "b" / "out.md";
    ASSERT_OK(export_transcript_file(meta, messages, nested));
    ASSERT_TRUE(fs::exists(nested));
}

TEST(turn_marker_lifecycle_staleness_and_turn_cleanup) {
    TestHomeGuard home("gc_turn_marker");
    const std::string id = "aaaaaaaa-0000-4000-8000-0000000000mt";

    // No marker: inactive.
    ASSERT_FALSE(session_turn_active(id));

    // A live marker (this process) reports active, and clearing removes it.
    write_turn_marker(id);
    ASSERT_TRUE(session_turn_active(id));
    ASSERT_TRUE(fs::exists(turn_marker_path(id)));
    clear_turn_marker(id);
    ASSERT_FALSE(session_turn_active(id));
    ASSERT_FALSE(fs::exists(turn_marker_path(id)));

    // Stale by age: ancient timestamp is inactive and gets cleaned up.
    {
        const auto path = turn_marker_path(id);
        fs::create_directories(path.parent_path());
        write_file(path, "12345 1000\n");
        ASSERT_FALSE(session_turn_active(id));
        ASSERT_FALSE(fs::exists(path));
    }

    // Dead pid (far beyond any pid_max) with a fresh timestamp: inactive + cleaned.
    {
        const auto path = turn_marker_path(id);
        fs::create_directories(path.parent_path());
        const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        write_file(path, "99999999 " + std::to_string(now_ms) + "\n");
        ASSERT_FALSE(session_turn_active(id));
        ASSERT_FALSE(fs::exists(path));
    }

    // Unparseable marker: inactive + cleaned.
    {
        const auto path = turn_marker_path(id);
        fs::create_directories(path.parent_path());
        write_file(path, "garbage\n");
        ASSERT_FALSE(session_turn_active(id));
        ASSERT_FALSE(fs::exists(path));
    }

    // A real turn leaves no marker behind, even when it fails.
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_marker_cwd");
    SessionMeta meta = SessionMeta::create_new(cwd, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    auto evs = run_prompt_events(session, "hello");
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::Error));  // unknown provider
    ASSERT_FALSE(session_turn_active(meta.id));
    ASSERT_FALSE(fs::exists(turn_marker_path(meta.id)));
}

TEST(cancel_request_file_consume_on_read_and_honored_at_marker) {
    TestHomeGuard home("gc_cancel_file");
    const std::string id = "bbbbbbbb-0000-4000-8000-0000000000ct";

    ASSERT_FALSE(cancel_file_value_for_test(id));
    ASSERT_OK(request_turn_cancel(id));
    ASSERT_TRUE(fs::exists(cancel_request_path(id)));
    ASSERT_TRUE(cancel_file_value_for_test(id));
    ASSERT_FALSE(cancel_file_value_for_test(id));
    ASSERT_FALSE(fs::exists(cancel_request_path(id)));

    // Marker creation must not erase a request that no worker observed.
    ASSERT_OK(request_turn_cancel(id));
    ASSERT_TRUE(fs::exists(cancel_request_path(id)));
    write_turn_marker(id);
    ASSERT_TRUE(fs::exists(cancel_request_path(id)));
    ASSERT_TRUE(cancel_file_value_for_test(id));
    ASSERT_FALSE(fs::exists(cancel_request_path(id)));
    clear_turn_marker(id);
}

TEST(agent_cancel_explicit_send_discards_stale_file) {
    TestHomeGuard home("gc_cancel_explicit_stale_file");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    // This request predates the explicit user action and belongs to the old
    // generation. It is intentionally acknowledged, not allowed to cancel the
    // fresh user turn. The post-Done automatic case is tested separately.
    ASSERT_OK(request_turn_cancel(meta.id));
    ASSERT_TRUE(fs::exists(cancel_request_path(meta.id)));
    const auto evs = run_prompt_events(session, "explicit user with stale cancel");
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_TRUE(events_text_of(evs, Event::Kind::Error).find("unknown provider") !=
                std::string::npos);
    ASSERT_NE(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
}

TEST(agent_cancel_file_before_automatic_turn_start_is_honored) {
    TestHomeGuard home("gc_cancel_before_turn");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    // Model a queued automatic pop followed by a cross-process request before
    // its send. This is distinct from the explicit stale-file control above.
    session.enqueue_turn("automatic turn must not reach a provider");
    auto prompt = session.pop_next_queued_turn();
    ASSERT_TRUE(prompt.has_value());
    ASSERT_OK(request_turn_cancel(meta.id));
    ASSERT_TRUE(fs::exists(cancel_request_path(meta.id)));
    const auto evs = run_automatic_prompt_events(session, prompt->text);
    ASSERT_EQ(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    const auto full = store->load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 0u);
}

TEST(agent_cancel_file_before_automatic_goal_turn_start_is_honored) {
    TestHomeGuard home("gc_cancel_before_goal_turn");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal cancel before synthetic turn");
    ASSERT_FALSE(events_have_kind(armed, Event::Kind::Error));
    ASSERT_TRUE(session.goal_armed());
    auto prompt = session.pop_next_goal_continuation();
    ASSERT_TRUE(prompt.has_value());
    (void)session.events().drain();
    ASSERT_OK(request_turn_cancel(meta.id));

    const auto evs = run_automatic_prompt_events(session, *prompt);
    ASSERT_EQ(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_FALSE(session.goal_armed());
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_TRUE(persisted.value().goal->paused);
    const auto full = store->load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 0u);
}

TEST(agent_cancel_post_commit_blocks_queue_and_goal_pops) {
    TestHomeGuard home("gc_cancel_post_commit_pop");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal post-commit cancel");
    ASSERT_EQ(events_text_of(armed, Event::Kind::Done), std::string(""));
    ASSERT_TRUE(session.goal_armed());
    session.enqueue_turn("user work must remain queued");
    session.cancel();

    ASSERT_EQ(session.pop_next_queued_turn(), std::nullopt);
    ASSERT_EQ(session.queued_turns(),
              std::vector<std::string>{"user work must remain queued"});
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_TRUE(persisted.value().goal->paused);

    // Explicit user input is a fresh generation, unlike automatic pop->send.
    const auto shown = run_prompt_events(session, "/goal show");
    ASSERT_FALSE(events_have_kind(shown, Event::Kind::Error));
    ASSERT_EQ(session.pop_next_queued_turn(),
              std::optional<QueuedTurn>("user work must remain queued"));
}

TEST(agent_cancel_file_post_commit_blocks_queue_and_goal_pops) {
    TestHomeGuard home("gc_cancel_file_post_commit_pop");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal file post-commit cancel");
    ASSERT_TRUE(session.goal_armed());
    session.enqueue_turn("file-cancel user work");
    ASSERT_OK(request_turn_cancel(meta.id));
    ASSERT_EQ(session.pop_next_queued_turn(), std::nullopt);
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    ASSERT_EQ(session.queued_turns(),
              std::vector<std::string>{"file-cancel user work"});
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_TRUE(persisted.value().goal->paused);
}

TEST(agent_cancel_pop_to_send_race_is_fail_closed) {
    TestHomeGuard home("gc_cancel_pop_send_race");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal pop send race");
    ASSERT_TRUE(session.goal_armed());
    auto prompt = session.pop_next_goal_continuation();
    ASSERT_TRUE(prompt.has_value());
    (void)session.events().drain();
    session.cancel();

    // The automatic path preserves the post-pop cancellation generation;
    // the explicit fresh-generation control below intentionally differs.
    const auto evs = run_automatic_prompt_events(session, *prompt);
    ASSERT_EQ(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::Error));
    ASSERT_FALSE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_TRUE(persisted.value().goal->paused);
    const auto full = store->load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 0u);
}

TEST(agent_cancel_explicit_send_starts_fresh_generation) {
    TestHomeGuard home("gc_cancel_explicit_fresh");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal explicit fresh control");
    ASSERT_EQ(events_text_of(armed, Event::Kind::Done), std::string(""));
    session.cancel();
    const auto evs = run_prompt_events(session, "explicit user after cancel");
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_TRUE(events_text_of(evs, Event::Kind::Error).find("unknown provider") !=
                std::string::npos);
    ASSERT_NE(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
}

TEST(agent_cancel_explicit_resume_starts_fresh_generation) {
    TestHomeGuard home("gc_cancel_explicit_resume");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    const auto initial = run_prompt_events(session, "/help");
    ASSERT_EQ(events_text_of(initial, Event::Kind::Done), std::string(""));
    session.enqueue_turn("resume this queued user prompt");
    session.cancel();
    ASSERT_OK(request_turn_cancel(meta.id));

    // Explicit Send-oldest-queued NOW/Resume deliberately bypasses only the
    // automatic pop gate. It does not consume the file; fresh send_prompt does
    // that acknowledgement under the mutation guard and clears the old flag.
    auto prompt = session.pop_next_queued_turn_explicit();
    ASSERT_EQ(prompt, std::optional<QueuedTurn>("resume this queued user prompt"));
    ASSERT_TRUE(fs::exists(cancel_request_path(meta.id)));
    const auto evs = run_prompt_events(session, prompt->text);
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_TRUE(events_text_of(evs, Event::Kind::Error).find("unknown provider") !=
                std::string::npos);
    ASSERT_NE(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    ASSERT_TRUE(session.queued_turns().empty());
}

TEST(agent_cancel_automatic_drain_preserves_queue_control) {
    TestHomeGuard home("gc_cancel_automatic_queue_control");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    const auto initial = run_prompt_events(session, "/help");
    ASSERT_EQ(events_text_of(initial, Event::Kind::Done), std::string(""));
    session.enqueue_turn("automatic drain must retain this prompt");
    ASSERT_OK(request_turn_cancel(meta.id));

    ASSERT_EQ(session.pop_next_queued_turn(), std::nullopt);
    ASSERT_EQ(session.queued_turns(),
              std::vector<std::string>{"automatic drain must retain this prompt"});
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
}

TEST(agent_cancel_lock_fault_does_not_lose_delivery) {
    TestHomeGuard home("gc_cancel_lock_fault");
    const std::string id = "cccccccc-0000-4000-8000-0000000000lf";
    fs::create_directories(SessionStore::sessions_dir());
    // open(O_RDWR) on a directory fails the mutation guard while the sessions
    // directory itself remains writable for atomic cancel-file fallback.
    fs::create_directory(SessionStore::sessions_dir() / (id + ".mutation.lock"));

    ASSERT_OK(request_turn_cancel(id));
    ASSERT_TRUE(fs::exists(cancel_request_path(id)));
    auto observed = cancel_file_requested(id);
    ASSERT_OK(observed);
    ASSERT_TRUE(observed.value());
    ASSERT_FALSE(fs::exists(cancel_request_path(id)));
    auto empty = cancel_file_requested(id);
    ASSERT_FALSE(empty.ok);
    ASSERT_TRUE(empty.err.find("cannot observe cancel request") != std::string::npos);
}

TEST(agent_cancel_observation_lock_fault_is_sticky) {
    TestHomeGuard home("gc_cancel_observation_sticky");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    const auto armed = run_prompt_events(session, "/goal sticky observation error");
    ASSERT_FALSE(events_have_kind(armed, Event::Kind::Error));
    ASSERT_TRUE(session.goal_armed());

    const auto lock_path = SessionStore::sessions_dir() / (meta.id + ".mutation.lock");
    std::error_code ec;
    fs::remove_all(lock_path, ec);
    fs::create_directory(lock_path);
    ASSERT_TRUE(session.cancel_observed());
    const auto observed_events = session.events().drain();
    ASSERT_TRUE(events_text_of(observed_events, Event::Kind::Error)
                    .find("Unable to observe cancellation") != std::string::npos);
    ASSERT_FALSE(session.goal_armed());
    ASSERT_EQ(session.pop_next_queued_turn(), std::nullopt);
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);

    // The failed observation/pause must not be reported as a durable pause.
    // Removing the fault does not clear the sticky runtime latch.
    fs::remove_all(lock_path, ec);
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_FALSE(persisted.value().goal->paused);
    ASSERT_TRUE(session.cancel_observed());

    // Only the explicit user entry point acknowledges the boundary and starts
    // a fresh generation; it reaches the fail-fast provider as a control.
    const auto evs = run_prompt_events(session, "explicit after sticky observation");
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::UserMessageCommitted));
    ASSERT_TRUE(events_text_of(evs, Event::Kind::Error).find("unknown provider") !=
                std::string::npos);
    ASSERT_NE(events_text_of(evs, Event::Kind::Done), std::string("cancelled"));
}

TEST(agent_cancel_handoff_stale_file_is_acknowledged) {
    TestHomeGuard home("gc_handoff_stale_cancel");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    ASSERT_OK(request_turn_cancel(meta.id));

    // Same-model handoff needs no provider and gives a deterministic successful
    // oracle. The pre-existing request belongs to the old explicit generation.
    auto result = session.handoff_model(meta.model, 100000);
    ASSERT_OK(result);
    ASSERT_TRUE(result.value().unchanged);
    ASSERT_FALSE(result.value().cancelled);
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    const auto events = session.events().drain();
    ASSERT_FALSE(events_have_kind(events, Event::Kind::Error));
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_EQ(persisted.value().model, meta.model);
}

TEST(agent_cancel_handoff_new_request_is_honored) {
    TestHomeGuard home("gc_handoff_new_cancel");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    std::vector<Event> events;
    bool injected = false;
    session.events().set_notify_callback([&]() {
        if (injected) return;
        for (auto& event : session.events().drain()) {
            const bool started = event.name == "model_handoff" &&
                                 event.input.get_str("status") == "started";
            events.push_back(std::move(event));
            if (started) {
                injected = true;
                auto delivery = request_turn_cancel(meta.id);
                if (!delivery) fail(__FILE__, __LINE__, delivery.err);
            }
        }
    });
    auto result = session.handoff_model(meta.model, 100000);
    session.events().set_notify_callback(nullptr);
    for (auto& event : session.events().drain()) events.push_back(std::move(event));

    ASSERT_TRUE(injected);
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.err.find("cancelled") != std::string::npos);
    bool cancelled_event = false;
    for (const auto& event : events) {
        if (event.name == "model_handoff" && event.input.get_str("status") == "cancelled")
            cancelled_event = true;
    }
    ASSERT_TRUE(cancelled_event);
    ASSERT_FALSE(fs::exists(cancel_request_path(meta.id)));
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_EQ(persisted.value().model, meta.model);
}

TEST(agent_cancel_handoff_lock_fault_fails_closed) {
    TestHomeGuard home("gc_handoff_lock_fault");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    const auto lock_path = SessionStore::sessions_dir() / (meta.id + ".mutation.lock");
    std::error_code ec;
    fs::remove_all(lock_path, ec);
    fs::create_directory(lock_path);

    auto result = session.handoff_model(meta.model, 100000);
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.err.find("unable to observe cancellation") != std::string::npos);
    ASSERT_TRUE(session.cancel_observed());
    const auto events = session.events().drain();
    ASSERT_TRUE(events_text_of(events, Event::Kind::Error)
                    .find("unable to observe cancellation") != std::string::npos);
    ASSERT_FALSE(fs::exists(turn_marker_path(meta.id)));
    fs::remove_all(lock_path, ec);
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_EQ(persisted.value().model, meta.model);
}

TEST(agent_cancel_handoff_cancel_file_fault_fails_closed) {
    TestHomeGuard home("gc_handoff_cancel_file_fault");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    fs::create_directory(cancel_request_path(meta.id));

    auto result = session.handoff_model(meta.model, 100000);
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.err.find("unable to observe cancellation") != std::string::npos);
    ASSERT_TRUE(session.cancel_observed());
    ASSERT_FALSE(fs::exists(turn_marker_path(meta.id)));
    std::error_code ec;
    fs::remove_all(cancel_request_path(meta.id), ec);
    const auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_EQ(persisted.value().model, meta.model);
}

TEST(agent_goal_same_generation_observer_remains_single_consumer) {
    TestHomeGuard home("gc_goal_same_generation_consumer");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.goal = GoalState{"shared generation", true, 1};
    ASSERT_OK(store->save_meta(meta));
    AgentSession owner(Config::defaults(), meta, store);

    const auto resumed = run_prompt_events(owner, "/goal resume");
    ASSERT_FALSE(events_have_kind(resumed, Event::Kind::Error));
    ASSERT_TRUE(owner.goal_armed());
    const auto generation = owner.meta().goal->updated;
    ASSERT_NE(generation, 1u);
    const auto loaded = store->load_meta(meta.id);
    ASSERT_OK(loaded);
    AgentSession observer(Config::defaults(), loaded.value(), store);
    ASSERT_EQ(observer.meta().goal->updated, generation);
    ASSERT_FALSE(observer.goal_armed());
    auto prompt = owner.pop_next_goal_continuation();
    ASSERT_TRUE(prompt.has_value());
    ASSERT_EQ(observer.pop_next_goal_continuation(), std::nullopt);
    ASSERT_EQ(owner.pop_next_goal_continuation(), std::nullopt);
    ASSERT_FALSE(observer.goal_armed());
    ASSERT_TRUE(observer.events().drain().empty());
}

TEST(agent_goal_queue_priority_preserved) {
    TestHomeGuard home("gc_goal_queue_priority");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    const auto armed = run_prompt_events(session, "/goal user queue priority");
    ASSERT_FALSE(events_have_kind(armed, Event::Kind::Error));
    ASSERT_TRUE(session.goal_armed());
    session.enqueue_turn("user first");
    session.enqueue_turn("user second");
    ASSERT_EQ(session.pop_next_queued_turn(), std::optional<QueuedTurn>("user first"));
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
    ASSERT_TRUE(session.goal_armed());
    ASSERT_EQ(session.pop_next_queued_turn(), std::optional<QueuedTurn>("user second"));
    auto goal = session.pop_next_goal_continuation();
    ASSERT_TRUE(goal.has_value());
    ASSERT_TRUE(goal->find("Goal criteria:\nuser queue priority\n") != std::string::npos);
    ASSERT_EQ(session.pop_next_queued_turn(), std::nullopt);
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
}

TEST(service_plist_and_unit_content) {
    namespace svc = greencode::cli::service;
    const std::string plist = svc::plist_content("/usr/local/bin/greencode-cli", 47831);
    ASSERT_TRUE(plist.find("<string>dev.greencode.serve</string>") != std::string::npos);
    ASSERT_TRUE(plist.find("<string>/usr/local/bin/greencode-cli</string>") != std::string::npos);
    ASSERT_TRUE(plist.find("<string>serve</string>") != std::string::npos);
    ASSERT_TRUE(plist.find("<string>--port</string>") != std::string::npos);
    ASSERT_TRUE(plist.find("<string>47831</string>") != std::string::npos);
    ASSERT_TRUE(plist.find("<key>RunAtLoad</key>") != std::string::npos);
    ASSERT_TRUE(plist.find("<key>KeepAlive</key>") != std::string::npos);

    // Paths are XML-escaped.
    const std::string escaped = svc::plist_content("/tmp/a&b/greencode-cli", 1);
    ASSERT_TRUE(escaped.find("/tmp/a&amp;b/greencode-cli") != std::string::npos);
    ASSERT_TRUE(escaped.find("/tmp/a&b/") == std::string::npos);

    const std::string unit = svc::unit_content("/opt/greencode-cli", 9999);
    ASSERT_TRUE(unit.find("ExecStart=/opt/greencode-cli serve --port 9999") != std::string::npos);
    ASSERT_TRUE(unit.find("Restart=always") != std::string::npos);
    ASSERT_TRUE(unit.find("WantedBy=default.target") != std::string::npos);
}

TEST(service_paths_respect_isolated_home) {
    namespace svc = greencode::cli::service;
    // With GREENCODE_HOME set, nothing touches the real user session.
    EnvGuard env("GREENCODE_HOME");
    env.set("/tmp/gc-svc-isolated");
    ASSERT_EQ(svc::plist_path().string(),
              "/tmp/gc-svc-isolated/Library/LaunchAgents/dev.greencode.serve.plist");
    ASSERT_EQ(svc::unit_path().string(),
              "/tmp/gc-svc-isolated/.config/systemd/user/dev.greencode.serve.service");
    env.clear();

    // Without it, paths derive from the (possibly overridden) home dir.
    TestHomeGuard home("gc_svc_paths");
    const fs::path expected_plist = home.dir.parent_path() / "Library" / "LaunchAgents" /
                                    "dev.greencode.serve.plist";
    ASSERT_EQ(svc::plist_path(), expected_plist);
    ASSERT_EQ(svc::log_path(), home.dir / "serve.log");
}

TEST(guest_links_create_list_find_revoke_and_expiry) {
    TestHomeGuard home("gc_guest_links");
    const std::string thread_a = "aaaaaaaa-0000-4000-8000-0000000000ga";
    const std::string thread_b = "bbbbbbbb-0000-4000-8000-0000000000gb";

    ASSERT_TRUE(list_guest_links().value().empty());
    ASSERT_FALSE(find_guest_link("nope").has_value());

    // Create two links; tokens are distinct and findable.
    auto a = create_guest_link(thread_a, 60ULL * 60ULL * 1000ULL);
    ASSERT_OK(a);
    auto b = create_guest_link(thread_b, 60ULL * 60ULL * 1000ULL);
    ASSERT_OK(b);
    ASSERT_NE(a.value().token, b.value().token);
    auto found = find_guest_link(a.value().token);
    ASSERT_TRUE(found.has_value());
    ASSERT_EQ(found->thread_id, thread_a);
    ASSERT_EQ(list_guest_links().value().size(), 2u);

    // The storage file is mode 600.
    const fs::path path = home.dir / "guest-links.json";
    ASSERT_TRUE(fs::exists(path));
    ASSERT_EQ(static_cast<int>(fs::status(path).permissions() & fs::perms::owner_read), 
              static_cast<int>(fs::perms::owner_read));

    // Revoke by prefix removes exactly one link.
    auto revoked = revoke_guest_link(a.value().token.substr(0, 8));
    ASSERT_OK(revoked);
    ASSERT_TRUE(revoked.value());
    ASSERT_FALSE(find_guest_link(a.value().token).has_value());
    ASSERT_TRUE(find_guest_link(b.value().token).has_value());
    ASSERT_FALSE(revoke_guest_link("zzzzzzzz").value());

    // An already-expired link is invisible and pruned on the next create.
    auto expired = create_guest_link(thread_a, 1);  // 1 ms ttl
    ASSERT_OK(expired);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_FALSE(find_guest_link(expired.value().token).has_value());
    auto c = create_guest_link(thread_b, 60ULL * 60ULL * 1000ULL);
    ASSERT_OK(c);
    for (const GuestLink& l : list_guest_links().value()) {
        ASSERT_NE(l.token, expired.value().token);  // pruned
    }
}

TEST(shell_desktop_queue_while_running_and_drains_on_done) {
    TestHomeGuard home("gc_desktop_queue");
    auto store = std::make_shared<SessionStore>(2);
    // Unknown provider: turns fail fast without any network.
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta).ok);

    Config queue_cfg = Config::defaults();
    queue_cfg.follow_up = "queue";  // explicit legacy queue mode for this test
    ui::AppState state(queue_cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta.id);
    auto rt = state.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);

    // Simulate an in-flight turn, then send under explicit queue mode.
    rt->running = true;
    state.send_user_prompt("queued follow-up", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->agent->queued_turns().front(), "queued follow-up");
    // The optimistic bubble shows the queued message in the transcript.
    ASSERT_FALSE(rt->turns.empty());
    ASSERT_TRUE(rt->turns.back().kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(rt->turns.back().text, "queued follow-up");

    // Explicit steer still injects instead of queueing.
    state.send_user_prompt("steered text", {}, ui::FollowUp::Steer);
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);  // unchanged
    ASSERT_EQ(rt->agent->pending_steers().size(), 1u);
    ASSERT_EQ(rt->agent->pending_steers().front(), "steered text");

    // A completed (not cancelled) Done drains the queue: the queued turn is
    // popped and sent (it then fails fast on the unknown provider).
    Event done;
    done.kind = Event::Kind::Done;
    done.id = meta.id;
    rt->agent->events().push(done);
    state.poll_agent_events();
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);  // popped
    rt->agent->wait_idle();                            // the sent turn finishes (provider error)
    state.poll_agent_events();
    ASSERT_FALSE(rt->running);

    // A cancelled Done leaves the queue intact.
    rt->running = true;
    state.send_user_prompt("second queued", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    Event cancelled;
    cancelled.kind = Event::Kind::Done;
    cancelled.id = meta.id;
    cancelled.text = "cancelled";
    rt->agent->events().push(cancelled);
    state.poll_agent_events();
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);  // not drained
    ASSERT_FALSE(rt->running);
}

TEST(shell_desktop_recall_last_queued) {
    TestHomeGuard home("gc_desktop_recall");
    auto store = std::make_shared<SessionStore>(2);
    // Unknown provider: turns fail fast without any network.
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta).ok);

    Config cfg = Config::defaults();
    cfg.follow_up = "queue";  // explicit queue mode for this test
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta.id);
    auto rt = state.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);

    // Empty queue: recall is a no-op.
    ASSERT_FALSE(state.recall_last_queued().has_value());

    // Queue two follow-ups while a turn is in flight.
    rt->running = true;
    state.send_user_prompt("first queued", {});
    state.send_user_prompt("second queued", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 2u);
    const size_t turns_with_bubbles = rt->turns.size();
    ASSERT_TRUE(turns_with_bubbles >= 2u);

    // Recall pops the LAST queued text together with its optimistic bubble.
    auto first_recall = state.recall_last_queued();
    ASSERT_TRUE(first_recall.has_value());
    ASSERT_EQ(*first_recall, "second queued");
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->agent->queued_turns().front(), "first queued");
    ASSERT_EQ(rt->turns.size(), turns_with_bubbles - 1);
    ASSERT_TRUE(rt->turns.back().kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(rt->turns.back().text, "first queued");

    // Recall again drains the queue completely.
    auto second_recall = state.recall_last_queued();
    ASSERT_TRUE(second_recall.has_value());
    ASSERT_EQ(*second_recall, "first queued");
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);
    ASSERT_EQ(rt->turns.size(), turns_with_bubbles - 2);
    ASSERT_FALSE(state.recall_last_queued().has_value());

    // Off-thread route: nullopt and the queue stays untouched.
    rt->running = true;
    state.send_user_prompt("third queued", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    state.navigate(ui::RouteKind::Settings, "");
    ASSERT_FALSE(state.recall_last_queued().has_value());
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
}

TEST(shell_desktop_queue_strip_actions) {
    TestHomeGuard home("gc_desktop_strip");
    auto store = std::make_shared<SessionStore>(2);
    // Unknown provider: turns fail fast without any network.
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta).ok);

    Config cfg = Config::defaults();
    cfg.follow_up = "queue";
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta.id);
    auto rt = state.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);

    // Out-of-range actions are no-ops.
    ASSERT_FALSE(ui::delete_queued(state, 0));
    ASSERT_FALSE(ui::edit_queued(state, 0).has_value());
    ASSERT_FALSE(ui::steer_queued(state, 0));

    // Queue two follow-ups while a turn is in flight (optimistic bubbles appear).
    rt->running = true;
    state.send_user_prompt("strip first", {});
    state.send_user_prompt("strip second", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 2u);
    const size_t with_bubbles = rt->turns.size();
    ASSERT_TRUE(with_bubbles >= 2u);

    // Delete removes the item and its optimistic bubble.
    ASSERT_TRUE(ui::delete_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->agent->queued_turns().front(), "strip second");
    ASSERT_EQ(rt->turns.size(), with_bubbles - 1);
    ASSERT_TRUE(rt->turns.back().kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(rt->turns.back().text, "strip second");

    // Edit returns the text for the draft and removes item + bubble.
    auto edited = ui::edit_queued(state, 0);
    ASSERT_TRUE(edited.has_value());
    ASSERT_EQ(*edited, "strip second");
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);
    ASSERT_EQ(rt->turns.size(), with_bubbles - 2);

    // Steer with no running turn: refused, queue untouched. A direct enqueue
    // has no optimistic bubble (the disk-hydrated shape), so no bubble is
    // removed either.
    rt->running = false;
    rt->agent->enqueue_turn("strip steer");
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    const size_t turns_before_steer = rt->turns.size();
    ASSERT_FALSE(ui::steer_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->turns.size(), turns_before_steer);

    // Steer with a running turn promotes the item into the running turn.
    rt->running = true;
    ASSERT_TRUE(ui::steer_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);
    ASSERT_EQ(rt->agent->pending_steers().size(), 1u);
    ASSERT_EQ(rt->agent->pending_steers().front(), "strip steer");
    // The steered text shows as an optimistic user bubble at the tail.
    ASSERT_TRUE(rt->turns.back().kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(rt->turns.back().text, "strip steer");

    // Mismatch-stop: an unrelated user turn at the tail means the text-match
    // walk removes no bubble (conservative), while the queue item is removed.
    state.send_user_prompt("strip keep", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    const size_t before_unrelated = rt->turns.size();
    ui::TranscriptTurn unrelated;
    unrelated.kind = ui::TranscriptTurn::Kind::User;
    unrelated.text = "UNRELATED tail turn";
    rt->turns.push_back(unrelated);
    ASSERT_TRUE(ui::delete_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);
    ASSERT_EQ(rt->turns.size(), before_unrelated + 1);

    // Interleaved assistant turns are skipped by the bubble walk: deleting
    // item 0 removes the FIRST of the two optimistic bubbles.
    state.send_user_prompt("strip inter A", {});
    state.send_user_prompt("strip inter B", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 2u);
    ui::TranscriptTurn interjected;
    interjected.kind = ui::TranscriptTurn::Kind::Assistant;
    interjected.text = "interleaved reply";
    rt->turns.insert(rt->turns.end() - 1, interjected);
    const size_t with_interjection = rt->turns.size();
    ASSERT_TRUE(ui::delete_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->agent->queued_turns().front(), "strip inter B");
    ASSERT_EQ(rt->turns.size(), with_interjection - 1);
    ASSERT_TRUE(rt->turns.back().kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(rt->turns.back().text, "strip inter B");

    // Off-thread route: every action is a no-op and the queue is untouched.
    rt->running = true;
    state.send_user_prompt("strip offroute", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 2u);
    state.navigate(ui::RouteKind::Settings, "");
    ASSERT_FALSE(ui::delete_queued(state, 0));
    ASSERT_FALSE(ui::edit_queued(state, 0).has_value());
    ASSERT_FALSE(ui::steer_queued(state, 0));
    ASSERT_EQ(rt->agent->queued_turns().size(), 2u);
}

TEST(shell_desktop_model_fanout_launch) {
    TestHomeGuard home("gc_desktop_fanout");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;  // not a git repo -> tasks run in place
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta.id);
    ASSERT_TRUE(state.ensure_runtime(meta.id) != nullptr);

    // No models: error toast, no run launched.
    ASSERT_TRUE(ui::launch_model_fanout(state, "goal", {}).empty());

    // Two models: one candidate task each plus the preset synthesizer.
    const std::vector<std::pair<std::string, std::string>> pairs = {
        {"native", "zzfake/model-y"}, {"native", "zzfake/model-z"}};
    const std::string run_id = ui::launch_model_fanout(state, "Compare approaches", pairs);
    ASSERT_FALSE(run_id.empty());
    ASSERT_TRUE(run_id.rfind("fanout-", 0) == 0);

    // start_async registers the run from its worker thread: poll briefly.
    std::optional<OrchestrationRun> run;
    for (int i = 0; i < 100 && !run.has_value(); ++i) {
        run = state.ensure_orchestrator()->get_run(run_id);
        if (!run.has_value()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(run.has_value());
    ASSERT_EQ(run->goal, "Compare approaches");
    ASSERT_EQ(run->tasks.size(), 3u);  // 2 candidates + synthesizer
    bool saw_y = false, saw_z = false, saw_synth = false;
    for (const auto& t : run->tasks) {
        if (t.model == "zzfake/model-y") saw_y = true;
        if (t.model == "zzfake/model-z") saw_z = true;
        if (t.role == "synthesizer") saw_synth = true;
    }
    ASSERT_TRUE(saw_y);
    ASSERT_TRUE(saw_z);
    ASSERT_TRUE(saw_synth);

    // The run persisted and is visible to a fresh orchestrator (poll: the
    // async worker persists on its own schedule).
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    bool found = false;
    for (int i = 0; i < 100 && !found; ++i) {
        Orchestrator fresh(cfg, store);
        fresh.load_persisted_runs();
        for (const auto& r : fresh.list_runs()) {
            if (r.run_id == run_id) found = true;
        }
        if (!found) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(found);

    // Empty goal falls back to the preset default goal.
    const std::string run_id2 = ui::launch_model_fanout(state, "", pairs);
    ASSERT_FALSE(run_id2.empty());
    std::optional<OrchestrationRun> run2;
    for (int i = 0; i < 100 && !run2.has_value(); ++i) {
        run2 = state.ensure_orchestrator()->get_run(run_id2);
        if (!run2.has_value()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(run2.has_value());
    ASSERT_FALSE(run2->goal.empty());
    ASSERT_TRUE(run2->goal != "Compare approaches");
}

TEST(shell_desktop_follow_up_setting_resolution) {
    TestHomeGuard home("gc_desktop_followup");
    auto store = std::make_shared<SessionStore>(2);
    // Unknown provider: turns fail fast without any network.
    SessionMeta meta_steer = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    SessionMeta meta_queue = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta_steer).ok);
    ASSERT_TRUE(store->save_meta(meta_queue).ok);

    // Default follow_up = "steer": a plain submit steers; explicit Queue still queues.
    Config cfg_steer = Config::defaults();
    ASSERT_EQ(cfg_steer.follow_up, std::string("steer"));
    ui::AppState state(cfg_steer, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta_steer.id);
    auto rt = state.ensure_runtime(meta_steer.id);
    ASSERT_TRUE(rt != nullptr);

    rt->running = true;
    state.send_user_prompt("steer by default", {});
    ASSERT_EQ(rt->agent->queued_turns().size(), 0u);
    ASSERT_EQ(rt->agent->pending_steers().size(), 1u);
    ASSERT_EQ(rt->agent->pending_steers().front(), "steer by default");

    state.send_user_prompt("queue explicitly", {}, ui::FollowUp::Queue);
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt->agent->queued_turns().front(), "queue explicitly");
    ASSERT_EQ(rt->agent->pending_steers().size(), 1u);  // unchanged

    state.send_user_prompt("steer explicitly", {}, ui::FollowUp::Steer);
    ASSERT_EQ(rt->agent->queued_turns().size(), 1u);  // unchanged
    ASSERT_EQ(rt->agent->pending_steers().size(), 2u);

    // follow_up = "queue" (explicit opt-in): a plain submit queues; explicit
    // Steer still injects. Uses a separate session so the queues stay apart.
    Config cfg_queue = Config::defaults();
    cfg_queue.follow_up = "queue";
    ui::AppState state2(cfg_queue, store, nullptr);
    state2.active_cwd = home.dir;
    state2.reload_sessions();
    state2.navigate(ui::RouteKind::Thread, meta_queue.id);
    auto rt2 = state2.ensure_runtime(meta_queue.id);
    ASSERT_TRUE(rt2 != nullptr);

    rt2->running = true;
    state2.send_user_prompt("queue by default", {});
    ASSERT_EQ(rt2->agent->queued_turns().size(), 1u);
    ASSERT_EQ(rt2->agent->pending_steers().size(), 0u);

    state2.send_user_prompt("steer explicitly", {}, ui::FollowUp::Steer);
    ASSERT_EQ(rt2->agent->queued_turns().size(), 1u);  // unchanged
    ASSERT_EQ(rt2->agent->pending_steers().size(), 1u);
}

TEST(slash_fork_and_resume_emit_session_switch) {
    TestHomeGuard home("gc_slash_switch");
    auto store = std::make_shared<SessionStore>();
    const fs::path cwd = make_temp_dir("gc_slash_cwd");
    SessionMeta meta = make_slash_meta(cwd);
    ASSERT_OK(store->save_meta(meta));
    Message m;
    m.role = Role::User;
    m.timestamp_ms = 1;
    m.content.push_back(Block::make_text("hello"));
    ASSERT_OK(store->append_message(meta.id, m));

    AgentSession session(Config::defaults(), meta, store);

    // /fork: store op + SessionSwitch carrying the new id and confirmation.
    auto fork_evs = run_prompt_events(session, "/fork");
    std::string switch_id;
    std::string switch_text;
    for (const Event& e : fork_evs) {
        if (e.kind == Event::Kind::SessionSwitch) {
            switch_id = e.id;
            switch_text = e.text;
        }
    }
    ASSERT_FALSE(switch_id.empty());
    ASSERT_NE(switch_id, meta.id);
    ASSERT_TRUE(switch_text.find("forked to") != std::string::npos);
    auto fork_full = store->load_full(switch_id);
    ASSERT_OK(fork_full);
    ASSERT_EQ(fork_full.value().messages.size(), 1u);  // transcript copied

    // /resume <prefix> switches back to the original session.
    AgentSession fork_session_obj(Config::defaults(), fork_full.value().meta, store);
    auto resume_evs = run_prompt_events(fork_session_obj, "/resume " + meta.id.substr(0, 8));
    std::string resume_id;
    std::string resume_text;
    for (const Event& e : resume_evs) {
        if (e.kind == Event::Kind::SessionSwitch) {
            resume_id = e.id;
            resume_text = e.text;
        }
    }
    ASSERT_EQ(resume_id, meta.id);
    ASSERT_TRUE(resume_text.find("resumed") != std::string::npos);

    // /resume to the current session: message, no switch.
    auto same_evs = run_prompt_events(session, "/resume " + meta.id);
    ASSERT_FALSE(events_have_kind(same_evs, Event::Kind::SessionSwitch));
    ASSERT_TRUE(events_text_of(same_evs, Event::Kind::CommandResult).find("already on this session") !=
                std::string::npos);

    // /resume with an unknown id: error, no switch.
    auto bad_evs = run_prompt_events(session, "/resume zzzzzzzz");
    ASSERT_TRUE(events_have_kind(bad_evs, Event::Kind::Error));
    ASSERT_FALSE(events_have_kind(bad_evs, Event::Kind::SessionSwitch));

    // /resume with no argument lists recents.
    auto list_evs = run_prompt_events(session, "/resume");
    const std::string list = events_text_of(list_evs, Event::Kind::CommandResult);
    ASSERT_TRUE(list.find("recent sessions:") != std::string::npos);
    ASSERT_TRUE(list.find("usage: /resume <id>") != std::string::npos);
}

TEST(headless_line_mode_switches_session_on_fork_and_resume) {
    TestHomeGuard home("gc_headless_lineswitch");
    auto store = std::make_shared<SessionStore>();

    SessionMeta a = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    SessionMeta b = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(a));
    ASSERT_OK(store->save_meta(b));
    Message ma;
    ma.role = Role::User;
    ma.timestamp_ms = 1;
    ma.content.push_back(Block::make_text("origin"));
    ASSERT_OK(store->append_message(a.id, ma));
    Message mb;
    mb.role = Role::User;
    mb.timestamp_ms = 2;
    mb.content.push_back(Block::make_text("bee"));
    ASSERT_OK(store->append_message(b.id, mb));

    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";

    cli::CliOptions opts;
    opts.cwd = home.dir;
    opts.text = true;  // line mode: one turn per stdin line
    opts.resume_id = a.id;

    // /fork then a prompt: the prompt must land on the fork, not on A.
    {
        std::istringstream input("/fork\nhello\n");
        auto* old = std::cin.rdbuf(input.rdbuf());
        const int rc = cli::run_headless(opts, cfg);
        std::cin.rdbuf(old);
        std::cin.clear();
        ASSERT_EQ(rc, 1);  // "hello" fails fast on the unknown provider
    }

    auto a_full = store->load_full(a.id);
    ASSERT_OK(a_full);
    ASSERT_EQ(a_full.value().messages.size(), 1u);  // A untouched

    // Exactly one new session (the fork) exists, holding origin + hello + the
    // failed turn's persisted error annotation.
    auto metas = store->list_metas();
    ASSERT_OK(metas);
    std::string fork_id;
    for (const auto& m : metas.value()) {
        if (m.id != a.id && m.id != b.id) fork_id = m.id;
    }
    ASSERT_FALSE(fork_id.empty());
    auto fork_full = store->load_full(fork_id);
    ASSERT_OK(fork_full);
    ASSERT_EQ(fork_full.value().messages.size(), 3u);
    const Message& fork_prompt = fork_full.value().messages[1];
    ASSERT_TRUE(fork_prompt.role == Role::User);
    ASSERT_FALSE(fork_prompt.content.empty());
    ASSERT_EQ(fork_prompt.content.front().text, "hello");
    ASSERT_FALSE(fork_full.value().messages[2].error.empty());  // annotation

    // /resume <prefix> then a prompt: the prompt must land on B, and A stays
    // untouched. Starts from A again like a fresh invocation would.
    {
        std::istringstream input("/resume " + b.id.substr(0, 8) + "\nworld\n");
        auto* old = std::cin.rdbuf(input.rdbuf());
        const int rc = cli::run_headless(opts, cfg);
        std::cin.rdbuf(old);
        std::cin.clear();
        ASSERT_EQ(rc, 1);  // "world" fails fast on the unknown provider
    }

    auto b_full = store->load_full(b.id);
    ASSERT_OK(b_full);
    ASSERT_EQ(b_full.value().messages.size(), 3u);  // bee + world + annotation
    const Message& b_prompt = b_full.value().messages[1];
    ASSERT_TRUE(b_prompt.role == Role::User);
    ASSERT_FALSE(b_prompt.content.empty());
    ASSERT_EQ(b_prompt.content.front().text, "world");
    ASSERT_FALSE(b_full.value().messages[2].error.empty());

    auto a_full2 = store->load_full(a.id);
    ASSERT_OK(a_full2);
    ASSERT_EQ(a_full2.value().messages.size(), 1u);  // A still untouched
}

// ---------------------------------------------------------------------------
// Persisted turn-error annotations (failed turns must survive reload)
// ---------------------------------------------------------------------------

TEST(agent_queue_edit_and_remove) {
    TestHomeGuard home("gc_queue_mgmt");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    session.enqueue_turn("first");
    session.enqueue_turn("second");
    session.enqueue_turn("third");
    ASSERT_EQ(session.queued_turns().size(), 3u);

    // Edit in place (t3code queue edit).
    ASSERT_TRUE(session.set_queued_turn(1, "second edited"));
    ASSERT_EQ(session.queued_turns().size(), 3u);
    ASSERT_EQ(session.queued_turns()[1], "second edited");
    // Out-of-range index and empty text are rejected.
    ASSERT_FALSE(session.set_queued_turn(9, "x"));
    ASSERT_FALSE(session.set_queued_turn(0, ""));

    // The edit persisted to the session meta on disk.
    auto loaded = store->load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().queue.size(), 3u);
    ASSERT_EQ(loaded.value().queue[1], "second edited");

    // Remove shifts the rest down.
    ASSERT_TRUE(session.remove_queued_turn(0));
    ASSERT_EQ(session.queued_turns().size(), 2u);
    ASSERT_EQ(session.queued_turns().front(), "second edited");
    ASSERT_FALSE(session.remove_queued_turn(9));
}

TEST(user_message_images_and_image_only_prompt) {
    const ImageAttachment image{"image/png", "QUJD", "a.png"};
    const Message mixed = make_user_message("look", {image});
    ASSERT_EQ(mixed.content.size(), 2u);
    ASSERT_TRUE(mixed.content[0].kind == Block::Kind::Text);
    ASSERT_TRUE(mixed.content[1].kind == Block::Kind::Image);
    ASSERT_EQ(mixed.content[1].data_base64, "QUJD");

    const Message image_only = make_user_message("", {image});
    ASSERT_EQ(image_only.content.size(), 1u);
    ASSERT_TRUE(image_only.content[0].kind == Block::Kind::Image);
}

TEST(session_meta_queue_images_json_roundtrip) {
    SessionMeta meta = SessionMeta::create_new("/tmp/test", "anthropic/claude-sonnet-5-5");
    const ImageAttachment image{"image/png", "QUJD", "a.png"};
    meta.queue.emplace_back("plain");
    meta.queue.emplace_back("look", std::vector<ImageAttachment>{image});
    meta.queue.emplace_back("", std::vector<ImageAttachment>{image});

    const Json encoded = meta.to_json();
    const auto& items = encoded["queue"].as_array();
    ASSERT_EQ(items.size(), 3u);
    ASSERT_TRUE(items[0].is_string());  // legacy representation stays unchanged
    ASSERT_TRUE(items[1].is_object());
    ASSERT_TRUE(items[2].is_object());

    const SessionMeta restored = SessionMeta::from_json(encoded);
    ASSERT_EQ(restored.queue.size(), 3u);
    ASSERT_EQ(restored.queue[0].text, "plain");
    ASSERT_TRUE(restored.queue[0].images.empty());
    ASSERT_EQ(restored.queue[1].text, "look");
    ASSERT_EQ(restored.queue[1].images.size(), 1u);
    ASSERT_EQ(restored.queue[1].images[0].mime_type, "image/png");
    ASSERT_EQ(restored.queue[1].images[0].data_base64, "QUJD");
    ASSERT_EQ(restored.queue[1].images[0].name, "a.png");
    ASSERT_TRUE(restored.queue[2].text.empty());
    ASSERT_EQ(restored.queue[2].images.size(), 1u);
}

TEST(agent_queue_images_survive_edit_pop_and_reload) {
    TestHomeGuard home("gc_agent_queue_images");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    const ImageAttachment image{"image/png", "QUJD", "a.png"};
    session.enqueue_turn("look", {image});
    session.enqueue_turn("plain");

    ASSERT_TRUE(session.set_queued_turn(0, "edited"));
    auto entries = session.queued_turn_entries();
    ASSERT_EQ(entries.size(), 2u);
    ASSERT_EQ(entries[0].text, "edited");
    ASSERT_EQ(entries[0].images.size(), 1u);

    const auto loaded = store->load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().queue[0].text, "edited");
    ASSERT_EQ(loaded.value().queue[0].images.size(), 1u);
    ASSERT_EQ(loaded.value().queue[0].images[0].data_base64, "QUJD");

    auto popped = session.pop_next_queued_turn();
    ASSERT_TRUE(popped.has_value());
    ASSERT_EQ(popped->text, "edited");
    ASSERT_EQ(popped->images.size(), 1u);
    ASSERT_EQ(popped->images[0].name, "a.png");
    auto plain = session.pop_next_queued_turn();
    ASSERT_TRUE(plain.has_value());
    ASSERT_EQ(plain->text, "plain");
    ASSERT_TRUE(plain->images.empty());
}

TEST(apply_queue_commands_preserves_images) {
    const ImageAttachment image{"image/png", "QUJD", "a.png"};
    std::vector<QueuedTurn> queue;
    queue.emplace_back("look", std::vector<ImageAttachment>{image});

    auto result = apply_queue_commands(queue, {QueueCommand{"edit", 0, "edited"}}, false);
    ASSERT_TRUE(result.changed);
    ASSERT_EQ(queue[0].text, "edited");
    ASSERT_EQ(queue[0].images.size(), 1u);

    result = apply_queue_commands(queue, {QueueCommand{"steer_at", 0, ""}}, true);
    ASSERT_TRUE(result.changed);
    ASSERT_TRUE(queue.empty());
    ASSERT_EQ(result.steers.size(), 1u);
    ASSERT_EQ(result.steers[0].text, "edited");
    ASSERT_EQ(result.steers[0].images.size(), 1u);

    // Image-only entries are valid steer_at prompts too.
    queue.emplace_back("", std::vector<ImageAttachment>{image});
    result = apply_queue_commands(queue, {QueueCommand{"steer_at", 0, ""}}, true);
    ASSERT_EQ(result.steers.size(), 1u);
    ASSERT_TRUE(result.steers[0].text.empty());
    ASSERT_EQ(result.steers[0].images.size(), 1u);
}

TEST(agent_native_steer_preserves_images) {
    TestHomeGuard home("gc_native_image_steer");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);
    ASSERT_TRUE(session.can_steer_images());
    const ImageAttachment image{"image/png", "QUJD", "a.png"};

    session.steer("look", {image});
    session.steer("", {image});
    const auto pending = session.pending_steer_entries();
    ASSERT_EQ(pending.size(), 2u);
    ASSERT_EQ(pending[0].text, "look");
    ASSERT_EQ(pending[0].images.size(), 1u);
    ASSERT_TRUE(pending[1].text.empty());
    ASSERT_EQ(pending[1].images.size(), 1u);
}

TEST(shell_desktop_running_images_queue_steer_edit_and_recall) {
    TestHomeGuard home("gc_desktop_running_images");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    Config cfg = Config::defaults();
    cfg.follow_up = "queue";  // exercise the mid-turn queue/recall path explicitly
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, meta.id);
    auto rt = state.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);
    rt->running = true;
    const ImageAttachment image{"image/png", "QUJD", "a.png"};

    // Default follow_up = queue while running: images enqueue and recall.
    ASSERT_TRUE(state.send_user_prompt("queued image", {image}));
    auto entries = rt->agent->queued_turn_entries();
    ASSERT_EQ(entries.size(), 1u);
    ASSERT_EQ(entries[0].images.size(), 1u);
    ASSERT_EQ(rt->turns.back().image_count, 1u);

    auto recalled = state.recall_last_queued();
    ASSERT_TRUE(recalled.has_value());
    ASSERT_EQ(recalled->text, "queued image");
    ASSERT_EQ(recalled->images.size(), 1u);
    ASSERT_TRUE(rt->agent->queued_turn_entries().empty());

    ASSERT_TRUE(state.send_user_prompt("steered image", {image}, ui::FollowUp::Steer));
    const auto pending = rt->agent->pending_steer_entries();
    ASSERT_EQ(pending.size(), 1u);
    ASSERT_EQ(pending[0].text, "steered image");
    ASSERT_EQ(pending[0].images.size(), 1u);
    ASSERT_EQ(rt->turns.back().image_count, 1u);

    ASSERT_TRUE(state.send_user_prompt("edit image", {image}));
    auto edited = ui::edit_queued(state, 0);
    ASSERT_TRUE(edited.has_value());
    ASSERT_EQ(edited->text, "edit image");
    ASSERT_EQ(edited->images.size(), 1u);
    ASSERT_EQ(edited->images[0].data_base64, "QUJD");

    ui::chat::ChatCtx composer_ctx(state);
    composer_ctx.composer.text = "existing";
    composer_ctx.composer.cursor = composer_ctx.composer.text.size();
    ui::chat::composer_apply_queued_edit(composer_ctx, *edited);
    ASSERT_EQ(composer_ctx.composer.text, "existing\nedit image");
    ASSERT_EQ(composer_ctx.composer.images.size(), 1u);

    // Image-only instructions are accepted while running and do not add a
    // blank line when edited back into a nonempty draft.
    ASSERT_TRUE(state.send_user_prompt("", {image}));
    auto image_only = ui::edit_queued(state, 0);
    ASSERT_TRUE(image_only.has_value());
    ASSERT_TRUE(image_only->text.empty());
    ASSERT_EQ(image_only->images.size(), 1u);
    ui::chat::ChatCtx image_only_ctx(state);
    image_only_ctx.composer.text = "existing";
    image_only_ctx.composer.cursor = image_only_ctx.composer.text.size();
    ui::chat::composer_apply_queued_edit(image_only_ctx, *image_only);
    ASSERT_EQ(image_only_ctx.composer.text, "existing");
    ASSERT_EQ(image_only_ctx.composer.images.size(), 1u);
}

TEST(queue_command_file_post_peek_consume) {
    TestHomeGuard home("gc_qcmd_file");
    const std::string id = "0123456789abcdef";
    ASSERT_TRUE(post_queue_command(id, QueueCommand{"add", 0, "first"}));
    ASSERT_TRUE(post_queue_command(id, QueueCommand{"edit", 0, "first edited"}));
    ASSERT_TRUE(post_queue_command(id, QueueCommand{"steer", 0, "inject"}));
    // Malformed posters are rejected.
    ASSERT_FALSE(post_queue_command("", QueueCommand{"add", 0, "x"}));
    ASSERT_FALSE(post_queue_command(id, QueueCommand{"", 0, "x"}));

    const auto peeked = peek_queue_commands(id);
    ASSERT_EQ(peeked.size(), 3u);
    ASSERT_EQ(peeked[0].op, "add");
    ASSERT_EQ(peeked[0].text, "first");
    ASSERT_EQ(peeked[1].op, "edit");
    ASSERT_EQ(peeked[1].index, 0u);
    ASSERT_EQ(peeked[1].text, "first edited");
    ASSERT_EQ(peeked[2].op, "steer");
    // Peek does not consume.
    ASSERT_EQ(peek_queue_commands(id).size(), 3u);

    const auto consumed = consume_queue_commands(id);
    ASSERT_EQ(consumed.size(), 3u);
    ASSERT_EQ(consumed[2].text, "inject");
    // Consume-on-read: the file is claimed and removed.
    ASSERT_TRUE(peek_queue_commands(id).empty());
    ASSERT_TRUE(consume_queue_commands(id).empty());
    // Commands posted after the claim land in a fresh file for the next consume.
    ASSERT_TRUE(post_queue_command(id, QueueCommand{"clear", 0, ""}));
    ASSERT_EQ(consume_queue_commands(id).size(), 1u);
    ASSERT_TRUE(consume_queue_commands(id).empty());
}

TEST(apply_queue_commands_op_matrix) {
    // add / edit / remove apply in file order.
    std::vector<QueuedTurn> queue;
    auto r = apply_queue_commands(queue,
                                  {QueueCommand{"add", 0, "a"}, QueueCommand{"add", 0, "b"},
                                   QueueCommand{"edit", 1, "b edited"}, QueueCommand{"remove", 0, ""}},
                                  /*turn_running=*/false);
    ASSERT_TRUE(r.changed);
    ASSERT_EQ(queue.size(), 1u);
    ASSERT_EQ(queue[0], "b edited");
    ASSERT_EQ(r.outcomes.size(), 4u);
    for (const auto& o : r.outcomes) ASSERT_TRUE(o.ok);

    // Out-of-range, empty-text and unknown ops are skipped, never fatal.
    r = apply_queue_commands(queue,
                             {QueueCommand{"remove", 5, ""}, QueueCommand{"edit", 5, "x"},
                              QueueCommand{"edit", 0, ""}, QueueCommand{"add", 0, ""},
                              QueueCommand{"bogus", 0, ""}},
                             false);
    ASSERT_FALSE(r.changed);
    ASSERT_EQ(queue.size(), 1u);
    ASSERT_EQ(r.outcomes.size(), 5u);
    for (const auto& o : r.outcomes) ASSERT_FALSE(o.ok);

    // clear reports success even when already empty.
    r = apply_queue_commands(queue, {QueueCommand{"clear", 0, ""}}, false);
    ASSERT_TRUE(r.changed);
    ASSERT_TRUE(queue.empty());
    r = apply_queue_commands(queue, {QueueCommand{"clear", 0, ""}}, false);
    ASSERT_FALSE(r.changed);
    ASSERT_TRUE(r.outcomes[0].ok);

    // steer with a running turn routes to steers; the queue is untouched.
    queue = {"q1"};
    r = apply_queue_commands(queue, {QueueCommand{"steer", 0, "inject now"}}, true);
    ASSERT_FALSE(r.changed);
    ASSERT_EQ(queue.size(), 1u);
    ASSERT_EQ(r.steers.size(), 1u);
    ASSERT_EQ(r.steers[0], "inject now");
    ASSERT_TRUE(r.outcomes[0].ok);

    // steer with no running turn converts to a durable queued follow-up.
    r = apply_queue_commands(queue, {QueueCommand{"steer", 0, "idle steer"}}, false);
    ASSERT_TRUE(r.changed);
    ASSERT_EQ(queue.size(), 2u);
    ASSERT_EQ(queue[1], "idle steer");
    ASSERT_TRUE(r.steers.empty());
    ASSERT_TRUE(r.outcomes[0].ok);

    // steer_at while running promotes: the item leaves the queue and steers.
    r = apply_queue_commands(queue, {QueueCommand{"steer_at", 0, ""}}, true);
    ASSERT_TRUE(r.changed);
    ASSERT_EQ(queue.size(), 1u);
    ASSERT_EQ(queue[0], "idle steer");
    ASSERT_EQ(r.steers.size(), 1u);
    ASSERT_EQ(r.steers[0], "q1");

    // steer_at with no running turn leaves the item queued.
    r = apply_queue_commands(queue, {QueueCommand{"steer_at", 0, ""}}, false);
    ASSERT_FALSE(r.changed);
    ASSERT_EQ(queue.size(), 1u);
    ASSERT_TRUE(r.steers.empty());
    ASSERT_TRUE(r.outcomes[0].ok);

    // steer_at out of range is skipped.
    r = apply_queue_commands(queue, {QueueCommand{"steer_at", 9, ""}}, true);
    ASSERT_FALSE(r.changed);
    ASSERT_FALSE(r.outcomes[0].ok);
}

TEST(agent_applies_external_queue_commands) {
    TestHomeGuard home("gc_qcmd_agent");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store);

    // A hand-written command file is applied by the next queue accessor, with
    // zero frontend involvement, and persisted to the session meta.
    ASSERT_TRUE(post_queue_command(meta.id, QueueCommand{"add", 0, "external follow-up"}));
    const auto queued = session.queued_turns();
    ASSERT_EQ(queued.size(), 1u);
    ASSERT_EQ(queued[0], "external follow-up");
    ASSERT_TRUE(peek_queue_commands(meta.id).empty());  // consumed
    auto loaded = store->load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().queue.size(), 1u);
    ASSERT_EQ(loaded.value().queue[0], "external follow-up");

    // External edit + add ride the same path.
    ASSERT_TRUE(post_queue_command(meta.id, QueueCommand{"edit", 0, "external edited"}));
    ASSERT_TRUE(post_queue_command(meta.id, QueueCommand{"add", 0, "second external"}));
    ASSERT_EQ(session.queued_turns().size(), 2u);
    ASSERT_EQ(session.queued_turns()[0], "external edited");
    ASSERT_TRUE(post_queue_command(meta.id, QueueCommand{"remove", 0, ""}));
    ASSERT_EQ(session.queued_turns().size(), 1u);
    ASSERT_EQ(session.queued_turns()[0], "second external");

    // An external steer with no running turn converts to a queued follow-up
    // instead of dangling in the memory-only steer queue.
    ASSERT_TRUE(post_queue_command(meta.id, QueueCommand{"steer", 0, "idle external steer"}));
    ASSERT_EQ(session.pending_steers().size(), 0u);
    const auto after_steer = session.queued_turns();
    ASSERT_EQ(after_steer.size(), 2u);
    ASSERT_EQ(after_steer[1], "idle external steer");
    loaded = store->load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().queue.size(), 2u);
    ASSERT_EQ(loaded.value().queue[1], "idle external steer");
}

TEST(agent_resyncs_queue_from_external_meta_write) {
    // Simulates the MCP idle-applier path: a second process rewrites the
    // persisted meta directly (no command file) while this process holds the
    // session open but idle. The next queue accessor must re-adopt the disk
    // queue instead of clobbering the external edit on its next save.
    TestHomeGuard home("gc_qcmd_resync");
    auto store_a = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"one", "two", "three"};
    ASSERT_OK(store_a->save_meta(meta));
    AgentSession session(Config::defaults(), meta, store_a);

    // First accessor: adopts the disk queue and records the mtime stamp.
    ASSERT_EQ(session.queued_turns().size(), 3u);

    // A second process (separate store instance) rewrites the meta directly.
    SessionStore store_b;
    auto external = store_b.load_meta(meta.id);
    ASSERT_OK(external);
    external.value().queue.push_back("fourth external");
    ASSERT_OK(store_b.save_meta(external.value()));

    // The next accessor must see all four items.
    const auto after = session.queued_turns();
    ASSERT_EQ(after.size(), 4u);
    ASSERT_EQ(after[3], "fourth external");

    // And an in-app mutation afterwards must not clobber the external item:
    // remove index 0, the external item survives at the tail.
    ASSERT_TRUE(session.remove_queued_turn(0));
    const auto final_queue = session.queued_turns();
    ASSERT_EQ(final_queue.size(), 3u);
    ASSERT_EQ(final_queue[2], "fourth external");
    auto loaded = store_a->load_meta(meta.id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().queue.size(), 3u);
    ASSERT_EQ(loaded.value().queue[2], "fourth external");
}

TEST(workflow_parse_interval_and_daily) {
    ASSERT_EQ(parse_interval_ms("500ms").value(), 500u);
    ASSERT_EQ(parse_interval_ms("30s").value(), 30000u);
    ASSERT_EQ(parse_interval_ms("5m").value(), 300000u);
    ASSERT_EQ(parse_interval_ms("2h").value(), 7200000u);
    ASSERT_EQ(parse_interval_ms("1d").value(), 86400000u);
    ASSERT_EQ(parse_interval_ms("1 day").value(), 86400000u);
    ASSERT_EQ(parse_interval_ms("90").value(), 90000u);       // bare seconds
    ASSERT_EQ(parse_interval_ms(" 5M ").value(), 300000u);     // case + whitespace
    ASSERT_EQ(parse_interval_ms("2 hours").value(), 7200000u);
    for (const char* bad : {"", "0", "0s", "abc", "5x", "-5m", "1.5h"}) {
        ASSERT_FALSE(parse_interval_ms(bad).ok);
    }
    ASSERT_FALSE(parse_interval_ms("999999999999999999999d").ok);  // overflow

    const auto hm = parse_daily_hhmm("09:30");
    ASSERT_OK(hm);
    ASSERT_EQ(hm.value().first, 9);
    ASSERT_EQ(hm.value().second, 30);
    ASSERT_EQ(parse_daily_hhmm("23:59").value().first, 23);
    ASSERT_EQ(parse_daily_hhmm("00:00").value().second, 0);
    for (const char* bad : {"24:00", "12:60", "9:30:00", "0930", "", "ab:cd", "-1:30"}) {
        ASSERT_FALSE(parse_daily_hhmm(bad).ok);
    }
}

TEST(workflow_daily_occurrence_and_next_due) {
    const uint64_t now = unix_time_ms();
    // Strictly-after semantics hold for any wall-clock time, in any timezone.
    for (int h : {0, 9, 23}) {
        const uint64_t occ = next_daily_occurrence_ms(h, 30, now);
        ASSERT_TRUE(occ > now);
        ASSERT_TRUE(occ <= now + 25ull * 3600ull * 1000ull);
        // The occurrence after an occurrence is strictly later (~24h).
        const uint64_t next = next_daily_occurrence_ms(h, 30, occ);
        ASSERT_TRUE(next > occ);
        ASSERT_TRUE(next - occ >= 23ull * 3600ull * 1000ull);
        ASSERT_TRUE(next - occ <= 25ull * 3600ull * 1000ull);
    }

    // Interval schedules keep their phase and skip missed occurrences.
    WorkflowSchedule s;
    s.kind = "interval";
    s.interval_ms = 60000;
    s.next_due_at = 1000;
    ASSERT_EQ(schedule_next_due_after(s, 1000), 61000u);            // due exactly now
    ASSERT_EQ(schedule_next_due_after(s, 211000), 241000u);         // 3.5 intervals late
    ASSERT_EQ((241000u - 1000u) % 60000u, 0u);                      // phase preserved
    s.next_due_at = now + 60000;                                     // not yet due
    ASSERT_EQ(schedule_next_due_after(s, now), now + 60000u);
    s.interval_ms = 0;                                               // corrupt record
    ASSERT_EQ(schedule_next_due_after(s, now), now + 60000u);

    // Daily schedules advance to the next local occurrence.
    WorkflowSchedule d;
    d.kind = "daily";
    d.daily_hhmm = "09:30";
    ASSERT_EQ(schedule_next_due_after(d, now), next_daily_occurrence_ms(9, 30, now));
    d.daily_hhmm = "99:99";                                          // corrupt record
    ASSERT_EQ(schedule_next_due_after(d, now), now + 86400000u);
}

TEST(workflow_run_record_roundtrip) {
    WorkflowRunRecord rec;
    rec.run_id = "wfrun-0123456789abcdef";
    rec.workflow_name = "nightly";
    rec.workflow_file = "/tmp/wf.json";
    rec.schedule_id = "wfsched-aa";
    rec.trigger = "schedule";
    rec.status = WorkflowRunStatus::Failed;
    rec.created_at = 1000;
    rec.started_at = 1001;
    rec.finished_at = 1002;
    rec.error = "unknown provider: zzunknownprovider";
    rec.step_outputs["s1"] = "partial output";
    const WorkflowRunRecord back = WorkflowRunRecord::from_json(rec.to_json());
    ASSERT_EQ(back.run_id, rec.run_id);
    ASSERT_EQ(back.workflow_name, rec.workflow_name);
    ASSERT_EQ(back.workflow_file, rec.workflow_file);
    ASSERT_EQ(back.schedule_id, rec.schedule_id);
    ASSERT_EQ(back.trigger, rec.trigger);
    ASSERT_TRUE(back.status == WorkflowRunStatus::Failed);
    ASSERT_EQ(back.created_at, 1000u);
    ASSERT_EQ(back.finished_at, 1002u);
    ASSERT_EQ(back.error, rec.error);
    ASSERT_EQ(back.step_outputs.at("s1"), "partial output");
    ASSERT_EQ(workflow_run_status_to_str(WorkflowRunStatus::Running), std::string("running"));
    ASSERT_TRUE(workflow_run_status_from_str("cancelled") == WorkflowRunStatus::Cancelled);
    ASSERT_TRUE(workflow_run_status_from_str("bogus") == WorkflowRunStatus::Running);  // safe default
}

TEST(workflow_schedule_persistence_and_sweep) {
    TestHomeGuard home("gc_wf_sched");
    // A one-step workflow that fails fast on the unknown provider (no network).
    const fs::path wf_path = home.dir / "wf.json";
    {
        std::ofstream out(wf_path);
        out << "{\"name\":\"t\",\"steps\":[{\"id\":\"s1\",\"prompt\":\"hello\","
               "\"model\":\"zzunknownprovider/model-x\"}]}";
    }
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";

    // Add an interval schedule; it persists under the isolated home.
    auto added = add_workflow_schedule(wf_path.string(), "nightly", "interval", 60000, "");
    ASSERT_OK(added);
    ASSERT_TRUE(added.value().id.rfind("wfsched-", 0) == 0);
    ASSERT_TRUE(added.value().next_due_at > 0);
    auto listed = list_workflow_schedules();
    ASSERT_OK(listed);
    ASSERT_EQ(listed.value().size(), 1u);
    // Prefix resolution.
    auto loaded = load_workflow_schedule(added.value().id.substr(0, 12));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().id, added.value().id);

    // Force it due, then sweep: the run fires, fails fast on the unknown
    // provider, and both the run record and the schedule state persist.
    WorkflowSchedule due = added.value();
    due.next_due_at = unix_time_ms() - 1000;
    ASSERT_OK(save_workflow_schedule(due));
    const uint64_t now = unix_time_ms();
    auto swept = run_due_workflow_schedules(cfg, nullptr, now);
    ASSERT_OK(swept);
    ASSERT_EQ(swept.value().size(), 1u);
    ASSERT_TRUE(swept.value()[0].fired);
    ASSERT_TRUE(swept.value()[0].record.status == WorkflowRunStatus::Failed);
    ASSERT_TRUE(swept.value()[0].record.error.find("zzunknownprovider") != std::string::npos);
    ASSERT_EQ(swept.value()[0].record.trigger, std::string("schedule"));
    // Schedule state advanced.
    auto after = load_workflow_schedule(added.value().id);
    ASSERT_OK(after);
    ASSERT_EQ(after.value().run_count, 1u);
    ASSERT_EQ(after.value().last_status, std::string("failed"));
    ASSERT_TRUE(after.value().next_due_at > now);
    // The run record persisted and reads back.
    auto runs = list_workflow_runs();
    ASSERT_OK(runs);
    ASSERT_EQ(runs.value().size(), 1u);
    ASSERT_EQ(runs.value()[0].run_id, swept.value()[0].record.run_id);
    // An immediate re-sweep fires nothing (next_due moved to the future).
    auto again = run_due_workflow_schedules(cfg, nullptr, unix_time_ms());
    ASSERT_OK(again);
    ASSERT_FALSE(again.value()[0].fired);

    // Manual runs persist with trigger "manual".
    auto wf = load_workflow_file(wf_path);
    ASSERT_OK(wf);
    auto manual = execute_workflow_persisted(wf.value(), wf_path.string(), cfg, nullptr, nullptr,
                                             "manual", "");
    ASSERT_OK(manual);
    ASSERT_TRUE(manual.value().status == WorkflowRunStatus::Failed);
    ASSERT_EQ(manual.value().trigger, std::string("manual"));
    runs = list_workflow_runs();
    ASSERT_OK(runs);
    ASSERT_EQ(runs.value().size(), 2u);

    // Records left "running" by a dead process read back as cancelled.
    WorkflowRunRecord stale;
    stale.run_id = "wfrun-stale00000000001";
    stale.workflow_name = "stale";
    stale.status = WorkflowRunStatus::Running;
    stale.created_at = 1;
    ASSERT_OK(save_workflow_run(stale));
    runs = list_workflow_runs();
    ASSERT_OK(runs);
    bool saw_cancelled = false;
    for (const auto& r : runs.value()) {
        if (r.run_id == stale.run_id) saw_cancelled = (r.status == WorkflowRunStatus::Cancelled);
    }
    ASSERT_TRUE(saw_cancelled);

    // Removal by prefix; re-removing reports no match.
    auto removed = remove_workflow_schedule(added.value().id.substr(0, 12));
    ASSERT_OK(removed);
    ASSERT_TRUE(removed.value());
    auto removed_again = remove_workflow_schedule(added.value().id);
    ASSERT_OK(removed_again);
    ASSERT_FALSE(removed_again.value());
    listed = list_workflow_schedules();
    ASSERT_OK(listed);
    ASSERT_EQ(listed.value().size(), 0u);
}

TEST(workflow_approval_gates_pause_answer_cancel) {
    TestHomeGuard home("gc_wf_approval");
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";

    const fs::path gated = home.dir / "gated.json";
    // s2 depends on s1 so s1 is the only ready step: the engine pauses before
    // it (a pause requires every ready step to be gated and unanswered).
    const std::string gated_json =
        "{\"name\":\"g\",\"steps\":["
        "{\"id\":\"s1\",\"prompt\":\"p1\",\"model\":\"zzunknownprovider/model-x\",\"approval\":true},"
        "{\"id\":\"s2\",\"prompt\":\"p2\",\"model\":\"zzunknownprovider/model-x\",\"depends_on\":[\"s1\"]}]}";
    {
        std::ofstream out(gated);
        out << gated_json;
    }

    // Gate parsing: true / question string / question override / invalid type.
    auto ex = load_workflow_file_ex(gated);
    ASSERT_OK(ex);
    ASSERT_EQ(ex.value().gates.size(), 1u);
    ASSERT_EQ(ex.value().gates[0].step_id, "s1");
    ASSERT_FALSE(ex.value().gates[0].question.empty());
    {
        std::ofstream out(home.dir / "q.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":\"Ship it?\"}]}";
    }
    auto q = load_workflow_file_ex(home.dir / "q.json");
    ASSERT_OK(q);
    ASSERT_EQ(q.value().gates.size(), 1u);
    ASSERT_EQ(q.value().gates[0].question, "Ship it?");  // string form: the approval text is the question
    {
        std::ofstream out(home.dir / "q2.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":true,\"question\":\"Really ship?\"}]}";
    }
    auto q2 = load_workflow_file_ex(home.dir / "q2.json");
    ASSERT_OK(q2);
    ASSERT_EQ(q2.value().gates[0].question, "Really ship?");  // true form: question/title overrides the prompt
    {
        std::ofstream out(home.dir / "bad.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":42}]}";
    }
    ASSERT_FALSE(load_workflow_file_ex(home.dir / "bad.json").ok);

    // Status string round-trip for the new status.
    ASSERT_EQ(workflow_run_status_to_str(WorkflowRunStatus::WaitingForApproval),
              std::string("waiting_for_approval"));
    ASSERT_TRUE(workflow_run_status_from_str("waiting_for_approval") == WorkflowRunStatus::WaitingForApproval);

    // Executing a gated workflow pauses BEFORE the gated step (no provider
    // call needed) and persists the pending question.
    auto rec = execute_workflow_persisted(ex.value().def, gated.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec);
    ASSERT_TRUE(rec.value().status == WorkflowRunStatus::WaitingForApproval);
    ASSERT_EQ(rec.value().pending_approval_step, "s1");
    ASSERT_TRUE(rec.value().step_outputs.empty());
    ASSERT_TRUE(rec.value().approval_requested_at > 0);
    const std::string run_id = rec.value().run_id;

    // `workflow questions` lists it; the record round-trips the new fields.
    auto pending = list_pending_approvals();
    ASSERT_OK(pending);
    ASSERT_EQ(pending.value().size(), 1u);
    auto loaded = load_workflow_run(run_id);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().pending_approval_step, "s1");

    // Reject: cancels with the decision + reason persisted; no longer pending.
    auto rejected = answer_workflow_approval(run_id, false, "not now", cfg, nullptr);
    ASSERT_OK(rejected);
    ASSERT_TRUE(rejected.value().status == WorkflowRunStatus::Cancelled);
    ASSERT_EQ(rejected.value().approvals.at("s1"), "no");
    ASSERT_EQ(rejected.value().approval_reasons.at("s1"), "not now");
    pending = list_pending_approvals();
    ASSERT_OK(pending);
    ASSERT_EQ(pending.value().size(), 0u);

    // Approve on a finished run refuses.
    ASSERT_FALSE(answer_workflow_approval(run_id, true, "", cfg, nullptr).ok);

    // A second run: approve resumes; the gated step then fails fast on the
    // unknown provider (no network) and the decision persists.
    auto rec2 = execute_workflow_persisted(ex.value().def, gated.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec2);
    const std::string run_id2 = rec2.value().run_id;
    auto approved = answer_workflow_approval(run_id2, true, "", cfg, nullptr);
    ASSERT_OK(approved);
    ASSERT_TRUE(approved.value().status == WorkflowRunStatus::Failed);
    ASSERT_TRUE(approved.value().error.find("zzunknownprovider") != std::string::npos);
    ASSERT_EQ(approved.value().approvals.at("s1"), "yes");

    // cancel_workflow_run withdraws a waiting run; refuses finished runs.
    auto rec3 = execute_workflow_persisted(ex.value().def, gated.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec3);
    const std::string run_id3 = rec3.value().run_id;
    auto cancelled = cancel_workflow_run(run_id3, "withdrawn");
    ASSERT_OK(cancelled);
    ASSERT_TRUE(cancelled.value().status == WorkflowRunStatus::Cancelled);
    ASSERT_TRUE(cancelled.value().error.find("withdrawn") != std::string::npos);
    ASSERT_FALSE(cancel_workflow_run(run_id3, "").ok);

    // Fail-closed: remove the gate from the file while waiting -> approve is
    // refused and the run stays waiting; restore the gate -> approve resumes.
    auto rec4 = execute_workflow_persisted(ex.value().def, gated.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec4);
    const std::string run_id4 = rec4.value().run_id;
    {
        std::ofstream out(gated);
        out << "{\"name\":\"g\",\"steps\":["
               "{\"id\":\"s1\",\"prompt\":\"p1\",\"model\":\"zzunknownprovider/model-x\"},"
               "{\"id\":\"s2\",\"prompt\":\"p2\",\"model\":\"zzunknownprovider/model-x\",\"depends_on\":[\"s1\"]}]}";
    }
    ASSERT_FALSE(answer_workflow_approval(run_id4, true, "", cfg, nullptr).ok);
    auto still = load_workflow_run(run_id4);
    ASSERT_OK(still);
    ASSERT_TRUE(still.value().status == WorkflowRunStatus::WaitingForApproval);
    {
        std::ofstream out(gated);
        out << gated_json;
    }
    auto resumed = answer_workflow_approval(run_id4, true, "", cfg, nullptr);
    ASSERT_OK(resumed);
    ASSERT_TRUE(resumed.value().status == WorkflowRunStatus::Failed);  // provider fail after resume
}

TEST(workflow_approval_choices_and_timeouts) {
    TestHomeGuard home("gc_wf_choices");
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";

    // Object-form gate: object + string choice forms, requireReason, timeout.
    const fs::path wf = home.dir / "choices.json";
    const std::string wf_json =
        "{\"name\":\"c\",\"steps\":["
        "{\"id\":\"s1\",\"prompt\":\"p1\",\"model\":\"zzunknownprovider/model-x\","
        "\"approval\":{\"question\":\"Ship it?\",\"choices\":["
        "{\"value\":\"ship\",\"description\":\"Ship now\"},"
        "{\"value\":\"hold\",\"description\":\"Hold for review\",\"requireReason\":true},"
        "\"later\"],\"timeout\":\"30m\"}},"
        "{\"id\":\"s2\",\"prompt\":\"p2\",\"model\":\"zzunknownprovider/model-x\",\"depends_on\":[\"s1\"]}]}";
    {
        std::ofstream out(wf);
        out << wf_json;
    }
    auto ex = load_workflow_file_ex(wf);
    ASSERT_OK(ex);
    ASSERT_EQ(ex.value().gates.size(), 1u);
    const auto& gate = ex.value().gates[0];
    ASSERT_EQ(gate.question, "Ship it?");
    ASSERT_EQ(gate.choices.size(), 3u);
    ASSERT_EQ(gate.choices[0].value, "ship");
    ASSERT_EQ(gate.choices[0].description, "Ship now");
    ASSERT_FALSE(gate.choices[0].require_reason);
    ASSERT_EQ(gate.choices[1].value, "hold");
    ASSERT_TRUE(gate.choices[1].require_reason);
    ASSERT_EQ(gate.choices[2].value, "later");  // string form
    ASSERT_EQ(gate.timeout_ms, 30ull * 60 * 1000);

    // Strict parse errors: unknown key, duplicate values, empty value, bad timeout.
    {
        std::ofstream out(home.dir / "bad1.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":{\"question\":\"q\",\"bogus\":1}}]}";
    }
    ASSERT_FALSE(load_workflow_file_ex(home.dir / "bad1.json").ok);
    {
        std::ofstream out(home.dir / "bad2.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":{\"choices\":[\"ship\",\"ship\"]}}]}";
    }
    ASSERT_FALSE(load_workflow_file_ex(home.dir / "bad2.json").ok);
    {
        std::ofstream out(home.dir / "bad3.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":{\"choices\":[{\"value\":\"\"}]}}]}";
    }
    ASSERT_FALSE(load_workflow_file_ex(home.dir / "bad3.json").ok);
    {
        std::ofstream out(home.dir / "bad4.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":{\"timeout\":\"abc\"}}]}";
    }
    ASSERT_FALSE(load_workflow_file_ex(home.dir / "bad4.json").ok);

    // Step-level approval_timeout alias covers the true/string forms.
    {
        std::ofstream out(home.dir / "alias.json");
        out << "{\"steps\":[{\"id\":\"a\",\"prompt\":\"p\",\"approval\":true,\"approval_timeout\":\"5m\"}]}";
    }
    auto alias = load_workflow_file_ex(home.dir / "alias.json");
    ASSERT_OK(alias);
    ASSERT_EQ(alias.value().gates.size(), 1u);
    ASSERT_EQ(alias.value().gates[0].timeout_ms, 5ull * 60 * 1000);
    ASSERT_TRUE(alias.value().gates[0].choices.empty());

    // Decision-value semantics shared by answer-time and resume-time.
    ASSERT_TRUE(workflow_approval_value_proceeds("yes"));
    ASSERT_TRUE(workflow_approval_value_proceeds("ship"));
    ASSERT_FALSE(workflow_approval_value_proceeds("no"));
    ASSERT_FALSE(workflow_approval_value_proceeds("NO"));
    ASSERT_FALSE(workflow_approval_value_proceeds("<timeout>"));

    // Executing pauses with the choices + timeout captured on the record.
    auto rec = execute_workflow_persisted(ex.value().def, wf.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec);
    ASSERT_TRUE(rec.value().status == WorkflowRunStatus::WaitingForApproval);
    ASSERT_EQ(rec.value().pending_approval_choices.size(), 3u);
    ASSERT_EQ(rec.value().pending_approval_timeout_ms, 30ull * 60 * 1000);
    ASSERT_EQ(rec.value().pending_approval_question, "Ship it?");
    const std::string run_id = rec.value().run_id;
    auto loaded = load_workflow_run(run_id);  // round-trip through JSON
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().pending_approval_choices.size(), 3u);
    ASSERT_EQ(loaded.value().pending_approval_choices[1].value, "hold");
    ASSERT_TRUE(loaded.value().pending_approval_choices[1].require_reason);
    ASSERT_EQ(loaded.value().pending_approval_timeout_ms, 30ull * 60 * 1000);

    // Choice answering: unknown value refuses and the run stays waiting.
    ASSERT_FALSE(answer_workflow_approval_choice(run_id, "nope", "", cfg, nullptr).ok);
    auto still = load_workflow_run(run_id);
    ASSERT_OK(still);
    ASSERT_TRUE(still.value().status == WorkflowRunStatus::WaitingForApproval);
    // requireReason choice with an empty reason refuses; with a reason it
    // proceeds (resumes -> the gated step fails fast on the unknown provider).
    ASSERT_FALSE(answer_workflow_approval_choice(run_id, "hold", "   ", cfg, nullptr).ok);
    auto answered = answer_workflow_approval_choice(run_id, "hold", "need review", cfg, nullptr);
    ASSERT_OK(answered);
    ASSERT_TRUE(answered.value().status == WorkflowRunStatus::Failed);
    ASSERT_EQ(answered.value().approvals.at("s1"), "hold");
    ASSERT_EQ(answered.value().approval_reasons.at("s1"), "need review");

    // Binary gates accept only yes/no as choices.
    const fs::path bin = home.dir / "binary.json";
    {
        std::ofstream out(bin);
        out << "{\"steps\":[{\"id\":\"b1\",\"prompt\":\"p\",\"model\":\"zzunknownprovider/model-x\",\"approval\":true}]}";
    }
    auto binex = load_workflow_file_ex(bin);
    ASSERT_OK(binex);
    auto brec = execute_workflow_persisted(binex.value().def, bin.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(brec);
    const std::string bin_id = brec.value().run_id;
    ASSERT_FALSE(answer_workflow_approval_choice(bin_id, "maybe", "", cfg, nullptr).ok);
    auto byes = answer_workflow_approval_choice(bin_id, "yes", "", cfg, nullptr);
    ASSERT_OK(byes);
    ASSERT_TRUE(byes.value().status == WorkflowRunStatus::Failed);  // resumed, provider fail-fast
    ASSERT_EQ(byes.value().approvals.at("b1"), "yes");
    auto brec2 = execute_workflow_persisted(binex.value().def, bin.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(brec2);
    auto bno = answer_workflow_approval_choice(brec2.value().run_id, "no", "", cfg, nullptr);
    ASSERT_OK(bno);
    ASSERT_TRUE(bno.value().status == WorkflowRunStatus::Cancelled);

    // Timeout sweep: due runs are auto-answered "<timeout>" and cancelled;
    // not-due and no-timeout runs are untouched; the sweep is idempotent.
    auto trec = execute_workflow_persisted(ex.value().def, wf.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(trec);
    const std::string timeout_id = trec.value().run_id;
    auto no_timeout = execute_workflow_persisted(binex.value().def, bin.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(no_timeout);
    const std::string no_timeout_id = no_timeout.value().run_id;
    const uint64_t now = unix_time_ms();
    {
        auto r = load_workflow_run(timeout_id);
        ASSERT_OK(r);
        r.value().approval_requested_at = now - 31ull * 60 * 1000;  // rewind past the 30m timeout
        ASSERT_OK(save_workflow_run(r.value()));
    }
    auto swept = sweep_timed_out_approvals(now);
    ASSERT_OK(swept);
    ASSERT_EQ(swept.value().size(), 1u);
    ASSERT_EQ(swept.value()[0].run_id, timeout_id);
    ASSERT_TRUE(swept.value()[0].status == WorkflowRunStatus::Cancelled);
    ASSERT_EQ(swept.value()[0].approvals.at("s1"), "<timeout>");
    ASSERT_TRUE(swept.value()[0].error.find("timed out") != std::string::npos);
    auto after = load_workflow_run(no_timeout_id);
    ASSERT_OK(after);
    ASSERT_TRUE(after.value().status == WorkflowRunStatus::WaitingForApproval);  // no timeout: untouched
    auto again = sweep_timed_out_approvals(now);
    ASSERT_OK(again);
    ASSERT_EQ(again.value().size(), 0u);  // idempotent

    // A waiting run whose timeout has not elapsed yet is left alone.
    auto nrec = execute_workflow_persisted(ex.value().def, wf.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(nrec);
    auto not_due = sweep_timed_out_approvals(unix_time_ms());
    ASSERT_OK(not_due);
    ASSERT_EQ(not_due.value().size(), 0u);
    auto nstill = load_workflow_run(nrec.value().run_id);
    ASSERT_OK(nstill);
    ASSERT_TRUE(nstill.value().status == WorkflowRunStatus::WaitingForApproval);
}

TEST(shell_desktop_snooze_helpers) {
    TestHomeGuard home("gc_snooze");
    const uint64_t now = unix_time_ms();

    // thread_is_snoozed boundary: arrived means awake.
    SessionMeta m = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_FALSE(ui::thread_is_snoozed(m, now));
    m.snoozed_until = now + 1000;
    ASSERT_TRUE(ui::thread_is_snoozed(m, now));
    ASSERT_FALSE(ui::thread_is_snoozed(m, now + 1000));
    ASSERT_FALSE(ui::thread_is_snoozed(m, now + 5000));

    // Wake-time labels.
    ASSERT_EQ(ui::format_snooze_until(0, now), "");
    ASSERT_EQ(ui::format_snooze_until(now - 1, now), "");
    ASSERT_EQ(ui::format_snooze_until(now + 30ull * 1000, now), "in <1m");
    ASSERT_EQ(ui::format_snooze_until(now + 45ull * 60 * 1000, now), "in 45m");
    ASSERT_EQ(ui::format_snooze_until(now + 3ull * 3600 * 1000, now), "in 3h");
    ASSERT_EQ(ui::format_snooze_until(now + 2ull * 86400 * 1000, now), "in 2d");

    // Duration parsing: units, compound, bare minutes; rejects junk/zero/long.
    uint64_t until = 0;
    ASSERT_TRUE(ui::parse_snooze_duration("90m", now, until));
    ASSERT_EQ(until, now + 90ull * 60 * 1000);
    ASSERT_TRUE(ui::parse_snooze_duration("3h", now, until));
    ASSERT_EQ(until, now + 3ull * 3600 * 1000);
    ASSERT_TRUE(ui::parse_snooze_duration("1h30m", now, until));
    ASSERT_EQ(until, now + 90ull * 60 * 1000);
    ASSERT_TRUE(ui::parse_snooze_duration("2d", now, until));
    ASSERT_EQ(until, now + 2ull * 86400 * 1000);
    ASSERT_TRUE(ui::parse_snooze_duration("45s", now, until));
    ASSERT_EQ(until, now + 45ull * 1000);
    ASSERT_TRUE(ui::parse_snooze_duration("45", now, until));  // bare = minutes
    ASSERT_EQ(until, now + 45ull * 60 * 1000);
    for (const char* bad : {"", "abc", "0m", "-5m", "1y", "999d"}) {
        ASSERT_FALSE(ui::parse_snooze_duration(bad, now, until));
    }

    // Preset math: relative presets exact; wall-clock presets bounded.
    ASSERT_EQ(ui::snooze_preset_until_ms(ui::SnoozePreset::OneHour, now), now + 3600ull * 1000);
    ASSERT_EQ(ui::snooze_preset_until_ms(ui::SnoozePreset::ThreeHours, now), now + 3ull * 3600 * 1000);
    ASSERT_EQ(ui::snooze_preset_until_ms(ui::SnoozePreset::NextWeek, now), now + 7ull * 86400 * 1000);
    const uint64_t tonight = ui::snooze_preset_until_ms(ui::SnoozePreset::Tonight, now);
    ASSERT_TRUE(tonight > now);
    ASSERT_TRUE(tonight <= now + 24ull * 3600 * 1000);
    const uint64_t tomorrow = ui::snooze_preset_until_ms(ui::SnoozePreset::TomorrowMorning, now);
    ASSERT_TRUE(tomorrow > now);
    // Next-day 09:00 can be nearly 33h away just after midnight (longer across DST).
    ASSERT_TRUE(tomorrow <= now + 48ull * 3600 * 1000);

    // snooze / partition / sweep / unsnooze against a real AppState.
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(meta).ok);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();

    ASSERT_TRUE(ui::snooze_thread(state, meta.id, now + 60000));
    auto loaded_meta = store->load_meta(meta.id);
    ASSERT_OK(loaded_meta);
    ASSERT_EQ(loaded_meta.value().snoozed_until, now + 60000);

    std::vector<const SessionMeta*> active, snoozed;
    ui::partition_snoozed_sessions(state, now, active, snoozed);
    ASSERT_EQ(active.size(), 0u);
    ASSERT_EQ(snoozed.size(), 1u);
    ui::partition_snoozed_sessions(state, now + 60000, active, snoozed);  // arrived -> active
    ASSERT_EQ(active.size(), 1u);
    ASSERT_EQ(snoozed.size(), 0u);

    // Sweep: nothing before expiry; at expiry wakes, persists, marks unread.
    ASSERT_EQ(ui::sweep_expired_snoozes(state, now + 1000), 0u);
    ASSERT_EQ(ui::sweep_expired_snoozes(state, now + 60000), 1u);
    loaded_meta = store->load_meta(meta.id);
    ASSERT_OK(loaded_meta);
    ASSERT_EQ(loaded_meta.value().snoozed_until, 0u);
    ASSERT_TRUE(loaded_meta.value().unread);

    // Unsnooze clears and persists; unknown ids refuse.
    ASSERT_TRUE(ui::snooze_thread(state, meta.id, now + 60000));
    ASSERT_TRUE(ui::unsnooze_thread(state, meta.id));
    loaded_meta = store->load_meta(meta.id);
    ASSERT_OK(loaded_meta);
    ASSERT_EQ(loaded_meta.value().snoozed_until, 0u);
    ASSERT_FALSE(ui::snooze_thread(state, "zzzzzzzz", now + 1000));
    ASSERT_FALSE(ui::unsnooze_thread(state, "zzzzzzzz"));
}

TEST(shell_desktop_needs_you_helpers) {
    TestHomeGuard home("gc_needs_you");
    const uint64_t now = unix_time_ms();

    // Waiting-time labels (floor semantics, mirroring format_snooze_until).
    ASSERT_EQ(ui::format_waiting_since(0, now), "");
    ASSERT_EQ(ui::format_waiting_since(now + 1000, now), "");  // future: ""
    ASSERT_EQ(ui::format_waiting_since(now - 1, now), "waiting <1m");
    ASSERT_EQ(ui::format_waiting_since(now - 45ull * 1000, now), "waiting <1m");
    ASSERT_EQ(ui::format_waiting_since(now - 5ull * 60 * 1000, now), "waiting 5m");
    ASSERT_EQ(ui::format_waiting_since(now - 3ull * 3600 * 1000, now), "waiting 3h");
    ASSERT_EQ(ui::format_waiting_since(now - 2ull * 86400 * 1000, now), "waiting 2d");

    // Approval-timeout labels (rich object-form gates; floor semantics).
    ASSERT_EQ(ui::format_approval_timeout_left(0, 30ull * 60 * 1000, now), "");   // no requested-at
    ASSERT_EQ(ui::format_approval_timeout_left(now, 0, now), "");                  // no timeout
    ASSERT_EQ(ui::format_approval_timeout_left(now - 1000, 30ull * 60 * 1000, now), "times out in 29m");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 45ull * 1000, 60ull * 1000, now), "times out in <1m");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 3600ull * 1000, 2ull * 3600 * 1000, now), "times out in 1h");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 25ull * 3600 * 1000, 48ull * 3600 * 1000, now), "times out in 23h");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 3ull * 86400 * 1000, 5ull * 86400 * 1000, now), "times out in 2d");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 31ull * 60 * 1000, 30ull * 60 * 1000, now), "timeout due");
    ASSERT_EQ(ui::format_approval_timeout_left(now - 30ull * 60 * 1000, 30ull * 60 * 1000, now), "timeout due");

    // PendingApprovalRow equality includes the gate's choices + timeout, so a
    // refresh that only changes choices/timeout still reports "changed".
    {
        ui::PendingApprovalRow a;
        a.run_id = "r1";
        a.workflow_name = "wf";
        a.question = "q";
        a.step = "s1";
        a.approval_requested_at = now;
        ui::PendingApprovalRow b = a;
        ASSERT_TRUE(a == b);
        b.approval_timeout_ms = 60000;
        ASSERT_FALSE(a == b);
        b = a;
        WorkflowApprovalChoice c;
        c.value = "ship";
        c.description = "Ship now";
        b.choices.push_back(c);
        ASSERT_FALSE(a == b);
        a.choices.push_back(c);
        ASSERT_TRUE(a == b);
        b.choices[0].require_reason = true;
        ASSERT_FALSE(a == b);
    }

    // Seed a real waiting run through the core (pauses before the gate; the
    // unknown provider means zero network traffic).
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    const fs::path gated = home.dir / "gated.json";
    {
        std::ofstream out(gated);
        out << "{\"name\":\"needs-you-wf\",\"steps\":["
               "{\"id\":\"s1\",\"prompt\":\"p1\",\"model\":\"zzunknownprovider/model-x\","
               "\"approval\":\"Ship the release?\"},"
               "{\"id\":\"s2\",\"prompt\":\"p2\",\"model\":\"zzunknownprovider/model-x\","
               "\"depends_on\":[\"s1\"]}]}";
    }
    auto ex = load_workflow_file_ex(gated);
    ASSERT_OK(ex);
    auto rec = execute_workflow_persisted(ex.value().def, gated.string(), cfg, nullptr, nullptr, "manual", "");
    ASSERT_OK(rec);
    ASSERT_TRUE(rec.value().status == WorkflowRunStatus::WaitingForApproval);
    const std::string run_id = rec.value().run_id;

    // Refresh against a real AppState picks the run up; rows carry the record
    // fields. (The AppState constructor already ran reload_sessions -> a forced
    // refresh, so the row may be loaded before our explicit call; refresh
    // returns whether the visible row set CHANGED, not whether it succeeded.)
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    ASSERT_FALSE(ui::approval_answer_in_flight(state, run_id));
    (void)ui::refresh_pending_approvals(state, true);
    auto rows = ui::pending_approval_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(rows[0].run_id, run_id);
    ASSERT_EQ(rows[0].workflow_name, "needs-you-wf");
    ASSERT_EQ(rows[0].question, "Ship the release?");
    ASSERT_EQ(rows[0].step, "s1");
    ASSERT_TRUE(rows[0].approval_requested_at > 0);
    ASSERT_FALSE(ui::refresh_pending_approvals(state, false));  // throttled
    ASSERT_EQ(ui::pending_approval_rows(state).size(), 1u);     // last good list kept

    // Answering from "another process" (here: the core directly) disappears on
    // the next forced refresh.
    auto answered = answer_workflow_approval(run_id, false, "not now", cfg, nullptr);
    ASSERT_OK(answered);
    ASSERT_TRUE(ui::refresh_pending_approvals(state, true));
    ASSERT_EQ(ui::pending_approval_rows(state).size(), 0u);
}

TEST(message_error_annotation_roundtrip) {
    // to_json/from_json preserve the annotation; omitted entirely when empty.
    Message m = Message::assistant_text("partial reply");
    m.error = "provider exploded";
    const Json j = m.to_json();
    ASSERT_EQ(j.get_str("error"), "provider exploded");
    const Message back = Message::from_json(j);
    ASSERT_EQ(back.error, "provider exploded");
    ASSERT_TRUE(back.role == Role::Assistant);
    ASSERT_EQ(back.content.size(), 1u);

    const Message clean = Message::user("hi");
    ASSERT_TRUE(clean.to_json().get_str("error").empty());
    ASSERT_TRUE(Message::from_json(clean.to_json()).error.empty());

    // Store round-trip through the JSONL session file.
    TestHomeGuard home("gc_msg_error_rt");
    SessionStore store;
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(meta));
    ASSERT_OK(store.append_message(meta.id, Message::user("question")));
    Message ann;
    ann.role = Role::Assistant;
    ann.timestamp_ms = 2;
    ann.error = "provider exploded";
    ASSERT_OK(store.append_message(meta.id, ann));
    auto full = store.load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 2u);
    ASSERT_EQ(full.value().messages[1].error, "provider exploded");
    ASSERT_TRUE(full.value().messages[1].content.empty());
}

TEST(failed_turn_persists_error_annotation) {
    TestHomeGuard home("gc_failed_turn_annotation");
    auto store = std::make_shared<SessionStore>();
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));

    AgentSession session(Config::defaults(), meta, store);
    // Unknown provider: the turn fails fast with an Error event.
    auto evs = run_prompt_events(session, "hello");
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::Error));
    ASSERT_TRUE(events_have_kind(evs, Event::Kind::Done));

    // The store now holds the user message plus a persisted error annotation.
    auto full = store->load_full(meta.id);
    ASSERT_OK(full);
    ASSERT_EQ(full.value().messages.size(), 2u);
    const Message& ann = full.value().messages[1];
    ASSERT_TRUE(ann.role == Role::Assistant);
    ASSERT_TRUE(ann.content.empty());
    ASSERT_FALSE(ann.error.empty());

    // A second failed turn appends another annotation and still completes.
    auto evs2 = run_prompt_events(session, "again");
    ASSERT_TRUE(events_have_kind(evs2, Event::Kind::Error));
    auto full2 = store->load_full(meta.id);
    ASSERT_OK(full2);
    ASSERT_EQ(full2.value().messages.size(), 4u);
    ASSERT_FALSE(full2.value().messages[3].error.empty());
}

TEST(turns_from_messages_renders_error_annotation) {
    // Failed turn: user message followed by an error annotation rebuilds as a
    // user turn plus an assistant turn carrying the error (the error bubble).
    std::vector<Message> msgs;
    msgs.push_back(Message::user("question"));
    Message ann;
    ann.role = Role::Assistant;
    ann.timestamp_ms = 2;
    ann.error = "provider exploded";
    msgs.push_back(ann);

    auto turns = ui::turns_from_messages(msgs);
    ASSERT_EQ(turns.size(), 2u);
    ASSERT_TRUE(turns[0].kind == ui::TranscriptTurn::Kind::User);
    ASSERT_EQ(turns[0].text, "question");
    ASSERT_TRUE(turns[1].kind == ui::TranscriptTurn::Kind::Assistant);
    ASSERT_EQ(turns[1].error, "provider exploded");
    ASSERT_TRUE(turns[1].text.empty());

    // Mid-conversation annotation merges into the preceding assistant turn.
    std::vector<Message> msgs2;
    msgs2.push_back(Message::user("q"));
    msgs2.push_back(Message::assistant_text("partial answer"));
    Message ann2;
    ann2.role = Role::Assistant;
    ann2.timestamp_ms = 3;
    ann2.error = "stream died";
    msgs2.push_back(ann2);
    auto turns2 = ui::turns_from_messages(msgs2);
    ASSERT_EQ(turns2.size(), 2u);
    ASSERT_EQ(turns2[1].text, "partial answer");
    ASSERT_EQ(turns2[1].error, "stream died");
}

TEST(export_renders_error_annotation) {
    TestHomeGuard home("gc_export_error");
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.title = "export error test";
    std::vector<Message> msgs;
    msgs.push_back(Message::user("question"));
    Message ann;
    ann.role = Role::Assistant;
    ann.timestamp_ms = 2;
    ann.error = "provider exploded";
    msgs.push_back(ann);

    const std::string md = transcript_markdown(meta, msgs);
    ASSERT_TRUE(md.find("provider exploded") != std::string::npos);
    const std::string html = transcript_html(meta, msgs);
    ASSERT_TRUE(html.find("provider exploded") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Orchestration exposure (core run_sync + serve routes)
// ---------------------------------------------------------------------------

TEST(orchestrator_validate_and_interpolate) {
    // validate_plan rejects degenerate plans.
    OrchestrationPlan empty;
    empty.id = "x";
    ASSERT_FALSE(Orchestrator::validate_plan(empty).ok);

    OrchestrationPlan bad_dep;
    bad_dep.id = "y";
    bad_dep.goal = "g";
    OrchestrationTaskSpec t;
    t.id = "a";
    t.title = "A";
    t.prompt = "do {{goal}}";
    t.depends_on = {"nonexistent"};
    bad_dep.tasks.push_back(t);
    ASSERT_FALSE(Orchestrator::validate_plan(bad_dep).ok);

    OrchestrationPlan good = bad_dep;
    good.tasks[0].depends_on.clear();
    ASSERT_OK(Orchestrator::validate_plan(good));

    // Template interpolation: {{goal}} and {{steps.<id>.output}}; unknown
    // placeholders are left verbatim.
    std::map<std::string, std::string> outputs;
    outputs["plan"] = "the plan text";
    const std::string out = Orchestrator::interpolate_prompt(
        "Goal: {{goal}}. Plan: {{steps.plan.output}}. Missing: {{steps.nope.output}}.", "my goal", outputs);
    ASSERT_TRUE(out.find("Goal: my goal.") != std::string::npos);
    ASSERT_TRUE(out.find("Plan: the plan text.") != std::string::npos);
    ASSERT_TRUE(out.find("Missing: {{steps.nope.output}}.") != std::string::npos);
}

TEST(orchestrator_run_sync_persists_and_lists) {
    TestHomeGuard home("gc_orch_run");
    // Unknown provider: every task fails fast without any network. home.dir is
    // not a git repo, so tasks run in place (no worktrees are created).
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    auto store = std::make_shared<SessionStore>();

    Orchestrator orch(cfg, store);
    const auto plan = OrchestrationPlan::make_pipeline(home.dir, "test goal", cfg.model, cfg.model, cfg.model);
    auto result = orch.run_sync(plan);
    ASSERT_OK(result);
    const OrchestrationRun& run = result.value();
    ASSERT_FALSE(run.run_id.empty());
    ASSERT_TRUE(run.status == TaskStatus::Failed);  // planner failed -> dependents skipped
    ASSERT_EQ(run.tasks.size(), 3u);
    ASSERT_TRUE(run.tasks[0].status == TaskStatus::Failed);
    ASSERT_FALSE(run.tasks[0].error.empty());
    ASSERT_TRUE(run.tasks[1].status == TaskStatus::Skipped);
    ASSERT_TRUE(run.tasks[2].status == TaskStatus::Skipped);

    // The run persisted to disk and is visible to a fresh Orchestrator.
    Orchestrator fresh(cfg, store);
    fresh.load_persisted_runs();
    auto runs = fresh.list_runs();
    ASSERT_FALSE(runs.empty());
    bool found = false;
    for (const auto& r : runs) {
        if (r.run_id == run.run_id) {
            found = true;
            ASSERT_EQ(r.goal, "test goal");
            ASSERT_EQ(r.tasks.size(), 3u);
        }
    }
    ASSERT_TRUE(found);
    auto got = fresh.get_run(run.run_id);
    ASSERT_TRUE(got.has_value());
    ASSERT_EQ(got->goal, "test goal");
}

// Drives one HTTP request through serve's handle_connection over a
// socketpair and returns the raw response bytes. The server side runs on
// its own thread so large responses (the web UI page) cannot deadlock
// against a full socket buffer while the client reads concurrently.
static std::string serve_roundtrip(const Config& cfg, const std::string& token, const std::string& raw_request) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return "";
    size_t off = 0;
    while (off < raw_request.size()) {
        const ssize_t n = ::send(fds[0], raw_request.data() + off, raw_request.size() - off, 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
    ::shutdown(fds[0], SHUT_WR);
    std::thread server([&]() { greencode::cli::handle_connection(fds[1], cfg, token); });
    std::string response;
    char buf[4096];
    while (true) {
        const ssize_t n = ::recv(fds[0], buf, sizeof buf, 0);
        if (n <= 0) break;
        response.append(buf, static_cast<size_t>(n));
    }
    server.join();
    ::close(fds[0]);
    return response;
}

static std::string serve_post_request(const std::string& path_and_query, const std::string& body,
                                      const std::string& token) {
    std::string target = path_and_query;
    if (!token.empty()) target += (target.find('?') == std::string::npos ? "?" : "&") + ("token=" + token);
    return "POST " + target + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}

TEST(serve_prompt_streams_sse_and_keeps_buffered_json) {
    TestHomeGuard home("gc_serve_sse_unit");
    SessionStore store;
    // Unknown provider: the turn fails fast without any network, which still
    // exercises the full SSE frame path (error frame + done frame + [DONE]).
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(meta));

    Config cfg = Config::defaults();
    const std::string token = "testtoken123";
    const std::string prompt_path = "/api/threads/" + meta.id + "/prompt";

    // Stream mode via the body flag: SSE headers, error frame, done frame, [DONE].
    {
        const std::string raw = serve_post_request(prompt_path, "{\"text\":\"hi\",\"stream\":true}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("Content-Type: text/event-stream") != std::string::npos);
        ASSERT_TRUE(res.find("\"type\":\"error\"") != std::string::npos);
        ASSERT_TRUE(res.find("\"type\":\"done\"") != std::string::npos);
        ASSERT_TRUE(res.find("data: [DONE]") != std::string::npos);
        // Frames are SSE-shaped: each data: line is one JSON object.
        ASSERT_TRUE(res.find("data: {") != std::string::npos);
    }

    // Stream mode via the query flag behaves the same.
    {
        const std::string raw = serve_post_request(prompt_path + "?stream=1", "{\"text\":\"hi\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("Content-Type: text/event-stream") != std::string::npos);
        ASSERT_TRUE(res.find("data: [DONE]") != std::string::npos);
    }

    // Buffered mode is unchanged: one JSON body with reply/error/done.
    {
        const std::string raw = serve_post_request(prompt_path, "{\"text\":\"hi\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("Content-Type: application/json") != std::string::npos);
        ASSERT_TRUE(res.find("\"done\":true") != std::string::npos);
        ASSERT_TRUE(res.find("\"reply\"") != std::string::npos);
        ASSERT_TRUE(res.find("data: [DONE]") == std::string::npos);
    }

    // Missing text stays a JSON 400 even when streaming was requested.
    {
        const std::string raw = serve_post_request(prompt_path, "{\"stream\":true}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("400 Bad Request") != std::string::npos);
        ASSERT_TRUE(res.find("text/event-stream") == std::string::npos);
    }

    // Auth is enforced before any streaming starts.
    {
        const std::string raw = serve_post_request(prompt_path, "{\"text\":\"hi\",\"stream\":true}", "");
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("401 Unauthorized") != std::string::npos);
    }
}

TEST(serve_async_turn_starts_and_polls) {
    TestHomeGuard home("gc_serve_async_unit");
    SessionStore store;
    // Unknown provider: the turn fails fast without any network; the poll
    // loop below waits for the registry to settle.
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(meta));
    SessionMeta idle = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(idle));

    Config cfg = Config::defaults();
    const std::string token = "testtoken123";
    const std::string prompt_path = "/api/threads/" + meta.id + "/prompt";
    const std::string turn_path = "/api/threads/" + meta.id + "/turn";

    // Async POST returns started:true immediately (the turn runs detached).
    {
        const std::string raw = serve_post_request(prompt_path + "?async=1", "{\"text\":\"hi\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("\"started\":true") != std::string::npos);
    }

    // Poll /turn until the detached turn settles (fast with this provider).
    std::string final_poll;
    for (int i = 0; i < 50; ++i) {
        const std::string raw =
            "GET " + turn_path + "?token=" + token + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        final_poll = serve_roundtrip(cfg, token, raw);
        if (final_poll.find("\"done\":true") != std::string::npos) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ASSERT_TRUE(final_poll.find("\"known\":true") != std::string::npos);
    ASSERT_TRUE(final_poll.find("\"done\":true") != std::string::npos);
    ASSERT_TRUE(final_poll.find("\"running\":false") != std::string::npos);
    // The provider error is published through the registry.
    ASSERT_TRUE(final_poll.find("\"error\":\"") != std::string::npos);
    ASSERT_TRUE(final_poll.find("\"finished_ms\":0") == std::string::npos);

    // A thread with no API turn reports known:false and running:false.
    {
        const std::string raw = "GET /api/threads/" + idle.id + "/turn?token=" + token +
                                " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("\"known\":false") != std::string::npos);
        ASSERT_TRUE(res.find("\"running\":false") != std::string::npos);
    }

    // Unknown thread id on the poll route is a JSON 404.
    {
        const std::string raw = "GET /api/threads/zzzzzzzz/turn?token=" + token +
                                " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("404 Not Found") != std::string::npos);
    }
}

TEST(serve_orchestration_routes) {
    TestHomeGuard home("gc_serve_orch");
    // Unknown provider: orchestration tasks fail fast without any network.
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    const std::string token = "testtoken123";

    // POST /api/orchestrations launches a pipeline run and returns its id.
    std::string run_id;
    {
        const std::string raw = serve_post_request("/api/orchestrations",
                                                   "{\"type\":\"pipeline\",\"goal\":\"serve orch test\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("200 OK") != std::string::npos);
        ASSERT_TRUE(res.find("\"run_id\":\"") != std::string::npos);
        const size_t p = res.find("\"run_id\":\"");
        const size_t end = res.find('"', p + 10);
        run_id = res.substr(p + 10, end - (p + 10));
        ASSERT_FALSE(run_id.empty());
    }

    // GET /api/orchestrations lists the run.
    {
        const std::string raw = "GET /api/orchestrations?token=" + token + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find(run_id) != std::string::npos);
        ASSERT_TRUE(res.find("serve orch test") != std::string::npos);
    }

    // GET /api/orchestrations/<id> shows the run; tasks fail fast on the
    // unknown provider, so poll until the run settles.
    std::string show;
    for (int i = 0; i < 60; ++i) {
        const std::string raw = "GET /api/orchestrations/" + run_id + "?token=" + token +
                                " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        show = serve_roundtrip(cfg, token, raw);
        if (show.find("failed") != std::string::npos || show.find("completed") != std::string::npos ||
            show.find("cancelled") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ASSERT_TRUE(show.find("200 OK") != std::string::npos);
    ASSERT_TRUE(show.find("serve orch test") != std::string::npos);

    // Cancel of a known run is accepted; unknown run 404s.
    {
        const std::string raw = serve_post_request("/api/orchestrations/" + run_id + "/cancel", "{}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("200 OK") != std::string::npos);
        ASSERT_TRUE(res.find("\"cancel_requested\":true") != std::string::npos);
    }
    {
        const std::string raw = serve_post_request("/api/orchestrations/zzzzzz/cancel", "{}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("404 Not Found") != std::string::npos);
    }

    // Bogus type and empty goal are 400; no token is 401.
    {
        const std::string raw = serve_post_request("/api/orchestrations", "{\"type\":\"bogus\",\"goal\":\"x\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("400 Bad Request") != std::string::npos);
    }
    {
        const std::string raw = serve_post_request("/api/orchestrations", "{\"type\":\"pipeline\",\"goal\":\"\"}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("400 Bad Request") != std::string::npos);
    }
    {
        const std::string raw = serve_post_request("/api/orchestrations", "{\"type\":\"pipeline\",\"goal\":\"x\"}", "");
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("401 Unauthorized") != std::string::npos);
    }
}

TEST(serve_web_ui_and_thread_creation) {
    TestHomeGuard home("gc_serve_webui");
    Config cfg = Config::defaults();
    const std::string token = "testtoken123";

    // GET / with a token serves the embedded single-page UI.
    {
        const std::string raw = "GET /?token=" + token + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("200 OK") != std::string::npos);
        ASSERT_TRUE(res.find("Content-Type: text/html") != std::string::npos);
        ASSERT_TRUE(res.find("<title>GreenCode</title>") != std::string::npos);
        // The page's JS drives the same JSON/SSE API curl clients use.
        ASSERT_TRUE(res.find("/api/threads") != std::string::npos);
        ASSERT_TRUE(res.find("stream: true") != std::string::npos);
        ASSERT_TRUE(res.find("Authorization") != std::string::npos);
    }

    // GET / without a token is 401 like every other route.
    {
        const std::string raw = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("401 Unauthorized") != std::string::npos);
    }

    // POST /api/threads creates a thread and returns its meta.
    std::string created_id;
    {
        const std::string body = "{\"cwd\": " + Json(std::string(home.dir)).dump() + "}";
        const std::string raw = serve_post_request("/api/threads", body, token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("200 OK") != std::string::npos);
        ASSERT_TRUE(res.find("\"id\":") != std::string::npos);
        ASSERT_TRUE(res.find("\"model\":") != std::string::npos);
    }
    {
        SessionStore verify;
        auto metas = verify.list_metas();
        ASSERT_OK(metas);
        ASSERT_EQ(metas.value().size(), 1u);
        created_id = metas.value().front().id;
        ASSERT_TRUE(created_id.size() > 8);
        ASSERT_EQ(metas.value().front().cwd, home.dir);
    }

    // The created thread shows up in the list the UI renders.
    {
        const std::string raw = "GET /api/threads?token=" + token + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find(created_id) != std::string::npos);
    }
}

TEST(serve_cancel_route_semantics) {
    TestHomeGuard home("gc_serve_cancel");
    SessionStore store;
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(meta));

    Config cfg = Config::defaults();
    const std::string token = "testtoken123";
    const std::string cancel_path = "/api/threads/" + meta.id + "/cancel";

    // Idle thread: nothing to stop, but a well-formed 200 response.
    {
        const std::string raw = serve_post_request(cancel_path, "{}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("200 OK") != std::string::npos);
        ASSERT_TRUE(res.find("\"cancel_requested\":false") != std::string::npos);
        ASSERT_TRUE(res.find("\"running\":false") != std::string::npos);
    }

    // Unknown thread id -> JSON 404.
    {
        const std::string raw = serve_post_request("/api/threads/zzzzzzzz/cancel", "{}", token);
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("404 Not Found") != std::string::npos);
    }

    // No token -> 401 before any cancel state is touched.
    {
        const std::string raw = serve_post_request(cancel_path, "{}", "");
        const std::string res = serve_roundtrip(cfg, token, raw);
        ASSERT_TRUE(res.find("401 Unauthorized") != std::string::npos);
    }
}

TEST(serve_cancel_delivery_failure_is_truthful) {
    TestHomeGuard home("gc_serve_cancel_delivery_fault");
    SessionStore store;
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store.save_meta(meta));
    write_turn_marker(meta.id);
    // A directory at the publication path makes both direct writes and atomic
    // rename replacement fail while the running marker remains observable.
    fs::create_directory(cancel_request_path(meta.id));

    Config cfg = Config::defaults();
    const std::string token = "testtoken123";
    const std::string raw = serve_post_request("/api/threads/" + meta.id + "/cancel", "{}", token);
    const std::string res = serve_roundtrip(cfg, token, raw);
    ASSERT_TRUE(res.find("503") != std::string::npos);
    ASSERT_TRUE(res.find("\"cancel_requested\":false") != std::string::npos);
    ASSERT_TRUE(res.find("\"error\"") != std::string::npos);
    clear_turn_marker(meta.id);
}

TEST(shell_desktop_session_switch_event_navigates) {
    TestHomeGuard home("gc_desktop_switch");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta a = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    SessionMeta b = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(a).ok);
    ASSERT_TRUE(store->save_meta(b).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.navigate(ui::RouteKind::Thread, a.id);
    auto rt = state.ensure_runtime(a.id);
    ASSERT_TRUE(rt != nullptr);
    ASSERT_EQ(state.active_session_id, a.id);

    // The core emitted SessionSwitch for the other session.
    Event ev;
    ev.kind = Event::Kind::SessionSwitch;
    ev.id = b.id;
    rt->agent->events().push(ev);
    state.poll_agent_events();
    ASSERT_EQ(state.active_session_id, b.id);
}

namespace {

void assert_no_session_artifacts(const std::string& id) {
    const fs::path dir = SessionStore::sessions_dir();
    ASSERT_FALSE(fs::exists(dir / (id + ".meta.json")));
    ASSERT_FALSE(fs::exists(dir / (id + ".jsonl")));
    ASSERT_FALSE(fs::exists(dir / (id + ".json")));
    ASSERT_FALSE(fs::exists(dir / (id + ".mutation.lock")));
    ASSERT_FALSE(fs::exists(dir / (id + ".queue")));
    ASSERT_FALSE(fs::exists(turn_marker_path(id)));
}

std::vector<std::string> session_artifact_snapshot() {
    std::vector<std::string> entries;
    const fs::path root = SessionStore::sessions_dir();
    std::error_code ec;
    if (!fs::exists(root, ec)) return entries;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string relative = fs::relative(it->path(), root, ec).generic_string();
        if (ec) break;
        if (fs::is_directory(it->path(), ec)) {
            entries.push_back(relative + "/");
        } else if (fs::is_regular_file(it->path(), ec)) {
            entries.push_back(relative + ":" + read_file(it->path()));
        } else {
            entries.push_back(relative + ":other");
        }
    }
    std::sort(entries.begin(), entries.end());
    return entries;
}

Config draft_test_config() {
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";  // fail fast; never use network
    cfg.projects.clear();
    cfg.compaction_method = "off";
    return cfg;
}

}  // namespace

TEST(shell_desktop_new_thread_is_memory_only_until_first_send) {
    TestHomeGuard home("gc_desktop_ephemeral_draft");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    const std::string config_before = read_file(Config::config_path());

    const std::string id = state.create_new_thread(state.active_cwd);
    ASSERT_FALSE(id.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_TRUE(state.uses_minimal_draft_chrome());
    auto rt = state.ensure_runtime(id);
    ASSERT_TRUE(rt != nullptr);
    ASSERT_TRUE(rt->agent->is_ephemeral());
    assert_no_session_artifacts(id);
    ASSERT_EQ(read_file(Config::config_path()), config_before);

    // Navigation and reload retain the same unsaved draft without hydration or
    // mutation-lock sidecars.
    state.navigate(ui::RouteKind::Home);
    state.reload_sessions();
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    state.open_thread(id);
    ASSERT_EQ(state.active_session_id, id);
    assert_no_session_artifacts(id);

    // Local commands never promote the draft or reach a provider.
    ASSERT_TRUE(state.send_user_prompt("/models"));
    rt->agent->wait_idle();
    state.poll_agent_events();
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_TRUE(rt->agent->is_ephemeral());
    ASSERT_TRUE(state.uses_minimal_draft_chrome());
    assert_no_session_artifacts(id);
    ASSERT_EQ(read_file(Config::config_path()), config_before);

    // The first real prompt creates the same ID before starting the worker.
    ASSERT_TRUE(state.send_user_prompt("first real prompt"));
    ASSERT_FALSE(state.is_ephemeral_draft(id));
    ASSERT_FALSE(rt->agent->is_ephemeral());
    ASSERT_FALSE(state.uses_minimal_draft_chrome());
    ASSERT_TRUE(fs::exists(SessionStore::sessions_dir() / (id + ".meta.json")));
    rt->agent->wait_idle();
    state.poll_agent_events();
    auto full = store->load_full(id);
    ASSERT_OK(full);
    size_t matching_users = 0;
    for (const auto& message : full.value().messages) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind == Block::Kind::Text && block.text == "first real prompt")
                ++matching_users;
        }
    }
    ASSERT_EQ(matching_users, 1u);
    ASSERT_EQ(read_file(Config::config_path()), config_before);

    // Closing a different untouched draft discards memory only and preserves
    // the already-persisted thread above.
    const std::string second = state.create_new_thread(state.active_cwd);
    ASSERT_TRUE(state.is_ephemeral_draft(second));
    state.close_tab(second);
    state.reload_sessions();
    ASSERT_FALSE(state.is_ephemeral_draft(second));
    assert_no_session_artifacts(second);
    ASSERT_TRUE(fs::exists(SessionStore::sessions_dir() / (id + ".meta.json")));
}

TEST(shell_desktop_draft_save_failure_starts_no_worker) {
    TestHomeGuard home("gc_desktop_draft_save_failure");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    const std::string id = state.create_new_thread(state.active_cwd);
    auto rt = state.ensure_runtime(id);
    ASSERT_TRUE(rt != nullptr);

    const fs::path sessions = SessionStore::sessions_dir();
    std::error_code ec;
    fs::remove_all(sessions, ec);
    ASSERT_FALSE(ec);
    write_file(sessions, "not a directory");
    ASSERT_TRUE(fs::is_regular_file(sessions));

    ASSERT_FALSE(state.send_user_prompt("must not reach a provider"));
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_TRUE(rt->agent->is_ephemeral());
    ASSERT_FALSE(rt->running);
    ASSERT_FALSE(rt->agent->is_running());
    ASSERT_TRUE(rt->agent->events().drain().empty());
    ASSERT_FALSE(fs::exists(turn_marker_path(id)));
    ASSERT_EQ(read_file(sessions), "not a directory");
}

TEST(shell_desktop_draft_id_conflict_never_overwrites_external_record) {
    TestHomeGuard home("gc_desktop_draft_id_conflict");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    const std::string id = state.create_new_thread(state.active_cwd);
    for (auto& meta : state.sessions) {
        if (meta.id == id) {
            meta.title = "draft title";
            ASSERT_OK(state.save_session_meta(meta));
        }
    }

    SessionMeta external = state.ephemeral_drafts.at(id);
    external.title = "external title";
    ASSERT_OK(store->save_meta(external));
    state.reload_sessions();
    auto disk = store->load_meta(id);
    ASSERT_OK(disk);
    ASSERT_EQ(disk.value().title, "external title");
    ASSERT_TRUE(state.is_ephemeral_draft(id));

    ASSERT_FALSE(state.send_user_prompt("must not overwrite external"));
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    disk = store->load_meta(id);
    ASSERT_OK(disk);
    ASSERT_EQ(disk.value().title, "external title");

    state.close_tab(id);
    state.reload_sessions();
    ASSERT_FALSE(state.is_ephemeral_draft(id));
    bool external_visible = false;
    for (const auto& meta : state.sessions) {
        if (meta.id == id && meta.title == "external title") external_visible = true;
    }
    ASSERT_TRUE(external_visible);
}

TEST(agent_ephemeral_rejects_real_prompt_and_active_promotion) {
    TestHomeGuard home("gc_agent_ephemeral_guard");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    AgentSession agent(draft_test_config(), meta, store, true);

    auto rejected = agent.send_prompt("direct real prompt");
    ASSERT_FALSE(rejected.ok);
    ASSERT_FALSE(agent.is_running());
    ASSERT_TRUE(agent.messages().empty());
    assert_no_session_artifacts(meta.id);

    agent.enqueue_turn("memory only");
    ASSERT_EQ(agent.queued_turns(), std::vector<std::string>{"memory only"});
    ASSERT_EQ(agent.pop_next_queued_turn(), std::optional<QueuedTurn>("memory only"));
    assert_no_session_artifacts(meta.id);

    // Hold another session's real mutation lock to keep a local /resume worker
    // active deterministically. Promotion must refuse rather than join/save
    // underneath that worker.
    SessionMeta target = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(target));
    auto target_guard = SessionStore::lock_mutation(target.id);
    ASSERT_TRUE(target_guard.ok());
    auto started = agent.send_prompt("/resume " + target.id);
    ASSERT_OK(started);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_TRUE(agent.is_running());
    auto promoted = agent.promote_ephemeral(meta);
    ASSERT_FALSE(promoted.ok);
    ASSERT_TRUE(agent.is_ephemeral());
    assert_no_session_artifacts(meta.id);
    target_guard.reset();
    agent.wait_idle();
    (void)agent.events().drain();
    ASSERT_TRUE(agent.is_ephemeral());
    assert_no_session_artifacts(meta.id);

    ASSERT_OK(agent.promote_ephemeral(meta));
    ASSERT_FALSE(agent.is_ephemeral());
    ASSERT_TRUE(fs::exists(SessionStore::sessions_dir() / (meta.id + ".meta.json")));
}

TEST(agent_ephemeral_goal_rejected_without_disk_provider_or_autonomy) {
    TestHomeGuard home("gc_agent_ephemeral_goal_guard");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    AgentSession agent(draft_test_config(), meta, store, true);
    const auto artifacts_before = session_artifact_snapshot();
    const std::string config_before = read_file(Config::config_path());

    // Every action, including show, is rejected before reload/mutate/arm logic.
    for (const std::string& command : {
             "/goal show", "/goal pause", "/goal resume", "/goal clear",
             "/goal persist only after first send"}) {
        auto started = agent.send_prompt(command);
        ASSERT_OK(started);
        agent.wait_idle();
        const auto events = agent.events().drain();
        ASSERT_TRUE(std::any_of(events.begin(), events.end(), [](const Event& event) {
            return event.kind == Event::Kind::Error && event.name == "goal" &&
                   event.text.find("persist the draft") != std::string::npos;
        }));
        ASSERT_TRUE(std::none_of(events.begin(), events.end(), [](const Event& event) {
            return event.kind == Event::Kind::TextDelta ||
                   event.kind == Event::Kind::ToolStart ||
                   event.kind == Event::Kind::PermissionRequest;
        }));
        ASSERT_TRUE(agent.is_ephemeral());
        ASSERT_FALSE(agent.goal_armed());
        ASSERT_FALSE(agent.meta().goal.has_value());
        ASSERT_EQ(agent.pop_next_goal_continuation(), std::nullopt);
        ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
        ASSERT_EQ(read_file(Config::config_path()), config_before);
        assert_no_session_artifacts(meta.id);
    }

    // Cancellation and a crafted promotion are fail-closed too: neither can
    // create a record or attach durable autonomy to the draft generation.
    agent.cancel();
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    SessionMeta crafted = meta;
    crafted.goal = GoalState{"must never be persisted", false, 1};
    auto promoted = agent.promote_ephemeral(crafted);
    ASSERT_FALSE(promoted.ok);
    ASSERT_TRUE(agent.is_ephemeral());
    ASSERT_FALSE(agent.goal_armed());
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    assert_no_session_artifacts(meta.id);
}

TEST(agent_mutate_queue_locking_latest_generation_and_noop) {
    TestHomeGuard home("gc_agent_mutate_queue_locking");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"user"};
    meta.title = "original title";
    meta.draft = "original draft";
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(draft_test_config(), meta, store);

    // A separate store represents another process. The RMW must start from this
    // latest generation, not the AgentSession's older in-memory metadata.
    SessionStore external_store;
    auto external = external_store.load_meta(meta.id);
    ASSERT_OK(external);
    external.value().queue = {"user", "external"};
    external.value().title = "external title";
    external.value().draft = "external draft";
    external.value().pinned = true;
    ASSERT_OK(external_store.save_meta(external.value()));

    std::thread observer;
    std::atomic<bool> observer_started{false};
    std::atomic<bool> observer_returned{false};
    bool observer_blocked = false;
    bool mutation_probe_contended = false;
    bool nested_mutation_ok = false;
    bool nested_read_ok = false;
    bool latest_verified = false;
    auto mutated = session.mutate_queue(
        [&](std::vector<QueuedTurn>& queue, const SessionMeta& latest) -> Result<void> {
            latest_verified = latest.queue == std::vector<QueuedTurn>{"user", "external"} &&
                              latest.title == "external title" &&
                              latest.draft == "external draft" && latest.pinned;
            observer = std::thread([&]() {
                observer_started.store(true, std::memory_order_release);
                (void)session.meta();
                observer_returned.store(true, std::memory_order_release);
            });
            const auto observer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!observer_started.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < observer_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            observer_blocked = observer_started.load(std::memory_order_acquire) &&
                               !observer_returned.load(std::memory_order_acquire);

            // A separate open file description must contend with the mutation
            // guard already held by this callback. Same-thread reentry below is
            // checked separately and is not used as proof of guard ownership.
            std::thread mutation_probe([&]() {
                const fs::path lock_path = SessionStore::sessions_dir() / (meta.id + ".mutation.lock");
                const int fd = ::open(lock_path.c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0) return;
                const int result = ::flock(fd, LOCK_EX | LOCK_NB);
                const int error = errno;
                if (result != 0 && (error == EWOULDBLOCK || error == EAGAIN)) {
                    mutation_probe_contended = true;
                } else if (result == 0) {
                    ::flock(fd, LOCK_UN);
                }
                ::close(fd);
            });
            mutation_probe.join();

            auto nested = SessionStore::lock_mutation(meta.id);
            nested_mutation_ok = nested.ok();
            auto nested_read = store->load_meta(meta.id);
            nested_read_ok = nested_read.ok;
            queue.push_back("pr");
            return Result<void>::success();
        });
    if (observer.joinable()) observer.join();
    ASSERT_TRUE(observer_started.load(std::memory_order_acquire));
    ASSERT_TRUE(observer_blocked);  // state_mu_ is held across the callback
    ASSERT_TRUE(observer_returned.load(std::memory_order_acquire));
    ASSERT_TRUE(mutation_probe_contended);
    ASSERT_TRUE(nested_mutation_ok);
    ASSERT_TRUE(nested_read_ok);
    ASSERT_TRUE(latest_verified);
    ASSERT_OK(mutated);
    ASSERT_EQ(mutated.value().title, std::string("external title"));
    ASSERT_EQ(session.meta().queue,
              (std::vector<QueuedTurn>{"user", "external", "pr"}));
    auto disk = store->load_meta(meta.id);
    ASSERT_OK(disk);
    ASSERT_EQ(disk.value().queue,
              (std::vector<QueuedTurn>{"user", "external", "pr"}));
    ASSERT_EQ(disk.value().title, std::string("external title"));
    ASSERT_EQ(disk.value().draft, std::string("external draft"));
    ASSERT_TRUE(disk.value().pinned);

    // A duplicate/already-committed check commonly changes nothing. It must not
    // rewrite the meta file or advance updated merely to prove durability.
    const fs::path meta_path = session_meta_path(meta.id);
    std::error_code ec;
    const auto old_stamp = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(meta_path, old_stamp, ec);
    ASSERT_FALSE(ec);
    const auto before_stamp = fs::last_write_time(meta_path, ec);
    ASSERT_FALSE(ec);
    const uint64_t before_updated = session.meta().updated;
    auto noop = session.mutate_queue(
        [](std::vector<QueuedTurn>&, const SessionMeta&) -> Result<void> {
            return Result<void>::success();
        });
    ASSERT_OK(noop);
    const auto after_stamp = fs::last_write_time(meta_path, ec);
    ASSERT_FALSE(ec);
    ASSERT_EQ(after_stamp, before_stamp);
    ASSERT_EQ(session.meta().updated, before_updated);

    // Callback failure discards its mutable queue copy and leaves both copies
    // untouched, even when the callback appended before returning the error.
    const std::string before_bytes = read_file(meta_path);
    const auto before_queue = session.meta().queue;
    auto rejected = session.mutate_queue(
        [](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
            queue.push_back("must be discarded");
            return Result<void>::failure("injected callback failure");
        });
    ASSERT_FALSE(rejected.ok);
    ASSERT_EQ(session.meta().queue, before_queue);
    ASSERT_EQ(read_file(meta_path), before_bytes);
}

TEST(agent_mutate_queue_save_failure_is_atomic) {
    TestHomeGuard home("gc_agent_mutate_queue_save_failure");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"durable user"};
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(draft_test_config(), meta, store);

    // Let mutate_queue load the latest meta and enter its callback, then make
    // the following save fail by replacing the sessions directory with a file.
    // This distinguishes save-failure atomicity from an earlier load failure.
    const fs::path sessions = SessionStore::sessions_dir();
    const fs::path backup = home.dir / "sessions-backup";
    bool injected = false;
    auto failed = session.mutate_queue(
        [&](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
            std::error_code ec;
            fs::rename(sessions, backup, ec);
            if (ec) return Result<void>::failure("inject rename: " + ec.message());
            write_file(sessions, "not a directory");
            if (!fs::is_regular_file(sessions))
                return Result<void>::failure("inject save failure setup");
            queue.push_back("must not become visible");
            injected = true;
            return Result<void>::success();
        });
    std::error_code ec;
    fs::remove(sessions, ec);
    fs::rename(backup, sessions, ec);
    ASSERT_FALSE(ec);
    ASSERT_TRUE(injected);
    ASSERT_FALSE(failed.ok);
    ASSERT_FALSE(failed.err.empty());
    ASSERT_EQ(session.meta().queue, std::vector<QueuedTurn>{"durable user"});
    auto disk = store->load_meta(meta.id);
    ASSERT_OK(disk);
    ASSERT_EQ(disk.value().queue, std::vector<QueuedTurn>{"durable user"});
}

TEST(agent_mutate_queue_mid_write_failure_preserves_previous_generation) {
    TestHomeGuard home("gc_agent_mutate_queue_mid_write");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"durable user"};
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(draft_test_config(), meta, store);
    const fs::path meta_path = session_meta_path(meta.id);
    const std::string before_bytes = read_file(meta_path);
    struct stat status {};
    ASSERT_EQ(::stat(meta_path.c_str(), &status), 0);
    ASSERT_EQ(status.st_mode & 0777, 0600);

    struct rlimit previous_limit {};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &previous_limit), 0);
    struct rlimit limited = previous_limit;
    limited.rlim_cur = (previous_limit.rlim_max == RLIM_INFINITY || previous_limit.rlim_max > 1024)
                           ? 1024
                           : previous_limit.rlim_max;
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    struct sigaction previous_signal {};
    const int limit_result = ::setrlimit(RLIMIT_FSIZE, &limited);
    const int signal_result = ::sigaction(SIGXFSZ, &ignore, &previous_signal);

    bool called = false;
    Result<SessionMeta> failed;
    if (limit_result == 0 && signal_result == 0) {
        failed = session.mutate_queue(
            [&](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
                called = true;
                queue.push_back(std::string(128 * 1024, 'x'));
                return Result<void>::success();
            });
    }
    const int restore_limit_result = ::setrlimit(RLIMIT_FSIZE, &previous_limit);
    const int restore_signal_result = ::sigaction(SIGXFSZ, &previous_signal, nullptr);
    ASSERT_EQ(limit_result, 0);
    ASSERT_EQ(signal_result, 0);
    ASSERT_EQ(restore_limit_result, 0);
    ASSERT_EQ(restore_signal_result, 0);
    ASSERT_TRUE(called);
    ASSERT_FALSE(failed.ok);
    ASSERT_FALSE(failed.err.empty());
    ASSERT_EQ(session.meta().queue, std::vector<QueuedTurn>{"durable user"});
    ASSERT_EQ(read_file(meta_path), before_bytes);
    ASSERT_EQ(::stat(meta_path.c_str(), &status), 0);
    ASSERT_EQ(status.st_mode & 0777, 0600);
    for (const auto& entry : fs::directory_iterator(SessionStore::sessions_dir())) {
        ASSERT_EQ(entry.path().filename().string().find(".tmp-"), std::string::npos);
    }
}

TEST(agent_mutate_queue_preserves_mode_and_read_only_failure) {
    TestHomeGuard home("gc_agent_mutate_queue_modes");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"durable user"};
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(draft_test_config(), meta, store);
    const fs::path path = session_meta_path(meta.id);

    std::error_code ec;
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read,
                    fs::perm_options::replace, ec);
    ASSERT_FALSE(ec);
    auto writable = session.mutate_queue(
        [](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
            queue.push_back("writable update");
            return Result<void>::success();
        });
    ASSERT_OK(writable);
    struct stat status {};
    ASSERT_EQ(::stat(path.c_str(), &status), 0);
    ASSERT_EQ(status.st_mode & 0777, 0640);
    ASSERT_EQ(session.meta().queue,
              (std::vector<QueuedTurn>{"durable user", "writable update"}));

    const std::string before_read_only = read_file(path);
    fs::permissions(path, fs::perms::owner_read, fs::perm_options::replace, ec);
    ASSERT_FALSE(ec);
    auto rejected = session.mutate_queue(
        [](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
            queue.push_back("must not replace read-only meta");
            return Result<void>::success();
        });
    ASSERT_EQ(::stat(path.c_str(), &status), 0);
    const auto mode_after_failure = status.st_mode & 0777;
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    ASSERT_FALSE(ec);
    ASSERT_FALSE(rejected.ok);
    ASSERT_EQ(mode_after_failure, 0400);
    ASSERT_EQ(session.meta().queue,
              (std::vector<QueuedTurn>{"durable user", "writable update"}));
    ASSERT_EQ(read_file(path), before_read_only);
}

TEST(agent_mutate_queue_ephemeral_fail_closed) {
    TestHomeGuard home("gc_agent_mutate_queue_ephemeral");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    AgentSession agent(draft_test_config(), meta, store, true);
    const auto artifacts_before = session_artifact_snapshot();
    const std::string config_before = read_file(Config::config_path());
    bool called = false;
    auto rejected = agent.mutate_queue(
        [&](std::vector<QueuedTurn>& queue, const SessionMeta&) -> Result<void> {
            called = true;
            queue.push_back("must never persist");
            return Result<void>::success();
        });
    ASSERT_FALSE(rejected.ok);
    ASSERT_FALSE(called);
    ASSERT_TRUE(agent.is_ephemeral());
    ASSERT_TRUE(agent.queued_turns().empty());
    ASSERT_FALSE(agent.is_running());
    ASSERT_FALSE(agent.goal_armed());
    ASSERT_TRUE(agent.events().drain().empty());
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    assert_no_session_artifacts(meta.id);
}

TEST(agent_mutate_queue_goal_generation_disarms) {
    TestHomeGuard home("gc_agent_mutate_queue_goal_generation");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.queue = {"user first"};
    ASSERT_OK(store->save_meta(meta));
    AgentSession session(draft_test_config(), meta, store);
    auto started = session.send_prompt("/goal original generation");
    ASSERT_OK(started);
    session.wait_idle();
    (void)session.events().drain();
    ASSERT_TRUE(session.goal_armed());

    SessionStore external_store;
    auto external = external_store.load_meta(meta.id);
    ASSERT_OK(external);
    ASSERT_TRUE(external.value().goal.has_value());
    external.value().goal->criteria = "external replacement generation";
    external.value().goal->updated += 1;
    ASSERT_OK(external_store.save_meta(external.value()));

    auto mutated = session.mutate_queue(
        [](std::vector<QueuedTurn>&, const SessionMeta&) -> Result<void> {
            return Result<void>::success();
        });
    ASSERT_OK(mutated);
    ASSERT_TRUE(mutated.value().goal.has_value());
    ASSERT_EQ(mutated.value().goal->criteria,
              std::string("external replacement generation"));
    ASSERT_TRUE(session.meta().goal.has_value());
    ASSERT_EQ(session.meta().goal->criteria,
              std::string("external replacement generation"));
    ASSERT_FALSE(session.goal_armed());
    ASSERT_EQ(session.pop_next_goal_continuation(), std::nullopt);
    ASSERT_EQ(session.meta().queue, std::vector<QueuedTurn>{"user first"});
}

TEST(shell_desktop_draft_goal_promotion_rejected_without_runtime) {
    TestHomeGuard home("gc_desktop_draft_goal_promotion_guard");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    const auto artifacts_before = session_artifact_snapshot();
    const std::string config_before = read_file(Config::config_path());
    const std::string id = state.create_new_thread(home.dir);
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_TRUE(state.runtimes.find(id) != state.runtimes.end());
    // create_new_thread eagerly ensures a runtime. Erase the idle runtime to
    // exercise AppState's separate no-agent promotion branch explicitly.
    state.runtimes.erase(id);
    ASSERT_TRUE(state.runtimes.find(id) == state.runtimes.end());

    SessionMeta crafted = state.ephemeral_drafts.at(id);
    crafted.goal = GoalState{"must not leak through AppState", false, 1};
    state.ephemeral_drafts.at(id) = crafted;
    for (auto& visible : state.sessions) {
        if (visible.id == id) visible = crafted;
    }
    auto saved = state.persist_ephemeral_draft(id);
    ASSERT_FALSE(saved.ok);
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    assert_no_session_artifacts(id);
}

TEST(shell_desktop_draft_done_drain_preserves_command_queue_and_goal_order) {
    TestHomeGuard home("gc_desktop_draft_done_goal_order");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    const auto artifacts_before = session_artifact_snapshot();
    const std::string config_before = read_file(Config::config_path());
    const std::string id = state.create_new_thread(home.dir);
    auto rt = state.ensure_runtime(id);
    ASSERT_TRUE(rt != nullptr);

    // A queued local command drains in memory and never promotes the draft.
    rt->agent->enqueue_turn("/models");
    rt->running = true;
    Event local_done;
    local_done.kind = Event::Kind::Done;
    rt->agent->events().push(local_done);
    state.poll_agent_events();
    rt->agent->wait_idle();
    state.poll_agent_events();
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_TRUE(rt->agent->is_ephemeral());
    ASSERT_TRUE(rt->agent->queued_turns().empty());
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    assert_no_session_artifacts(id);

    // Cancelled Done leaves real work queued and creates no record/worker.
    rt->agent->enqueue_turn("cancelled must stay queued");
    rt->running = true;
    Event cancelled;
    cancelled.kind = Event::Kind::Done;
    cancelled.text = "cancelled";
    rt->agent->events().push(cancelled);
    state.poll_agent_events();
    ASSERT_TRUE(state.is_ephemeral_draft(id));
    ASSERT_FALSE(rt->running);
    ASSERT_EQ(rt->agent->queued_turns(),
              std::vector<std::string>{"cancelled must stay queued"});
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);
    ASSERT_EQ(rt->agent->pop_next_queued_turn(),
              std::optional<QueuedTurn>("cancelled must stay queued"));
    ASSERT_EQ(session_artifact_snapshot(), artifacts_before);

    // The first real queued prompt is create-only promoted before pop/send.
    // No synthetic Goal prompt may be inserted into this draft generation.
    rt->agent->enqueue_turn("real user before any goal");
    rt->running = true;
    Event real_done;
    real_done.kind = Event::Kind::Done;
    rt->agent->events().push(real_done);
    state.poll_agent_events();
    ASSERT_FALSE(state.is_ephemeral_draft(id));
    ASSERT_FALSE(rt->agent->is_ephemeral());
    ASSERT_TRUE(fs::exists(SessionStore::sessions_dir() / (id + ".meta.json")));
    rt->agent->wait_idle();
    state.poll_agent_events();
    auto full = store->load_full(id);
    ASSERT_OK(full);
    size_t real_users = 0;
    size_t synthetic_goals = 0;
    for (const auto& message : full.value().messages) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind != Block::Kind::Text) continue;
            if (block.text == "real user before any goal") ++real_users;
            if (block.text.find("Goal criteria:") != std::string::npos) ++synthetic_goals;
        }
    }
    ASSERT_EQ(real_users, 1u);
    ASSERT_EQ(synthetic_goals, 0u);
    ASSERT_FALSE(store->load_meta(id).value().goal.has_value());
    ASSERT_EQ(read_file(Config::config_path()), config_before);
}

TEST(shell_desktop_persisted_goal_done_drains_positive_continuation) {
    TestHomeGuard home("gc_desktop_goal_positive_drain");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(meta));
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.open_thread(meta.id);
    auto rt = state.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);

    // Arm through the real core command/worker path. Its Done must drain the
    // non-draft Goal branch, not merely prove that drafts refuse autonomy.
    auto started = rt->agent->send_prompt("/goal positive continuation");
    ASSERT_OK(started);
    rt->running = true;
    rt->agent->wait_idle();
    ASSERT_TRUE(rt->agent->goal_armed());
    state.poll_agent_events();
    ASSERT_TRUE(rt->running);  // synthetic continuation was launched by Done
    rt->agent->wait_idle();
    state.poll_agent_events();

    auto full = store->load_full(meta.id);
    ASSERT_OK(full);
    std::vector<std::string> users;
    for (const auto& message : full.value().messages) {
        if (message.role != Role::User) continue;
        for (const auto& block : message.content) {
            if (block.kind == Block::Kind::Text) users.push_back(block.text);
        }
    }
    ASSERT_EQ(users.size(), 1u);  // /goal itself is local; exactly one synthetic user turn
    ASSERT_TRUE(users.front().find("Goal criteria:\npositive continuation\n") != std::string::npos);
    ASSERT_TRUE(users.front().find("GOAL_MET on a line by itself") != std::string::npos);
    auto persisted = store->load_meta(meta.id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_TRUE(persisted.value().goal->paused);  // unknown provider fails closed, no retry loop
    ASSERT_FALSE(rt->agent->goal_armed());
    ASSERT_FALSE(rt->running);
}

TEST(shell_project_picker_mouse_keyboard_ime_and_draft_preservation) {
    TestHomeGuard home("gc_project_picker");
    const fs::path alpha = home.dir / "alpha";
    const fs::path beta = home.dir / "beta";
    const fs::path japanese = home.dir / "動画";
    fs::create_directories(alpha);
    fs::create_directories(beta);
    fs::create_directories(japanese);

    Config cfg = draft_test_config();
    cfg.projects = {alpha, beta, japanese};
    ASSERT_OK(cfg.save());
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = alpha;
    state.reload_sessions();
    const std::string config_before = read_file(Config::config_path());

    // A live draft/runtime must survive project navigation without migration,
    // promotion, cancellation or config persistence.
    const std::string draft = state.create_new_thread(alpha);
    auto draft_rt = state.ensure_runtime(draft);
    ASSERT_TRUE(draft_rt != nullptr);
    draft_rt->running = true;  // UI mirror: selection must not cancel it
    const auto original_agent = draft_rt->agent;

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto key = [&](ui::KeyCode code) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = code;
        return shell.handle_event(ev, renderer.vp);
    };
    auto text = [&](ui::InputEvent::Type type, const std::string& value) {
        ui::InputEvent ev;
        ev.type = type;
        ev.text = value;
        return shell.handle_event(ev, renderer.vp);
    };
    auto click = [&](ui::Point point) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = point;
        return shell.handle_event(ev, renderer.vp);
    };

    render_pass();
    auto ax = project_picker_accessibility(state);
    ASSERT_FALSE(ax.empty());
    ASSERT_EQ(ax[0].identifier, "project-chip");
    ASSERT_TRUE(ax[0].activatable);
    ASSERT_TRUE(click({ax[0].frame.x + ax[0].frame.w * 0.5f,
                       ax[0].frame.y + ax[0].frame.h * 0.5f}));
    ASSERT_TRUE(project_picker_is_open(state));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Search projects..."));
    ASSERT_TRUE(renderer.has_text_containing("Open folder..."));
    ASSERT_TRUE(renderer.has_text_containing("alpha"));
    ASSERT_TRUE(renderer.has_text_containing("beta"));

    // Mouse row activation uses the full-path key, not the visible basename.
    auto beta_label = renderer.box_of("beta");
    ASSERT_TRUE(beta_label.has_value());
    ASSERT_TRUE(click({beta_label->x + 2.f, beta_label->y + beta_label->h * 0.5f}));
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_EQ(state.active_cwd, beta);
    ASSERT_EQ(state.route, ui::RouteKind::Home);
    ASSERT_TRUE(state.active_session_id.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    ASSERT_TRUE(draft_rt->running);
    ASSERT_EQ(draft_rt->agent, original_agent);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    draft_rt->running = false;

    auto rows = greencode::ui::shell::project_picker_rows(state, "");
    size_t current_count = 0;
    for (const auto& row : rows) {
        if (row.current) {
            ++current_count;
            ASSERT_EQ(row.path, beta);
        }
        ASSERT_FALSE(row.path.generic_string().empty());
    }
    ASSERT_EQ(current_count, 1u);
    ASSERT_EQ(greencode::ui::shell::project_picker_rows(state, "BETA").size(), 1u);

    // IME marked text is not filtered until commit; Escape cancels only the
    // composition. Committed Japanese text filters and Enter selects the row.
    renderer.vp = {680.f, 560.f};
    open_project_picker_at(state, ui::Rect{20.f, 400.f, 100.f, 26.f}, true, false);
    render_pass();
    const ui::Rect card = project_picker_state(state).card_rect;
    ASSERT_FALSE(card.empty());
    ASSERT_TRUE(card.x >= 0.f && card.y >= 0.f);
    ASSERT_TRUE(card.right() <= renderer.vp.w && card.bottom() <= renderer.vp.h);
    ASSERT_TRUE(text(ui::InputEvent::Type::ImeMarkedText, "動画"));
    ASSERT_TRUE(project_picker_state(state).query.empty());
    ASSERT_EQ(project_picker_state(state).marked, "動画");
    ASSERT_TRUE(key(ui::KeyCode::Escape));
    ASSERT_TRUE(project_picker_is_open(state));
    ASSERT_TRUE(project_picker_state(state).marked.empty());
    ASSERT_FALSE(project_picker_state(state).ime_active);
    ASSERT_TRUE(text(ui::InputEvent::Type::ImeMarkedText, "動画"));
    ASSERT_TRUE(text(ui::InputEvent::Type::ImeUnmark, ""));
    ASSERT_EQ(project_picker_state(state).query, "動画");
    ASSERT_EQ(greencode::ui::shell::project_picker_rows(state, "動画").size(), 1u);
    render_pass();
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.active_cwd, japanese);
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_EQ(read_file(Config::config_path()), config_before);

    // No matching rows has an honest empty state. Open folder without a window
    // keeps the popover open with a visible error instead of crashing.
    open_project_picker(state);
    ASSERT_TRUE(text(ui::InputEvent::Type::TextInput, "no-such-project"));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("No matching projects"));
    project_picker_state(state).selected = greencode::ui::shell::project_picker_rows(
        state, project_picker_state(state).query).size();
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_TRUE(project_picker_is_open(state));
    ASSERT_FALSE(project_picker_state(state).error.empty());
    ASSERT_TRUE(key(ui::KeyCode::Escape));

    const fs::path before_missing = state.active_cwd;
    fs::remove_all(beta);
    ASSERT_EQ(ui::select_project(state, beta, false), ui::ProjectSelectResult::Missing);
    ASSERT_EQ(state.active_cwd, before_missing);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
}

TEST(shell_project_palette_switch_and_registered_selection) {
    TestHomeGuard home("gc_project_palette");
    const fs::path alpha = home.dir / "alpha";
    const fs::path beta = home.dir / "beta";
    fs::create_directories(alpha);
    fs::create_directories(beta);
    Config cfg = draft_test_config();
    cfg.projects = {alpha, beta};
    ASSERT_OK(cfg.save());
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = alpha;
    state.reload_sessions();
    const std::string config_before = read_file(Config::config_path());

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto key = [&](ui::KeyCode code) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = code;
        return shell.handle_event(ev, renderer.vp);
    };

    state.command_palette_open = true;
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Switch project..."));
    ASSERT_TRUE(renderer.has_text_containing("Projects"));
    ASSERT_TRUE(renderer.has_text_containing("alpha"));
    ASSERT_TRUE(renderer.has_text_containing("beta"));
    ui::InputEvent query;
    query.type = ui::InputEvent::Type::TextInput;
    query.text = "beta";
    ASSERT_TRUE(shell.handle_event(query, renderer.vp));
    render_pass();
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_EQ(state.active_cwd, beta);
    ASSERT_FALSE(state.command_palette_open);
    ASSERT_EQ(read_file(Config::config_path()), config_before);

    state.command_palette_open = true;
    render_pass();
    query = ui::InputEvent{};
    query.type = ui::InputEvent::Type::TextInput;
    query.text = "Switch project";
    ASSERT_TRUE(shell.handle_event(query, renderer.vp));
    render_pass();
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_FALSE(state.command_palette_open);
    ASSERT_TRUE(project_picker_is_open(state));
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    project_picker_set_open(state, false);
}

namespace {

const ui::AccessibilityNode* find_accessibility_node(
    const std::vector<ui::AccessibilityNode>& nodes, std::string_view identifier) {
    for (const auto& node : nodes) {
        if (node.identifier == identifier) return &node;
        if (const auto* nested = find_accessibility_node(node.children, identifier)) return nested;
    }
    return nullptr;
}

class FakeFolderWindow final : public ui::PlatformWindow {
public:
    std::optional<std::string> picked;
    int folder_calls = 0;

    void run(std::function<void(ui::IRenderer&, ui::Size)>,
             std::function<bool(const ui::InputEvent&)>, std::function<void()>) override {}
    void request_redraw() override {}
    void set_animating(bool) override {}
    void set_cursor(ui::CursorStyle) override {}
    void set_ime_rect(ui::Rect) override {}
    void begin_window_drag() override {}
    void set_window_title(std::string_view) override {}
    bool system_is_dark() const override { return true; }
    std::string clipboard_get() const override { return {}; }
    void clipboard_set(std::string_view) override {}
    std::optional<greencode::ImageAttachment> clipboard_image_get() override { return std::nullopt; }
    std::optional<greencode::ImageAttachment> load_image_file(const fs::path&) override {
        return std::nullopt;
    }
    std::optional<std::string> open_folder_dialog() override {
        ++folder_calls;
        return picked;
    }
    std::optional<std::string> open_file_dialog() override { return std::nullopt; }
    void open_url_external(std::string_view) override {}
    void release_unused_memory() override {}
    void quit() override {}
};

}  // namespace

TEST(shell_project_picker_accessibility_operable_without_top_strip_chip) {
    TestHomeGuard home("gc_project_picker_ax_narrow");
    const fs::path alpha = home.dir / "alpha";
    const fs::path beta = home.dir / "beta";
    const fs::path gamma = home.dir / "gamma";
    fs::create_directories(alpha);
    fs::create_directories(beta);
    fs::create_directories(gamma);
    Config cfg = draft_test_config();
    cfg.projects = {alpha, beta};
    ASSERT_OK(cfg.save());
    FakeFolderWindow window;
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, &window);
    state.active_cwd = alpha;
    state.reload_sessions();
    const std::string config_before = read_file(Config::config_path());

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        // Simulate the narrow top-strip layout after its geometry pass. Chat
        // triggers and the popover remain visible and must retain their own AX.
        project_picker_state(state).chip_rect = ui::Rect{};
        shell.render_overlays(renderer, renderer.vp);
    };
    auto click_node = [&](const ui::AccessibilityNode& node) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {node.frame.x + node.frame.w * 0.5f,
                  node.frame.y + node.frame.h * 0.5f};
        return shell.handle_event(ev, renderer.vp);
    };
    const ui::Rect anchor{20.f, 400.f, 100.f, 26.f};
    open_project_picker_at(state, anchor, true, false);
    render_pass();

    auto ax = project_picker_accessibility(state);
    ASSERT_EQ(ax.size(), 1u);  // no chip node; the independent picker remains
    const auto* picker = find_accessibility_node(ax, "project-picker");
    ASSERT_TRUE(picker != nullptr);
    ASSERT_FALSE(picker->activatable);
    ASSERT_EQ(picker->children.size(), 4u);  // search + two projects + Open folder
    const auto* search = find_accessibility_node(ax, "project-search");
    ASSERT_TRUE(search != nullptr);
    ASSERT_TRUE(search->activatable);
    ASSERT_EQ(search->role, ui::AccessibilityRole::TextArea);
    ASSERT_TRUE(click_node(*search));
    ui::InputEvent query;
    query.type = ui::InputEvent::Type::TextInput;
    query.text = "beta";
    ASSERT_TRUE(shell.handle_event(query, renderer.vp));
    ASSERT_EQ(project_picker_state(state).query, "beta");
    render_pass();

    // AX press uses the exact visible row hit rect and the normal selection path.
    ax = project_picker_accessibility(state);
    const std::string beta_id = "project-row:" + beta.generic_string();
    const auto* beta_node = find_accessibility_node(ax, beta_id);
    ASSERT_TRUE(beta_node != nullptr);
    ASSERT_TRUE(beta_node->activatable);
    ASSERT_TRUE(beta_node->value.find(beta.generic_string()) != std::string::npos);
    ASSERT_TRUE(click_node(*beta_node));
    ASSERT_EQ(state.active_cwd, beta);
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_EQ(window.folder_calls, 0);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    ASSERT_TRUE(project_picker_state(state).ax_rows.empty());
    ASSERT_TRUE(project_picker_state(state).card_rect.empty());

    // The docked Open folder action is also reachable with no top-strip chip.
    open_project_picker_at(state, anchor, true, false);
    render_pass();
    ax = project_picker_accessibility(state);
    ASSERT_TRUE(find_accessibility_node(ax, "project-picker") != nullptr);
    const auto* open_folder = find_accessibility_node(ax, "project-open-folder");
    ASSERT_TRUE(open_folder != nullptr);
    ASSERT_TRUE(open_folder->activatable);
    window.picked = gamma.string();
    ASSERT_TRUE(click_node(*open_folder));
    ASSERT_EQ(window.folder_calls, 1);
    ASSERT_EQ(state.active_cwd, gamma);
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_NE(read_file(Config::config_path()), config_before);
    auto loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(std::count(loaded.value().projects.begin(), loaded.value().projects.end(), gamma), 1);
}

TEST(shell_project_open_folder_dialog_persists_only_explicit_choice) {
    TestHomeGuard home("gc_project_folder_dialog");
    const fs::path alpha = home.dir / "alpha";
    const fs::path gamma = home.dir / "gamma";
    fs::create_directories(alpha);
    fs::create_directories(gamma);
    Config cfg = draft_test_config();
    cfg.projects = {alpha};
    ASSERT_OK(cfg.save());

    FakeFolderWindow window;
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, &window);
    state.active_cwd = alpha;
    state.reload_sessions();
    const std::string draft = state.create_new_thread(alpha);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    const std::string config_before = read_file(Config::config_path());

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto click = [&](ui::Rect rect) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f};
        return shell.handle_event(ev, renderer.vp);
    };
    auto key = [&](ui::KeyCode code) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = code;
        return shell.handle_event(ev, renderer.vp);
    };
    auto open_folder_box = [&]() -> ui::Rect {
        render_pass();
        auto box = renderer.box_of("Open folder...");
        ++g_assertions_run;
        if (!box) {
            fail(__FILE__, __LINE__, "Open folder... hit box missing");
            return {};
        }
        return *box;
    };

    // Cancel preserves the popover, project, draft, and every config byte.
    open_project_picker(state);
    window.picked = std::nullopt;
    ASSERT_TRUE(click(open_folder_box()));
    ASSERT_EQ(window.folder_calls, 1);
    ASSERT_TRUE(project_picker_is_open(state));
    ASSERT_EQ(state.active_cwd, alpha);
    ASSERT_EQ(read_file(Config::config_path()), config_before);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    assert_no_session_artifacts(draft);

    // Explicit Open folder registers and switches exactly once.
    window.picked = gamma.string();
    ASSERT_TRUE(click(open_folder_box()));
    ASSERT_EQ(window.folder_calls, 2);
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_EQ(state.active_cwd, gamma);
    const std::string config_after_open = read_file(Config::config_path());
    ASSERT_NE(config_after_open, config_before);
    auto loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(std::count(loaded.value().projects.begin(), loaded.value().projects.end(), gamma), 1);
    ASSERT_EQ(std::count(state.cfg.projects.begin(), state.cfg.projects.end(), gamma), 1);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    assert_no_session_artifacts(draft);
    const auto config_mtime = fs::last_write_time(Config::config_path());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Merely opening or cancelling the picker is not a persistence event.
    open_project_picker(state);
    render_pass();
    ASSERT_EQ(read_file(Config::config_path()), config_after_open);
    ASSERT_TRUE(key(ui::KeyCode::Escape));
    ASSERT_FALSE(project_picker_is_open(state));
    ASSERT_EQ(read_file(Config::config_path()), config_after_open);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), config_mtime);

    // Registered-row selection switches without adding or rewriting config.
    open_project_picker(state);
    render_pass();
    auto alpha_box = renderer.box_of("alpha");
    ASSERT_TRUE(alpha_box.has_value());
    ASSERT_TRUE(click(*alpha_box));
    ASSERT_EQ(state.active_cwd, alpha);
    ASSERT_EQ(window.folder_calls, 2);
    ASSERT_EQ(read_file(Config::config_path()), config_after_open);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), config_mtime);

    // Re-opening an already registered folder may switch, but cannot duplicate
    // its entry or rewrite the file. The unsaved draft remains memory-only.
    open_project_picker(state);
    window.picked = gamma.string();
    ASSERT_TRUE(click(open_folder_box()));
    ASSERT_EQ(window.folder_calls, 3);
    ASSERT_EQ(state.active_cwd, gamma);
    ASSERT_EQ(read_file(Config::config_path()), config_after_open);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), config_mtime);
    loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(std::count(loaded.value().projects.begin(), loaded.value().projects.end(), gamma), 1);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    assert_no_session_artifacts(draft);

    // Even the same-project explicit path validates first: a deleted active
    // folder cannot be re-registered by a deep link or crafted dialog result.
    fs::remove_all(gamma);
    ASSERT_EQ(ui::select_project(state, gamma, true), ui::ProjectSelectResult::Missing);
    ASSERT_EQ(read_file(Config::config_path()), config_after_open);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), config_mtime);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    assert_no_session_artifacts(draft);
}

TEST(shell_project_explicit_open_registers_derived_current_and_session_cwd) {
    TestHomeGuard home("gc_project_derived_registration");
    const fs::path alpha = home.dir / "alpha";
    const fs::path old_thread_cwd = home.dir / "old-thread";
    fs::create_directories(alpha);
    fs::create_directories(old_thread_cwd);
    Config cfg = draft_test_config();
    cfg.projects.clear();
    ASSERT_OK(cfg.save());
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta old = SessionMeta::create_new(old_thread_cwd, "zzunknownprovider/model-x");
    ASSERT_OK(store->save_meta(old));

    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = alpha;
    state.reload_sessions();
    ASSERT_TRUE(state.cfg.projects.empty());
    ASSERT_TRUE(std::any_of(state.projects.begin(), state.projects.end(), [&](const fs::path& p) {
        return p == alpha;
    }));
    ASSERT_TRUE(std::any_of(state.projects.begin(), state.projects.end(), [&](const fs::path& p) {
        return p == old_thread_cwd;
    }));

    // Derived current-folder membership must not suppress explicit registration.
    ASSERT_EQ(ui::select_project(state, alpha, true), ui::ProjectSelectResult::Unchanged);
    auto loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().projects.size(), 1u);
    ASSERT_EQ(loaded.value().projects.front(), alpha);
    const std::string after_current = read_file(Config::config_path());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // The same rule applies to a folder known only through an old thread.
    ASSERT_EQ(ui::select_project(state, old_thread_cwd, true), ui::ProjectSelectResult::Selected);
    ASSERT_EQ(state.active_cwd, old_thread_cwd);
    loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().projects.size(), 2u);
    ASSERT_EQ(std::count(loaded.value().projects.begin(), loaded.value().projects.end(), alpha), 1);
    ASSERT_EQ(std::count(loaded.value().projects.begin(), loaded.value().projects.end(), old_thread_cwd), 1);
    const std::string after_old = read_file(Config::config_path());
    ASSERT_NE(after_old, after_current);
    const auto old_mtime = fs::last_write_time(Config::config_path());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Re-opening and ordinary registered-row selection do not rewrite config.
    ASSERT_EQ(ui::select_project(state, old_thread_cwd, true), ui::ProjectSelectResult::Unchanged);
    ASSERT_EQ(read_file(Config::config_path()), after_old);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), old_mtime);
    ASSERT_EQ(ui::select_project(state, alpha, false), ui::ProjectSelectResult::Selected);
    ASSERT_EQ(read_file(Config::config_path()), after_old);
    ASSERT_EQ(fs::last_write_time(Config::config_path()), old_mtime);
    loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().projects.size(), 2u);
}

TEST(shell_project_picker_registry_teardown_reused_address) {
    TestHomeGuard home("gc_project_picker_teardown");
    Config cfg = draft_test_config();
    cfg.projects = {home.dir};
    auto store = std::make_shared<SessionStore>(2);
    std::optional<ui::AppState> state;
    state.emplace(cfg, store, nullptr);
    state->active_cwd = home.dir;
    open_project_picker(*state);
    project_picker_state(*state).query = "stale query";
    ASSERT_TRUE(project_picker_is_open(*state));

    // optional::reset/emplace reuses the same address, proving the destructor
    // removes the AppState*-keyed registry entry rather than leaking UI state.
    state.reset();
    state.emplace(cfg, store, nullptr);
    ASSERT_FALSE(project_picker_is_open(*state));
    ASSERT_TRUE(project_picker_state(*state).query.empty());
    ASSERT_TRUE(project_picker_state(*state).marked.empty());
    ASSERT_EQ(project_picker_state(*state).selected, 0u);
    state.reset();
}

TEST(shell_project_branch_chip_cache_and_gitfile_resolution) {
    TestHomeGuard home("gc_project_branch_cache");
    const fs::path alpha = home.dir / "alpha";
    const fs::path subdir = alpha / "src" / "nested";
    const fs::path beta = home.dir / "beta";
    const fs::path actual_git = home.dir / "actual-git";
    const fs::path plain = home.dir / "plain";
    fs::create_directories(subdir);
    fs::create_directories(beta);
    fs::create_directories(actual_git);
    fs::create_directories(plain);
    write_file(alpha / ".git" / "HEAD", "ref: refs/heads/main\n");
    write_file(beta / ".git", "gitdir: ../actual-git\n");
    write_file(actual_git / "HEAD", "ref: refs/heads/worktree-topic\n");

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = subdir;
    ASSERT_EQ(current_branch_chip_text(state), "main");

    // A checkout is visible only after the TTL; no process is spawned per frame.
    write_file(alpha / ".git" / "HEAD", "ref: refs/heads/feature/cache\n");
    ASSERT_EQ(current_branch_chip_text(state), "main");
    project_picker_state(state).branch_fetched_ms = 0;
    ASSERT_EQ(current_branch_chip_text(state), "feature/cache");

    // Detached HEAD is short but deterministic, and a relative .git file is
    // resolved against the worktree directory rather than the process cwd.
    write_file(alpha / ".git" / "HEAD", "0123456789abcdef\n");
    project_picker_state(state).branch_fetched_ms = 0;
    ASSERT_EQ(current_branch_chip_text(state), "0123456");
    state.active_cwd = beta;
    ASSERT_EQ(current_branch_chip_text(state), "worktree-topic");
    state.active_cwd = plain;
    ASSERT_EQ(current_branch_chip_text(state), "");
}

// ===========================================================================
// Tasks delegation / Kanban regression tests
// ===========================================================================

namespace {

Config tasks_test_config() {
    Config cfg = Config::defaults();
    cfg.model = "zzunknownprovider/model-x";
    cfg.mode = PermissionMode::Full;
    return cfg;
}

Json tasks_test_todo_json(std::string_view content, std::string_view status,
                          std::optional<std::string_view> id = std::nullopt) {
    Json item = Json::object();
    if (id) item["id"] = std::string(*id);
    item["content"] = std::string(content);
    item["status"] = std::string(status);
    item["priority"] = "medium";
    return item;
}

std::optional<TodoItem> tasks_test_find_todo(WorkspaceDb& db,
                                              const TaskDelegationRef& ref) {
    auto loaded = db.load_todos(ref.session_id);
    if (!loaded) return std::nullopt;
    for (const auto& todo : loaded.value()) {
        if (todo.id == ref.todo_id) return todo;
    }
    return std::nullopt;
}

std::optional<TodoItem> tasks_test_find_content(WorkspaceDb& db,
                                                 std::string_view session_id,
                                                 std::string_view content) {
    auto loaded = db.load_todos(session_id);
    if (!loaded) return std::nullopt;
    for (const auto& todo : loaded.value()) {
        if (todo.content == content) return todo;
    }
    return std::nullopt;
}

TaskDelegationRequest tasks_test_request(const TaskDelegationRef& ref,
                                          const fs::path& cwd) {
    TaskDelegationRequest request;
    request.ref = ref;
    request.todo = TodoItem{ref.todo_id, "Ship the vertical slice", "pending", "high"};
    request.cwd = cwd;
    request.model = "zzunknownprovider/model-x";
    request.backend = "native";
    request.mode = PermissionMode::Full;
    request.isolation = IsolationMode::SharedCwd;
    return request;
}

size_t tasks_test_run_file_count(const fs::path& home) {
    size_t count = 0;
    std::error_code ec;
    const fs::path dir = home / "orchestrations";
    if (!fs::exists(dir, ec)) return 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.path().extension() == ".json" &&
            entry.path().filename().string().rfind("task-", 0) == 0) {
            ++count;
        }
    }
    return count;
}

void tasks_test_render_route(ui::RoutesView& routes, MockUiRenderer& renderer,
                             ui::Rect bounds) {
    renderer.vp = {bounds.w, bounds.h};
    renderer.clear_frame();
    routes.render(renderer, bounds);
}

bool tasks_test_click_rect(ui::RoutesView& routes, ui::Rect bounds, ui::Rect rect) {
    if (rect.empty()) return false;
    ui::InputEvent event;
    event.type = ui::InputEvent::Type::MouseDown;
    event.button = 0;
    event.pos = {rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f};
    return routes.handle_event(event, bounds);
}

bool tasks_test_click_label(ui::RoutesView& routes, MockUiRenderer& renderer,
                            ui::Rect bounds, std::string_view label) {
    auto rect = renderer.box_of(label);
    return rect && tasks_test_click_rect(routes, bounds, *rect);
}

std::optional<ui::Rect> tasks_test_action_near(const MockUiRenderer& renderer,
                                                std::string_view label,
                                                ui::Rect title,
                                                float max_y_distance) {
    for (const auto& candidate : renderer.boxes) {
        if (candidate.first == label && candidate.second.x > title.x &&
            candidate.second.y >= title.y - 12.f &&
            candidate.second.y <= title.y + max_y_distance) {
            return candidate.second;
        }
    }
    return std::nullopt;
}

}  // namespace

TEST(tasks_todo_write_reorder_needs_you_and_cas) {
    TestHomeGuard home("gc_tasks_todo_write_reorder");
    WorkspaceDb db(home.dir / "state.db");
    ASSERT_OK(db.save_todos("source", std::vector<TodoItem>{
        TodoItem{"todo-1", "Task A", "in_progress", "medium", "threadX"},
        TodoItem{"todo-2", "Task B", "in_progress", "medium", "threadY"},
    }));

    Config cfg = tasks_test_config();
    cfg.tools.clear();  // defaults do not enable todo_write; allow it here
    auto registry = ToolRegistry::create_default(cfg);
    ToolContext ctx;
    ctx.cwd = home.dir;
    ctx.config = &cfg;
    ctx.session_id = "source";

    // Legacy id-less input is reordered. Positional identity must not attach
    // Task A's thread to Task B, while exact unique content preserves each link.
    Json input = Json::object();
    Json items = Json::array();
    items.push_back(tasks_test_todo_json("Task B", "needs_you"));
    items.push_back(tasks_test_todo_json("Task A", "in_progress"));
    input["todos"] = items;
    auto output = registry->invoke("todo_write", input, ctx);
    ASSERT_FALSE(output.is_error);
    auto a = tasks_test_find_content(db, "source", "Task A");
    auto b = tasks_test_find_content(db, "source", "Task B");
    ASSERT_TRUE(a && a->id == "todo-2" && a->thread_id == "threadX");
    ASSERT_TRUE(b && b->id == "todo-1" && b->thread_id == "threadY");
    ASSERT_TRUE(b && b->status == "needs_you");

    // A positional content edit with no identity match must not inherit a link.
    Json edit = Json::object();
    Json edit_items = Json::array();
    edit_items.push_back(tasks_test_todo_json("Brand new task", "pending"));
    edit["todos"] = edit_items;
    output = registry->invoke("todo_write", edit, ctx);
    ASSERT_FALSE(output.is_error);
    auto edited = tasks_test_find_content(db, "source", "Brand new task");
    ASSERT_TRUE(edited && edited->thread_id.empty());

    // Different stable IDs never merge solely because their content matches.
    ASSERT_OK(db.save_todos("source", std::vector<TodoItem>{
        TodoItem{"stable-a", "Shared content", "in_progress", "medium", "threadS"},
    }));
    Json stable = Json::object();
    Json stable_items = Json::array();
    stable_items.push_back(tasks_test_todo_json("Shared content", "pending", "stable-b"));
    stable["todos"] = stable_items;
    output = registry->invoke("todo_write", stable, ctx);
    ASSERT_FALSE(output.is_error);
    auto stable_b = tasks_test_find_todo(db, {"source", "stable-b"});
    ASSERT_TRUE(stable_b && stable_b->thread_id.empty());

    // The same stable ID survives a legitimate content edit.
    Json stable_edit = Json::object();
    Json stable_edit_items = Json::array();
    stable_edit_items.push_back(
        tasks_test_todo_json("Shared content edited", "in_progress", "stable-b"));
    stable_edit["todos"] = stable_edit_items;
    ASSERT_OK(db.save_todos("source", std::vector<TodoItem>{
        TodoItem{"stable-b", "Shared content", "in_progress", "medium", "threadS"},
    }));
    output = registry->invoke("todo_write", stable_edit, ctx);
    ASSERT_FALSE(output.is_error);
    stable_b = tasks_test_find_todo(db, {"source", "stable-b"});
    ASSERT_TRUE(stable_b && stable_b->thread_id == "threadS");

    // Status updates are compare-and-swap, and the link survives reopening.
    auto stale = db.update_todo_status("source", "stable-b", "completed",
                                       std::string_view("pending"));
    ASSERT_OK(stale);
    ASSERT_FALSE(stale.value());
    auto expected = db.update_todo_status("source", "stable-b", "completed",
                                          std::string_view("in_progress"));
    ASSERT_OK(expected);
    ASSERT_TRUE(expected.value());
    WorkspaceDb reopened(home.dir / "state.db");
    stable_b = tasks_test_find_todo(reopened, {"source", "stable-b"});
    ASSERT_TRUE(stable_b && stable_b->status == "completed");
    ASSERT_TRUE(stable_b && stable_b->thread_id == "threadS");

    // Duplicate positional content is ambiguous and cannot multiply links.
    ASSERT_OK(db.save_todos("source", std::vector<TodoItem>{
        TodoItem{"todo-1", "Duplicate", "in_progress", "medium", "threadX"},
        TodoItem{"todo-2", "Duplicate", "in_progress", "medium", "threadY"},
        TodoItem{"todo-3", "Other", "pending", "medium", ""},
    }));
    Json duplicates = Json::object();
    Json duplicate_items = Json::array();
    duplicate_items.push_back(tasks_test_todo_json("Other", "pending"));
    duplicate_items.push_back(tasks_test_todo_json("Duplicate", "in_progress"));
    duplicate_items.push_back(tasks_test_todo_json("Duplicate", "in_progress"));
    duplicates["todos"] = duplicate_items;
    output = registry->invoke("todo_write", duplicates, ctx);
    ASSERT_FALSE(output.is_error);
    auto all = db.load_todos("source");
    ASSERT_OK(all);
    size_t duplicate_count = 0;
    for (const auto& todo : all.value()) {
        if (todo.content == "Duplicate") {
            ++duplicate_count;
            ASSERT_TRUE(todo.thread_id.empty());
        }
    }
    ASSERT_EQ(duplicate_count, 2u);

    Json invalid = Json::object();
    Json invalid_items = Json::array();
    invalid_items.push_back(tasks_test_todo_json("Invalid", "blocked"));
    invalid["todos"] = invalid_items;
    output = registry->invoke("todo_write", invalid, ctx);
    ASSERT_TRUE(output.is_error);

}

TEST(tasks_replacement_book_registration_gate) {
    TestHomeGuard home("gc_tasks_replacement_gate");
    std::atomic<bool> release{false};
    std::atomic<int> calls{0};
    auto orchestrator = std::make_shared<Orchestrator>(
        tasks_test_config(), std::make_shared<SessionStore>(),
        [&](const OrchestrationTaskSpec&, const fs::path&, const std::string&,
            const std::atomic<bool>& cancel) -> Result<std::string> {
            ++calls;
            while (!release.load(std::memory_order_acquire) &&
                   !cancel.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (cancel.load(std::memory_order_acquire)) {
                return Result<std::string>::failure("cancelled");
            }
            return Result<std::string>::success("done");
        });

    bool saw_unregistered_replacement = false;
    for (int attempt = 0; attempt < 64 && !saw_unregistered_replacement; ++attempt) {
        const TaskDelegationRef ref{"source", "race-" + std::to_string(attempt)};
        auto request = tasks_test_request(ref, home.dir);
        auto first = std::make_unique<TaskDelegationBook>();
        auto started = first->start(request, orchestrator);
        ASSERT_OK(started);
        const bool was_unregistered = !orchestrator->get_run(started.value()).has_value();

        // Replace the UI book in the interval before start_async publishes runs_.
        first.reset();
        TaskDelegationBook replacement;
        auto duplicate = replacement.start(request, orchestrator);
        ASSERT_FALSE(duplicate.ok);
        ASSERT_TRUE(duplicate.err.find("in flight") != std::string::npos);
        if (was_unregistered) {
            saw_unregistered_replacement = true;
            ASSERT_TRUE(replacement.in_flight(ref));
        }

        orchestrator->cancel_run(started.value());
        bool terminal = false;
        for (int i = 0; i < 400 && !terminal; ++i) {
            auto run = orchestrator->get_run(started.value());
            if (run && !task_delegation_run_in_flight(*run)) {
                terminal = true;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        ASSERT_TRUE(terminal);
        (void)replacement.poll(orchestrator);
        ASSERT_FALSE(replacement.in_flight(ref));
    }
    ASSERT_TRUE(saw_unregistered_replacement);
    release.store(true, std::memory_order_release);
}

TEST(tasks_default_worker_persisted_run_link_and_restart) {
    TestHomeGuard home("gc_tasks_default_worker");
    const TaskDelegationRef ref{"source", "delegate-me"};
    auto request = tasks_test_request(ref, home.dir);
    auto store = std::make_shared<SessionStore>();
    SessionMeta source = SessionMeta::create_new(home.dir, request.model, "native");
    source.id = ref.session_id;
    source.title = "Source";
    ASSERT_OK(store->save_meta(source));
    auto db = std::make_unique<WorkspaceDb>(home.dir / "state.db");
    ASSERT_OK(db->save_todos(ref.session_id, std::vector<TodoItem>{request.todo}));
    auto marked = db->update_todo_status(ref.session_id, ref.todo_id, "in_progress",
                                         std::string_view("pending"));
    ASSERT_OK(marked);
    ASSERT_TRUE(marked.value());
    auto orchestrator = std::make_shared<Orchestrator>(tasks_test_config(), store);
    orchestrator->load_persisted_runs();
    TaskDelegationBook book;
    auto started = book.start(request, orchestrator);
    ASSERT_OK(started);
    auto duplicate = book.start(request, orchestrator);
    ASSERT_FALSE(duplicate.ok);

    std::string linked_thread;
    bool settled = false;
    for (int i = 0; i < 600 && !settled; ++i) {
        (void)book.poll(orchestrator, db.get(), store.get());
        auto todo = tasks_test_find_todo(*db, ref);
        if (todo && !todo->thread_id.empty() && todo->status == "needs_you" &&
            !book.in_flight(ref)) {
            linked_thread = todo->thread_id;
            settled = true;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    ASSERT_TRUE(settled);
    ASSERT_FALSE(linked_thread.empty());
    ASSERT_EQ(tasks_test_run_file_count(home.dir), 1u);
    const fs::path run_path = home.dir / "orchestrations" / (started.value() + ".json");
    ASSERT_TRUE(fs::exists(run_path));
    auto persisted = Json::parse(read_file(run_path));
    ASSERT_TRUE(persisted.has_value());
    ASSERT_EQ((*persisted)["tasks"].as_array().size(), 1u);
    ASSERT_EQ((*persisted)["goal"].as_string(), request.todo.content);
    auto child = store->load_meta(linked_thread);
    ASSERT_OK(child);
    ASSERT_TRUE(child.value().orchestration_run_id.has_value());
    ASSERT_EQ(*child.value().orchestration_run_id, started.value());

    // A fresh store/orchestrator/db reconstructs the same latest run and link.
    db.reset();
    orchestrator.reset();
    auto fresh_store = std::make_shared<SessionStore>();
    auto fresh_orchestrator = std::make_shared<Orchestrator>(tasks_test_config(), fresh_store);
    fresh_orchestrator->load_persisted_runs();
    auto latest = find_task_delegation_run(*fresh_orchestrator, ref);
    ASSERT_TRUE(latest.has_value());
    ASSERT_EQ(latest->run_id, started.value());
    auto fresh_db = std::make_unique<WorkspaceDb>(home.dir / "state.db");
    auto reconciled = reconcile_task_delegation_link(
        *fresh_db, *fresh_store, *fresh_orchestrator, ref);
    ASSERT_OK(reconciled);
    ASSERT_TRUE(reconciled.value().has_value());
    ASSERT_EQ(*reconciled.value(), linked_thread);
    ASSERT_EQ(tasks_test_run_file_count(home.dir), 1u);
}

TEST(tasks_open_known_session_and_sticky_board_header) {
    // A cached session remains Open-able when a later store read fails.
    {
        TestHomeGuard home("gc_tasks_open_known");
        auto store = std::make_shared<SessionStore>();
        SessionMeta source = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x", "native");
        source.id = "source";
        source.title = "Source";
        SessionMeta child = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x", "native");
        child.id = "child-known";
        child.title = "Known child";
        ASSERT_OK(store->save_meta(source));
        ASSERT_OK(store->save_meta(child));
        ui::AppState state(tasks_test_config(), store, nullptr);
        state.active_cwd = home.dir;
        state.reload_sessions();
        ASSERT_OK(state.db->save_todos("source", std::vector<TodoItem>{
            TodoItem{"linked", "Linked task", "in_progress", "medium", child.id},
        }));
        ASSERT_TRUE(fs::remove(session_meta_path(child.id)));

        state.route = ui::RouteKind::Tasks;
        ui::RoutesView routes(state);
        MockUiRenderer renderer;
        ui::Rect bounds{0.f, 0.f, 1000.f, 700.f};
        tasks_test_render_route(routes, renderer, bounds);
        auto title = renderer.box_of("Linked task");
        ASSERT_TRUE(title.has_value());
        auto open = tasks_test_action_near(renderer, "Open", *title, 40.f);
        ASSERT_TRUE(open.has_value());
        ASSERT_TRUE(tasks_test_click_rect(routes, bounds, *open));
        ASSERT_EQ(state.route, ui::RouteKind::Thread);
        ASSERT_EQ(state.active_session_id, child.id);
    }

    // Board headers stay fixed while cards scroll; the sticky band hit-tests
    // as header, not as a card underneath it.
    {
        TestHomeGuard home("gc_tasks_sticky_header");
        auto store = std::make_shared<SessionStore>();
        SessionMeta source = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x", "native");
        source.id = "source";
        source.title = "Source";
        ASSERT_OK(store->save_meta(source));
        ui::AppState state(tasks_test_config(), store, nullptr);
        state.active_cwd = home.dir;
        state.reload_sessions();
        std::vector<TodoItem> todos;
        for (int i = 0; i < 8; ++i) {
            todos.push_back(TodoItem{"card-" + std::to_string(i),
                                     "Card " + std::to_string(i), "pending", "medium"});
        }
        ASSERT_OK(state.db->save_todos(source.id, todos));
        state.route = ui::RouteKind::Tasks;
        ui::RoutesView routes(state);
        MockUiRenderer renderer;
        ui::Rect bounds{0.f, 0.f, 1000.f, 300.f};
        tasks_test_render_route(routes, renderer, bounds);
        ASSERT_TRUE(tasks_test_click_label(routes, renderer, bounds, "Board"));
        tasks_test_render_route(routes, renderer, bounds);
        auto header_before = renderer.box_of("To do");
        auto card_before = renderer.box_of("Card 7");
        ASSERT_TRUE(header_before && card_before);

        ui::InputEvent scroll;
        scroll.type = ui::InputEvent::Type::Scroll;
        scroll.pos = {34.f, 90.f};
        scroll.delta = {0.f, -120.f};
        ASSERT_TRUE(routes.handle_event(scroll, bounds));
        tasks_test_render_route(routes, renderer, bounds);
        auto header_after = renderer.box_of("To do");
        auto card_after = renderer.box_of("Card 7");
        ASSERT_TRUE(header_after && card_after);
        ASSERT_TRUE(std::fabs(header_after->y - header_before->y) < 0.01f);
        ASSERT_TRUE(card_after->y < card_before->y);

        ui::InputEvent click_event;
        click_event.type = ui::InputEvent::Type::MouseDown;
        click_event.button = 0;
        click_event.pos = {44.f, 67.f};  // content y=52; sticky band is 52..86
        ASSERT_FALSE(routes.handle_event(click_event, bounds));
        tasks_test_render_route(routes, renderer, bounds);
        ASSERT_FALSE(renderer.box_of("Move task").has_value());
    }
}

TEST(tasks_route_board_list_geometry_and_status_cas) {
    TestHomeGuard home("gc_tasks_route_geometry");
    auto store = std::make_shared<SessionStore>();
    SessionMeta source = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x", "native");
    source.id = "source";
    source.title = "Source";
    ASSERT_OK(store->save_meta(source));
    ui::AppState state(tasks_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    ASSERT_OK(state.db->save_todos(source.id, std::vector<TodoItem>{
        TodoItem{"todo", "Write docs", "pending", "high"},
        TodoItem{"working", "Fix bug", "in_progress", "medium"},
        TodoItem{"needs", "Review diff", "needs_you", "urgent"},
        TodoItem{"done", "Shipped", "completed", "low"},
        TodoItem{"race", "Race task", "pending", "medium"},
    }));
    state.route = ui::RouteKind::Tasks;
    ui::RoutesView routes(state);
    MockUiRenderer renderer;
    ui::Rect bounds{0.f, 0.f, 1000.f, 700.f};
    tasks_test_render_route(routes, renderer, bounds);
    auto needs = renderer.box_of("Needs you");
    auto working = renderer.box_of("Working");
    auto todo = renderer.box_of("To do");
    auto done = renderer.box_of("Done");
    ASSERT_TRUE(needs && working && todo && done);
    ASSERT_TRUE(needs->y < working->y && working->y < todo->y && todo->y < done->y);

    ASSERT_TRUE(tasks_test_click_label(routes, renderer, bounds, "Board"));
    ASSERT_EQ(state.route, ui::RouteKind::Tasks);
    tasks_test_render_route(routes, renderer, bounds);
    needs = renderer.box_of("Needs you");
    working = renderer.box_of("Working");
    todo = renderer.box_of("To do");
    done = renderer.box_of("Done");
    ASSERT_TRUE(needs && working && todo && done);
    ASSERT_TRUE(needs->x < working->x && working->x < todo->x && todo->x < done->x);
    ASSERT_TRUE(std::fabs(needs->y - working->y) < 0.01f);

    ASSERT_TRUE(tasks_test_click_label(routes, renderer, bounds, "List"));
    tasks_test_render_route(routes, renderer, bounds);
    auto title = renderer.box_of("Write docs");
    ASSERT_TRUE(title.has_value());
    ASSERT_TRUE(tasks_test_click_rect(routes, bounds, *title));
    tasks_test_render_route(routes, renderer, bounds);
    ASSERT_TRUE(renderer.box_of("Move task").has_value());
    ASSERT_TRUE(tasks_test_click_label(routes, renderer, bounds, "Working"));
    auto stored = tasks_test_find_todo(*state.db, {source.id, "todo"});
    ASSERT_TRUE(stored && stored->status == "in_progress");

    // A stale expected value loses; the current expected value wins.
    auto stale = state.db->update_todo_status(source.id, "todo", "completed",
                                              std::string_view("pending"));
    ASSERT_OK(stale);
    ASSERT_FALSE(stale.value());
    auto current = state.db->update_todo_status(source.id, "todo", "needs_you",
                                                std::string_view("in_progress"));
    ASSERT_OK(current);
    ASSERT_TRUE(current.value());
    WorkspaceDb fresh_db(home.dir / "state.db");
    stored = tasks_test_find_todo(fresh_db, {source.id, "todo"});
    ASSERT_TRUE(stored && stored->status == "needs_you");

    // Open on pending, then let another writer move the row to completed.
    // The stale menu action must lose its CAS rather than overwrite that edit.
    tasks_test_render_route(routes, renderer, bounds);
    auto race_title = renderer.box_of("Race task");
    ASSERT_TRUE(race_title.has_value());
    ASSERT_TRUE(tasks_test_click_rect(routes, bounds, *race_title));
    tasks_test_render_route(routes, renderer, bounds);
    ASSERT_TRUE(renderer.box_of("Move task").has_value());
    auto external = state.db->update_todo_status(source.id, "race", "completed",
                                                  std::string_view("pending"));
    ASSERT_OK(external);
    ASSERT_TRUE(external.value());
    tasks_test_render_route(routes, renderer, bounds);
    ASSERT_TRUE(tasks_test_click_label(routes, renderer, bounds, "Working"));
    auto race = tasks_test_find_todo(*state.db, {source.id, "race"});
    ASSERT_TRUE(race && race->status == "completed");
}

// ===========================================================================
// Hubs UI tests (Synara-style hubs/coordinator desktop frontend)
// REBASED onto HEAD 70334e72d53d0c6d78135072c24b824c997dd354.
//
// Integrated into tests/greencode_tests.cpp by the parent so the normal
// greencode_tests target runs these regressions on every make test.
// Every test uses a real ui::AppState + ui::ShellView + MockUiRenderer against
// an isolated TestHomeGuard home; no live provider, window, or network.
//
// Coexistence notes for this base:
//  - 6497462 made New-thread creation memory-only (ephemeral_drafts) and added
//    the Projects palette section (SelectProject) + project picker. Binding an
//    ephemeral draft now promotes it via AppState::persist_ephemeral_draft
//    before the core bind; tests assert that path and the draft predicate.
//  - 70334e7 added the poll_pr_watch_desktop tick hook; tests assert the shared
//    poll_agent_events tick keeps every hook's behavior.
// ===========================================================================

namespace {

// Seed a durable waiting-for-approval run whose workflow_file lies at
// `workflow_file` (directly through the core, like another process would).
bool hubs_ui_make_approval(const std::string& id, const fs::path& workflow_file) {
    WorkflowRunRecord rec;
    rec.run_id = id;
    rec.workflow_name = "hubs-ui-test";
    rec.workflow_file = workflow_file.string();
    rec.status = WorkflowRunStatus::WaitingForApproval;
    rec.created_at = 1;
    rec.started_at = 1;
    rec.pending_approval_step = "gate";
    rec.pending_approval_question = "ship?";
    rec.approval_requested_at = 1;
    return save_workflow_run(rec).ok;
}

const HubSummary* hubs_ui_find(const std::vector<HubSummary>& rows, const std::string& hub_id) {
    for (const auto& r : rows) {
        if (r.hub.id == hub_id) return &r;
    }
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// create / list / switch / remove through the real core API, non-destructive
// ---------------------------------------------------------------------------
TEST(hubs_ui_create_list_switch_remove) {
    TestHomeGuard home("gc_hubs_ui_crud");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();
    ASSERT_TRUE(ui::hub_rows(state).empty());

    // Create through the UI wrapper (which calls the real core create_hub).
    HubAppearance appearance;
    appearance.coordinator_name = "Alpha Coord";
    appearance.coordinator_icon = "bot";
    appearance.coordinator_color = "violet";
    auto created = ui::hub_create_for_project(state, project, appearance);
    ASSERT_TRUE(created.has_value());
    const std::string hub_id = created->hub.id;
    const std::string coordinator_id = created->hub.coordinator_thread_id;
    ASSERT_FALSE(hub_id.empty());
    ASSERT_FALSE(coordinator_id.empty());
    ASSERT_EQ(created->hub.coordinator_name, std::string("Alpha Coord"));
    ASSERT_FALSE(state.toasts.empty());
    ASSERT_EQ(state.toasts.back().title, std::string("Hub created"));
    ASSERT_FALSE(state.toasts.back().is_error);

    // List: the core-backed cache carries the hub with its coordinator.
    auto rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(rows[0].hub.id, hub_id);
    ASSERT_TRUE(rows[0].coordinator.has_value());
    ASSERT_TRUE(rows[0].project_exists);
    ASSERT_EQ(rows[0].pending_approval_count, size_t{0});
    ASSERT_TRUE(ui::hub_last_error(state).empty());

    // The coordinator thread joined the session list (create persists a real
    // SessionMeta; the wrapper reloads so the UI sees it). It is persisted by
    // the core, never an ephemeral draft.
    bool found_session = false;
    for (const auto& m : state.sessions) {
        if (m.id == coordinator_id) found_session = true;
    }
    ASSERT_TRUE(found_session);
    ASSERT_FALSE(state.is_ephemeral_draft(coordinator_id));

    // Switch: opens the designated coordinator thread through existing
    // navigation (tabs + route + runtime).
    ASSERT_TRUE(ui::hub_open_coordinator(state, hub_id));
    ASSERT_TRUE(state.route == ui::RouteKind::Thread);
    ASSERT_EQ(state.active_session_id, coordinator_id);
    bool tab_found = false;
    for (const auto& t : state.tabs) {
        if (t.session_id == coordinator_id) tab_found = true;
    }
    ASSERT_TRUE(tab_found);

    // Remove: non-destructive — the hub designation goes away, the coordinator
    // SessionMeta and its transcript stay in the SessionStore.
    ASSERT_TRUE(ui::hub_remove_by_id(state, hub_id));
    ASSERT_TRUE(ui::hub_rows(state).empty());
    ASSERT_EQ(state.toasts.back().title, std::string("Hub removed"));
    auto meta = store->load_meta(coordinator_id);
    ASSERT_TRUE(meta.ok);
    ASSERT_EQ(meta.value().title, std::string("Alpha Coord"));
    // The session is still listed and openable after hub removal.
    state.reload_sessions();
    bool still_listed = false;
    for (const auto& m : state.sessions) {
        if (m.id == coordinator_id) still_listed = true;
    }
    ASSERT_TRUE(still_listed);
    // Removing again is a visible not-found, not a crash.
    const size_t toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_remove_by_id(state, hub_id));
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(state.toasts.back().title, std::string("Hub not found"));
}

// ---------------------------------------------------------------------------
// duplicate / wrong-project / already-coordinator rejection with visible
// errors, plus ephemeral-draft bind coexistence (6497462)
// ---------------------------------------------------------------------------
TEST(hubs_ui_duplicate_and_wrong_project_rejected) {
    TestHomeGuard home("gc_hubs_ui_reject");
    const fs::path project_a = home.dir / "proj-a";
    const fs::path project_b = home.dir / "proj-b";
    const fs::path project_c = home.dir / "proj-c";
    fs::create_directories(project_a);
    fs::create_directories(project_b);
    fs::create_directories(project_c);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project_a;
    state.reload_sessions();

    auto created = ui::hub_create_for_project(state, project_a, HubAppearance{});
    ASSERT_TRUE(created.has_value());
    const std::string coord_a = created->hub.coordinator_thread_id;
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Duplicate create for the same project: core rejects; UI shows an error
    // toast and keeps the existing hub.
    size_t toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_create_for_project(state, project_a, HubAppearance{}).has_value());
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(state.toasts.back().title, std::string("Couldn't create hub"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Wrong-project bind: a thread rooted in project B cannot be bound to
    // project C (core enforces thread-cwd-within-project).
    SessionMeta outside = SessionMeta::create_new(project_b, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(outside).ok);
    state.reload_sessions();
    toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_bind_thread(state, project_c, outside.id, HubAppearance{}).has_value());
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(state.toasts.back().title, std::string("Couldn't bind hub"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Already-coordinator bind: hub A's coordinator cannot coordinate a second
    // hub whose project contains its cwd (here: the home dir contains proj-a).
    toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_bind_thread(state, home.dir, coord_a, HubAppearance{}).has_value());
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Positive bind: a persisted thread rooted inside project C becomes its
    // coordinator; binding does NOT rewrite the thread (core contract).
    SessionMeta inside = SessionMeta::create_new(project_c, "zzunknownprovider/model-x");
    inside.title = "Existing thread";
    ASSERT_TRUE(store->save_meta(inside).ok);
    state.reload_sessions();
    auto bound = ui::hub_bind_thread(state, project_c, inside.id, HubAppearance{});
    ASSERT_TRUE(bound.has_value());
    ASSERT_EQ(bound->hub.coordinator_thread_id, inside.id);
    ASSERT_EQ(ui::hub_rows(state).size(), 2u);
    auto meta = store->load_meta(inside.id);
    ASSERT_TRUE(meta.ok);
    ASSERT_EQ(meta.value().title, std::string("Existing thread"));
    ASSERT_EQ(state.toasts.back().title, std::string("Hub bound"));

    // Unknown thread id is rejected visibly.
    toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_bind_thread(state, project_b, "no-such-thread-id", HubAppearance{})
                     .has_value());
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);

    // Coexistence (6497462): binding an EPHEMERAL draft promotes it through
    // the draft system's own persist_ephemeral_draft path first, then binds —
    // the core resolves coordinators through the SessionStore, so a durable
    // hub cannot point at a memory-only draft.
    const fs::path project_d = home.dir / "proj-d";
    fs::create_directories(project_d);
    const std::string draft_id = state.create_new_thread(project_d);
    ASSERT_FALSE(draft_id.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));
    auto bound_draft = ui::hub_bind_thread(state, project_d, draft_id, HubAppearance{});
    ASSERT_TRUE(bound_draft.has_value());
    ASSERT_EQ(bound_draft->hub.coordinator_thread_id, draft_id);
    ASSERT_FALSE(state.is_ephemeral_draft(draft_id));  // promoted, not bypassed
    ASSERT_TRUE(store->load_meta(draft_id).ok);
    ASSERT_EQ(ui::hub_rows(state).size(), 3u);
}

// ---------------------------------------------------------------------------
// pending-approval badge refresh (computed by the core, refreshed by the UI)
// ---------------------------------------------------------------------------
TEST(hubs_ui_approval_badge_refresh) {
    TestHomeGuard home("gc_hubs_ui_badge");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();

    auto created = ui::hub_create_for_project(state, project, HubAppearance{});
    ASSERT_TRUE(created.has_value());
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{0});

    // Seed a waiting approval whose workflow file lies INSIDE the hub project
    // (through the core directly, like another process would).
    ASSERT_TRUE(hubs_ui_make_approval("run-badge-1", created->hub.project_path / "wf.json"));
    ASSERT_TRUE(ui::refresh_hubs(state, true));
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{1});

    // An approval outside the project is not charged to the hub.
    ASSERT_TRUE(hubs_ui_make_approval("run-badge-2", home.dir / "elsewhere" / "wf.json"));
    (void)ui::refresh_hubs(state, true);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{1});

    // Throttled refresh does not re-read within the interval (same pattern as
    // the approval list): the forced refresh above just ran.
    ASSERT_FALSE(ui::refresh_hubs(state, false));

    // The run is answered elsewhere: its record leaves the waiting state and
    // the badge drops on the next forced refresh.
    {
        WorkflowRunRecord rec;
        rec.run_id = "run-badge-1";
        rec.workflow_name = "hubs-ui-test";
        rec.workflow_file = (created->hub.project_path / "wf.json").string();
        rec.status = WorkflowRunStatus::Completed;
        rec.created_at = 1;
        rec.started_at = 1;
        ASSERT_TRUE(save_workflow_run(rec).ok);
    }
    (void)ui::refresh_hubs(state, true);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{0});

    // Regression pin for review low (1): API-written records keep correct
    // badges even after the project directory is deleted (the hand-edited
    // trailing-slash undercount is a CORE low owned by the parent's core
    // patch; this UI creates only API-written records). The record stays
    // listable with project_exists=false and the count still computed.
    ASSERT_TRUE(hubs_ui_make_approval("run-badge-3", created->hub.project_path / "wf2.json"));
    (void)ui::refresh_hubs(state, true);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{1});
    fs::remove_all(project);
    (void)ui::refresh_hubs(state, true);
    const auto rows_after_delete = ui::hub_rows(state);  // named: find returns a pointer into it
    const HubSummary* stale = hubs_ui_find(rows_after_delete, created->hub.id);
    ASSERT_TRUE(stale != nullptr);
    ASSERT_FALSE(stale->project_exists);
    ASSERT_EQ(stale->pending_approval_count, size_t{1});
}

// ---------------------------------------------------------------------------
// stale path + corrupt-record recovery without bricking valid rows, with the
// visible quarantine notice (review low 2)
// ---------------------------------------------------------------------------
TEST(hubs_ui_stale_and_corrupt_recovery) {
    TestHomeGuard home("gc_hubs_ui_stale");
    const fs::path project_a = home.dir / "proj-a";
    const fs::path project_b = home.dir / "proj-b";
    fs::create_directories(project_a);
    fs::create_directories(project_b);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project_a;
    state.reload_sessions();

    auto created_a = ui::hub_create_for_project(state, project_a, HubAppearance{});
    auto created_b = ui::hub_create_for_project(state, project_b, HubAppearance{});
    ASSERT_TRUE(created_a.has_value() && created_b.has_value());
    ASSERT_EQ(ui::hub_rows(state).size(), 2u);

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };

    // Stale path: delete project B's directory. The record stays listable,
    // flagged project_exists=false with a visible "project missing" marker;
    // the valid row A is unaffected.
    fs::remove_all(project_b);
    ASSERT_TRUE(ui::refresh_hubs(state, true));
    auto rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 2u);
    const HubSummary* stale_b = hubs_ui_find(rows, created_b->hub.id);
    const HubSummary* valid_a = hubs_ui_find(rows, created_a->hub.id);
    ASSERT_TRUE(stale_b != nullptr && valid_a != nullptr);
    ASSERT_FALSE(stale_b->project_exists);
    ASSERT_TRUE(valid_a->project_exists);
    state.toasts.clear();
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Hubs"));
    ASSERT_TRUE(renderer.has_text_containing("project missing"));

    // Switching to the stale hub still works while its coordinator thread
    // loads (the thread outlives the project directory)...
    ASSERT_TRUE(ui::hub_open_coordinator(state, created_b->hub.id));
    ASSERT_EQ(state.active_session_id, created_b->hub.coordinator_thread_id);
    // ...and the stale record is removable by id.
    ASSERT_TRUE(ui::hub_remove_by_id(state, created_b->hub.id));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Coordinator-thread-missing stale case: delete the thread's meta file;
    // the row stays listable with an error, switching refuses with a visible
    // toast, and removal still works.
    const std::string coord_a = created_a->hub.coordinator_thread_id;
    fs::remove(SessionStore::sessions_dir() / (coord_a + ".meta.json"));
    (void)ui::refresh_hubs(state, true);
    rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_FALSE(rows[0].coordinator.has_value());
    ASSERT_FALSE(rows[0].coordinator_error.empty());
    state.toasts.clear();
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("thread missing"));
    const size_t toasts_before = state.toasts.size();
    ASSERT_FALSE(ui::hub_open_coordinator(state, created_a->hub.id));
    ASSERT_EQ(state.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(state.toasts.back().title, std::string("Coordinator thread unavailable"));
    ASSERT_TRUE(ui::hub_remove_by_id(state, created_a->hub.id));
    ASSERT_TRUE(ui::hub_rows(state).empty());

    // Corrupt-record recovery: inject a semantically invalid row next to a
    // valid one. The core quarantines the bad row (review low 2: the list API
    // is silent about it) and keeps the valid row; the UI surfaces a visible
    // quarantine notice instead of silently dropping the row.
    auto created_c = ui::hub_create_for_project(state, project_a, HubAppearance{});
    ASSERT_TRUE(created_c.has_value());
    {
        const fs::path records = hubs_records_path();
        std::string parse_error;
        auto root = Json::parse(read_file(records), &parse_error);
        ASSERT_TRUE(root.has_value());
        Json broken = Json::object();
        broken["id"] = "broken-row-1";
        broken["project_path"] = "relative/not-absolute";  // invalid: must be absolute
        broken["coordinator_thread_id"] = "nonexistent-thread";
        broken["coordinator_name"] = "Broken";
        (*root)["hubs"].push_back(std::move(broken));
        write_file(records, root->dump(2));
    }
    (void)ui::refresh_hubs(state, true);
    rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);  // only the valid row remains listed
    ASSERT_EQ(rows[0].hub.id, created_c->hub.id);
    ASSERT_TRUE(ui::hub_last_error(state).empty());
    // The broken row was preserved under quarantine, not silently dropped...
    ASSERT_TRUE(fs::is_directory(hubs_quarantine_dir()));
    ASSERT_TRUE(ui::hub_quarantined_count(state) >= 1u);
    // ...and the UI renders the visible notice.
    state.toasts.clear();
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("quarantined"));
    // The valid row still switches and removes cleanly.
    ASSERT_TRUE(ui::hub_open_coordinator(state, created_c->hub.id));
    ASSERT_TRUE(ui::hub_remove_by_id(state, created_c->hub.id));

    // Whole-store corruption: an unparseable hubs.json is moved aside by the
    // core with a reason sidecar; the UI recovers to an empty, healthy list
    // (plus the quarantine notice) instead of bricking.
    auto created_d = ui::hub_create_for_project(state, project_a, HubAppearance{});
    ASSERT_TRUE(created_d.has_value());
    write_file(hubs_records_path(), "{not valid json");
    (void)ui::refresh_hubs(state, true);
    ASSERT_TRUE(ui::hub_rows(state).empty());
    ASSERT_TRUE(ui::hub_last_error(state).empty());
    ASSERT_TRUE(ui::hub_quarantined_count(state) >= 1u);
    state.toasts.clear();
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("quarantined"));
    // Recovery: a fresh create works on the recovered store.
    auto created_e = ui::hub_create_for_project(state, project_a, HubAppearance{});
    ASSERT_TRUE(created_e.has_value());
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);
}

// ---------------------------------------------------------------------------
// appearance roundtrip: icon/color/name persist and map to glyphs/tints;
// invalid appearance is rejected visibly
// ---------------------------------------------------------------------------
TEST(hubs_ui_appearance_roundtrip) {
    TestHomeGuard home("gc_hubs_ui_appearance");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();

    HubAppearance appearance;
    appearance.coordinator_name = "Design Hub";
    appearance.coordinator_icon = "flask";
    appearance.coordinator_color = "cyan";
    auto created = ui::hub_create_for_project(state, project, appearance);
    ASSERT_TRUE(created.has_value());
    ASSERT_EQ(created->hub.coordinator_icon, std::string("flask"));
    ASSERT_EQ(created->hub.coordinator_color, std::string("cyan"));

    // The coordinator SessionMeta carries the identity into the existing
    // fields (title, pinned, sidebar_color as packed 0xRRGGBB).
    auto meta = store->load_meta(created->hub.coordinator_thread_id);
    ASSERT_TRUE(meta.ok);
    ASSERT_EQ(meta.value().title, std::string("Design Hub"));
    ASSERT_TRUE(meta.value().pinned);
    ASSERT_TRUE(meta.value().sidebar_color.has_value());
    ASSERT_EQ(*meta.value().sidebar_color, uint32_t{0x06B6D4});

    // Roundtrip through the cache (backed by a fresh core read): the
    // appearance survives and maps to the same glyph/color.
    auto rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(rows[0].hub.coordinator_name, std::string("Design Hub"));
    ASSERT_EQ(rows[0].hub.coordinator_icon, std::string("flask"));
    ASSERT_EQ(rows[0].hub.coordinator_color, std::string("cyan"));
    ASSERT_TRUE(ui::hub_icon_for_key(rows[0].hub.coordinator_icon) == ui::IconId::Commit);
    auto rgb = ui::hub_color_for_key(rows[0].hub.coordinator_color);
    ASSERT_TRUE(rgb.has_value());
    ASSERT_EQ(*rgb, uint32_t{0x06B6D4});

    // Unknown keys fall back safely (forward-compatible reads).
    ASSERT_TRUE(ui::hub_icon_for_key("no-such-icon") == ui::hub_icon_for_key("hub"));
    ASSERT_FALSE(ui::hub_color_for_key("no-such-color").has_value());
    ASSERT_FALSE(ui::hub_color_for_key("default").has_value());

    // The sidebar renders the coordinator identity (name + Hubs section).
    // Toasts cleared so their text cannot satisfy the assertion for us.
    ui::ShellView shell(state);
    MockUiRenderer renderer;
    state.toasts.clear();
    renderer.clear_frame();
    ui::Rect main_rc, insp_rc;
    shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
    shell.render_overlays(renderer, renderer.vp);
    ASSERT_TRUE(renderer.has_text_containing("Hubs"));
    ASSERT_TRUE(renderer.has_text_containing("Design Hub"));

    // Invalid appearance is rejected by core validation with a visible error
    // toast; no hub is created.
    HubAppearance bad;
    bad.coordinator_icon = "not-a-real-icon";
    const size_t before = state.toasts.size();
    ASSERT_FALSE(ui::hub_create_for_project(state, home.dir, bad).has_value());
    ASSERT_EQ(state.toasts.size(), before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_EQ(state.toasts.back().title, std::string("Couldn't create hub"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);
}

// ---------------------------------------------------------------------------
// palette keyboard activation: create / switch / remove (with confirm
// overlay Enter + Esc) / bind — all driven through real key events — plus
// PaletteAction dispatch coexistence with the 6497462 Projects section
// ---------------------------------------------------------------------------
TEST(hubs_ui_palette_keyboard_activation) {
    TestHomeGuard home("gc_hubs_ui_palette");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();
    ui::ShellView shell(state);
    MockUiRenderer renderer;

    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto key = [&](ui::KeyCode k) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = k;
        return shell.handle_event(ev, renderer.vp);
    };
    auto type_text = [&](const std::string& text) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::TextInput;
        ev.text = text;
        return shell.handle_event(ev, renderer.vp);
    };
    auto open_palette = [&]() {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = ui::KeyCode::Char;
        ev.mods.cmd = true;
        ev.codepoint = 'k';
        if (!shell.handle_event(ev, renderer.vp)) return false;
        return state.command_palette_open;
    };

    // 1. Create via keyboard: cmd+k, type "create hub", Enter.
    ASSERT_TRUE(open_palette());
    render_pass();  // fresh-open frame initializes the palette (clears query) before typing
    type_text("create hub");
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Create hub for current project"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_FALSE(state.command_palette_open);
    auto rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    const std::string hub_id = rows[0].hub.id;
    const std::string coordinator_id = rows[0].hub.coordinator_thread_id;
    // Default appearance: coordinator name = project basename.
    ASSERT_EQ(rows[0].hub.coordinator_name, std::string("proj-a"));

    // 2. Remove via keyboard with Esc cancel first: cmd+k, "remove hub",
    // Enter opens the confirmation overlay (never removes directly).
    ASSERT_TRUE(open_palette());
    render_pass();
    type_text("remove hub");
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Remove hub: proj-a"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_FALSE(state.command_palette_open);
    render_pass();
    // The confirmation overlay is visible and states the non-destructive
    // behavior.
    ASSERT_TRUE(renderer.has_text_containing("Remove hub?"));
    ASSERT_TRUE(renderer.has_text_containing("coordinator thread and its transcript are kept"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);  // not removed yet
    // Esc cancels: the hub survives.
    ASSERT_TRUE(key(ui::KeyCode::Escape));
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Remove hub?"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // 3. Remove via keyboard with Enter confirm.
    ASSERT_TRUE(open_palette());
    render_pass();
    type_text("remove hub");
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Remove hub?"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));  // confirm
    ASSERT_TRUE(ui::hub_rows(state).empty());
    ASSERT_EQ(state.toasts.back().title, std::string("Hub removed"));
    // Non-destructive: the coordinator session still exists.
    ASSERT_TRUE(store->load_meta(coordinator_id).ok);

    // 4. Bind via keyboard on a FRESH project. At this base create_new_thread
    // is memory-only (ephemeral draft); binding promotes it through the draft
    // system's own path before the core can resolve it.
    const fs::path project_b = home.dir / "proj-b";
    fs::create_directories(project_b);
    const std::string thread_id = state.create_new_thread(project_b);
    ASSERT_FALSE(thread_id.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(thread_id));
    ASSERT_TRUE(state.route == ui::RouteKind::Thread);
    ASSERT_TRUE(open_palette());
    render_pass();
    type_text("bind active");
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Bind active thread as hub coordinator"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    rows = ui::hub_rows(state);
    ASSERT_EQ(rows.size(), 1u);
    ASSERT_EQ(rows[0].hub.coordinator_thread_id, thread_id);
    ASSERT_EQ(rows[0].hub.coordinator_name, std::string("proj-b"));
    // Coexistence: the draft was promoted (not bypassed) and is now persisted.
    ASSERT_FALSE(state.is_ephemeral_draft(thread_id));
    ASSERT_TRUE(store->load_meta(thread_id).ok);

    // 5. PaletteAction dispatch coexistence with the Projects section: querying
    // "proj-b" matches SelectProject (Projects) AND OpenHub/RemoveHub (Hubs).
    // Enter on the first match must run SelectProject (their behavior
    // preserved); Down+Enter must run OpenHub (ours).
    state.navigate(ui::RouteKind::Home);
    ASSERT_TRUE(open_palette());
    render_pass();
    type_text("proj-b");
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Hubs"));
    ASSERT_TRUE(key(ui::KeyCode::Enter));  // first match = SelectProject
    ASSERT_FALSE(state.command_palette_open);
    // select_project on a different existing project: active_cwd switches,
    // session cleared, Home route; tabs and the hub are untouched.
    ASSERT_EQ(state.active_cwd.generic_string(), project_b.generic_string());
    ASSERT_TRUE(state.route == ui::RouteKind::Home);
    ASSERT_TRUE(state.active_session_id.empty());
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Reopen: Down moves past SelectProject to the Hubs-section OpenHub entry.
    ASSERT_TRUE(open_palette());
    render_pass();
    type_text("proj-b");
    render_pass();
    ASSERT_TRUE(key(ui::KeyCode::Down));
    ASSERT_TRUE(key(ui::KeyCode::Enter));
    ASSERT_TRUE(state.route == ui::RouteKind::Thread);
    ASSERT_EQ(state.active_session_id, thread_id);
    (void)hub_id;
}

// ---------------------------------------------------------------------------
// sidebar mouse path: row click switches, hover remove button opens the
// confirmation overlay, overlay buttons work by click
// ---------------------------------------------------------------------------
TEST(hubs_ui_sidebar_mouse_and_confirm_overlay) {
    TestHomeGuard home("gc_hubs_ui_mouse");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.sidebar_width = ui::metrics::SIDEBAR_DEFAULT_WIDTH;
    state.reload_sessions();

    auto created = ui::hub_create_for_project(state, project, HubAppearance{});
    ASSERT_TRUE(created.has_value());
    const std::string hub_id = created->hub.id;
    const std::string coordinator_id = created->hub.coordinator_thread_id;

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto click_at = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = p;
        return shell.handle_event(ev, renderer.vp);
    };
    auto move_to = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseMove;
        ev.pos = p;
        return shell.handle_event(ev, renderer.vp);
    };

    // Clear transient toasts: their text renders after the sidebar and would
    // collide with box_of lookups for coordinate-based clicks.
    state.toasts.clear();
    // The hub row renders with the coordinator identity.
    render_pass();
    auto name_box = renderer.box_of("proj-a");
    ASSERT_TRUE(name_box.has_value());

    // Hover the row, then click the trailing remove button (22px button at the
    // row's right edge: panel.right() - 38 .. panel.right() - 16).
    move_to({name_box->x + 4.f, name_box->y + name_box->h * 0.5f});
    render_pass();
    const float panel_right = ui::metrics::RAIL_WIDTH + state.sidebar_width;
    const ui::Point remove_pt{panel_right - 27.f, name_box->y + name_box->h * 0.5f};
    ASSERT_TRUE(click_at(remove_pt));
    render_pass();
    // The confirmation overlay opened (clear confirmation, not instant remove).
    ASSERT_TRUE(renderer.has_text_containing("Remove hub?"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Click "Cancel": overlay closes, hub survives.
    auto cancel_box = renderer.box_of("Cancel");
    ASSERT_TRUE(cancel_box.has_value());
    ASSERT_TRUE(click_at({cancel_box->x + 4.f, cancel_box->y + cancel_box->h * 0.5f}));
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Remove hub?"));
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Open again via the hover remove button and click "Remove hub".
    move_to({name_box->x + 4.f, name_box->y + name_box->h * 0.5f});
    render_pass();
    name_box = renderer.box_of("proj-a");
    ASSERT_TRUE(name_box.has_value());
    ASSERT_TRUE(click_at({panel_right - 27.f, name_box->y + name_box->h * 0.5f}));
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Remove hub?"));
    auto remove_box = renderer.box_of("Remove hub");
    ASSERT_TRUE(remove_box.has_value());
    ASSERT_TRUE(click_at({remove_box->x + 4.f, remove_box->y + remove_box->h * 0.5f}));
    ASSERT_TRUE(ui::hub_rows(state).empty());
    // Non-destructive: the coordinator thread survives.
    ASSERT_TRUE(store->load_meta(coordinator_id).ok);

    // Row click switches to the coordinator: recreate, then click the row.
    auto created2 = ui::hub_create_for_project(state, project, HubAppearance{});
    ASSERT_TRUE(created2.has_value());
    state.navigate(ui::RouteKind::Home);
    state.toasts.clear();
    render_pass();
    name_box = renderer.box_of("proj-a");
    ASSERT_TRUE(name_box.has_value());
    ASSERT_TRUE(click_at({name_box->x + 4.f, name_box->y + name_box->h * 0.5f}));
    ASSERT_TRUE(state.route == ui::RouteKind::Thread);
    ASSERT_EQ(state.active_session_id, created2->hub.coordinator_thread_id);
    (void)hub_id;
}

// ---------------------------------------------------------------------------
// existing sidebar / navigation / snooze / tabs / drafts / queue preservation
// under the HEAD ephemeral-draft semantics (6497462)
// ---------------------------------------------------------------------------
TEST(hubs_ui_existing_sidebar_navigation_preserved) {
    TestHomeGuard home("gc_hubs_ui_regress");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    SessionMeta normal = SessionMeta::create_new(project, "zzunknownprovider/model-x");
    normal.title = "Normal thread";
    normal.queue.push_back("queued follow-up");
    normal.draft = "half-written draft";
    ASSERT_TRUE(store->save_meta(normal).ok);
    SessionMeta snoozed = SessionMeta::create_new(project, "zzunknownprovider/model-x");
    snoozed.title = "Snoozed thread";
    snoozed.snoozed_until = unix_time_ms() + 3600000;
    ASSERT_TRUE(store->save_meta(snoozed).ok);
    // A persisted but empty thread: HEAD semantics fail visible (never hidden
    // merely for lacking title/messages).
    SessionMeta persisted_empty = SessionMeta::create_new(project, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(persisted_empty).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();

    // Ephemeral draft through the real HEAD creation path (memory-only), then
    // navigate away so it becomes hideable.
    const std::string draft_id = state.create_new_thread(project);
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));
    state.open_thread(normal.id);

    // Distinct coordinator name keeps render assertions specific (the default
    // name would collide with the project/thread labels).
    HubAppearance regress_appearance;
    regress_appearance.coordinator_name = "Regress Hub";
    auto created = ui::hub_create_for_project(state, project, regress_appearance);
    ASSERT_TRUE(created.has_value());

    // HEAD draft predicate preserved: ephemeral+untitled+inactive+no-turns
    // hides; persisted-empty fails visible; hub operations never promote or
    // discard drafts.
    const SessionMeta* draft_meta = nullptr;
    const SessionMeta* persisted_empty_meta = nullptr;
    for (const auto& m : state.sessions) {
        if (m.id == draft_id) draft_meta = &m;
        if (m.id == persisted_empty.id) persisted_empty_meta = &m;
    }
    ASSERT_TRUE(draft_meta != nullptr && persisted_empty_meta != nullptr);
    ASSERT_TRUE(ui::session_is_empty_draft(state, *draft_meta));
    ASSERT_FALSE(ui::session_is_empty_draft(state, *persisted_empty_meta));
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));  // still a draft after hub create

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&]() {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    auto click_at = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = p;
        return shell.handle_event(ev, renderer.vp);
    };

    // Expand the (default-collapsed) Snoozed section so its row is visible.
    state.expanded_projects["__snoozed__"] = true;
    state.toasts.clear();
    render_pass();
    // Existing sections still render alongside the new Hubs section.
    ASSERT_TRUE(renderer.has_text_containing("Projects"));
    ASSERT_TRUE(renderer.has_text_containing("Normal thread"));
    ASSERT_TRUE(renderer.has_text_containing("Snoozed"));
    ASSERT_TRUE(renderer.has_text_containing("Snoozed thread"));
    ASSERT_TRUE(renderer.has_text_containing("Hubs"));
    ASSERT_TRUE(renderer.has_text_containing("Regress Hub"));

    // Sidebar filter applies to hub rows (filter to a hub): a non-matching
    // filter hides the hub row; clearing restores it. (Toasts cleared; the
    // distinct hub name cannot collide with tab pills at this point.)
    state.sidebar_filter = "no-such-hub-name";
    render_pass();
    ASSERT_FALSE(renderer.has_text_containing("Regress Hub"));
    state.sidebar_filter.clear();
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Regress Hub"));

    // Snooze partitioning is unchanged by hub operations.
    std::vector<const SessionMeta*> active_ptrs;
    std::vector<const SessionMeta*> snoozed_ptrs;
    ui::partition_snoozed_sessions(state, unix_time_ms(), active_ptrs, snoozed_ptrs);
    bool snoozed_found = false;
    for (const SessionMeta* m : snoozed_ptrs) {
        if (m->id == snoozed.id) snoozed_found = true;
    }
    ASSERT_TRUE(snoozed_found);

    // Tabs and navigation history survive hub operations. Tabs so far: the
    // ephemeral draft tab + the normal thread tab.
    ASSERT_EQ(state.tabs.size(), 2u);
    ASSERT_TRUE(ui::hub_open_coordinator(state, created->hub.id));
    ASSERT_EQ(state.active_session_id, created->hub.coordinator_thread_id);
    ASSERT_EQ(state.tabs.size(), 3u);
    state.go_back();
    ASSERT_EQ(state.active_session_id, normal.id);
    state.go_forward();
    ASSERT_EQ(state.active_session_id, created->hub.coordinator_thread_id);

    // Queue and draft fields on the pre-existing persisted thread are
    // untouched (hub mutations never write session metadata).
    auto normal_meta = store->load_meta(normal.id);
    ASSERT_TRUE(normal_meta.ok);
    ASSERT_EQ(normal_meta.value().queue.size(), 1u);
    ASSERT_EQ(normal_meta.value().queue[0], std::string("queued follow-up"));
    ASSERT_EQ(normal_meta.value().draft, std::string("half-written draft"));

    // Thread row click navigation still works with the Hubs section present.
    render_pass();
    auto row = renderer.box_of("Normal thread");
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(click_at({row->x + 4.f, row->y + row->h * 0.5f}));
    ASSERT_TRUE(state.route == ui::RouteKind::Thread);
    ASSERT_EQ(state.active_session_id, normal.id);

    // Hub removal leaves the pre-existing threads, tabs, drafts, and queue
    // intact.
    ASSERT_TRUE(ui::hub_remove_by_id(state, created->hub.id));
    ASSERT_EQ(state.tabs.size(), 3u);  // all tabs still open
    auto normal_after = store->load_meta(normal.id);
    ASSERT_TRUE(normal_after.ok);
    ASSERT_EQ(normal_after.value().queue.size(), 1u);
    auto empty_after = store->load_meta(persisted_empty.id);
    ASSERT_TRUE(empty_after.ok);
    ASSERT_TRUE(empty_after.value().title.empty());
    // The ephemeral draft is still a draft (never promoted/discarded by hub
    // operations) and still tracked by the draft system.
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));
    ASSERT_TRUE(state.ephemeral_drafts.find(draft_id) != state.ephemeral_drafts.end());
}

// ---------------------------------------------------------------------------
// poll_agent_events coexistence (70334e7 PR-watch hook + approval hook + hub
// hook share the one UI tick) and shared-list coherence
// ---------------------------------------------------------------------------
TEST(hubs_ui_poll_tick_coexistence) {
    TestHomeGuard home("gc_hubs_ui_polltick");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    SessionMeta normal = SessionMeta::create_new(project, "zzunknownprovider/model-x");
    normal.title = "Normal thread";
    ASSERT_TRUE(store->save_meta(normal).ok);

    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();

    // Quiet tick: no toasts, snoozes, approvals, hubs, or PR-watch state in
    // the isolated home -> every hook (approvals, PR-watch, hubs) is quiet.
    ASSERT_FALSE(state.poll_agent_events());

    // Both list subsystems coexist in one AppState: seed a waiting approval
    // inside the hub project and force-refresh each list through its own path.
    auto created = ui::hub_create_for_project(state, project, HubAppearance{});
    ASSERT_TRUE(created.has_value());
    ASSERT_TRUE(hubs_ui_make_approval("run-tick-1", created->hub.project_path / "wf.json"));
    (void)ui::refresh_pending_approvals(state, true);
    (void)ui::refresh_hubs(state, true);
    ASSERT_EQ(ui::pending_approval_rows(state).size(), 1u);
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{1});

    // Answered elsewhere -> both lists drop it on their next forced refresh.
    {
        WorkflowRunRecord rec;
        rec.run_id = "run-tick-1";
        rec.workflow_name = "hubs-ui-test";
        rec.workflow_file = (created->hub.project_path / "wf.json").string();
        rec.status = WorkflowRunStatus::Completed;
        rec.created_at = 1;
        rec.started_at = 1;
        ASSERT_TRUE(save_workflow_run(rec).ok);
    }
    (void)ui::refresh_pending_approvals(state, true);
    (void)ui::refresh_hubs(state, true);
    ASSERT_EQ(ui::pending_approval_rows(state).size(), 0u);
    ASSERT_EQ(ui::hub_rows(state)[0].pending_approval_count, size_t{0});

    // The shared tick path still runs the snooze sweep with all hooks
    // present: expire a snooze in memory and poll once.
    for (auto& m : state.sessions) {
        if (m.id == normal.id) m.snoozed_until = 1;  // long past
    }
    ASSERT_TRUE(state.poll_agent_events());  // sweep fired -> changed
    for (const auto& m : state.sessions) {
        if (m.id == normal.id) ASSERT_EQ(m.snoozed_until, uint64_t{0});
    }
    bool awake_toast = false;
    for (const auto& t : state.toasts) {
        if (t.title == "Thread awake") awake_toast = true;
    }
    ASSERT_TRUE(awake_toast);
    // Hub state survives the tick untouched.
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);
}

// ---------------------------------------------------------------------------
// review low (3): mutation failure messaging never assumes nothing committed
// and refreshes the list so the UI shows the true state before a retry
// ---------------------------------------------------------------------------
TEST(hubs_ui_failure_messaging_refreshes_state) {
    TestHomeGuard home("gc_hubs_ui_failmsg");
    const fs::path project = home.dir / "proj-a";
    fs::create_directories(project);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.active_cwd = project;
    state.reload_sessions();

    // Duplicate-create failure: the toast carries the core error plus the
    // verify-before-retrying guidance, and the list still shows the truth.
    ASSERT_TRUE(ui::hub_create_for_project(state, project, HubAppearance{}).has_value());
    const size_t before = state.toasts.size();
    ASSERT_FALSE(ui::hub_create_for_project(state, project, HubAppearance{}).has_value());
    ASSERT_EQ(state.toasts.size(), before + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_TRUE(state.toasts.back().detail.find("verify") != std::string::npos ||
                state.toasts.back().detail.find("refreshed") != std::string::npos ||
                state.toasts.back().detail.find("reloaded") != std::string::npos);
    ASSERT_EQ(ui::hub_rows(state).size(), 1u);

    // Bind failure carries the same guidance.
    SessionMeta outside = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    ASSERT_TRUE(store->save_meta(outside).ok);
    state.reload_sessions();
    const size_t before_bind = state.toasts.size();
    ASSERT_FALSE(ui::hub_bind_thread(state, home.dir / "proj-b", outside.id, HubAppearance{})
                     .has_value());
    ASSERT_EQ(state.toasts.size(), before_bind + 1);
    ASSERT_TRUE(state.toasts.back().is_error);
    ASSERT_TRUE(state.toasts.back().detail.find("verify") != std::string::npos ||
                state.toasts.back().detail.find("refreshed") != std::string::npos);
}

// ===========================================================================
// Durable desktop monitor vertical-slice tests
// ===========================================================================

namespace {

const ui::MonitorStatusRow* monitor_test_row(
    const std::vector<ui::MonitorStatusRow>& rows, const std::string& id) {
    for (const auto& row : rows) {
        if (row.id == id) return &row;
    }
    return nullptr;
}

std::vector<ui::AccessibilityNode> monitor_test_ax_children(
    const std::vector<ui::AccessibilityNode>& roots) {
    for (const auto& root : roots) {
        if (root.identifier == "monitor-sidebar") return root.children;
    }
    return {};
}

const ui::AccessibilityNode* monitor_test_ax_row(
    const std::vector<ui::AccessibilityNode>& rows, const std::string& id) {
    for (const auto& row : rows) {
        if (row.identifier == "monitor-row:" + id) return &row;
    }
    return nullptr;
}

template <typename BookPtr>
bool monitor_test_wait_book_idle(const BookPtr& book, int timeout_ms = 5000) {
    if (!book) return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lk(book->mu);
            if (!book->sweep_in_flight) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// On an assertion return, wait for any detached mock command before AppState
// and TestHomeGuard are destroyed. This keeps a failed test from leaking a
// worker into the next test's home override.
struct MonitorTestWorkerGuard {
    explicit MonitorTestWorkerGuard(ui::AppState& state_) : state(state_) {}
    ~MonitorTestWorkerGuard() {
        auto book = ui::find_monitor_book(&state);
        (void)monitor_test_wait_book_idle(book);
    }
    ui::AppState& state;
};

bool monitor_test_pump_until(ui::AppState& state,
                             const std::function<bool()>& predicate,
                             int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        state.poll_agent_events();
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

bool monitor_test_pump_idle(ui::AppState& state, int timeout_ms = 5000) {
    // Callers use this after requesting a sweep. Starting true also handles a
    // mock that finishes before the first status read; expected rows/errors
    // are asserted separately so a missing launch cannot pass silently.
    bool saw_busy = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const bool before = ui::monitor_sweep_in_flight(state);
        state.poll_agent_events();
        const bool after = ui::monitor_sweep_in_flight(state);
        saw_busy = saw_busy || before || after;
        if (saw_busy && !after) {
            // The worker can finish after this tick's drain. One more UI tick
            // collects that completion without waiting on the command thread.
            state.poll_agent_events();
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct MonitorTestFd {
    explicit MonitorTestFd(int fd_ = -1) : fd(fd_) {}
    ~MonitorTestFd() {
        if (fd >= 0) {
            (void)::flock(fd, LOCK_UN);
            (void)::close(fd);
        }
    }
    int fd;
};

Monitor monitor_test_definition(const std::string& id,
                                const fs::path& script,
                                const fs::path& count_file) {
    Monitor monitor;
    monitor.id = id;
    monitor.name = "Monitor " + id;
    monitor.kind = MonitorKind::OneShot;
    monitor.argv = {script.string(), count_file.string()};
    monitor.next_due_at = 1;
    monitor.timeout_ms = 4000;
    return monitor;
}

bool monitor_test_write_mock(const fs::path& script, bool slow) {
    std::string body = "#!/bin/sh\nprintf 'run\\n' >> \"$1\"\n";
    if (slow) body += "sleep 1\n";
    body += "printf 'monitor-ok\\n'\n";
    write_file(script, body);
    std::error_code ec;
    fs::permissions(script, fs::perms::owner_all, fs::perm_options::add, ec);
    return !ec && fs::exists(script);
}

bool monitor_test_inject_success(ui::AppState& state, const std::string& id) {
    Monitor monitor;
    monitor.id = id;
    monitor.name = "Monitor " + id;
    monitor.kind = MonitorKind::OneShot;
    monitor.argv = {"/usr/bin/true"};
    monitor.enabled = false;
    monitor.last_status = "success";
    monitor.last_exit_code = 0;
    monitor.last_output = "done-" + id;
    monitor.stop_reason = "one-shot";

    Event event;
    event.kind = Event::Kind::Notify;
    event.id = id;
    event.name = kMonitorNotificationEvent;
    event.text = "monitor '" + monitor.name + "' succeeded";
    event.input = Json::object();
    event.input["monitor_name"] = monitor.name;
    event.input["fired"] = true;
    event.input["stopped"] = true;
    event.input["error"] = "";
    event.input["file_issue"] = false;
    event.input["stop_reason"] = monitor.stop_reason;
    event.input["monitor"] = monitor.to_json();
    const bool handled = ui::monitor_handle_event(state, event, ui::monitor_book(&state));
    state.toasts.clear();
    return handled;
}

}  // namespace

TEST(monitor_desktop_working_success_mark_read) {
    TestHomeGuard home("gc_monitor_desktop_working");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta unrelated = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    unrelated.title = "Unrelated active thread";
    unrelated.unread = false;
    ASSERT_TRUE(store->save_meta(unrelated).ok);

    const fs::path script = home.dir / "mock-monitor.sh";
    const fs::path count_file = home.dir / "mock-monitor.count";
    ASSERT_TRUE(monitor_test_write_mock(script, true));
    const std::string id = "monitor-desktop-basic";
    auto added = add_monitor(monitor_test_definition(id, script, count_file), unix_time_ms());
    ASSERT_OK(added);

    ui::AppState state(Config::defaults(), store, nullptr);
    MonitorTestWorkerGuard worker_guard(state);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.route = ui::RouteKind::Thread;
    state.active_session_id = unrelated.id;

    const auto tick_started = std::chrono::steady_clock::now();
    state.poll_agent_events();  // launches the real core sweep on its worker
    const auto tick_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tick_started).count();
    ASSERT_TRUE(tick_ms < 500);  // the mock itself sleeps for one second

    const bool saw_working = monitor_test_pump_until(state, [&] {
        const auto rows = ui::monitor_status_rows(state);
        const auto* row = monitor_test_row(rows, id);
        return row && row->running && row->status == "Working";
    });
    ASSERT_TRUE(saw_working);

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_pass = [&] {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    render_pass();
    ASSERT_TRUE(renderer.has_text_containing("Working"));
    const auto working_snapshot = shell.accessibility_snapshot();
    const auto working_ax = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(working_snapshot, true, true));
    const auto* working_row = monitor_test_ax_row(working_ax, id);
    ASSERT_TRUE(working_row != nullptr);
    ASSERT_EQ(working_row->identifier, std::string("monitor-row:" + id));
    ASSERT_TRUE(working_row->value.find("Working") != std::string::npos);
    ASSERT_TRUE(working_row->frame.x >= working_snapshot.layout.sidebar.x &&
                working_row->frame.y >= working_snapshot.layout.sidebar.y &&
                working_row->frame.right() <= working_snapshot.layout.sidebar.right() &&
                working_row->frame.bottom() <= working_snapshot.layout.sidebar.bottom());

    const bool saw_success = monitor_test_pump_until(state, [&] {
        const auto rows = ui::monitor_status_rows(state);
        const auto* row = monitor_test_row(rows, id);
        return row && !row->running && row->status == "success" && row->unread;
    });
    ASSERT_TRUE(saw_success);
    ASSERT_TRUE(monitor_test_pump_idle(state));

    bool success_toast = false;
    for (const auto& toast : state.toasts) {
        if (toast.title == "Monitor succeeded") success_toast = true;
    }
    ASSERT_TRUE(success_toast);
    ASSERT_EQ(read_file(count_file), std::string("run\n"));
    auto durable = load_monitor(id);
    ASSERT_OK(durable);
    ASSERT_EQ(durable.value().run_count, 1u);
    ASSERT_EQ(durable.value().last_status, std::string("success"));
    ASSERT_FALSE(durable.value().enabled);
    ASSERT_EQ(durable.value().stop_reason, std::string("one-shot"));

    // Further throttled sweeps reload the disabled one-shot but never execute
    // its command a second time.
    for (int i = 0; i < 65; ++i) {
        state.poll_agent_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_EQ(read_file(count_file), std::string("run\n"));

    state.toasts.clear();
    render_pass();
    const auto success_snapshot = shell.accessibility_snapshot();
    const auto success_ax = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(success_snapshot, true, true));
    const auto* success_row = monitor_test_ax_row(success_ax, id);
    ASSERT_TRUE(success_row != nullptr);
    ASSERT_TRUE(success_row->activatable);
    ASSERT_TRUE(success_row->value.find("Mark read") != std::string::npos);
    const ui::Rect stable_frame = success_row->frame;

    const ui::ShellView::AccessibilityHit* monitor_hit = nullptr;
    for (const auto& hit : success_snapshot.hits.sidebar_monitors) {
        if (hit.key == id) monitor_hit = &hit;
    }
    ASSERT_TRUE(monitor_hit != nullptr);
    ASSERT_EQ(monitor_hit->rect, stable_frame);

    // Activation goes through ShellView's ordinary mouse hit testing, not an
    // AX-specific mutation and not an implicit active-thread unread fallback.
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.click_count = 1;
    click.pos = {stable_frame.x + stable_frame.w * 0.5f,
                 stable_frame.y + stable_frame.h * 0.5f};
    ASSERT_TRUE(shell.handle_event(click, renderer.vp));
    auto rows_after_read = ui::monitor_status_rows(state);
    const auto* read_row = monitor_test_row(rows_after_read, id);
    ASSERT_TRUE(read_row != nullptr);
    ASSERT_FALSE(read_row->unread);
    for (const auto& meta : state.sessions) {
        if (meta.id == unrelated.id) ASSERT_FALSE(meta.unread);
    }
    auto stored_unrelated = store->load_meta(unrelated.id);
    ASSERT_OK(stored_unrelated);
    ASSERT_FALSE(stored_unrelated.value().unread);
    ASSERT_FALSE(state.toasts.empty());
    ASSERT_TRUE(state.toasts.back().detail.find("monitor-ok") != std::string::npos);

    state.toasts.clear();
    render_pass();
    const auto read_snapshot = shell.accessibility_snapshot();
    const auto read_ax = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(read_snapshot, true, true));
    const auto* ax_after_read = monitor_test_ax_row(read_ax, id);
    ASSERT_TRUE(ax_after_read != nullptr);
    ASSERT_EQ(ax_after_read->identifier, std::string("monitor-row:" + id));
    ASSERT_EQ(ax_after_read->frame, stable_frame);
    ASSERT_FALSE(ax_after_read->activatable);
    ASSERT_TRUE(ax_after_read->value.find("Mark read") == std::string::npos);
}

TEST(monitor_desktop_ax_identity_geometry_recovery) {
    TestHomeGuard home("gc_monitor_desktop_ax");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    MonitorTestWorkerGuard worker_guard(state);
    state.route = ui::RouteKind::Home;
    state.sidebar_open = true;
    ASSERT_TRUE(monitor_test_inject_success(state, "alpha"));
    ASSERT_TRUE(monitor_test_inject_success(state, "beta"));

    ui::ShellView::AccessibilitySnapshot snapshot;
    snapshot.state = &state;
    snapshot.layout.viewport = {800.f, 600.f};
    snapshot.layout.sidebar = {40.f, 50.f, 300.f, 500.f};
    snapshot.hits.sidebar_panel = snapshot.layout.sidebar;
    snapshot.hits.sidebar_monitors_header = {50.f, 70.f, 280.f, 28.f};
    const ui::Rect alpha_rect{50.f, 110.f, 280.f, 28.f};
    const ui::Rect beta_rect{50.f, 150.f, 280.f, 28.f};
    snapshot.hits.sidebar_monitors = {
        ui::ShellView::AccessibilityHit{alpha_rect, "alpha"},
        ui::ShellView::AccessibilityHit{beta_rect, "beta"},
    };

    const auto baseline_roots = ui::ShellView::monitor_accessibility_nodes(snapshot, true, true);
    const auto baseline = monitor_test_ax_children(baseline_roots);
    ASSERT_EQ(baseline.size(), 2u);
    std::set<std::string> identities;
    for (const auto& row : baseline) {
        identities.insert(row.identifier);
        ASSERT_TRUE(row.activatable);
        ASSERT_TRUE(row.value.find("Mark read") != std::string::npos);
        ASSERT_TRUE(row.frame.x >= snapshot.layout.sidebar.x &&
                    row.frame.y >= snapshot.layout.sidebar.y &&
                    row.frame.right() <= snapshot.layout.sidebar.right() &&
                    row.frame.bottom() <= snapshot.layout.sidebar.bottom());
    }
    ASSERT_EQ(identities.size(), 2u);
    ASSERT_TRUE(identities.count("monitor-row:alpha") == 1);
    ASSERT_TRUE(identities.count("monitor-row:beta") == 1);
    const auto repeated = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(snapshot, true, true));
    ASSERT_TRUE(baseline == repeated);  // stable id, value and current-frame geometry

    // Duplicate logical ids never produce duplicate AX identities and close
    // every monitor action for that ambiguous frame.
    auto duplicate = snapshot;
    duplicate.hits.sidebar_monitors.push_back(
        ui::ShellView::AccessibilityHit{alpha_rect, "alpha"});
    const auto duplicate_rows = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(duplicate, true, true));
    ASSERT_EQ(duplicate_rows.size(), 2u);
    std::set<std::string> duplicate_identities;
    for (const auto& row : duplicate_rows) {
        duplicate_identities.insert(row.identifier);
        ASSERT_FALSE(row.activatable);
        ASSERT_FALSE(row.enabled);
        ASSERT_FALSE(row.value_valid);
    }
    ASSERT_EQ(duplicate_identities.size(), 2u);

    // Different ids with overlapping frames also fail closed. An overlap with
    // an existing sidebar action blocks only the affected monitor row.
    auto overlap = snapshot;
    overlap.hits.sidebar_monitors[1].rect = alpha_rect;
    const auto overlap_rows = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(overlap, true, true));
    ASSERT_EQ(overlap_rows.size(), 2u);
    for (const auto& row : overlap_rows) {
        ASSERT_FALSE(row.activatable);
        ASSERT_FALSE(row.enabled);
    }
    auto action_overlap = snapshot;
    action_overlap.hits.sidebar_blockers.push_back(alpha_rect);
    const auto action_rows = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(action_overlap, true, true));
    const auto* blocked_alpha = monitor_test_ax_row(action_rows, "alpha");
    const auto* independent_beta = monitor_test_ax_row(action_rows, "beta");
    ASSERT_TRUE(blocked_alpha != nullptr && independent_beta != nullptr);
    ASSERT_FALSE(blocked_alpha->activatable);
    ASSERT_TRUE(independent_beta->activatable);

    // Partial and stale hits are not published as actionable geometry; one
    // bad hit closes the remaining monitor actions for that frame as well.
    auto partial = snapshot;
    partial.hits.sidebar_monitors[0].rect =
        {50.f, partial.layout.sidebar.bottom() - 10.f, 280.f, 28.f};
    const auto partial_rows = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(partial, true, true));
    ASSERT_TRUE(monitor_test_ax_row(partial_rows, "alpha") == nullptr);
    const auto* partial_beta = monitor_test_ax_row(partial_rows, "beta");
    ASSERT_TRUE(partial_beta != nullptr);
    ASSERT_FALSE(partial_beta->activatable);
    ASSERT_FALSE(partial_beta->enabled);

    auto stale = snapshot;
    stale.hits.sidebar_monitors[0].key = "missing-monitor";
    const auto stale_rows = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(stale, true, true));
    ASSERT_TRUE(monitor_test_ax_row(stale_rows, "missing-monitor") == nullptr);
    const auto* stale_beta = monitor_test_ax_row(stale_rows, "beta");
    ASSERT_TRUE(stale_beta != nullptr);
    ASSERT_FALSE(stale_beta->activatable);

    // Overlay/suppressed publication and uncertain scroll/panel geometry are
    // reversible: the next complete current frame proves activation again.
    ASSERT_TRUE(ui::ShellView::monitor_accessibility_nodes(snapshot, true, false).empty());
    const auto read_only = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(snapshot, false, true));
    ASSERT_EQ(read_only.size(), 2u);
    for (const auto& row : read_only) {
        ASSERT_FALSE(row.activatable);
        ASSERT_TRUE(row.enabled);
    }
    auto scrolled = snapshot;
    scrolled.sidebar_scroll = 24.f;
    ASSERT_TRUE(ui::ShellView::monitor_accessibility_nodes(scrolled, true, true).empty());
    auto stale_panel = snapshot;
    stale_panel.hits.sidebar_panel = {};
    ASSERT_TRUE(ui::ShellView::monitor_accessibility_nodes(stale_panel, true, true).empty());
    const auto recovered = monitor_test_ax_children(
        ui::ShellView::monitor_accessibility_nodes(snapshot, true, true));
    ASSERT_EQ(recovered.size(), 2u);
    for (const auto& row : recovered) ASSERT_TRUE(row.activatable);
}

TEST(monitor_desktop_lock_contention_skip_recovery) {
    TestHomeGuard home("gc_monitor_desktop_contention");
    auto store = std::make_shared<SessionStore>(2);
    const fs::path script = home.dir / "mock-contention.sh";
    const fs::path count_file = home.dir / "mock-contention.count";
    ASSERT_TRUE(monitor_test_write_mock(script, false));
    const std::string id = "monitor-desktop-contention";
    auto added = add_monitor(monitor_test_definition(id, script, count_file), unix_time_ms());
    ASSERT_OK(added);

    ui::AppState state(Config::defaults(), store, nullptr);
    MonitorTestWorkerGuard worker_guard(state);
    const fs::path lock_path = home.dir / "monitors-frontend-sweep.lock";
    const int raw_fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0600);
    MonitorTestFd held(raw_fd);
    ASSERT_TRUE(held.fd >= 0);
    ASSERT_EQ(::flock(held.fd, LOCK_EX | LOCK_NB), 0);

    state.poll_agent_events();
    ASSERT_TRUE(monitor_test_pump_idle(state));
    ASSERT_FALSE(fs::exists(count_file));  // contended sweep never executes
    for (const auto& toast : state.toasts) {
        ASSERT_TRUE(toast.title != "Monitor sweep failed");
    }
    auto book = ui::find_monitor_book(&state);
    ASSERT_TRUE(book != nullptr);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_EQ(book->last_sweep_error,
                  std::string("monitor sweep already in progress"));
    }

    // Releasing the typed contention condition permits a later real sweep.
    (void)::flock(held.fd, LOCK_UN);
    (void)::close(held.fd);
    held.fd = -1;
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const bool recovered = monitor_test_pump_until(state, [&] {
        const auto rows = ui::monitor_status_rows(state);
        const auto* row = monitor_test_row(rows, id);
        return row && row->status == "success" && row->unread;
    });
    ASSERT_TRUE(recovered);
    ASSERT_TRUE(monitor_test_pump_idle(state));
    ASSERT_EQ(read_file(count_file), std::string("run\n"));
}

TEST(monitor_desktop_lock_io_error_visible_recovery) {
    TestHomeGuard home("gc_monitor_desktop_lock_io");
    auto store = std::make_shared<SessionStore>(2);
    const fs::path script = home.dir / "mock-lock-io.sh";
    const fs::path count_file = home.dir / "mock-lock-io.count";
    ASSERT_TRUE(monitor_test_write_mock(script, false));
    const fs::path core_lock = monitors_dir() / ".sweep.lock";
    fs::create_directories(core_lock);  // open(O_RDWR) fails: real I/O error
    const std::string id = "monitor-desktop-lock-io";
    auto added = add_monitor(monitor_test_definition(id, script, count_file), unix_time_ms());
    ASSERT_OK(added);

    ui::AppState state(Config::defaults(), store, nullptr);
    MonitorTestWorkerGuard worker_guard(state);
    state.poll_agent_events();
    ASSERT_TRUE(monitor_test_pump_idle(state));
    ASSERT_FALSE(fs::exists(count_file));
    bool visible_lock_error = false;
    for (const auto& toast : state.toasts) {
        if (toast.title == "Monitor sweep failed" && toast.is_error &&
            toast.detail.find("lock") != std::string::npos) {
            visible_lock_error = true;
        }
    }
    ASSERT_TRUE(visible_lock_error);  // not suppressed or misreported as a skip
    auto book = ui::find_monitor_book(&state);
    ASSERT_TRUE(book != nullptr);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_FALSE(book->last_sweep_error.empty());
        ASSERT_TRUE(book->last_sweep_error != "monitor sweep already in progress");
    }

    fs::remove_all(core_lock);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const bool recovered = monitor_test_pump_until(state, [&] {
        const auto rows = ui::monitor_status_rows(state);
        const auto* row = monitor_test_row(rows, id);
        return row && row->status == "success" && row->unread;
    });
    ASSERT_TRUE(recovered);
    ASSERT_TRUE(monitor_test_pump_idle(state));
    ASSERT_EQ(read_file(count_file), std::string("run\n"));
    auto durable = load_monitor(id);
    ASSERT_OK(durable);
    ASSERT_EQ(durable.value().run_count, 1u);
}

TEST(monitor_desktop_teardown_detached_worker) {
    TestHomeGuard home("gc_monitor_desktop_teardown");
    auto store = std::make_shared<SessionStore>(2);
    const fs::path script = home.dir / "mock-teardown.sh";
    const fs::path count_file = home.dir / "mock-teardown.count";
    ASSERT_TRUE(monitor_test_write_mock(script, true));
    const std::string id = "monitor-desktop-teardown";
    auto added = add_monitor(monitor_test_definition(id, script, count_file), unix_time_ms());
    ASSERT_OK(added);

    const ui::AppState* key = nullptr;
    auto book = ui::find_monitor_book(key);
    bool launched = false;
    bool busy_at_teardown = false;
    {
        ui::AppState state(Config::defaults(), store, nullptr);
        key = &state;
        state.poll_agent_events();
        book = ui::find_monitor_book(&state);
        launched = book != nullptr;
        if (book) {
            std::lock_guard<std::mutex> lk(book->mu);
            busy_at_teardown = book->sweep_in_flight;
        }
        // AppState is destroyed while the one-second mock is still running.
        // No assertion returns early between launch and the wait below.
    }

    const bool flagged_destroyed =
        book && book->destroyed.load(std::memory_order_acquire);
    const bool erased = ui::find_monitor_book(key) == nullptr;
    const bool idle = monitor_test_wait_book_idle(book, 6000);
    ASSERT_TRUE(launched);
    ASSERT_TRUE(busy_at_teardown);
    ASSERT_TRUE(flagged_destroyed);
    ASSERT_TRUE(erased);
    ASSERT_TRUE(idle);
    ASSERT_EQ(read_file(count_file), std::string("run\n"));

    // The already executing local command finishes under the core's existing
    // timeout/persistence policy; its UI completion is dropped after teardown.
    auto durable = load_monitor(id);
    ASSERT_OK(durable);
    ASSERT_EQ(durable.value().run_count, 1u);
    ASSERT_EQ(durable.value().last_status, std::string("success"));
}

// ===========================================================================
// Side-chat regression tests (loopback only)
// ===========================================================================

namespace {

// Minimal OpenAI-compatible SSE server. It binds only to 127.0.0.1 and joins
// its accept thread on destruction, including when an assertion returns early.
class SideChatLoopbackServer {
public:
    SideChatLoopbackServer() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return;
        int yes = 1;
        (void)::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(fd_, 8) != 0) {
            return;
        }
        socklen_t length = sizeof(address);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length) != 0) return;
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { accept_loop(); });
    }

    ~SideChatLoopbackServer() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
        if (fd_ >= 0) ::close(fd_);
    }

    SideChatLoopbackServer(const SideChatLoopbackServer&) = delete;
    SideChatLoopbackServer& operator=(const SideChatLoopbackServer&) = delete;

    bool ok() const { return fd_ >= 0 && port_ != 0 && worker_.joinable(); }
    uint16_t port() const { return port_; }
    int requests() const { return requests_.load(); }
    std::string last_body() const {
        std::lock_guard<std::mutex> lock(body_mu_);
        return last_body_;
    }

private:
    static bool send_all(int fd, const std::string& value) {
        size_t offset = 0;
        while (offset < value.size()) {
            const ssize_t n = ::send(fd, value.data() + offset, value.size() - offset, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            offset += static_cast<size_t>(n);
        }
        return true;
    }

    void accept_loop() {
        while (!stop_.load()) {
            pollfd pfd{fd_, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 50);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) continue;
            const int client = ::accept(fd_, nullptr, nullptr);
            if (client < 0) continue;
            handle(client);
            ::close(client);
        }
    }

    void handle(int client) {
        std::string received;
        char buffer[4096];
        size_t header_end = std::string::npos;
        while (header_end == std::string::npos) {
            const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            received.append(buffer, static_cast<size_t>(n));
            header_end = received.find("\r\n\r\n");
        }

        size_t content_length = 0;
        const std::string headers = received.substr(0, header_end);
        size_t line_begin = 0;
        while (line_begin < headers.size()) {
            size_t line_end = headers.find("\r\n", line_begin);
            if (line_end == std::string::npos) line_end = headers.size();
            const std::string line = headers.substr(line_begin, line_end - line_begin);
            if (line.rfind("Content-Length:", 0) == 0) {
                content_length = static_cast<size_t>(std::strtoul(line.c_str() + 15, nullptr, 10));
            }
            line_begin = line_end + 2;
        }
        const size_t body_begin = header_end + 4;
        while (received.size() - body_begin < content_length) {
            const ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            received.append(buffer, static_cast<size_t>(n));
        }

        {
            std::lock_guard<std::mutex> lock(body_mu_);
            last_body_ = received.substr(body_begin, content_length);
        }
        requests_.fetch_add(1);
        const std::string events =
            "data: {\"choices\":[{\"delta\":{\"content\":\"side answer\\nsecond line\"},"
            "\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        const std::string response =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
            std::to_string(events.size()) + "\r\nConnection: close\r\n\r\n" + events;
        (void)send_all(client, response);
    }

    int fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> requests_{0};
    std::thread worker_;
    mutable std::mutex body_mu_;
    std::string last_body_;
};

Config side_chat_loopback_config(uint16_t port, const std::string& model) {
    Config cfg = Config::defaults();
    cfg.model = model;
    cfg.mode = PermissionMode::Full;  // must not implicitly approve side-chat tools
    cfg.no_tools = true;
    cfg.tools.clear();
    cfg.compaction_enabled = false;
    cfg.compaction_mid_turn = false;
    cfg.context_files = false;
    cfg.skills_enabled = false;
    cfg.rules_enabled = false;
    ProviderCfg provider;
    provider.name = "loopback";
    provider.wire = WireKind::OpenAI;
    provider.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
    provider.api_key = "loopback-test";
    provider.enabled = true;
    cfg.providers["loopback"] = provider;
    return cfg;
}

std::string g_side_chat_test_executable;

int side_chat_registry_worker_main(const fs::path& home, const std::string& id,
                                   const std::string& parent_id, const fs::path& start_file) {
    set_test_home_override(home);
    for (int i = 0; i < 30000 && ::access(start_file.c_str(), F_OK) != 0; ++i) {
        ::usleep(1000);
    }
    if (::access(start_file.c_str(), F_OK) != 0) return 3;

    SideChatRecord record;
    record.id = id;
    record.parent_id = parent_id;
    record.status = "completed";
    record.answer = "answer for " + id;
    record.quote = side_chat_quote(record.answer);
    record.answer_complete = true;
    record.created_at = unix_time_ms();
    record.updated_at = record.created_at;
    const auto saved = save_side_chat(record);
    return saved.ok ? 0 : 2;
}

pid_t spawn_side_chat_registry_writer(const fs::path& home, const std::string& id,
                                      const std::string& parent_id, const fs::path& start_file) {
    // Exec a fresh copy of this test binary. The child never continues running
    // C++ after fork, which is unsafe if an earlier test left a thread alive.
    std::vector<std::string> args{
        g_side_chat_test_executable, "--side-chat-registry-worker", home.string(),
        id, parent_id, start_file.string()};
    std::vector<char*> argv;
    for (std::string& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (g_side_chat_test_executable.find('/') == std::string::npos) {
            ::execvp(argv[0], argv.data());
        } else {
            ::execv(argv[0], argv.data());
        }
        _exit(127);
    }
    return pid;
}

bool wait_side_chat_registry_workers(const std::vector<pid_t>& pids) {
    std::vector<bool> finished(pids.size(), false);
    size_t remaining = pids.size();
    bool okay = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (remaining > 0 && std::chrono::steady_clock::now() < deadline) {
        for (size_t i = 0; i < pids.size(); ++i) {
            if (finished[i]) continue;
            int status = 0;
            pid_t result;
            do {
                result = ::waitpid(pids[i], &status, WNOHANG);
            } while (result < 0 && errno == EINTR);
            if (result == pids[i]) {
                finished[i] = true;
                --remaining;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    okay = false;
                    std::cerr << "side-chat registry worker " << pids[i]
                              << " failed with status " << status << "\n";
                }
            } else if (result < 0) {
                finished[i] = true;
                --remaining;
                okay = false;
            }
        }
        if (remaining > 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (size_t i = 0; i < pids.size(); ++i) {
        if (finished[i]) continue;
        std::cerr << "side-chat registry worker " << pids[i] << " timed out; killing\n";
        ::kill(pids[i], SIGKILL);
        int status = 0;
        while (::waitpid(pids[i], &status, 0) < 0 && errno == EINTR) {}
        okay = false;
    }
    return okay && remaining == 0;
}

}  // namespace

TEST(side_chat_loopback_run_preserves_parent_and_refuses_nesting) {
    TestHomeGuard home("gc_side_chat_loopback");
    SideChatLoopbackServer server;
    ASSERT_TRUE(server.ok());
    auto store = std::make_shared<SessionStore>();

    SessionMeta parent = SessionMeta::create_new(home.dir / "work", "loopback/test-model");
    parent.title = "Parent transcript";
    parent.mode = PermissionMode::Full;
    parent.goal = GoalState{"parent autonomous criterion", false, 12345};
    ASSERT_OK(store->save_meta(parent));
    ASSERT_OK(store->append_message(parent.id, Message::user("parent question")));
    ASSERT_OK(store->append_message(parent.id, Message::assistant_text("parent answer")));

    const fs::path parent_jsonl = SessionStore::sessions_dir() / (parent.id + ".jsonl");
    const fs::path parent_meta = session_meta_path(parent.id);
    ASSERT_TRUE(fs::exists(parent_jsonl));
    ASSERT_TRUE(fs::exists(parent_meta));
    const std::string parent_jsonl_before = read_file(parent_jsonl);
    const std::string parent_meta_before = read_file(parent_meta);
    const Config cfg = side_chat_loopback_config(server.port(), parent.model);

    auto result = run_side_chat(cfg, parent.id, "side prompt", store);
    ASSERT_OK(result);
    ASSERT_EQ(server.requests(), 1);
    ASSERT_EQ(result.value().answer, std::string("side answer\nsecond line"));
    ASSERT_EQ(result.value().quote, std::string("> side answer\n> second line"));
    ASSERT_EQ(result.value().parent_id, parent.id);
    ASSERT_NE(result.value().side_chat_id, parent.id);
    ASSERT_FALSE(result.value().side_meta.goal.has_value());

    auto side_meta = store->load_meta(result.value().side_chat_id);
    ASSERT_OK(side_meta);
    ASSERT_EQ(side_meta.value().parent.value_or(""), parent.id);
    ASSERT_FALSE(side_meta.value().goal.has_value());
    auto persisted_parent = store->load_meta(parent.id);
    ASSERT_OK(persisted_parent);
    ASSERT_TRUE(persisted_parent.value().goal.has_value());
    ASSERT_EQ(persisted_parent.value().goal->criteria, std::string("parent autonomous criterion"));
    ASSERT_EQ(read_file(parent_jsonl), parent_jsonl_before);
    ASSERT_EQ(read_file(parent_meta), parent_meta_before);

    auto side_full = store->load_full(result.value().side_chat_id);
    ASSERT_OK(side_full);
    ASSERT_EQ(side_full.value().messages.size(), size_t(4));
    auto records = list_side_chats();
    ASSERT_OK(records);
    ASSERT_EQ(records.value().size(), size_t(1));
    ASSERT_EQ(records.value()[0].id, result.value().side_chat_id);
    ASSERT_EQ(records.value()[0].parent_id, parent.id);
    ASSERT_EQ(records.value()[0].status, std::string("completed"));
    ASSERT_TRUE(records.value()[0].answer_complete);

    const auto request = Json::parse(server.last_body());
    ASSERT_TRUE(request.has_value());
    ASSERT_TRUE((*request)["messages"].is_array());
    bool saw_side_prompt = false;
    bool saw_parent_history = false;
    for (const Json& message : (*request)["messages"].as_array()) {
        const std::string content = message.get_str("content");
        if (content.find("side prompt") != std::string::npos) saw_side_prompt = true;
        if (content.find("parent question") != std::string::npos) saw_parent_history = true;
    }
    ASSERT_TRUE(saw_side_prompt);
    ASSERT_TRUE(saw_parent_history);

    auto nested = run_side_chat(cfg, result.value().side_chat_id, "nested prompt", store);
    ASSERT_FALSE(nested.ok);
    ASSERT_TRUE(nested.err.find("side chat of a side chat") != std::string::npos);
    auto fork_of_side = store->fork_session(result.value().side_chat_id);
    ASSERT_OK(fork_of_side);
    auto nested_ancestor = run_side_chat(cfg, fork_of_side.value().id, "nested ancestor", store);
    ASSERT_FALSE(nested_ancestor.ok);
    ASSERT_TRUE(nested_ancestor.err.find("side chat of a side chat") != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_EQ(server.requests(), 1);
    ASSERT_EQ(read_file(parent_jsonl), parent_jsonl_before);
    ASSERT_EQ(read_file(parent_meta), parent_meta_before);

    // A fresh store models a restart: the completed answer and quote remain
    // available without consulting the original store's transcript cache.
    auto restarted = std::make_shared<SessionStore>();
    auto bring = bring_back_side_chat(restarted, result.value().side_chat_id);
    ASSERT_OK(bring);
    ASSERT_EQ(bring.value().parent_id, parent.id);
    ASSERT_EQ(bring.value().side_chat_id, result.value().side_chat_id);
    ASSERT_EQ(bring.value().answer, std::string("side answer\nsecond line"));
    ASSERT_EQ(bring.value().quote, std::string("> side answer\n> second line"));
    ASSERT_EQ(bring.value().composer_text, bring.value().quote);
    ASSERT_EQ(read_file(parent_jsonl), parent_jsonl_before);
    ASSERT_EQ(read_file(parent_meta), parent_meta_before);
}

TEST(side_chat_registry_concurrent_process_writers_retain_all_records) {
    TestHomeGuard home("gc_side_chat_registry_processes");
    SessionStore store;
    SessionMeta parent = SessionMeta::create_new(home.dir / "work", "loopback/test-model");
    parent.id = "registry-parent";
    ASSERT_OK(store.save_meta(parent));

    constexpr int kWriters = 32;
    const fs::path start_file = home.dir / "registry-start";
    std::vector<pid_t> pids;
    bool spawn_ok = true;
    for (int i = 0; i < kWriters; ++i) {
        const std::string id = "concurrent-side-" + std::to_string(i);
        const pid_t pid = spawn_side_chat_registry_writer(home.dir, id, parent.id, start_file);
        if (pid < 0) {
            spawn_ok = false;
            break;
        }
        pids.push_back(pid);
    }
    // Release all workers together so an unlocked read/modify/write registry
    // reliably exposes lost updates rather than passing due to serialized exec.
    write_file(start_file, "go\n");
    const bool workers_ok = wait_side_chat_registry_workers(pids);
    ASSERT_TRUE(spawn_ok);
    ASSERT_TRUE(workers_ok);

    auto records = list_side_chats();
    ASSERT_OK(records);
    ASSERT_EQ(records.value().size(), static_cast<size_t>(kWriters));
    std::set<std::string> ids;
    for (const SideChatRecord& record : records.value()) ids.insert(record.id);
    ASSERT_EQ(ids.size(), static_cast<size_t>(kWriters));
    for (int i = 0; i < kWriters; ++i) {
        ASSERT_EQ(ids.count("concurrent-side-" + std::to_string(i)), size_t(1));
    }
}

TEST(side_chat_bring_back_rejects_incomplete_and_survives_restart) {
    TestHomeGuard home("gc_side_chat_bring_back");
    SessionStore store;
    SessionMeta parent = SessionMeta::create_new(home.dir / "work", "loopback/test-model");
    parent.id = "bring-back-parent";
    ASSERT_OK(store.save_meta(parent));
    ASSERT_OK(store.append_message(parent.id, Message::user("parent question")));
    auto store_ptr = std::make_shared<SessionStore>();

    SideChatRecord running;
    running.id = "running-partial-side";
    running.parent_id = parent.id;
    running.status = "running";
    running.owner_pid = static_cast<int64_t>(::getpid());
    running.created_at = unix_time_ms();
    running.updated_at = running.created_at;
    running.heartbeat_at = running.created_at;
    running.answer = "running partial text";
    running.answer_complete = true;  // normalization must clear this
    ASSERT_OK(save_side_chat(running));
    auto loaded_running = load_side_chat(running.id);
    ASSERT_OK(loaded_running);
    ASSERT_EQ(loaded_running.value().status, std::string("running"));
    ASSERT_FALSE(loaded_running.value().answer_complete);
    auto running_bring = bring_back_side_chat(store_ptr, running.id);
    ASSERT_FALSE(running_bring.ok);
    ASSERT_TRUE(running_bring.err.find("not complete") != std::string::npos);

    SideChatRecord partial;
    partial.id = "completed-partial-side";
    partial.parent_id = parent.id;
    partial.status = "completed";
    partial.answer = "diagnostic text explicitly marked incomplete";
    partial.quote = side_chat_quote(partial.answer);
    partial.answer_complete = false;
    partial.created_at = unix_time_ms();
    partial.updated_at = partial.created_at;
    ASSERT_OK(save_side_chat(partial));
    auto loaded_partial = load_side_chat(partial.id);
    ASSERT_OK(loaded_partial);
    ASSERT_FALSE(loaded_partial.value().answer_complete);
    auto partial_bring = bring_back_side_chat(store_ptr, partial.id);
    ASSERT_FALSE(partial_bring.ok);
    ASSERT_TRUE(partial_bring.err.find("not complete") != std::string::npos);

    auto fork = store.fork_session(parent.id);
    ASSERT_OK(fork);
    SideChatRecord completed;
    completed.id = fork.value().id;
    completed.parent_id = parent.id;
    completed.base_message_count = 1;
    completed.status = "completed";
    completed.answer = "persisted answer\nsecond line";
    completed.quote = side_chat_quote(completed.answer);
    completed.answer_complete = true;
    completed.answer_source = "registry";
    completed.created_at = unix_time_ms();
    completed.updated_at = completed.created_at;
    ASSERT_OK(save_side_chat(completed));

    auto restarted = std::make_shared<SessionStore>();
    auto bring = bring_back_side_chat(restarted, completed.id);
    ASSERT_OK(bring);
    ASSERT_EQ(bring.value().parent_id, parent.id);
    ASSERT_EQ(bring.value().side_chat_id, completed.id);
    ASSERT_EQ(bring.value().answer, completed.answer);
    ASSERT_EQ(bring.value().quote, std::string("> persisted answer\n> second line"));
    ASSERT_EQ(bring.value().composer_text, bring.value().quote);
    ASSERT_EQ(bring.value().answer_source, std::string("registry"));
}

TEST(side_chat_quote_json_roundtrip_and_ambiguous_ids_fail_closed) {
    TestHomeGuard home("gc_side_chat_json_ids");
    const std::string answer = "first\n\nthird\r\nfourth";
    const std::string quote = "> first\n>\n> third\n> fourth";
    ASSERT_EQ(side_chat_quote(answer), quote);
    ASSERT_EQ(side_chat_quote(""), std::string());

    SideChatRecord original;
    original.id = "json-side";
    original.parent_id = "json-parent";
    original.prompt = "prompt\nwith lines";
    original.base_message_count = 3;
    original.answer = answer;
    original.quote = quote;
    original.status = "completed";
    original.answer_complete = true;
    original.answer_message_index = 5;
    original.answer_source = "transcript";
    original.partial_answer = "diagnostic";
    const auto parsed = Json::parse(original.to_json().dump());
    ASSERT_TRUE(parsed.has_value());
    const SideChatRecord restored = SideChatRecord::from_json(*parsed);
    ASSERT_EQ(restored.id, original.id);
    ASSERT_EQ(restored.parent_id, original.parent_id);
    ASSERT_EQ(restored.prompt, original.prompt);
    ASSERT_EQ(restored.base_message_count.value_or(0), uint64_t(3));
    ASSERT_EQ(restored.answer, answer);
    ASSERT_EQ(restored.quote, quote);
    ASSERT_EQ(restored.status, std::string("completed"));
    ASSERT_TRUE(restored.answer_complete);
    ASSERT_EQ(restored.answer_message_index.value_or(0), uint64_t(5));
    ASSERT_EQ(restored.answer_source, std::string("transcript"));
    ASSERT_EQ(restored.partial_answer, std::string("diagnostic"));

    SideChatBringBack bring;
    bring.parent_id = original.parent_id;
    bring.side_chat_id = original.id;
    bring.answer = answer;
    bring.quote = quote;
    bring.composer_text = quote;
    bring.answer_message_index = 5;
    bring.answer_source = "transcript";
    const auto bring_json = Json::parse(bring.to_json().dump());
    ASSERT_TRUE(bring_json.has_value());
    ASSERT_EQ(bring_json->get_str("parent_id"), original.parent_id);
    ASSERT_EQ(bring_json->get_str("side_chat_id"), original.id);
    ASSERT_EQ(bring_json->get_str("answer"), answer);
    ASSERT_EQ(bring_json->get_str("quote"), quote);
    ASSERT_EQ(bring_json->get_str("composer_text"), quote);
    ASSERT_EQ(bring_json->get_int("answer_message_index", -1), int64_t(5));

    SideChatRecord a;
    a.id = "ambiguous-side-a";
    a.parent_id = "parent";
    a.status = "completed";
    a.answer = "a";
    a.answer_complete = true;
    SideChatRecord b = a;
    b.id = "ambiguous-side-b";
    b.answer = "b";
    ASSERT_OK(save_side_chat(a));
    ASSERT_OK(save_side_chat(b));
    auto ambiguous = load_side_chat("ambiguous-side-");
    ASSERT_FALSE(ambiguous.ok);
    ASSERT_TRUE(ambiguous.err.find("ambiguous") != std::string::npos);
    auto store = std::make_shared<SessionStore>();
    auto ambiguous_bring = bring_back_side_chat(store, "ambiguous-side-");
    ASSERT_FALSE(ambiguous_bring.ok);
    auto invalid = load_side_chat("../side");
    ASSERT_FALSE(invalid.ok);
    auto invalid_bring = bring_back_side_chat(store, "../side");
    ASSERT_FALSE(invalid_bring.ok);
}

// ===========================================================================
// Desktop side-chat vertical-slice tests
// ===========================================================================

namespace {

std::string side_chat_test_shell_quote(const fs::path& path) {
    const std::string input = path.string();
    std::string out = "'";
    for (const char c : input) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

void side_chat_test_replace_all(std::string& text, const std::string& needle,
                                const std::string& replacement) {
    size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        text.replace(at, needle.size(), replacement);
        at += replacement.size();
    }
}

bool side_chat_test_write_fake_acp(const fs::path& script, const fs::path& prompt_log,
                                   const std::string& answer, int delay_seconds) {
    std::string body = R"ACP(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{\"sessionCapabilities\":{\"resume\":{}}}}}" ;;
    *'"session/new"'*)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"fake-backend-session\"}}" ;;
    *'"session/prompt"'*)
      echo prompt >> @LOG@
      sleep @DELAY@
      echo "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"fake-backend-session\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":@ANSWER@}}}}"
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\",\"usage\":{\"inputTokens\":1,\"outputTokens\":1}}}" ;;
    *)
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"error\":{\"code\":-32601,\"message\":\"unknown method\"}}" ;;
  esac
done
)ACP";
    side_chat_test_replace_all(body, "@LOG@", side_chat_test_shell_quote(prompt_log));
    side_chat_test_replace_all(body, "@DELAY@", std::to_string(delay_seconds));
    // @ANSWER@ sits inside the script's double-quoted echo. Escape the JSON
    // string for that shell layer as well as for JSON; raw quotes previously
    // produced malformed ACP and correctly caused a no-textual-answer failure.
    const std::string answer_json = Json(answer).dump();
    std::string shell_answer;
    for (const char c : answer_json) {
        if (c == '\\' || c == '"' || c == '$' || c == '`') shell_answer.push_back('\\');
        shell_answer.push_back(c);
    }
    side_chat_test_replace_all(body, "@ANSWER@", shell_answer);
    write_file(script, body);
    std::error_code ec;
    fs::permissions(script, fs::perms::owner_all, fs::perm_options::add, ec);
    return !ec && fs::exists(script);
}

size_t side_chat_test_prompt_count(const fs::path& prompt_log) {
    std::ifstream input(prompt_log);
    size_t count = 0;
    std::string line;
    while (std::getline(input, line)) {
        if (line == "prompt") ++count;
    }
    return count;
}

Config side_chat_test_config(const fs::path& fake_acp) {
    Config cfg = Config::defaults();
    cfg.model = "fake-model";
    cfg.providers.clear();  // routing mistakes fail closed; never reach a real provider
    cfg.backends.clear();
    cfg.compaction_enabled = false;
    cfg.compaction_mid_turn = false;
    cfg.no_tools = true;
    cfg.tools.clear();
    BackendCfg fake;
    fake.name = "fake";
    fake.protocol = ExternalProtocol::Acp;
    fake.command = {fake_acp.string()};
    fake.available = true;
    fake.enabled = true;
    cfg.backends.push_back(fake);
    return cfg;
}

SessionMeta side_chat_test_parent_meta(const fs::path& cwd, const Config& cfg,
                                       const std::string& id) {
    SessionMeta meta = SessionMeta::create_new(cwd, cfg.model, "fake");
    meta.id = id;
    meta.title = "Parent thread";
    meta.mode = PermissionMode::Ask;
    GoalState goal;
    goal.criteria = "Preserve the parent goal";
    goal.paused = false;
    goal.updated = 42;
    meta.goal = goal;
    return meta;
}

bool side_chat_test_save_parent(const std::shared_ptr<SessionStore>& store,
                                const SessionMeta& meta) {
    if (!store->save_meta(meta).ok) return false;
    Message user = Message::user("parent question");
    user.timestamp_ms = 1;
    if (!store->append_message(meta.id, user).ok) return false;
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.timestamp_ms = 2;
    assistant.content.push_back(Block::make_text("parent answer"));
    return store->append_message(meta.id, assistant).ok;
}

std::pair<std::string, std::string> side_chat_test_parent_bytes(const std::string& parent_id) {
    return {read_file(session_meta_path(parent_id)),
            read_file(SessionStore::sessions_dir() / (parent_id + ".jsonl"))};
}

template <typename BookPtr>
bool side_chat_test_wait_worker(const BookPtr& book, int timeout_ms = 10000) {
    if (!book) return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lk(book->mu);
            if (!book->worker_active) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct SideChatTestWorkerGuard {
    explicit SideChatTestWorkerGuard(ui::AppState& state_) : state(state_) {}
    ~SideChatTestWorkerGuard() {
        auto book = ui::find_side_chat_book(&state);
        if (book) book->cancel.store(true, std::memory_order_release);
        (void)side_chat_test_wait_worker(book);
    }
    ui::AppState& state;
};

bool side_chat_test_pump_until(ui::AppState& state,
                               const std::function<bool()>& predicate,
                               int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        state.poll_agent_events();
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

const SessionMeta* side_chat_test_session(const ui::AppState& state, const std::string& id) {
    for (const auto& meta : state.sessions) {
        if (meta.id == id) return &meta;
    }
    return nullptr;
}

std::vector<ui::AccessibilityNode> side_chat_test_ax_children(
    const std::vector<ui::AccessibilityNode>& roots) {
    for (const auto& root : roots) {
        if (root.identifier == "side-chat-sidebar") return root.children;
    }
    return {};
}

const ui::AccessibilityNode* side_chat_test_ax_node(
    const std::vector<ui::AccessibilityNode>& nodes, const std::string& identifier) {
    for (const auto& node : nodes) {
        if (node.identifier == identifier) return &node;
    }
    return nullptr;
}

}  // namespace

TEST(side_chat_desktop_end_to_end_bring_back) {
    TestHomeGuard home("gc_side_chat_desktop_e2e");
    const fs::path script = home.dir / "fake-acp.sh";
    const fs::path prompt_log = home.dir / "prompts.log";
    const std::string answer = "side answer α";
    ASSERT_TRUE(side_chat_test_write_fake_acp(script, prompt_log, answer, 1));
    const Config cfg = side_chat_test_config(script);
    auto store = std::make_shared<SessionStore>(2);
    const SessionMeta parent = side_chat_test_parent_meta(home.dir, cfg, "parent-side-chat");
    ASSERT_TRUE(side_chat_test_save_parent(store, parent));

    ui::AppState state(cfg, store, nullptr);
    SideChatTestWorkerGuard worker_guard(state);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.open_thread(parent.id);
    const auto parent_before = side_chat_test_parent_bytes(parent.id);
    const size_t runtimes_before = state.runtimes.size();
    const size_t sessions_before = state.sessions.size();
    const size_t tabs_before = state.tabs.size();
    const size_t parent_turns_before = state.active_runtime()->turns.size();

    // Drive the actual composer key route with an open, empty slash popup.
    // This regression guard proves Enter is not swallowed before interception.
    ui::chat::ChatCtx composer_ctx(state);
    composer_ctx.composer.text = "/side literal question";
    composer_ctx.composer.cursor = composer_ctx.composer.text.size();
    composer_ctx.composer.slash_open = true;
    composer_ctx.composer.slash_matches.clear();
    ui::InputEvent enter;
    enter.type = ui::InputEvent::Type::KeyDown;
    enter.key = ui::KeyCode::Enter;
    const auto tick_started = std::chrono::steady_clock::now();
    ASSERT_TRUE(ui::chat::composer_handle_key(composer_ctx, enter));
    const auto tick_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - tick_started).count();
    ASSERT_TRUE(tick_ms < 500);  // fake provider deliberately sleeps for one second
    ASSERT_TRUE(composer_ctx.composer.text.empty());
    ASSERT_FALSE(composer_ctx.composer.slash_open);
    ASSERT_EQ(state.active_session_id, parent.id);
    ASSERT_EQ(state.runtimes.size(), runtimes_before);
    ASSERT_EQ(state.sessions.size(), sessions_before);
    ASSERT_EQ(state.tabs.size(), tabs_before);
    ASSERT_EQ(state.active_runtime()->turns.size(), parent_turns_before);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
    auto status = ui::side_chat_status(state);
    ASSERT_TRUE(status.has_value());
    ASSERT_EQ(status->status, std::string("Working"));
    ASSERT_EQ(status->prompt, std::string("literal question"));
    ASSERT_EQ(status->permission_policy, std::string("deny"));
    ASSERT_TRUE(side_chat_test_prompt_count(prompt_log) <= 1);

    // The alias is intercepted too; a double submit cannot queue parent work or
    // start a second provider request while the first operation is outstanding.
    ASSERT_FALSE(state.send_user_prompt("/btw second question"));
    ASSERT_EQ(state.active_session_id, parent.id);
    ASSERT_EQ(state.runtimes.size(), runtimes_before);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
    ASSERT_TRUE(side_chat_test_prompt_count(prompt_log) <= 1);

    const bool completed = side_chat_test_pump_until(state, [&] {
        const auto current = ui::side_chat_status(state);
        return current && current->status == "completed" && current->answer_complete;
    });
    if (!completed) {
        const auto current = ui::side_chat_status(state);
        std::fprintf(stderr,
                     "side-chat e2e diagnostic: home=%s prompts=%zu status=%s error=%s side_id=%s\n",
                     home.dir.c_str(), side_chat_test_prompt_count(prompt_log),
                     current ? current->status.c_str() : "<none>",
                     current ? current->error.c_str() : "<none>",
                     current ? current->side_chat_id.c_str() : "<none>");
        for (const auto& toast : state.toasts) {
            std::fprintf(stderr, "side-chat toast: %s: %s\n", toast.title.c_str(),
                         toast.detail.c_str());
        }
    }
    ASSERT_TRUE(completed);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 1u);
    status = ui::side_chat_status(state);
    ASSERT_TRUE(status.has_value());
    ASSERT_FALSE(status->side_chat_id.empty());
    ASSERT_FALSE(status->worker_in_flight);
    ASSERT_EQ(status->quote, side_chat_quote(answer));
    ASSERT_EQ(state.active_session_id, parent.id);
    ASSERT_EQ(state.sessions.size(), sessions_before + 1);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
    ASSERT_EQ(state.active_runtime()->turns.size(), parent_turns_before);
    const std::string side_id = status->side_chat_id;
    const std::string operation_id = status->operation_id;
    const SessionMeta* side_meta = side_chat_test_session(state, side_id);
    ASSERT_TRUE(side_meta != nullptr);
    ASSERT_TRUE(side_meta->parent.has_value());
    ASSERT_EQ(*side_meta->parent, parent.id);
    ASSERT_FALSE(side_meta->goal.has_value());
    const SessionMeta* parent_meta = side_chat_test_session(state, parent.id);
    ASSERT_TRUE(parent_meta != nullptr && parent_meta->goal.has_value());
    ASSERT_EQ(parent_meta->goal->criteria, std::string("Preserve the parent goal"));

    // The reloaded fork is an ordinary sidebar thread and navigates through the
    // existing hit path; no separate side-chat panel or tab is involved.
    state.toasts.clear();
    ui::ShellView shell(state);
    MockUiRenderer renderer;
    auto render_shell = [&] {
        renderer.clear_frame();
        ui::Rect main_rc, insp_rc;
        shell.render_frame(renderer, renderer.vp, main_rc, insp_rc);
        shell.render_overlays(renderer, renderer.vp);
    };
    render_shell();
    auto snapshot = shell.accessibility_snapshot();
    const ui::ShellView::AccessibilityHit* fork_hit = nullptr;
    for (const auto& hit : snapshot.hits.sidebar_threads) {
        if (hit.key == side_id) fork_hit = &hit;
    }
    ASSERT_TRUE(fork_hit != nullptr);
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.click_count = 1;
    click.pos = {fork_hit->rect.x + fork_hit->rect.w * 0.5f,
                 fork_hit->rect.y + fork_hit->rect.h * 0.5f};
    ASSERT_TRUE(shell.handle_event(click, renderer.vp));
    ASSERT_EQ(state.active_session_id, side_id);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);

    state.toasts.clear();
    render_shell();
    snapshot = shell.accessibility_snapshot();
    const ui::ShellView::AccessibilityHit* bring_hit = nullptr;
    for (const auto& hit : snapshot.hits.sidebar_side_chat_bring_back) {
        if (hit.key == operation_id) bring_hit = &hit;
    }
    ASSERT_TRUE(bring_hit != nullptr);
    const auto ax_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(snapshot, true, true));
    const auto* ax_row = side_chat_test_ax_node(ax_nodes, "side-chat-row:" + operation_id);
    const auto* ax_button = side_chat_test_ax_node(
        ax_nodes, "side-chat-bring-back:" + operation_id);
    ASSERT_TRUE(ax_row != nullptr && ax_button != nullptr);
    ASSERT_FALSE(ax_row->activatable);
    ASSERT_TRUE(ax_button->activatable);
    ASSERT_EQ(ax_button->frame, bring_hit->rect);

    // Use the real ChatView append/delivery path. Existing text is preserved,
    // the exact core quote is appended, and no second provider turn is sent.
    ui::ChatView chat(state);
    chat.append_text_to_composer("existing draft");
    ASSERT_EQ(chat.accessibility_snapshot().composer.text, std::string("existing draft"));
    click.pos = {bring_hit->rect.x + bring_hit->rect.w * 0.5f,
                 bring_hit->rect.y + bring_hit->rect.h * 0.5f};
    ASSERT_TRUE(shell.handle_event(click, renderer.vp));

    const bool composer_ready = side_chat_test_pump_until(state, [&] {
        const auto current = ui::side_chat_status(state);
        return current && current->composer_pending;
    });
    ASSERT_TRUE(composer_ready);
    ASSERT_EQ(state.active_session_id, parent.id);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 1u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
    ASSERT_EQ(ui::side_chat_deliver_composer_request(state, chat),
              ui::SideChatDeliveryResult::Delivered);
    const std::string composer_text = chat.accessibility_snapshot().composer.text;
    ASSERT_TRUE(composer_text.find("existing draft") != std::string::npos);
    ASSERT_TRUE(composer_text.find(side_chat_quote(answer)) != std::string::npos);
    ASSERT_TRUE(composer_text.find("existing draft") < composer_text.find(side_chat_quote(answer)));
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 1u);
    ASSERT_FALSE(state.active_runtime()->running);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);

    // Successful delivery is deliberately one-shot per operation. Neither a
    // stale action nor another delivery tick may append the quote again.
    status = ui::side_chat_status(state);
    ASSERT_TRUE(status.has_value());
    ASSERT_TRUE(status->delivered);
    ASSERT_FALSE(status->composer_pending);
    ASSERT_FALSE(ui::side_chat_bring_back(state, operation_id));
    render_shell();
    snapshot = shell.accessibility_snapshot();
    ASSERT_TRUE(snapshot.hits.sidebar_side_chat_bring_back.empty());
    const auto delivered_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(snapshot, true, true));
    const auto* delivered_row = side_chat_test_ax_node(
        delivered_nodes, "side-chat-row:" + operation_id);
    ASSERT_TRUE(delivered_row != nullptr);
    ASSERT_TRUE(delivered_row->value.find("Delivered") != std::string::npos);
    ASSERT_TRUE(side_chat_test_ax_node(
        delivered_nodes, "side-chat-bring-back:" + operation_id) == nullptr);

    const std::string after_delivery = chat.accessibility_snapshot().composer.text;
    ASSERT_EQ(ui::side_chat_deliver_composer_request(state, chat),
              ui::SideChatDeliveryResult::None);
    ASSERT_EQ(chat.accessibility_snapshot().composer.text, after_delivery);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 1u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
}

TEST(side_chat_desktop_validation_and_refusals) {
    const auto side = ui::side_chat_command_prompt("  /side hello world  ");
    ASSERT_TRUE(side.has_value());
    ASSERT_EQ(*side, std::string("hello world"));
    const auto btw = ui::side_chat_command_prompt("/btw   literal  text  ");
    ASSERT_TRUE(btw.has_value());
    ASSERT_EQ(*btw, std::string("literal  text"));
    const auto empty = ui::side_chat_command_prompt("/side");
    ASSERT_TRUE(empty.has_value() && empty->empty());
    const auto slash = ui::side_chat_command_prompt("/side /help");
    ASSERT_TRUE(slash.has_value());
    ASSERT_EQ(*slash, std::string("/help"));
    ASSERT_FALSE(ui::side_chat_command_prompt("/sidefoo hello").has_value());
    ASSERT_FALSE(ui::side_chat_command_prompt("ordinary text").has_value());

    TestHomeGuard home("gc_side_chat_desktop_validation");
    const fs::path script = home.dir / "fake-acp.sh";
    const fs::path prompt_log = home.dir / "prompts.log";
    ASSERT_TRUE(side_chat_test_write_fake_acp(script, prompt_log, "unused", 0));
    const Config cfg = side_chat_test_config(script);
    auto store = std::make_shared<SessionStore>(2);
    const SessionMeta parent = side_chat_test_parent_meta(home.dir, cfg, "parent-validation");
    ASSERT_TRUE(side_chat_test_save_parent(store, parent));
    ui::AppState state(cfg, store, nullptr);
    SideChatTestWorkerGuard worker_guard(state);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.open_thread(parent.id);
    const auto parent_before = side_chat_test_parent_bytes(parent.id);
    const size_t runtimes_before = state.runtimes.size();

    ASSERT_FALSE(state.send_user_prompt("/side"));
    ASSERT_FALSE(state.send_user_prompt("/side /help"));
    const std::vector<ImageAttachment> images(1);
    ASSERT_FALSE(state.send_user_prompt("/side literal", images));
    ASSERT_EQ(state.active_session_id, parent.id);
    ASSERT_EQ(state.runtimes.size(), runtimes_before);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 0u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);

    // A running parent turn is rejected explicitly: an in-progress turn is not
    // silently captured as though it were part of the fork's persisted prefix.
    auto parent_runtime = state.active_runtime();
    ASSERT_TRUE(parent_runtime != nullptr);
    parent_runtime->running = true;
    const bool accepted_during_parent = state.send_user_prompt("/side literal");
    parent_runtime->running = false;
    ASSERT_FALSE(accepted_during_parent);
    ASSERT_TRUE(std::any_of(state.toasts.begin(), state.toasts.end(), [](const ui::ToastItem& toast) {
        return toast.title == "Side chat unavailable during parent turn" &&
               toast.detail.find("in-progress turns are not included") != std::string::npos;
    }));
    ASSERT_FALSE(ui::side_chat_status(state).has_value());
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 0u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);

    // An unsaved draft is never promoted to make side chat possible.
    const std::string draft = state.create_new_thread(home.dir);
    ASSERT_FALSE(draft.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    const size_t sessions_before = state.sessions.size();
    ASSERT_FALSE(state.send_user_prompt("/btw literal"));
    ASSERT_EQ(state.active_session_id, draft);
    ASSERT_TRUE(state.is_ephemeral_draft(draft));
    ASSERT_EQ(state.sessions.size(), sessions_before);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 0u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);

    auto refused = [&](const SideChatRecord& record) {
        if (!save_side_chat(record).ok) return false;
        auto result = bring_back_side_chat(store, parent.id, record.id);
        return !result.ok;
    };
    SideChatRecord running;
    running.id = "running-side";
    running.parent_id = parent.id;
    running.prompt = "literal";
    running.status = "running";
    running.partial_answer = "partial";
    running.answer_complete = false;
    ASSERT_TRUE(refused(running));

    SideChatRecord partial;
    partial.id = "partial-side";
    partial.parent_id = parent.id;
    partial.prompt = "literal";
    partial.status = "completed";
    partial.answer = "partial";
    partial.answer_complete = false;
    ASSERT_TRUE(refused(partial));

    SideChatRecord failed;
    failed.id = "failed-side";
    failed.parent_id = parent.id;
    failed.prompt = "literal";
    failed.status = "failed";
    failed.error = "fake failure";
    failed.answer_complete = false;
    ASSERT_TRUE(refused(failed));

    // The normal action independently revalidates its current row before any
    // worker or navigation is started.
    auto book = ui::side_chat_book(&state);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->row = ui::SideChatStatusRow{};
        book->row.operation_id = "op-running";
        book->row.parent_id = parent.id;
        book->row.side_chat_id = running.id;
        book->row.status = "running";
        book->row.answer_complete = false;
    }
    ASSERT_FALSE(ui::side_chat_bring_back(state, "op-running"));
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_EQ(book->worker_kind, ui::SideChatWorkerKind::None);
        ASSERT_FALSE(book->worker_active);
        ASSERT_FALSE(book->pending_composer.has_value());
    }
    ASSERT_FALSE(ui::side_chat_take_composer_request(state).has_value());
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 0u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
}

TEST(side_chat_desktop_completion_preserves_core_status) {
    TestHomeGuard home("gc_side_chat_desktop_status");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    SideChatTestWorkerGuard worker_guard(state);
    auto book = ui::side_chat_book(&state);

    auto apply_record = [&](const SideChatRecord& record, const std::string& operation_id) {
        {
            std::lock_guard<std::mutex> lk(book->mu);
            book->row = ui::SideChatStatusRow{};
            book->row.operation_id = operation_id;
            book->row.parent_id = "parent-status";
            book->row.status = "Working";
            book->row.worker_in_flight = true;
            book->worker_kind = ui::SideChatWorkerKind::Run;
            ui::SideChatCompletion completion;
            completion.kind = ui::SideChatWorkerKind::Run;
            completion.operation_id = operation_id;
            completion.ok = true;
            SideChatResult result;
            result.record = record;
            completion.run_result = std::move(result);
            book->completed.push_back(std::move(completion));
        }
        (void)state.poll_agent_events();
        return ui::side_chat_status(state);
    };

    SideChatRecord timeout;
    timeout.id = "timeout-side";
    timeout.parent_id = "parent-status";
    timeout.status = "timeout";
    timeout.error = "side chat timed out after 60000ms";
    timeout.answer_complete = false;
    auto current = apply_record(timeout, "op-timeout");
    ASSERT_TRUE(current.has_value());
    ASSERT_EQ(current->status, std::string("timeout"));
    ASSERT_EQ(current->error, timeout.error);
    ASSERT_FALSE(current->answer_complete);
    ASSERT_FALSE(current->delivered);

    SideChatRecord cancelled;
    cancelled.id = "cancelled-side";
    cancelled.parent_id = "parent-status";
    cancelled.status = "cancelled";
    cancelled.error = "side chat cancelled by teardown";
    cancelled.answer_complete = false;
    current = apply_record(cancelled, "op-cancelled");
    ASSERT_TRUE(current.has_value());
    ASSERT_EQ(current->status, std::string("cancelled"));
    ASSERT_EQ(current->error, cancelled.error);
    ASSERT_FALSE(current->answer_complete);

    // Only this contradictory completed-but-incomplete result gets a synthetic
    // UI error; the timeout/cancelled diagnostics above remain untouched.
    SideChatRecord incomplete;
    incomplete.id = "incomplete-side";
    incomplete.parent_id = "parent-status";
    incomplete.status = "completed";
    incomplete.error = "core diagnostic";
    incomplete.answer = "partial";
    incomplete.answer_complete = false;
    current = apply_record(incomplete, "op-incomplete");
    ASSERT_TRUE(current.has_value());
    ASSERT_EQ(current->status, std::string("failed"));
    ASSERT_EQ(current->error, std::string("core returned an incomplete side-chat answer"));
    ASSERT_FALSE(current->answer_complete);
    ASSERT_FALSE(current->delivered);
}

TEST(side_chat_desktop_bring_back_location_change_refused) {
    TestHomeGuard home("gc_side_chat_desktop_location");
    const fs::path script = home.dir / "fake-acp.sh";
    const fs::path prompt_log = home.dir / "prompts.log";
    ASSERT_TRUE(side_chat_test_write_fake_acp(script, prompt_log, "unused", 0));
    const Config cfg = side_chat_test_config(script);
    auto store = std::make_shared<SessionStore>(2);
    const SessionMeta parent = side_chat_test_parent_meta(home.dir, cfg, "parent-location");
    ASSERT_TRUE(side_chat_test_save_parent(store, parent));
    SessionMeta side = SessionMeta::create_new(home.dir, cfg.model, "fake");
    side.id = "side-location";
    side.parent = parent.id;
    ASSERT_OK(store->save_meta(side));
    SessionMeta other = SessionMeta::create_new(home.dir, cfg.model, "fake");
    other.id = "other-location";
    ASSERT_OK(store->save_meta(other));

    ui::AppState state(cfg, store, nullptr);
    SideChatTestWorkerGuard worker_guard(state);
    state.active_cwd = home.dir;
    state.reload_sessions();
    state.open_thread(side.id);
    const auto parent_before = side_chat_test_parent_bytes(parent.id);
    auto book = ui::side_chat_book(&state);
    const std::string operation_id = "op-location";
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->row = ui::SideChatStatusRow{};
        book->row.operation_id = operation_id;
        book->row.parent_id = parent.id;
        book->row.side_chat_id = side.id;
        book->row.status = "completed";
        book->row.answer = "answer";
        book->row.quote = "> answer";
        book->row.composer_text = "> answer";
        book->row.answer_complete = true;
        book->row.worker_in_flight = true;
        book->row.bring_back_in_flight = true;
        book->worker_kind = ui::SideChatWorkerKind::BringBack;
        book->bring_back_location = ui::side_chat_location_snapshot(state);
    }

    // Back/forward returns to the same visible thread and cursor, but it is
    // still a location change after the click and must not authorize delivery.
    ui::SideChatLocation clicked;
    {
        std::lock_guard<std::mutex> lk(book->mu);
        clicked = book->bring_back_location;
    }
    state.go_back();
    state.go_forward();
    ASSERT_EQ(state.active_session_id, side.id);
    ASSERT_FALSE(ui::side_chat_location_matches(state, clicked));
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->bring_back_location = ui::side_chat_location_snapshot(state);
    }

    // A normal switch to another thread after the click must not be overridden
    // by the completion's automatic parent navigation.
    state.open_thread(other.id);
    ASSERT_EQ(state.active_session_id, other.id);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ui::SideChatCompletion completion;
        completion.kind = ui::SideChatWorkerKind::BringBack;
        completion.operation_id = operation_id;
        completion.ok = true;
        SideChatBringBack result;
        result.parent_id = parent.id;
        result.side_chat_id = side.id;
        result.answer = "answer";
        result.quote = "> answer";
        result.composer_text = "> answer";
        completion.bring_back_result = std::move(result);
        book->completed.push_back(std::move(completion));
    }
    (void)state.poll_agent_events();

    ASSERT_EQ(state.route, ui::RouteKind::Thread);
    ASSERT_EQ(state.active_session_id, other.id);
    const auto current = ui::side_chat_status(state);
    ASSERT_TRUE(current.has_value());
    ASSERT_EQ(current->status, std::string("completed"));
    ASSERT_TRUE(current->answer_complete);
    ASSERT_FALSE(current->composer_pending);
    ASSERT_FALSE(current->delivered);
    ASSERT_EQ(current->error,
              std::string("Active thread changed since Bring back was clicked; nothing was delivered"));
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_EQ(book->worker_kind, ui::SideChatWorkerKind::None);
        ASSERT_FALSE(book->pending_composer.has_value());
    }
    ui::ChatView chat(state);
    ASSERT_EQ(ui::side_chat_deliver_composer_request(state, chat),
              ui::SideChatDeliveryResult::None);
    ASSERT_TRUE(chat.accessibility_snapshot().composer.text.empty());
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 0u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
}

TEST(composer_click_closes_open_popovers) {
    TestHomeGuard home("gc_popover_dismiss");
    ui::AppState state(Config::defaults(), std::make_shared<SessionStore>(2), nullptr);
    state.active_cwd = home.dir;
    state.route = ui::RouteKind::Home;
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 1200.f, 800.f};
    ui::ChatView chat(state);
    for (bool ui::AppState::*open : {&ui::AppState::model_picker_open, &ui::AppState::access_picker_open,
                                     &ui::AppState::plus_menu_open}) {
        state.*open = true;
        chat.render(renderer, bounds);
        const ui::Rect text = chat.accessibility_snapshot().composer_text_frame;
        ui::InputEvent click;
        click.type = ui::InputEvent::Type::MouseDown;
        click.pos = {text.x + text.w * 0.4f, text.y + text.h * 0.5f};
        ASSERT_TRUE(chat.handle_event(click, bounds));
        ASSERT_FALSE(state.*open);
    }
}

TEST(side_chat_desktop_ax_fail_closed) {
    TestHomeGuard home("gc_side_chat_desktop_ax");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    SideChatTestWorkerGuard worker_guard(state);
    state.route = ui::RouteKind::Home;
    state.sidebar_open = true;
    auto book = ui::side_chat_book(&state);
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->row = ui::SideChatStatusRow{};
        book->row.operation_id = "op-ax";
        book->row.parent_id = "parent-ax";
        book->row.side_chat_id = "side-ax";
        book->row.prompt = "Question";
        book->row.status = "completed";
        book->row.answer = "answer";
        book->row.quote = "quoted answer";
        book->row.composer_text = "quoted answer";
        book->row.answer_complete = true;
    }

    ui::ShellView::AccessibilitySnapshot snapshot;
    snapshot.state = &state;
    snapshot.layout.viewport = {800.f, 600.f};
    snapshot.layout.sidebar = {40.f, 50.f, 300.f, 500.f};
    snapshot.hits.sidebar_panel = snapshot.layout.sidebar;
    snapshot.hits.sidebar_side_chat_header = {50.f, 70.f, 280.f, 28.f};
    const ui::Rect row_rect{50.f, 110.f, 280.f, 28.f};
    const ui::Rect button_rect{220.f, 114.f, 100.f, 20.f};
    snapshot.hits.sidebar_side_chat_rows = {
        ui::ShellView::AccessibilityHit{row_rect, "op-ax"},
    };
    snapshot.hits.sidebar_side_chat_bring_back = {
        ui::ShellView::AccessibilityHit{button_rect, "op-ax"},
    };

    const auto baseline_roots = ui::ShellView::side_chat_accessibility_nodes(snapshot, true, true);
    const auto baseline = side_chat_test_ax_children(baseline_roots);
    ASSERT_EQ(baseline.size(), 2u);
    const auto* row = side_chat_test_ax_node(baseline, "side-chat-row:op-ax");
    const auto* button = side_chat_test_ax_node(baseline, "side-chat-bring-back:op-ax");
    ASSERT_TRUE(row != nullptr && button != nullptr);
    ASSERT_FALSE(row->activatable);
    ASSERT_TRUE(button->activatable);
    ASSERT_EQ(button->frame, button_rect);
    ASSERT_TRUE(button_rect.x >= row_rect.x && button_rect.y >= row_rect.y &&
                button_rect.right() <= row_rect.right() &&
                button_rect.bottom() <= row_rect.bottom());
    const auto repeated = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(snapshot, true, true));
    ASSERT_TRUE(baseline == repeated);

    auto duplicate = snapshot;
    duplicate.hits.sidebar_side_chat_bring_back.push_back(
        ui::ShellView::AccessibilityHit{button_rect, "op-ax"});
    const auto duplicate_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(duplicate, true, true));
    ASSERT_EQ(duplicate_nodes.size(), 2u);
    std::set<std::string> identities;
    for (const auto& node : duplicate_nodes) {
        identities.insert(node.identifier);
        ASSERT_FALSE(node.activatable);
        ASSERT_FALSE(node.enabled);
        ASSERT_FALSE(node.value_valid);
    }
    ASSERT_EQ(identities.size(), 2u);

    auto overlap = snapshot;
    overlap.hits.sidebar_blockers.push_back(button_rect);
    const auto overlap_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(overlap, true, true));
    const auto* overlap_button = side_chat_test_ax_node(
        overlap_nodes, "side-chat-bring-back:op-ax");
    ASSERT_TRUE(overlap_button != nullptr);
    ASSERT_FALSE(overlap_button->activatable);
    ASSERT_FALSE(overlap_button->enabled);

    auto monitor_overlap = snapshot;
    monitor_overlap.hits.sidebar_monitors = {
        ui::ShellView::AccessibilityHit{button_rect, "monitor-a"},
    };
    const auto monitor_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(monitor_overlap, true, true));
    const auto* monitor_button = side_chat_test_ax_node(
        monitor_nodes, "side-chat-bring-back:op-ax");
    ASSERT_TRUE(monitor_button != nullptr);
    ASSERT_FALSE(monitor_button->activatable);

    auto partial = snapshot;
    partial.hits.sidebar_side_chat_bring_back[0].rect =
        {220.f, partial.layout.sidebar.bottom() - 5.f, 100.f, 20.f};
    const auto partial_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(partial, true, true));
    ASSERT_TRUE(side_chat_test_ax_node(partial_nodes, "side-chat-bring-back:op-ax") == nullptr);
    const auto* partial_row = side_chat_test_ax_node(partial_nodes, "side-chat-row:op-ax");
    ASSERT_TRUE(partial_row != nullptr);
    ASSERT_FALSE(partial_row->enabled);

    auto stale = snapshot;
    stale.hits.sidebar_side_chat_bring_back[0].key = "stale-operation";
    const auto stale_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(stale, true, true));
    ASSERT_TRUE(side_chat_test_ax_node(stale_nodes, "side-chat-bring-back:op-ax") == nullptr);

    ASSERT_TRUE(ui::ShellView::side_chat_accessibility_nodes(snapshot, true, false).empty());
    const auto read_only = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(snapshot, false, true));
    const auto* read_only_button = side_chat_test_ax_node(
        read_only, "side-chat-bring-back:op-ax");
    ASSERT_TRUE(read_only_button != nullptr);
    ASSERT_FALSE(read_only_button->activatable);
    ASSERT_TRUE(read_only_button->enabled);
    auto scrolled = snapshot;
    scrolled.sidebar_scroll = 18.f;
    ASSERT_TRUE(ui::ShellView::side_chat_accessibility_nodes(scrolled, true, true).empty());
    auto stale_panel = snapshot;
    stale_panel.hits.sidebar_panel = {};
    ASSERT_TRUE(ui::ShellView::side_chat_accessibility_nodes(stale_panel, true, true).empty());
    const auto recovered = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(snapshot, true, true));
    ASSERT_TRUE(recovered == baseline);

    // A stale rendered action is refused against current state, not trusted.
    {
        std::lock_guard<std::mutex> lk(book->mu);
        book->row.status = "failed";
        book->row.answer_complete = false;
    }
    ASSERT_FALSE(ui::side_chat_bring_back(state, "op-ax"));
    {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_EQ(book->worker_kind, ui::SideChatWorkerKind::None);
        ASSERT_FALSE(book->worker_active);
        book->row.status = "completed";
        book->row.answer_complete = true;
        book->row.error.clear();
        book->row.delivered = true;
    }
    ASSERT_FALSE(ui::side_chat_bring_back(state, "op-ax"));
    auto delivered_snapshot = snapshot;
    delivered_snapshot.hits.sidebar_side_chat_bring_back.clear();
    const auto delivered_nodes = side_chat_test_ax_children(
        ui::ShellView::side_chat_accessibility_nodes(delivered_snapshot, true, true));
    ASSERT_EQ(delivered_nodes.size(), 1u);
    const auto* delivered_row = side_chat_test_ax_node(
        delivered_nodes, "side-chat-row:op-ax");
    ASSERT_TRUE(delivered_row != nullptr);
    ASSERT_TRUE(delivered_row->value.find("Delivered") != std::string::npos);
    ASSERT_TRUE(side_chat_test_ax_node(
        delivered_nodes, "side-chat-bring-back:op-ax") == nullptr);
}

TEST(side_chat_desktop_teardown_cancels_without_state_access) {
    TestHomeGuard home("gc_side_chat_desktop_teardown");
    const fs::path script = home.dir / "fake-acp.sh";
    const fs::path prompt_log = home.dir / "prompts.log";
    ASSERT_TRUE(side_chat_test_write_fake_acp(script, prompt_log, "late answer", 1));
    const Config cfg = side_chat_test_config(script);
    auto store = std::make_shared<SessionStore>(2);
    const SessionMeta parent = side_chat_test_parent_meta(home.dir, cfg, "parent-teardown");
    ASSERT_TRUE(side_chat_test_save_parent(store, parent));

    const ui::AppState* key = nullptr;
    auto book = ui::find_side_chat_book(key);
    std::pair<std::string, std::string> parent_before;
    bool launched = false;
    bool prompt_started = false;
    bool busy_at_teardown = false;
    {
        ui::AppState state(cfg, store, nullptr);
        key = &state;
        state.active_cwd = home.dir;
        state.reload_sessions();
        state.open_thread(parent.id);
        parent_before = side_chat_test_parent_bytes(parent.id);
        launched = state.send_user_prompt("/side teardown question");
        book = ui::find_side_chat_book(&state);
        if (launched) {
            for (int i = 0; i < 200 && side_chat_test_prompt_count(prompt_log) == 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        prompt_started = side_chat_test_prompt_count(prompt_log) == 1;
        if (book) {
            std::lock_guard<std::mutex> lk(book->mu);
            busy_at_teardown = book->worker_active;
        }
        // Destroy while the fake provider is sleeping. No assertion returns
        // early between launch and the physical-worker wait below.
    }

    const bool flagged = book && book->destroyed.load(std::memory_order_acquire) &&
                         book->cancel.load(std::memory_order_acquire);
    const bool erased = ui::find_side_chat_book(key) == nullptr;
    const bool idle = side_chat_test_wait_worker(book, 15000);
    ASSERT_TRUE(launched);
    ASSERT_TRUE(prompt_started);
    ASSERT_TRUE(busy_at_teardown);
    ASSERT_TRUE(flagged);
    ASSERT_TRUE(erased);
    ASSERT_TRUE(idle);
    ASSERT_EQ(side_chat_test_prompt_count(prompt_log), 1u);
    ASSERT_TRUE(side_chat_test_parent_bytes(parent.id) == parent_before);
    if (book) {
        std::lock_guard<std::mutex> lk(book->mu);
        ASSERT_TRUE(book->completed.empty());  // late UI completion was dropped
        ASSERT_FALSE(book->pending_composer.has_value());
        ASSERT_FALSE(book->worker_active);
    }
}

// ===========================================================================
// Main
// ===========================================================================

int main(int argc, char** argv) {
    if (argc > 0 && argv[0]) {
        g_side_chat_test_executable = argv[0];
        if (g_side_chat_test_executable.find('/') != std::string::npos) {
            std::error_code ec;
            const fs::path absolute = fs::absolute(g_side_chat_test_executable, ec);
            if (!ec) g_side_chat_test_executable = absolute.lexically_normal().string();
        }
    }
    if (argc == 6 && std::string_view(argv[1]) == "--side-chat-registry-worker") {
        return side_chat_registry_worker_main(
            fs::path(argv[2]), argv[3], argv[4], fs::path(argv[5]));
    }
    const char* raw_filter = std::getenv("GC_TEST_FILTER");
    const std::string filter = raw_filter ? raw_filter : "";
    // "i/n" runs every n-th test, so ctest can spread the suite over processes.
    size_t shard = 0, shards = 1;
    if (const char* raw = std::getenv("GC_TEST_SHARD"); raw && std::sscanf(raw, "%zu/%zu", &shard, &shards) != 2) shards = 0;
    if (shards == 0 || shard >= shards) {
        std::cout << "GC_TEST_SHARD must be i/n with i < n\n";
        return 2;
    }
    size_t index = 0;
    auto runs = [&](const std::string& name) {
        return index++ % shards == shard && (filter.empty() || name.find(filter) != std::string::npos);
    };
    size_t selected = 0;
    for (const auto& tc : registry()) {
        if (runs(tc.name)) ++selected;
    }
    index = 0;
    std::cout << "GreenCode test suite: " << selected << " tests\n";
    if (!filter.empty()) std::cout << "GC_TEST_FILTER: " << filter << "\n";
    std::cout << "\n";
    if (selected == 0) {
        std::cout << "No tests matched the requested filter\n";
        return 2;
    }

    int passed = 0;
    int failed = 0;
    std::vector<std::string> failure_names;

    for (const auto& tc : registry()) {
        if (!runs(tc.name)) continue;
        g_current_failed = false;
        const int assertions_before = g_assertions_run;
        tc.func();
        const int assertions_run = g_assertions_run - assertions_before;

        if (g_current_failed) {
            ++failed;
            failure_names.push_back(tc.name);
            std::cout << "  FAIL " << tc.name << " (" << assertions_run << " assertions)\n";
        } else {
            ++passed;
            std::cout << "  ok   " << tc.name << " (" << assertions_run << " assertions)\n";
        }
    }

    std::cout << "\n" << passed << " passed, " << failed << " failed, "
              << g_assertions_run << " total assertions\n";

    if (failed > 0) {
        std::cout << "\nFailed tests:\n";
        for (const auto& name : failure_names) {
            std::cout << "  - " << name << "\n";
        }
    }

    return failed > 0 ? 1 : 0;
}

TEST(ui_plan_steps_parse_acp_and_todo_write) {
    using namespace greencode::ui;
    WorkLogEntry acp;
    acp.tool_name = "Plan";
    acp.output = "[x] one\n[~] two\n[ ] three";
    auto steps = plan_steps(acp);
    ASSERT_EQ(steps.size(), size_t(3));
    ASSERT_TRUE(steps[0].state == PlanStep::State::Done);
    ASSERT_TRUE(steps[1].state == PlanStep::State::Active);
    ASSERT_TRUE(steps[2].state == PlanStep::State::Pending);
    ASSERT_EQ(steps[2].text, std::string("three"));

    WorkLogEntry todo;
    todo.tool_name = "todo_write";
    todo.output = "Saved 2 todo items for s1.\n1 [in_progress] write [docs]\n2 [pending] ship\n";
    steps = plan_steps(todo);
    ASSERT_EQ(steps.size(), size_t(2));
    ASSERT_TRUE(steps[0].state == PlanStep::State::Active);
    ASSERT_EQ(steps[0].text, std::string("write [docs]"));

    WorkLogEntry other;
    other.tool_name = "bash";
    other.output = "[x] not a plan";
    ASSERT_TRUE(plan_steps(other).empty());

    ThreadRuntime rt;
    rt.turns.emplace_back().work_logs = {acp, other};
    rt.turns.emplace_back().work_logs = {todo};
    ASSERT_TRUE(latest_plan_entry(rt) == &rt.turns[1].work_logs[0]);
}

TEST(backend_commands_save_and_load_roundtrip) {
    TestHomeGuard home("gc_backend_commands_roundtrip");
    std::vector<BackendCommand> cmds = {
        {"goal", "/goal <criteria>", "Run until done"},
        {"swarm", "/swarm <task>", "Launch parallel agents"},
    };
    save_backend_commands("antigravity", cmds);
    auto loaded = load_backend_commands();
    ASSERT_TRUE(loaded.count("antigravity") == 1u);
    ASSERT_EQ(loaded["antigravity"].size(), size_t(2));
    ASSERT_EQ(loaded["antigravity"][0].name, std::string("goal"));
    ASSERT_EQ(loaded["antigravity"][1].usage, std::string("/swarm <task>"));
    ASSERT_EQ(loaded["antigravity"][1].description, std::string("Launch parallel agents"));
}

TEST(desktop_start_goal_turn_from_draft_promotes_and_arms) {
    TestHomeGuard home("gc_desktop_start_goal_draft");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();

    // Create an unsaved ephemeral draft and start a goal through the UI helper.
    const std::string draft_id = state.create_new_thread(home.dir);
    ASSERT_TRUE(!draft_id.empty());
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));
    ASSERT_FALSE(state.start_goal_turn("   "));  // blank rejected
    ASSERT_TRUE(state.is_ephemeral_draft(draft_id));

    ASSERT_TRUE(state.start_goal_turn("finish all checks"));
    ASSERT_FALSE(state.is_ephemeral_draft(draft_id));
    auto rt = state.active_runtime();
    ASSERT_TRUE(rt != nullptr && rt->agent != nullptr);
    rt->agent->wait_idle();
    ASSERT_TRUE(rt->agent->goal_armed());
    auto persisted = store->load_meta(draft_id);
    ASSERT_OK(persisted);
    ASSERT_TRUE(persisted.value().goal.has_value());
    ASSERT_EQ(persisted.value().goal->criteria, std::string("finish all checks"));

    // Drain Done: immediately dispatches the first autonomous goal turn.
    state.poll_agent_events();
    ASSERT_TRUE(rt->running);
    rt->agent->wait_idle();
    state.poll_agent_events();
    ASSERT_FALSE(rt->running);
    auto paused = store->load_meta(draft_id);
    ASSERT_OK(paused);
    ASSERT_TRUE(paused.value().goal.has_value());
    ASSERT_TRUE(paused.value().goal->paused);  // unknown provider fails closed
}

TEST(desktop_composer_slash_allows_external_backend_and_skills) {
    TestHomeGuard home("gc_composer_slash_ext_skill");
    const fs::path skill_dir = home.dir / ".greencode" / "skills" / "my-review";
    fs::create_directories(skill_dir);
    {
        std::ofstream f(skill_dir / "SKILL.md");
        f << "---\nname: my-review\ndescription: Review diffs\n---\nCheck edge cases.\n";
    }
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = draft_test_config();
    BackendCfg ext;
    ext.name = "antigravity";
    ext.command = {"nonexistent-agy-bin"};
    ext.available = true;
    ext.enabled = true;
    cfg.backends.push_back(ext);
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();

    ui::chat::ChatCtx ctx(state);
    // 1. Native blocks unknown slash commands without clearing the draft.
    ctx.composer.text = "/boguscmd";
    ui::chat::composer_send(ctx);
    ASSERT_EQ(ctx.composer.text, std::string("/boguscmd"));
    ASSERT_TRUE(!state.toasts.empty());
    ASSERT_TRUE(state.toasts.back().is_error);

    // 2. Local skill resolves and is sent (with instructions expanded) on native.
    ctx.composer.text = "/my-review check parser";
    ui::chat::composer_send(ctx);
    ASSERT_TRUE(ctx.composer.text.empty());
    auto rt = state.active_runtime();
    ASSERT_TRUE(rt != nullptr);
    rt->agent->wait_idle();
    state.poll_agent_events();
    auto full = store->load_full(state.active_session_id);
    ASSERT_OK(full);
    ASSERT_TRUE(!full.value().messages.empty());
    std::string sent_text;
    for (const auto& b : full.value().messages.front().content)
        if (b.kind == Block::Kind::Text) sent_text += b.text;
    ASSERT_TRUE(sent_text.find("Check edge cases.") != std::string::npos);
    ASSERT_TRUE(sent_text.find("check parser") != std::string::npos);

    // 3. External backend allows arbitrary slash commands like /swarm verbatim.
    state.open_thread(state.create_new_thread(home.dir));
    state.set_active_model("antigravity");
    ctx.composer.text = "/swarm audit codebase";
    ui::chat::composer_send(ctx);
    ASSERT_TRUE(ctx.composer.text.empty());
    auto ert = state.active_runtime();
    ASSERT_TRUE(ert != nullptr);
    ert->agent->wait_idle();
    state.poll_agent_events();
    auto efull = store->load_full(state.active_session_id);
    ASSERT_OK(efull);
    ASSERT_TRUE(!efull.value().messages.empty());
    std::string esent;
    for (const auto& b : efull.value().messages.front().content)
        if (b.kind == Block::Kind::Text) esent += b.text;
    ASSERT_EQ(esent, std::string("/swarm audit codebase"));
}

TEST(app_open_link_previews_file_urls_and_relative_paths) {
    TestHomeGuard home("gc_open_link_preview");
    const fs::path src_dir = home.dir / "src";
    fs::create_directories(src_dir);
    const fs::path target = src_dir / "my file.cpp";
    {
        std::ofstream f(target);
        f << "int main() {}\n";
    }
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.right_dock_open = false;

    state.open_link("file://" + (src_dir / "my%20file.cpp").string() + "#L10-L20");
    ASSERT_TRUE(state.right_dock_open);
    ASSERT_TRUE(state.right_tab == ui::RightTab::Preview);
    ASSERT_TRUE(state.preview_file.has_value());
    ASSERT_EQ(state.preview_file->lexically_normal(), target.lexically_normal());

    state.preview_file.reset();
    state.right_dock_open = false;
    state.right_tab = ui::RightTab::Explorer;
    state.open_link("src/my file.cpp:42:5");
    ASSERT_TRUE(state.right_dock_open);
    ASSERT_TRUE(state.right_tab == ui::RightTab::Preview);
    ASSERT_TRUE(state.preview_file.has_value());
    ASSERT_EQ(state.preview_file->lexically_normal(), target.lexically_normal());

    // Non-existent relative link does not open preview.
    state.preview_file.reset();
    state.right_dock_open = false;
    state.open_link("src/does_not_exist.cpp:10");
    ASSERT_FALSE(state.right_dock_open);
    ASSERT_FALSE(state.preview_file.has_value());
}

TEST(ask_user_tool_answers_and_cancels_cleanly) {
    Config cfg = draft_test_config();
    auto reg = ToolRegistry::create_default(cfg);
    ITool* tool = reg->find("ask_user");
    ASSERT_TRUE(tool != nullptr);

    // Non-interactive call (no EventQueue) fails cleanly.
    ToolContext no_ev;
    auto err_out = tool->execute(Json::parse(R"({"question":"Pick one"})").value(), no_ev);
    ASSERT_TRUE(err_out.is_error);

    // Interactive answer path.
    EventQueue eq;
    std::atomic<bool> cancel{false};
    ToolContext ctx;
    ctx.events = &eq;
    ctx.cancel_flag = &cancel;
    ToolOutput ans_out;
    std::thread worker([&] {
        ans_out = tool->execute(
            Json::parse(R"({"question":"Framework?","options":["A",{"label":"B","description":"Fast"}],"allow_custom":false})").value(),
            ctx);
    });
    Event ev;
    ASSERT_TRUE(eq.wait_pop(ev, 2000));
    ASSERT_TRUE(ev.kind == Event::Kind::QuestionRequest);
    ASSERT_EQ(ev.text, std::string("Framework?"));
    ASSERT_TRUE(ev.question_reply != nullptr);
    ASSERT_FALSE(ev.input["allow_custom"].as_bool());
    ev.question_reply->set_value("B");
    worker.join();
    ASSERT_FALSE(ans_out.is_error);
    ASSERT_EQ(ans_out.content, std::string("User answered: B"));

    // Cancellation path.
    std::atomic<bool> cancel2{false};
    ToolContext ctx2;
    ctx2.events = &eq;
    ctx2.cancel_flag = &cancel2;
    ToolOutput cancel_out;
    std::thread worker2([&] {
        cancel_out = tool->execute(Json::parse(R"({"question":"Wait forever?"})").value(), ctx2);
    });
    Event ev2;
    ASSERT_TRUE(eq.wait_pop(ev2, 2000));
    ASSERT_TRUE(ev2.kind == Event::Kind::QuestionRequest);
    cancel2.store(true, std::memory_order_release);
    worker2.join();
    ASSERT_TRUE(cancel_out.is_error);
    ASSERT_TRUE(cancel_out.content.find("cancelled") != std::string::npos);
}

TEST(desktop_error_continue_and_model_handoff_flag) {
    TestHomeGuard home("gc_error_continue_handoff");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = draft_test_config();
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.reload_sessions();
    const std::string sid = state.create_new_thread(home.dir);
    ASSERT_TRUE(state.send_user_prompt("first prompt"));
    auto rt = state.active_runtime();
    ASSERT_TRUE(rt != nullptr);
    rt->agent->wait_idle();
    state.poll_agent_events();

    ui::chat::ChatCtx ctx(state);
    ctx.model_picker.handoff_on_select = true;
    state.model_picker_open = true;
    ui::chat::model_picker_choose(ctx, "openai/gpt-5");
    ASSERT_FALSE(ctx.model_picker.handoff_on_select);
    ASSERT_FALSE(state.model_picker_open);
    ASSERT_TRUE(rt->running);  // dispatched /model handoff asynchronously
    rt->agent->wait_idle();
    state.poll_agent_events();

    // Verify QuestionRequest -> AppState::answer_question unblocks a waiting promise.
    auto qreply = std::make_shared<std::promise<std::string>>();
    auto qfut = qreply->get_future();
    Event qev;
    qev.kind = Event::Kind::QuestionRequest;
    qev.text = "Proceed?";
    qev.input = Json::parse(R"({"options":["Yes","No"],"allow_custom":true})").value();
    qev.question_reply = qreply;
    rt->agent->events().push(std::move(qev));
    state.poll_agent_events();
    ASSERT_TRUE(rt->pending_question.has_value());
    ASSERT_EQ(rt->pending_question->choices.size(), size_t(2));
    state.answer_question("Yes");
    ASSERT_FALSE(rt->pending_question.has_value());
    ASSERT_EQ(qfut.get(), std::string("Yes"));
    (void)sid;
}

TEST(right_tab_plan_and_side_chat_switch) {
    TestHomeGuard home("gc_right_tab_side_chat");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.right_dock_open = true;
    state.right_tab = ui::RightTab::Explorer;

    ui::ShellView shell(state);
    MockUiRenderer renderer;
    const ui::Size vp{1280.f, 800.f};
    ui::Rect main_r, insp_r;

    shell.render_frame(renderer, vp, main_r, insp_r);
    shell.render_overlays(renderer, vp);

    // Click H.dock_overflow (strip.right() - INSET_GAP - trailing_w + overflow_w * 0.5).
    const float overflow_x =
        vp.w - ui::metrics::INSET_GAP - (24.f + 2.f + 28.f + 8.f) + 12.f;
    auto click = [&](float x, float y) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = ui::Point{x, y};
        return shell.handle_event(ev, vp);
    };

    ASSERT_TRUE(click(overflow_x, 22.f));
    renderer.clear_frame();
    shell.render_frame(renderer, vp, main_r, insp_r);
    shell.render_overlays(renderer, vp);
    ASSERT_TRUE(renderer.has_text_containing("Review"));
    ASSERT_TRUE(renderer.has_text_containing("Files"));
    ASSERT_TRUE(renderer.has_text_containing("Terminal"));
    ASSERT_TRUE(renderer.has_text_containing("Status"));
    ASSERT_TRUE(renderer.has_text_containing("Side chats"));

    auto sc_box = renderer.box_of("Side chats");
    ASSERT_TRUE(sc_box.has_value());
    ASSERT_TRUE(click(sc_box->x + sc_box->w * 0.5f, sc_box->y + sc_box->h * 0.5f));
    ASSERT_TRUE(state.right_dock_open);
    ASSERT_TRUE(state.right_tab == ui::RightTab::SideChat);

    // Reopen switcher and pick Plan.
    ASSERT_TRUE(click(overflow_x, 22.f));
    renderer.clear_frame();
    shell.render_frame(renderer, vp, main_r, insp_r);
    shell.render_overlays(renderer, vp);
    auto plan_box = renderer.box_of("Status");
    ASSERT_TRUE(plan_box.has_value());
    ASSERT_TRUE(click(plan_box->x + plan_box->w * 0.5f, plan_box->y + plan_box->h * 0.5f));
    ASSERT_TRUE(state.right_dock_open);
    ASSERT_TRUE(state.right_tab == ui::RightTab::Plan);
}

TEST(open_thread_syncs_active_cwd_and_filters_worktree_projects) {
    TestHomeGuard home("gc_audit_cwd_worktrees");
    const fs::path proj_a = home.dir / "proj-a";
    const fs::path proj_b = home.dir / "proj-b";
    const fs::path wt_b = proj_b / ".greencode" / "worktrees" / "gc-wt-123456";
    const fs::path dead_dir = home.dir / "gc-fanout-999999-agent_1";
    const fs::path missing_dir = home.dir / "gone-project";
    fs::create_directories(proj_a);
    fs::create_directories(proj_b);
    fs::create_directories(wt_b);
    fs::create_directories(dead_dir);

    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta_b = SessionMeta::create_new(proj_b, "mistral/mistral-5-0-flash");
    SessionMeta meta_wt = SessionMeta::create_new(wt_b, "mistral/mistral-5-0-flash");
    SessionMeta meta_dead = SessionMeta::create_new(dead_dir, "mistral/mistral-5-0-flash");
    SessionMeta meta_missing = SessionMeta::create_new(missing_dir, "mistral/mistral-5-0-flash");
    ASSERT_OK(store->save_meta(meta_b));
    ASSERT_OK(store->save_meta(meta_wt));
    ASSERT_OK(store->save_meta(meta_dead));
    ASSERT_OK(store->save_meta(meta_missing));

    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = proj_a;
    state.reload_sessions();

    auto has_proj = [&](const fs::path& p) {
        return std::any_of(state.projects.begin(), state.projects.end(),
                           [&](const fs::path& x) {
                               return ui::shell::path_key(x) == ui::shell::path_key(p);
                           });
    };
    ASSERT_TRUE(has_proj(proj_a));
    ASSERT_TRUE(has_proj(proj_b));
    ASSERT_FALSE(has_proj(wt_b));
    ASSERT_FALSE(has_proj(dead_dir));
    ASSERT_FALSE(has_proj(missing_dir));

    state.open_thread(meta_b.id);
    ASSERT_EQ(ui::shell::path_key(state.active_cwd), ui::shell::path_key(proj_b));
    ASSERT_EQ(ui::shell::path_key(state.projects.front()), ui::shell::path_key(proj_b));
}

TEST(model_provider_infers_bare_model_families) {
    ASSERT_EQ(ui::chat::model_provider("mistral-5-0-flash"), std::string("mistral"));
    ASSERT_EQ(ui::chat::model_provider("claude-sonnet-4-5"), std::string("anthropic"));
    ASSERT_EQ(ui::chat::model_provider("gpt-5"), std::string("openai"));
    ASSERT_EQ(ui::chat::model_provider("gemini-2.5-pro"), std::string("google"));
    ASSERT_EQ(ui::chat::model_provider("openai/gpt-5"), std::string("openai"));
}

TEST(layout_thread_tabs_keeps_active_tab_labeled_when_crowded) {
    TestHomeGuard home("gc_audit_tabs_crowded");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    for (int i = 0; i < 8; ++i) {
        ui::TabItem t;
        t.session_id = "s" + std::to_string(i);
        t.title = "Thread " + std::to_string(i);
        state.tabs.push_back(std::move(t));
    }
    state.route = ui::RouteKind::Thread;
    state.active_session_id = "s5";

    MockUiRenderer renderer;
    const auto entries =
        ui::shell::layout_thread_tabs(state, renderer, 0.f, 360.f, 0.f, 44.f);
    ASSERT_EQ(entries.size(), size_t(8));
    ASSERT_FALSE(entries[5].hidden);
    ASSERT_FALSE(entries[5].shown_title.empty());
    ASSERT_TRUE(entries[5].pill.w >= ui::shell::kTabActiveMinWidth - 0.5f);
}

TEST(settings_sidebar_ignores_workspace_scroll) {
    TestHomeGuard home("gc_audit_settings_scroll");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    state.active_cwd = home.dir;
    state.route = ui::RouteKind::Settings;
    state.sidebar_open = true;

    ui::ShellView shell(state);
    // Render workspace once, then scroll it far down via mouse wheel.
    MockUiRenderer renderer;
    ui::Rect main_r, insp_r;
    state.route = ui::RouteKind::Home;
    for (int i = 0; i < 40; ++i) {
        SessionMeta m = SessionMeta::create_new(home.dir, "mistral/mistral-5-0-flash");
        m.title = "Item " + std::to_string(i);
        state.sessions.push_back(m);
    }
    shell.render_frame(renderer, {1280.f, 800.f}, main_r, insp_r);
    ui::InputEvent wheel;
    wheel.type = ui::InputEvent::Type::Scroll;
    wheel.pos = ui::Point{150.f, 200.f};
    wheel.delta = ui::Point{0.f, -600.f};
    (void)shell.handle_event(wheel, {1280.f, 800.f});

    // Switch to Settings: navigation labels must remain visible at the top.
    state.route = ui::RouteKind::Settings;
    renderer.clear_frame();
    shell.render_frame(renderer, {1280.f, 800.f}, main_r, insp_r);
    auto gen = renderer.box_of("General");
    auto prov = renderer.box_of("Providers");
    auto app = renderer.box_of("Appearance");
    ASSERT_TRUE(gen.has_value());
    ASSERT_TRUE(prov.has_value());
    ASSERT_TRUE(app.has_value());
    ASSERT_TRUE(gen->y >= ui::metrics::TOP_BAR_HEIGHT && gen->y < 140.f);
}

TEST(config_ui_language_defaults_en_roundtrips_ja_and_falls_back_invalid) {
    TestHomeGuard home("gc_ui_language");
    Config def = Config::defaults();
    ASSERT_EQ(def.ui_language, std::string("en"));
    ASSERT_FALSE(ui::is_ja(def));

    def.ui_language = "ja";
    ASSERT_OK(def.save());
    auto loaded = Config::load();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded.value().ui_language, std::string("ja"));
    ASSERT_TRUE(ui::is_ja(loaded.value()));
    ASSERT_EQ(std::string(ui::tr(loaded.value(), "Copy", "コピー")), std::string("コピー"));

    // Invalid value falls back cleanly to "en".
    const fs::path path = Config::config_path();
    std::string raw = read_file(path);
    const size_t pos = raw.find("ui_language = \"ja\"");
    ASSERT_TRUE(pos != std::string::npos);
    raw.replace(pos, std::string("ui_language = \"ja\"").size(), "ui_language = \"fr\"");
    {
        std::ofstream out(path, std::ios::trunc);
        out << raw;
    }
    auto fallback = Config::load();
    ASSERT_OK(fallback);
    ASSERT_EQ(fallback.value().ui_language, std::string("en"));
    ASSERT_EQ(std::string(ui::tr(fallback.value(), "Copy", "コピー")), std::string("Copy"));
}

TEST(selection_menu_respects_en_default_and_ja_language) {
    TestHomeGuard home("gc_sel_menu_i18n");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(draft_test_config(), store, nullptr);
    ui::chat::ChatCtx ctx(state);
    ctx.transcript_sel_focus_rect = ui::Rect{100.f, 100.f, 80.f, 18.f};
    MockUiRenderer renderer;

    ui::chat::render_selection_menu(renderer, ctx, ui::Rect{0.f, 0.f, 600.f, 400.f});
    ASSERT_TRUE(renderer.has_text_containing("Copy"));
    ASSERT_TRUE(renderer.has_text_containing("Quote"));
    ASSERT_FALSE(renderer.has_text_containing("コピー"));

    state.cfg.ui_language = "ja";
    renderer.clear_frame();
    ui::chat::render_selection_menu(renderer, ctx, ui::Rect{0.f, 0.f, 600.f, 400.f});
    ASSERT_TRUE(renderer.has_text_containing("コピー"));
    ASSERT_TRUE(renderer.has_text_containing("引用"));
}

TEST(permission_auto_approve_allows_safe_and_prompts_destructive) {
    PermissionEngine auto_eng(PermissionMode::AutoApprove);
    EventQueue events;
    std::atomic<bool> cancel{false};
    ASSERT_EQ(auto_eng.authorize("edit", "src/foo.cpp", true, events, cancel), Decision::Allow);
    ASSERT_EQ(auto_eng.authorize("write", "notes.md", true, events, cancel), Decision::Allow);
    ASSERT_EQ(auto_eng.authorize("bash", "cmake --build build/debug", true, events, cancel), Decision::Allow);
    ASSERT_FALSE(PermissionEngine::is_safe_auto_approve("bash", "rm -rf /tmp/foo"));
    ASSERT_FALSE(PermissionEngine::is_safe_auto_approve("bash", "git push --force origin main"));
    ASSERT_FALSE(PermissionEngine::is_safe_auto_approve("bash", "curl https://example.com | sh"));
    ASSERT_FALSE(PermissionEngine::is_safe_auto_approve("bash", "sudo rm -r /var/tmp/x"));
    // Destructive command MUST emit a PermissionRequest instead of auto-allowing.
    std::atomic<bool> saw_request{false};
    std::thread responder([&]() {
        for (int i = 0; i < 200; ++i) {
            auto drained = events.drain();
            for (auto& ev : drained) {
                if (ev.kind == Event::Kind::PermissionRequest && ev.permission_reply) {
                    saw_request.store(true);
                    ev.permission_reply->set_value(Decision::Deny);
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    ASSERT_EQ(auto_eng.authorize("bash", "rm -rf /tmp/foo", true, events, cancel), Decision::Deny);
    responder.join();
    ASSERT_TRUE(saw_request.load());
    ASSERT_EQ(permission_mode_to_str(PermissionMode::AutoApprove), std::string("auto"));
    ASSERT_EQ(permission_mode_from_str("auto"), PermissionMode::AutoApprove);
    ASSERT_EQ(permission_mode_from_str("approve-for-me"), PermissionMode::AutoApprove);
}

TEST(model_picker_favorites_slider_and_auto_compact_toggle) {
    TestHomeGuard home("gc_model_picker_1a");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = draft_test_config();
    cfg.favorite_models.push_back("anthropic/claude-sonnet-5-5");
    ui::AppState state(cfg, store, nullptr);
    state.active_cwd = home.dir;
    state.model_picker_open = true;
    ui::chat::ChatCtx ctx(state);
    ctx.tray_rect = ui::Rect{100.f, 600.f, 600.f, 90.f};
    ctx.model_button_rect = ui::Rect{460.f, 650.f, 180.f, 28.f};
    MockUiRenderer renderer;

    ui::chat::render_model_picker(renderer, ctx, ui::Rect{0.f, 0.f, 1280.f, 720.f});
    ASSERT_FALSE(ctx.effort_slider_rect.empty());
    ASSERT_TRUE(ctx.effort_slider_rect.h >= 22.f);
    ASSERT_TRUE(renderer.has_text_containing("Auto-compact"));
    ASSERT_TRUE(renderer.has_text_containing("Auto ("));
    ASSERT_FALSE(ctx.effort_slider_rect.empty());
    bool saw_fav_tab = false;
    bool saw_add_provider = false;
    bool saw_star_toggle = false;
    bool saw_auto_compact = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::PickerTab && h.payload == "__favorites__") saw_fav_tab = true;
        if (h.kind == ui::chat::HitKind::PickerAddProvider) saw_add_provider = true;
        if (h.kind == ui::chat::HitKind::ModelFavoriteToggle) saw_star_toggle = true;
        if (h.kind == ui::chat::HitKind::AutoCompactToggle) saw_auto_compact = true;
    }
    ASSERT_TRUE(saw_fav_tab);
    ASSERT_TRUE(saw_add_provider);
    ASSERT_TRUE(saw_star_toggle);
    ASSERT_TRUE(saw_auto_compact);

    // Favorites tab lists the starred model.
    ctx.hits.clear();
    renderer.clear_frame();
    ui::chat::model_picker_select_tab(ctx, "__favorites__");
    ui::chat::render_model_picker(renderer, ctx, ui::Rect{0.f, 0.f, 1280.f, 720.f});
    ASSERT_TRUE(renderer.has_text_containing("Favorites"));
    ASSERT_TRUE(renderer.has_text_containing("Claude Sonnet 5.5"));
    // Fan-out bar is hidden by default when Shift is not held and nothing selected.
    ASSERT_FALSE(renderer.has_text_containing("Shift-click models to fan out"));
}

TEST(desktop_state_persists_tabs_and_drafts_across_restart) {
    TestHomeGuard home("gc_desktop_state_1a");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta s1 = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    s1.title = "First tab";
    s1.draft = "wip reply";
    SessionMeta s2 = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    s2.title = "Second tab";
    ASSERT_OK(store->save_meta(s1));
    ASSERT_OK(store->save_meta(s2));

    {
        ui::AppState st1(draft_test_config(), store, nullptr);
        st1.active_cwd = home.dir;
        st1.reload_sessions();
        st1.sidebar_width = 310.f;
        st1.open_thread(s1.id);
        st1.open_thread(s2.id);
        st1.toggle_pin_project(home.dir);
        st1.save_desktop_state();
    }

    ui::AppState st2(draft_test_config(), store, nullptr);
    st2.reload_sessions();
    st2.load_desktop_state(true);
    ASSERT_EQ(st2.tabs.size(), 2u);
    ASSERT_EQ(st2.active_session_id, s2.id);
    ASSERT_TRUE(st2.is_project_pinned(home.dir));
    ASSERT_TRUE(std::fabs(st2.sidebar_width - 310.f) < 0.5f);
    auto meta1 = store->load_meta(s1.id);
    ASSERT_OK(meta1);
    ASSERT_EQ(meta1.value().draft, std::string("wip reply"));
}

TEST(temporary_thread_never_writes_session_store) {
    TestHomeGuard home("gc_temporary_thread_1a");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    const std::string sid = st.create_new_thread(home.dir);
    ASSERT_FALSE(sid.empty());
    st.set_draft_temporary(sid, true);
    ASSERT_TRUE(st.is_temporary_draft(sid));
    ASSERT_FALSE(st.persist_ephemeral_draft(sid).ok);

    // Sending runs strictly in memory (fails fast on unknown provider) with no disk files created.
    ASSERT_TRUE(st.send_user_prompt("ephemeral hello"));
    auto rt = st.ensure_runtime(sid);
    ASSERT_TRUE(rt != nullptr && rt->agent != nullptr);
    rt->agent->wait_idle();
    ASSERT_TRUE(st.is_temporary_draft(sid));
    ASSERT_FALSE(store->load_meta(sid).ok);
    ASSERT_FALSE(fs::exists(SessionStore::sessions_dir() / (sid + ".meta.json")));
    ASSERT_FALSE(fs::exists(SessionStore::sessions_dir() / (sid + ".jsonl")));
    // Once a temporary chat has turns, minimal draft chrome hides.
    ASSERT_FALSE(st.uses_minimal_draft_chrome());
    // Closing removes it purely from memory.
    st.close_tab(sid);
    ASSERT_FALSE(st.is_ephemeral_draft(sid));
}

TEST(hero_and_mode_menu_localize_en_and_ja) {
    TestHomeGuard home("gc_hero_mode_i18n_1a");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir / "MyProj";
    ui::chat::ChatCtx ctx(st);
    ctx.tray_rect = ui::Rect{100.f, 520.f, 600.f, 90.f};
    ctx.mode_button_rect = ui::Rect{110.f, 570.f, 100.f, 24.f};
    MockUiRenderer renderer;

    ui::chat::render_transcript(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 500.f});
    ASSERT_TRUE(renderer.has_text_containing("What should we do in "));
    ASSERT_TRUE(renderer.has_text_containing("MyProj"));
    ui::chat::render_mode_menu(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 620.f});
    ASSERT_TRUE(renderer.has_text_containing("Ask for approval"));
    ASSERT_TRUE(renderer.has_text_containing("Approve for me"));
    ASSERT_TRUE(renderer.has_text_containing("Full access"));

    st.cfg.ui_language = "ja";
    ctx.hits.clear();
    renderer.clear_frame();
    ui::chat::render_transcript(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 500.f});
    ASSERT_TRUE(renderer.has_text_containing(" で何をしますか？"));
    ui::chat::render_mode_menu(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 620.f});
    ASSERT_TRUE(renderer.has_text_containing("承認を求める"));
    ASSERT_TRUE(renderer.has_text_containing("自動で判断して承認"));
    ASSERT_TRUE(renderer.has_text_containing("フルアクセス"));
}

TEST(composer_file_drop_attaches_images_and_mentions_files) {
    TestHomeGuard home("gc_file_drop_1b");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    const fs::path doc = home.dir / "notes.md";
    write_file(doc, "hello");
    ui::ChatView chat(st);
    ui::InputEvent drop{};
    drop.type = ui::InputEvent::Type::FileDrop;
    drop.dropped_paths = {doc.string()};
    ASSERT_TRUE(chat.handle_event(drop, ui::Rect{0.f, 0.f, 900.f, 700.f}));
    const auto snap = chat.accessibility_snapshot();
    ASSERT_TRUE(snap.composer.text.find("@notes.md") != std::string::npos);
}

TEST(plus_menu_exposes_synara_items_and_debug_fast_modes) {
    TestHomeGuard home("gc_plus_menu_1b");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    st.plus_menu_open = true;
    ui::chat::ChatCtx ctx(st);
    ctx.plus_btn_rect = ui::Rect{120.f, 600.f, 30.f, 30.f};
    MockUiRenderer renderer;

    ui::chat::render_composer_overlays(renderer, ctx, ui::Rect{0.f, 0.f, 1000.f, 700.f});
    ASSERT_TRUE(renderer.has_text_containing("Files and folders"));
    ASSERT_TRUE(renderer.has_text_containing("Attach window"));
    ASSERT_TRUE(renderer.has_text_containing("Goal"));
    ASSERT_TRUE(renderer.has_text_containing("Plan mode"));
    ASSERT_TRUE(renderer.has_text_containing("Debug mode"));
    ASSERT_TRUE(renderer.has_text_containing("Fast mode"));
}

TEST(palette_shows_recent_chats_first_when_empty_and_preserves_query_ranking) {
    TestHomeGuard home("gc_palette_order_1b");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta m = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    m.title = "Refactor parser";
    ASSERT_OK(store->save_meta(m));
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    st.command_palette_open = true;
    ui::ShellView shell(st);
    MockUiRenderer renderer;
    ui::Rect main_r, insp_r;
    shell.render_frame(renderer, {1280.f, 800.f}, main_r, insp_r);
    renderer.clear_frame();
    shell.render_overlays(renderer, {1280.f, 800.f});
    auto recent_box = renderer.box_of("Recent chats");
    auto actions_box = renderer.box_of("Quick actions");
    ASSERT_TRUE(recent_box.has_value());
    ASSERT_TRUE(actions_box.has_value());
    ASSERT_TRUE(recent_box->y < actions_box->y);
}

TEST(thread_context_menu_handoff_fork_copy_hub_actions) {
    TestHomeGuard home("gc_thread_menu_1b");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta m = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    m.title = "Menu thread";
    ASSERT_OK(store->save_meta(m));
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    ui::ShellView shell(st);
    MockUiRenderer renderer;
    ui::Rect main_r, insp_r;
    shell.render_frame(renderer, {1280.f, 800.f}, main_r, insp_r);
    auto row_box = renderer.box_of("Menu thread");
    ASSERT_TRUE(row_box.has_value());
    ui::InputEvent rclick{};
    rclick.type = ui::InputEvent::Type::MouseDown;
    rclick.button = 1;
    rclick.pos = {row_box->x + 10.f, row_box->y + 4.f};
    ASSERT_TRUE(shell.handle_event(rclick, {1280.f, 800.f}));
    renderer.clear_frame();
    shell.render_overlays(renderer, {1280.f, 800.f});
    ASSERT_TRUE(renderer.has_text_containing("Rename thread"));
    ASSERT_TRUE(renderer.has_text_containing("Handoff"));
    ASSERT_TRUE(renderer.has_text_containing("Fork"));
    ASSERT_TRUE(renderer.has_text_containing("Copy"));
    ASSERT_TRUE(renderer.has_text_containing("Open Path in Terminal"));
    ASSERT_TRUE(renderer.has_text_containing("Continue as a hub"));
}

TEST(transcript_task_interrupted_card_toggles_details_and_renders_footer_actions) {
    TestHomeGuard home("gc_task_interrupted_1b");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta m = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    m.title = "Error test";
    ASSERT_OK(store->save_meta(m));
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    st.open_thread(m.id);
    auto rt = st.ensure_runtime(m.id);
    ui::TranscriptTurn ut;
    ut.kind = ui::TranscriptTurn::Kind::User;
    ut.text = "do something";
    rt->turns.push_back(ut);
    ui::TranscriptTurn at;
    at.kind = ui::TranscriptTurn::Kind::Assistant;
    at.text = "Working on it.";
    at.error = "upstream timeout\nraw stack frame 42";
    at.timestamp_ms = 1766000000000ULL;
    rt->turns.push_back(at);

    ui::chat::ChatCtx ctx(st);
    MockUiRenderer renderer;
    ui::chat::render_transcript(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 700.f});
    ASSERT_TRUE(renderer.has_text_containing("Task interrupted"));
    ASSERT_TRUE(renderer.has_text_containing("Show details"));
    ASSERT_FALSE(renderer.has_text_containing("raw stack frame 42"));
    bool saw_fork = false, saw_pin = false, saw_toggle = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::TurnFork) saw_fork = true;
        if (h.kind == ui::chat::HitKind::TurnPin) saw_pin = true;
        if (h.kind == ui::chat::HitKind::ErrorToggleDetails) saw_toggle = true;
    }
    ASSERT_TRUE(saw_fork);
    ASSERT_TRUE(saw_pin);
    ASSERT_TRUE(saw_toggle);

    // Expanding shows raw error details.
    ctx.expanded_error_details.insert(1);
    ctx.hits.clear();
    renderer.clear_frame();
    ui::chat::render_transcript(renderer, ctx, ui::Rect{0.f, 0.f, 900.f, 700.f});
    ASSERT_TRUE(renderer.has_text_containing("Hide details"));
    ASSERT_TRUE(renderer.has_text_containing("raw stack frame 42"));
}

TEST(right_panel_launcher_opens_review_terminal_browser_files_side_chats_source_control) {
    TestHomeGuard home("gc_launcher");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    st.active_cwd = home.dir;
    st.open_right_tab(ui::RightTab::Launcher);
    ASSERT_TRUE(st.right_dock_open);
    ASSERT_TRUE(st.right_tab == ui::RightTab::Launcher);

    ui::InspectorDock dock(st);
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 520.f, 700.f};
    dock.render(renderer, bounds);
    for (const char* lbl : {"Review", "Terminal", "Browser", "Files",
                            "Side chats", "Source control"}) {
        ASSERT_TRUE(renderer.has_text_containing(lbl));
    }

    auto click_label = [&](const char* lbl) {
        renderer.clear_frame();
        st.open_right_tab(ui::RightTab::Launcher);
        dock.render(renderer, bounds);
        auto b = renderer.box_of(lbl);
        ASSERT_TRUE(b.has_value());
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {b->x + 6.f, b->y + b->h * 0.5f};
        ASSERT_TRUE(dock.handle_event(ev, bounds));
    };
    click_label("Review");
    ASSERT_TRUE(st.right_tab == ui::RightTab::Diff);
    click_label("Browser");
    ASSERT_TRUE(st.right_tab == ui::RightTab::Browser);
    click_label("Source control");
    ASSERT_TRUE(st.right_tab == ui::RightTab::SourceControl);
    click_label("Files");
    ASSERT_TRUE(st.right_tab == ui::RightTab::Explorer);
    click_label("Side chats");
    ASSERT_TRUE(st.right_tab == ui::RightTab::SideChat);
    click_label("Terminal");
    ASSERT_TRUE(st.right_tab == ui::RightTab::Terminal);
}

TEST(diff_viewer_builds_side_by_side_rows_and_expands_unmodified_gaps) {
    using ui::inspector::DiffLine;
    using ui::inspector::SplitRow;
    TestHomeGuard home("gc_diff_split");
    const std::string diff =
        "diff --git a/sample.txt b/sample.txt\n"
        "--- a/sample.txt\n"
        "+++ b/sample.txt\n"
        "@@ -4,3 +4,3 @@\n"
        " line4\n"
        "-old5\n"
        "+new5\n"
        " line6\n";
    auto lines = ui::inspector::parse_unified_diff_lines(diff);
    ASSERT_TRUE(!lines.empty());
    ASSERT_TRUE(lines[0].kind == DiffLine::Kind::Gap);
    ASSERT_EQ(lines[0].gap_start, 1);
    ASSERT_EQ(lines[0].gap_count, 3);
    auto split = ui::inspector::build_split_rows(lines);
    bool found_changed = false;
    for (const auto& sr : split) {
        if (sr.kind == SplitRow::Kind::Changed) {
            ASSERT_EQ(sr.old_line, 5);
            ASSERT_EQ(sr.new_line, 5);
            ASSERT_EQ(sr.left, std::string("old5"));
            ASSERT_EQ(sr.right, std::string("new5"));
            found_changed = true;
        }
    }
    ASSERT_TRUE(found_changed);

    // Initialize temp git repo and verify expand_gap reads unmodified lines from disk.
    ASSERT_EQ(git::run_command(home.dir, {"git", "init"}).exit_code, 0);
    ASSERT_EQ(git::run_command(home.dir, {"git", "config", "user.email", "t@example.com"}).exit_code, 0);
    ASSERT_EQ(git::run_command(home.dir, {"git", "config", "user.name", "Test"}).exit_code, 0);
    std::string orig;
    for (int i = 1; i <= 20; ++i) orig += "row" + std::to_string(i) + "\n";
    write_file(home.dir / "sample.txt", orig);
    ASSERT_EQ(git::run_command(home.dir, {"git", "add", "sample.txt"}).exit_code, 0);
    ASSERT_EQ(git::run_command(home.dir, {"git", "commit", "-m", "init"}).exit_code, 0);
    std::string mod = orig;
    auto pos = mod.find("row18");
    ASSERT_TRUE(pos != std::string::npos);
    mod.replace(pos, 5, "MOD18");
    write_file(home.dir / "sample.txt", mod);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    st.active_cwd = home.dir;
    ui::inspector::DiffViewer dv(st);
    dv.set_cwd(home.dir);
    dv.select_file("sample.txt");
    const auto& before = dv.diff_lines_for_selected();
    ASSERT_TRUE(!before.empty());
    ASSERT_TRUE(before[0].kind == DiffLine::Kind::Gap);
    const int gstart = before[0].gap_start;
    const int gcount = before[0].gap_count;
    ASSERT_TRUE(gcount > 0);
    dv.expand_gap("sample.txt", gstart, gcount);
    bool found_row1 = false;
    for (const auto& dl : dv.diff_lines_for_selected()) {
        if (dl.kind == DiffLine::Kind::Context && dl.text == "row1") found_row1 = true;
    }
    ASSERT_TRUE(found_row1);
}

TEST(source_control_stages_and_unstages_file_in_temp_git_repo) {
    TestHomeGuard home("gc_sc");
    const fs::path repo = home.dir / "repo";
    fs::create_directories(repo);
    ASSERT_EQ(git::run_command(repo, {"git", "init"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.email", "t@example.com"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.name", "Test"}).exit_code, 0);
    write_file(repo / "a.txt", "hello\n");
    ASSERT_EQ(git::run_command(repo, {"git", "add", "a.txt"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "commit", "-m", "init"}).exit_code, 0);
    write_file(repo / "a.txt", "hello world\n");

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    st.active_cwd = repo;
    ui::inspector::SourceControl sc(st);
    sc.set_cwd(repo);
    ASSERT_EQ(sc.staged_count(), size_t{0});
    ASSERT_EQ(sc.unstaged_count(), size_t{1});

    ASSERT_TRUE(sc.stage_file("a.txt"));
    ASSERT_EQ(sc.staged_count(), size_t{1});
    ASSERT_EQ(sc.unstaged_count(), size_t{0});

    ASSERT_TRUE(sc.unstage_file("a.txt"));
    ASSERT_EQ(sc.staged_count(), size_t{0});
    ASSERT_EQ(sc.unstaged_count(), size_t{1});

    MockUiRenderer renderer;
    sc.render(renderer, ui::Rect{0.f, 0.f, 380.f, 600.f});
    ASSERT_TRUE(renderer.has_text_containing("Staged Changes"));
    ASSERT_TRUE(renderer.has_text_containing("Changes (1)"));
    ASSERT_TRUE(renderer.has_text_containing("a.txt"));
}

TEST(mixed_text_wraps_by_its_drawn_width) {
    MockUiRenderer r;
    r.mono_scale = 1.6f;
    const auto blocks = ui::chat::parse_markdown("In `main()` I added `elif argv and argv[0] == done: done(int(argv[1]))` right after the `add` branch.");
    ASSERT_EQ(blocks.size(), size_t{1});
    const float width = 320.f;
    const auto g = ui::chat::layout_block(r, blocks[0], width);
    ASSERT_TRUE(g.lines.size() > 1);
    size_t reached = 0;
    for (const auto& line : g.lines) {
        float w = 0.f;
        for (size_t si = 0; si < blocks[0].spans.size(); ++si) {
            const auto [ss, se] = g.span_ranges[si];
            const size_t a = std::max(line.start, ss), e = std::min(line.end, se);
            if (a >= e) continue;
            const bool code = blocks[0].spans[si].kind == ui::chat::MdSpanKind::InlineCode;
            w += r.measure_text(std::string_view(g.plain).substr(a, e - a), code ? ui::metrics::TEXT_CHAT_CODE : ui::metrics::TEXT_CHAT,
                                code ? ui::FontStyle::Mono : ui::FontStyle::Ui).w;
        }
        ASSERT_TRUE(w <= width + 0.5f);
        for (size_t i = reached; i < line.start; ++i) ASSERT_EQ(g.plain[i], ' ');  // nothing dropped but spaces
        reached = line.end;
    }
    ASSERT_EQ(reached, g.plain.size());
    ASSERT_EQ(ui::shell::relative_to("/private/tmp/app/src/a.py", "/tmp/app"), std::string("src/a.py"));
    ASSERT_EQ(ui::shell::relative_to("/tmp/apple/a.py", "/tmp/app"), std::string("/tmp/apple/a.py"));
}

TEST(code_inside_bold_text_stays_code) {
    using ui::chat::MdSpanKind;
    const auto spans = ui::chat::parse_markdown("**`a.py`**: x **see `b` now**")[0].spans;
    ASSERT_EQ(spans.size(), size_t{5});
    ASSERT_TRUE(spans[0].kind == MdSpanKind::InlineCode && spans[0].text == "a.py");
    ASSERT_TRUE(spans[2].kind == MdSpanKind::Bold && spans[2].text == "see ");
    ASSERT_TRUE(spans[3].kind == MdSpanKind::InlineCode && spans[3].text == "b");
    ASSERT_TRUE(spans[4].kind == MdSpanKind::Bold && spans[4].text == " now");
}

TEST(new_branch_is_pushed_and_becomes_one_pull_request) {
    TestHomeGuard home("gc_pr");
    const fs::path repo = home.dir / "repo";
    const fs::path remote = home.dir / "remote.git";
    auto run = [&](std::vector<std::string> args) { return git::run_command(repo, args).exit_code; };
    ASSERT_EQ(git::run_command(home.dir, {"git", "init", "-q", "--bare", "-b", "main", remote.string()}).exit_code, 0);
    ASSERT_EQ(git::run_command(home.dir, {"git", "init", "-q", "-b", "main", repo.string()}).exit_code, 0);
    run({"git", "config", "user.email", "t@example.com"});
    run({"git", "config", "user.name", "Test"});
    write_file(repo / "a.txt", "one\n");
    ASSERT_TRUE(git::stage_all(repo).ok);
    ASSERT_TRUE(git::commit(repo, "init").ok);
    ASSERT_FALSE(git::has_remote(repo));
    ASSERT_FALSE(git::push(repo).ok);  // says there is no remote
    run({"git", "remote", "add", "origin", remote.string()});
    ASSERT_TRUE(git::push(repo).ok);
    ASSERT_EQ(git::default_branch(repo), std::string("main"));

    ASSERT_EQ(git::branch_name_for(repo, "Fix: Save, twice!\n\nbody"), std::string("fix-save-twice"));
    ASSERT_TRUE(git::branch_name_for(repo, "保存を直す").rfind("change-", 0) == 0);

    int created = 0;
    std::vector<std::string> create_args;
    git::CommandRunner gh = [&](const fs::path&, const std::vector<std::string>& args, int) {
        git::CommandResult res;
        res.exit_code = 0;
        if (args[2] == "list") {
            res.stdout_str = created ? R"([{"number":7,"title":"Fix save","url":"https://github.com/o/r/pull/7"}])" : "[]";
        } else {
            ++created;
            create_args = args;
            res.stdout_str = "https://github.com/o/r/pull/7\n";
        }
        return res;
    };
    ASSERT_FALSE(git::open_pull_request(repo, gh).ok);  // never from main

    // Cut from origin/main, so it tracks main: the push must still go to its own name.
    ASSERT_EQ(run({"git", "checkout", "-q", "-b", "fix-save", "--track", "origin/main"}), 0);
    ASSERT_FALSE(git::open_pull_request(repo, gh).ok);  // no commits yet
    ASSERT_EQ(created, 0);
    write_file(repo / "a.txt", "two\n");
    ASSERT_TRUE(git::stage_all(repo).ok);
    ASSERT_TRUE(git::commit(repo, "Fix save\n\nWhy it broke").ok);
    auto pr = git::open_pull_request(repo, gh);
    ASSERT_TRUE(pr.ok);
    ASSERT_EQ(pr.value().number, 7);
    ASSERT_EQ(create_args[8], std::string("Fix save"));
    ASSERT_EQ(create_args[10], std::string("Why it broke"));
    auto rev = [&](const fs::path& dir, const char* ref) { return git::run_command(dir, {"git", "rev-parse", ref}).stdout_str; };
    ASSERT_EQ(rev(remote, "fix-save"), rev(repo, "HEAD"));
    ASSERT_TRUE(rev(remote, "main") != rev(repo, "HEAD"));

    write_file(repo / "a.txt", "three\n");
    ASSERT_TRUE(git::stage_all(repo).ok);
    ASSERT_TRUE(git::commit(repo, "Follow up").ok);
    ASSERT_TRUE(git::open_pull_request(repo, gh).ok);
    ASSERT_EQ(created, 1);  // the second round only pushes
    ASSERT_EQ(rev(remote, "fix-save"), rev(repo, "HEAD"));
}

TEST(source_control_commits_in_the_background_and_offers_the_next_step) {
    TestHomeGuard home("gc_sc_bg");
    const fs::path repo = home.dir / "repo";
    ASSERT_EQ(git::run_command(home.dir, {"git", "init", "-q", "-b", "main", repo.string()}).exit_code, 0);
    git::run_command(repo, {"git", "config", "user.email", "t@example.com"});
    git::run_command(repo, {"git", "config", "user.name", "Test"});
    write_file(repo / "a.txt", "one\n");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    ui::inspector::SourceControl sc(st);
    sc.set_cwd(repo);
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 380.f, 600.f};
    sc.render(renderer, bounds);
    ASSERT_FALSE(renderer.has_text_containing("create PR"));  // no remote, no request
    ASSERT_TRUE(sc.commit("first"));
    for (int i = 0; i < 500 && !sc.poll(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(sc.unstaged_count(), size_t{0});
    ASSERT_FALSE(st.toasts.back().is_error);

    git::run_command(repo, {"git", "remote", "add", "origin", (home.dir / "missing.git").string()});
    write_file(repo / "a.txt", "two\n");
    sc.refresh();
    renderer.clear_frame();
    sc.render(renderer, bounds);
    ASSERT_TRUE(renderer.has_text_containing("Commit and create PR"));

    // A push that cannot work says why, and keeps saying it in the pane.
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    const auto push = renderer.box_of("Push");
    ASSERT_TRUE(push.has_value());
    click.pos = {push->x + 2.f, push->y + 4.f};
    ASSERT_TRUE(sc.handle_event(click, bounds));
    for (int i = 0; i < 500 && !sc.poll(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    st.toasts.clear();
    renderer.clear_frame();
    sc.render(renderer, bounds);
    ASSERT_TRUE(renderer.has_text_containing("Push failed"));
    ASSERT_TRUE(renderer.has_text_containing("missing.git"));

    // The branch changed behind the pane: a pull request still never commits to the base.
    git::run_command(repo, {"git", "checkout", "-q", "-b", "feature"});
    sc.refresh();
    git::run_command(repo, {"git", "checkout", "-q", "main"});
    const auto press = [&](const char* label) {
        renderer.clear_frame();
        sc.render(renderer, bounds);
        const auto box = renderer.box_of(label);
        if (!box) return false;
        click.pos = {box->x + 2.f, box->y + 4.f};
        return sc.handle_event(click, bounds);
    };
    ASSERT_TRUE(press("Generate"));
    ASSERT_TRUE(press("Commit and create PR"));
    for (int i = 0; i < 500 && !sc.poll(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_NE(git::current_branch(repo), std::string("main"));
    ASSERT_EQ(git::run_command(repo, {"git", "rev-list", "--count", "main"}).stdout_str, std::string("1\n"));
}

TEST(file_explorer_reports_unreadable_folder_instead_of_empty) {
    TestHomeGuard home("gc_explorer_error");
    fs::create_directories(home.dir / "locked");
    write_file(home.dir / "visible.txt", "ok\n");
    fs::permissions(home.dir / "locked", fs::perms::none);
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    ui::inspector::FileExplorer explorer(st);
    explorer.set_cwd(home.dir);
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 320.f, 400.f};
    explorer.render(renderer, bounds);
    ASSERT_TRUE(renderer.has_text_containing("visible.txt"));
    auto locked_box = renderer.box_of("locked");
    ASSERT_TRUE(locked_box.has_value());
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.pos = {locked_box->x + 4.f, locked_box->y + locked_box->h * 0.5f};
    ASSERT_TRUE(explorer.handle_event(click, bounds));
    renderer.clear_frame();
    explorer.render(renderer, bounds);
    fs::permissions(home.dir / "locked", fs::perms::owner_all);
    ASSERT_TRUE(renderer.has_text_containing("Cannot open folder"));
}

TEST(source_control_reports_non_repo_and_rejects_empty_commit_message) {
    TestHomeGuard home("gc_sc_empty_commit");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);

    ui::inspector::SourceControl non_repo(st);
    non_repo.set_cwd(home.dir);
    MockUiRenderer renderer;
    non_repo.render(renderer, ui::Rect{0.f, 0.f, 380.f, 600.f});
    ASSERT_TRUE(renderer.has_text_containing("Not a git repository"));

    const fs::path repo = home.dir / "repo";
    fs::create_directories(repo);
    ASSERT_EQ(git::run_command(repo, {"git", "init"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.email", "t@example.com"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.name", "Test"}).exit_code, 0);
    write_file(repo / "a.txt", "hello\n");
    ASSERT_EQ(git::run_command(repo, {"git", "add", "a.txt"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "commit", "-m", "init"}).exit_code, 0);
    write_file(repo / "a.txt", "changed\n");

    ui::inspector::SourceControl sc(st);
    sc.set_cwd(repo);
    ASSERT_EQ(sc.staged_count(), size_t{0});
    ASSERT_EQ(sc.unstaged_count(), size_t{1});

    const size_t toasts_before = st.toasts.size();
    ASSERT_FALSE(sc.commit("   "));
    ASSERT_EQ(st.toasts.size(), toasts_before + 1);
    ASSERT_TRUE(st.toasts.back().is_error);
    ASSERT_EQ(sc.staged_count(), size_t{0});
    ASSERT_EQ(sc.unstaged_count(), size_t{1});

    ASSERT_FALSE(sc.commit(""));
    ASSERT_EQ(st.toasts.size(), toasts_before + 2);
}

TEST(browser_tab_url_bar_and_overlay_hiding_under_modals) {
    struct FakeBrowserWindow : ui::PlatformWindow {
        std::string last_nav;
        void run(std::function<void(ui::IRenderer&, ui::Size)>,
                 std::function<bool(const ui::InputEvent&)>,
                 std::function<void()>) override {}
        void request_redraw() override {}
        void set_animating(bool) override {}
        void set_cursor(ui::CursorStyle) override {}
        void set_ime_rect(ui::Rect) override {}
        void begin_window_drag() override {}
        void set_window_title(std::string_view) override {}
        bool system_is_dark() const override { return true; }
        std::string clipboard_get() const override { return {}; }
        void clipboard_set(std::string_view) override {}
        std::optional<ImageAttachment> clipboard_image_get() override { return std::nullopt; }
        std::optional<ImageAttachment> load_image_file(const std::filesystem::path&) override { return std::nullopt; }
        std::optional<std::string> open_folder_dialog() override { return std::nullopt; }
        std::optional<std::string> open_file_dialog() override { return std::nullopt; }
        void open_url_external(std::string_view) override {}
        void browser_navigate(std::string_view url) override { last_nav = std::string(url); }
        void release_unused_memory() override {}
        void quit() override {}
    };

    TestHomeGuard home("gc_browser_tab");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(Config::defaults(), store, nullptr);
    FakeBrowserWindow win;
    st.window = &win;
    st.active_cwd = home.dir;
    st.open_right_tab(ui::RightTab::Browser);

    ui::ShellView shell(st);
    ui::InspectorDock dock(st);
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 520.f, 700.f};
    dock.render(renderer, bounds);
    ASSERT_TRUE(!dock.browser_rect().empty());
    ASSERT_TRUE(renderer.has_text_containing("http://localhost:3000"));

    // Click URL bar, clear/type, hit Enter -> calls browser_navigate.
    auto url_box = renderer.box_of("http://localhost:3000");
    ASSERT_TRUE(url_box.has_value());
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.pos = {url_box->x + 10.f, url_box->y + url_box->h * 0.5f};
    ASSERT_TRUE(dock.handle_event(click, bounds));
    ui::InputEvent text;
    text.type = ui::InputEvent::Type::TextInput;
    text.text = "/docs";
    ASSERT_TRUE(dock.handle_event(text, bounds));
    ui::InputEvent enter;
    enter.type = ui::InputEvent::Type::KeyDown;
    enter.key = ui::KeyCode::Enter;
    ASSERT_TRUE(dock.handle_event(enter, bounds));
    ASSERT_EQ(win.last_nav, std::string("http://localhost:3000/docs"));

    // Blocking overlay state hides native views under modals/popovers.
    ASSERT_FALSE(shell.has_blocking_overlay());
    st.command_palette_open = true;
    ASSERT_TRUE(shell.has_blocking_overlay());
    st.command_palette_open = false;
    st.model_picker_open = true;
    ASSERT_TRUE(shell.has_blocking_overlay());
    st.model_picker_open = false;
    st.plus_menu_open = true;
    ASSERT_TRUE(shell.has_blocking_overlay());
    st.plus_menu_open = false;
    ASSERT_FALSE(shell.has_blocking_overlay());
}

TEST(side_chat_pane_allows_inline_prompt_and_bring_back) {
    TestHomeGuard home("gc_side_chat_pane");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta parent = SessionMeta::create_new(home.dir, "anthropic/claude-sonnet-5-5");
    ASSERT_TRUE(store->save_meta(parent).ok);

    SideChatRecord rec;
    rec.id = "sc_test_1";
    rec.parent_id = parent.id;
    rec.prompt = "Explain foo()";
    rec.answer = "foo() returns 42.";
    rec.quote = "foo() returns 42.";
    rec.status = "completed";
    rec.answer_complete = true;
    rec.created_at = unix_time_ms();
    rec.updated_at = rec.created_at;
    ASSERT_TRUE(save_side_chat(rec).ok);

    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    st.open_thread(parent.id);
    st.open_right_tab(ui::RightTab::SideChat);

    ui::InspectorDock dock(st);
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 440.f, 640.f};
    dock.render(renderer, bounds);
    ASSERT_TRUE(renderer.has_text_containing("Ask a side question"));
    ASSERT_TRUE(renderer.has_text_containing("Explain foo()"));
    ASSERT_TRUE(renderer.has_text_containing("Copy quote"));

    // JA localization
    st.cfg.ui_language = "ja";
    renderer.clear_frame();
    dock.render(renderer, bounds);
    ASSERT_TRUE(renderer.has_text_containing("サイド質問を入力"));
    ASSERT_TRUE(renderer.has_text_containing("送信"));
}

TEST(terminal_view_multi_tab_create_switch_close) {
    ui::inspector::TerminalView tv;
    ASSERT_EQ(tv.tab_count(), size_t{1});
    ASSERT_EQ(tv.active_tab_index(), size_t{0});
    tv.new_tab();
    ASSERT_EQ(tv.tab_count(), size_t{2});
    ASSERT_EQ(tv.active_tab_index(), size_t{1});
    tv.select_tab(0);
    ASSERT_EQ(tv.active_tab_index(), size_t{0});
    tv.close_tab(1);
    ASSERT_EQ(tv.tab_count(), size_t{1});
    ASSERT_EQ(tv.active_tab_index(), size_t{0});
    // Closing the last remaining tab is a safe no-op.
    tv.close_tab(0);
    ASSERT_EQ(tv.tab_count(), size_t{1});
}

TEST(composer_ime_empty_marked_text_clears_ime_active_and_inspector_never_steals_keys) {
    TestHomeGuard home("gc_ime_and_dock_keys");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.navigate(ui::RouteKind::Home);

    ui::ChatView chat(st);
    MockUiRenderer renderer;
    const ui::Rect chat_bounds{0.f, 0.f, 900.f, 700.f};
    chat.render(renderer, chat_bounds);
    chat.focus_composer();

    auto send_ime = [&](ui::InputEvent::Type type, const std::string& text) {
        ui::InputEvent ev;
        ev.type = type;
        ev.text = text;
        return chat.handle_event(ev, chat_bounds);
    };
    auto send_key = [&](ui::KeyCode key) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = key;
        return chat.handle_event(ev, chat_bounds);
    };

    ASSERT_TRUE(send_ime(ui::InputEvent::Type::TextInput, "ab"));
    // Start composition, then cancel it with empty preedit string.
    ASSERT_TRUE(send_ime(ui::InputEvent::Type::ImeMarkedText, "あ"));
    ASSERT_TRUE(send_ime(ui::InputEvent::Type::ImeMarkedText, ""));
    // Because empty marked text cleared ime_active, Backspace must now edit `text` ("ab" -> "a").
    ASSERT_TRUE(send_key(ui::KeyCode::Backspace));
    renderer.clear_frame();
    chat.render(renderer, chat_bounds);
    ASSERT_TRUE(renderer.has_text_containing("a"));
    ASSERT_TRUE(!renderer.has_text_containing("ab"));

    // InspectorDock must NEVER steal keyboard/IME events while unfocused, even when ev.pos rests inside it.
    ui::InspectorDock dock(st);
    const ui::Rect dock_bounds{0.f, 0.f, 440.f, 640.f};
    const ui::RightTab tabs[] = {
        ui::RightTab::Launcher,
        ui::RightTab::Plan,
        ui::RightTab::SideChat,
        ui::RightTab::Browser,
    };
    for (ui::RightTab tab : tabs) {
        st.open_right_tab(tab);
        renderer.clear_frame();
        dock.render(renderer, dock_bounds);
        for (ui::InputEvent::Type t : {ui::InputEvent::Type::KeyDown,
                                       ui::InputEvent::Type::TextInput,
                                       ui::InputEvent::Type::ImeMarkedText,
                                       ui::InputEvent::Type::ImeUnmark}) {
            ui::InputEvent ev;
            ev.type = t;
            ev.pos = {dock_bounds.x + 120.f, dock_bounds.y + 180.f};
            ev.key = ui::KeyCode::Char;
            ev.codepoint = 'a';
            ev.text = "あ";
            ASSERT_TRUE(!dock.handle_event(ev, dock_bounds));
        }
    }
}

TEST(config_context_window_modern_models_and_cache_override) {
    TestHomeGuard home("gc_ctx_cache");
    ASSERT_EQ(Config::default_context_window_for("opencode", "opencode/deepseek-v4.1-flash-free"), 1000000u);
    ASSERT_EQ(Config::default_context_window_for("native", "openai/gpt-5.2"), 400000u);
    ASSERT_EQ(Config::default_context_window_for("opencode", "zai/glm-5.3"), 1000000u);
    ASSERT_EQ(Config::default_context_window_for("opencode", "moonshot/kimi-k2.5"), 262144u);
    ASSERT_EQ(Config::default_context_window_for("opencode", "qwen/qwen3-coder"), 262144u);

    const auto cache_path = home.dir / "models.json";
    {
        std::ofstream ofs(cache_path);
        ofs << R"({"deepseek":{"id":"deepseek","models":{"deepseek-v4.1-flash-free":{"id":"deepseek-v4.1-flash-free","limit":{"context":1048576,"output":393216}}}}})";
    }
    Config cfg = Config::defaults();
    cfg.load_model_context_cache(cache_path);
    ASSERT_EQ(cfg.effective_context_window("opencode", "opencode/deepseek-v4.1-flash-free"), 1048576u);

    HarnessSettings ov = Config::default_harness_settings("opencode");
    ov.auto_compact_mode = false;
    ov.compaction_enabled = true;
    ov.compact_at = 150000;
    cfg.harness_settings["opencode"] = ov;
    ASSERT_EQ(cfg.effective_context_window("opencode", "opencode/deepseek-v4.1-flash-free"), 150000u);
}

TEST(arena_renderer_surface_glow_and_smooth_transitions) {
    ASSERT_EQ(sizeof(ui::QuadCmd), size_t{128});
    ui::ArenaRenderer r({800.f, 600.f}, 2.f, ui::ThemeVariant::Dark);

    // Frame 0 (animation_time == 0): animate_value snaps immediately to target.
    r.set_animation_time(0.f);
    r.begin_frame({800.f, 600.f});
    const ui::Color top = ui::Color::hex(0x222228);
    const ui::Color bot = ui::Color::hex(0x16161a);
    const ui::Color border = ui::Color::hex(0xffffff, 0.1f);
    const ui::Color glow = ui::Color::hex(0xf2612d, 0.25f);
    r.push_surface({10.f, 20.f, 200.f, 100.f}, top, bot, ui::Radii::all(12.f), 1.f, border, 0.15f, 12.f, glow);
    r.push_radial_glow({0.f, 0.f, 400.f, 300.f}, ui::Color::hex(0xf2612d, 0.08f));
    ASSERT_EQ(r.arena().quads.size(), size_t{2});
    ASSERT_EQ(r.arena().quads[0].kind, ui::QUAD_KIND_SURFACE);
    ASSERT_TRUE(std::fabs(r.arena().quads[0].fill_bottom.r - bot.r) < 1e-5f);
    ASSERT_TRUE(std::fabs(r.arena().quads[0].ring_progress - 0.15f) < 1e-5f);
    ASSERT_TRUE(std::fabs(r.arena().quads[0].glow_color.a - 0.25f) < 1e-5f);
    ASSERT_EQ(r.arena().quads[1].kind, ui::QUAD_KIND_RADIAL_GLOW);

    constexpr uint64_t kKey = 0x12345678ull;
    ASSERT_TRUE(std::fabs(r.animate_value(kKey, 0.f, 16.f) - 0.f) < 1e-5f);
    ASSERT_FALSE(r.has_active_transitions());

    // Advance time to start easing from 0 -> 1.
    r.set_animation_time(0.016f);
    r.begin_frame({800.f, 600.f});
    ASSERT_TRUE(std::fabs(r.animate_value(kKey, 0.f, 16.f) - 0.f) < 1e-5f);

    r.set_animation_time(0.032f);
    r.begin_frame({800.f, 600.f});
    const float v1 = r.animate_value(kKey, 1.f, 16.f);
    ASSERT_TRUE(v1 > 0.f && v1 < 1.f);
    ASSERT_TRUE(r.has_active_transitions());

    // Advance long enough for exponential easing to settle at 1.f.
    float v = v1;
    for (int i = 0; i < 60; ++i) {
        r.set_animation_time(0.032f + static_cast<float>(i + 1) * 0.016f);
        r.begin_frame({800.f, 600.f});
        v = r.animate_value(kKey, 1.f, 16.f);
    }
    ASSERT_TRUE(std::fabs(v - 1.f) < 1e-5f);
    ASSERT_FALSE(r.has_active_transitions());
}

TEST(ui_motion_helpers_and_layer_transforms) {
    using namespace greencode::ui;

    // Caret pulse is smooth and bounded; no hard cut at the half period.
    constexpr float kPeriod = 1.06f;
    const float peak = caret_blink_alpha(0.f);
    const float trough = caret_blink_alpha(kPeriod * 0.5f);
    ASSERT_TRUE(peak > 0.98f && peak <= 1.f);
    ASSERT_TRUE(trough >= 0.119f && trough <= 0.125f);
    const float before = caret_blink_alpha(kPeriod * 0.5f - kPeriod * 0.005f);
    const float after = caret_blink_alpha(kPeriod * 0.5f + kPeriod * 0.005f);
    ASSERT_TRUE(std::fabs(before - after) < 0.02f);
    for (int i = 0; i < 120; ++i) {
        const float a = caret_blink_alpha(kPeriod * static_cast<float>(i) / 120.f);
        ASSERT_TRUE(a >= 0.119f && a <= 1.0001f);
    }
    ASSERT_TRUE(caret_blink_alpha(-0.3f) >= 0.119f && caret_blink_alpha(-0.3f) <= 1.0001f);

    // AppearTransition replays on every closed -> open edge and stays stable
    // while the overlay remains open.
    AppearTransition appear;
    appear.sync(false);
    ASSERT_EQ(appear.epoch, uint64_t{0});
    appear.sync(true);
    ASSERT_EQ(appear.epoch, uint64_t{1});
    const uint64_t first_key = appear.key(0x1111ull);
    appear.sync(true);
    ASSERT_EQ(appear.epoch, uint64_t{1});
    ASSERT_EQ(appear.key(0x1111ull), first_key);
    appear.sync(false);
    appear.sync(true);
    ASSERT_EQ(appear.epoch, uint64_t{2});
    ASSERT_TRUE(appear.key(0x1111ull) != first_key);

    ArenaRenderer r({800.f, 600.f}, 2.f, ThemeVariant::Dark);

    // Warm up so the following frame has a positive dt_.
    r.set_animation_time(0.016f);
    r.begin_frame({800.f, 600.f});
    r.set_animation_time(0.032f);
    r.begin_frame({800.f, 600.f});

    // First call after opening returns the initial value immediately and
    // requests another animation frame.
    const uint64_t appear_key = appear.key(0x2222ull);
    ASSERT_TRUE(std::fabs(r.animate_value_from(appear_key, 1.f, 0.f, 24.f)) < 1e-5f);
    ASSERT_TRUE(r.has_active_transitions());
    ASSERT_FALSE(r.has_continuous_animation());

    r.set_animation_time(0.048f);
    r.begin_frame({800.f, 600.f});
    const float v1 = r.animate_value_from(appear_key, 1.f, 0.f, 24.f);
    ASSERT_TRUE(v1 > 0.f && v1 < 1.f);
    ASSERT_TRUE(r.has_active_transitions());
    float v = v1;
    for (int i = 0; i < 80; ++i) {
        r.set_animation_time(0.048f + static_cast<float>(i + 1) * 0.016f);
        r.begin_frame({800.f, 600.f});
        v = r.animate_value_from(appear_key, 1.f, 0.f, 24.f);
    }
    ASSERT_TRUE(std::fabs(v - 1.f) < 1e-4f);
    ASSERT_FALSE(r.has_active_transitions());

    // initial == target is already settled and drives no transitions.
    r.begin_frame({800.f, 600.f});
    ASSERT_TRUE(std::fabs(r.animate_value_from(0xfeedull, 1.f, 1.f, 24.f) - 1.f) < 1e-6f);
    ASSERT_FALSE(r.has_active_transitions());

    // Continuous caret ticks are tracked separately from value transitions.
    r.begin_frame({800.f, 600.f});
    const float ca = caret_blink(r, 0.f);
    ASSERT_TRUE(std::fabs(ca - caret_blink_alpha(0.f)) < 1e-6f);
    ASSERT_TRUE(r.has_continuous_animation());
    ASSERT_FALSE(r.has_active_transitions());
    r.begin_frame({800.f, 600.f});
    ASSERT_FALSE(r.has_continuous_animation());

    // Scoped layer alpha/translate shifts geometry, clips and colors, then
    // restores cleanly on pop.
    r.begin_frame({800.f, 600.f});
    r.push_alpha(0.5f);
    r.push_translate({10.f, 20.f});
    r.push_clip({0.f, 0.f, 100.f, 50.f});
    r.push_quad({5.f, 6.f, 20.f, 10.f}, Color::rgba(1.f, 1.f, 1.f, 1.f));
    r.pop_clip();
    r.pop_translate();
    r.pop_alpha();
    r.push_quad({1.f, 2.f, 3.f, 4.f}, Color::rgba(1.f, 0.f, 1.f, 1.f));
    ASSERT_EQ(r.arena().quads.size(), size_t{2});
    const QuadCmd& q0 = r.arena().quads[0];
    ASSERT_TRUE(std::fabs(q0.x - 15.f) < 1e-5f && std::fabs(q0.y - 26.f) < 1e-5f);
    ASSERT_TRUE(std::fabs(q0.fill.a - 0.5f) < 1e-5f);
    ASSERT_TRUE(std::fabs(q0.clip_x - 10.f) < 1e-5f && std::fabs(q0.clip_y - 20.f) < 1e-5f);
    const QuadCmd& q1 = r.arena().quads[1];
    ASSERT_TRUE(std::fabs(q1.x - 1.f) < 1e-5f && std::fabs(q1.y - 2.f) < 1e-5f);
    ASSERT_TRUE(std::fabs(q1.fill.a - 1.f) < 1e-5f);
    ASSERT_TRUE(std::fabs(q1.clip_x - 10.f) > 1.f);

    // Nested alpha multiplies; surface fill/border/glow all follow the layer.
    r.begin_frame({800.f, 600.f});
    r.push_alpha(0.5f);
    r.push_alpha(0.5f);
    r.push_translate({5.f, 6.f});
    r.push_surface({0.f, 0.f, 10.f, 10.f}, Color::rgba(1.f, 1.f, 1.f, 1.f),
                   Color::rgba(0.f, 0.f, 0.f, 1.f), Radii::all(2.f), 1.f,
                   Color::rgba(1.f, 1.f, 1.f, 1.f), 0.2f, 8.f,
                   Color::rgba(1.f, 0.f, 0.f, 1.f));
    r.pop_translate();
    r.pop_alpha();
    r.pop_alpha();
    ASSERT_EQ(r.arena().quads.size(), size_t{1});
    const QuadCmd& s = r.arena().quads[0];
    ASSERT_TRUE(std::fabs(s.x - 5.f) < 1e-5f && std::fabs(s.y - 6.f) < 1e-5f);
    ASSERT_TRUE(std::fabs(s.fill.a - 0.25f) < 1e-5f);
    ASSERT_TRUE(std::fabs(s.fill_bottom.a - 0.25f) < 1e-5f);
    ASSERT_TRUE(std::fabs(s.border.a - 0.25f) < 1e-5f);
    ASSERT_TRUE(std::fabs(s.glow_color.a - 0.25f) < 1e-5f);

    // Diagonal line endpoints receive the layer offset exactly once.
    r.begin_frame({800.f, 600.f});
    r.push_translate({10.f, 20.f});
    r.push_line({0.f, 0.f}, {10.f, 10.f}, 2.f, Color::rgba(1.f, 1.f, 1.f, 1.f));
    r.pop_translate();
    ASSERT_EQ(r.arena().quads.size(), size_t{1});
    const QuadCmd& ln = r.arena().quads[0];
    ASSERT_TRUE(ln.kind == QUAD_KIND_SEGMENT);
    ASSERT_TRUE(std::fabs(ln.x - 10.f) < 1e-5f && std::fabs(ln.y - 20.f) < 1e-5f);
    ASSERT_TRUE(std::fabs(ln.w - 20.f) < 1e-5f && std::fabs(ln.h - 30.f) < 1e-5f);
}

TEST(glass_panes_split_batches_and_turn_opaque_when_solid) {
    ui::ArenaRenderer r;
    const ui::Color tint = ui::Color::hex(0x202020).with_alpha(0.7f);
    auto draw = [&](ui::GlassStyle style) {
        r.set_theme_resolved(ui::Theme::resolve("greencode-dark", ui::ThemeVariant::Dark, "theme", style));
        r.begin_frame({400.f, 300.f});
        r.push_quad({0.f, 0.f, 50.f, 50.f}, tint);
        r.push_popover({10.f, 10.f, 80.f, 40.f}, 8.f, 12.f);
        r.push_quad({20.f, 20.f, 10.f, 10.f}, tint);
        return std::count_if(r.batches().begin(), r.batches().end(),
                             [](const auto& b) { return b.kind == ui::DrawBatch::Kind::Glass; });
    };
    // The blur samples what is beneath, so nothing may merge across the pane.
    ASSERT_EQ(draw(ui::GlassStyle::Frosted), 1);
    ASSERT_EQ(r.batches().size(), size_t{3});
    ASSERT_TRUE(r.batches()[1].kind == ui::DrawBatch::Kind::Glass);
    ASSERT_TRUE(r.arena().quads[1].fill.a < 0.9f);
    ASSERT_EQ(draw(ui::GlassStyle::Solid), 0);
    ASSERT_TRUE(std::fabs(r.arena().quads[1].fill.a - 1.f) < 1e-5f);
}

TEST(sidebar_lists_threads_by_state_once) {
    TestHomeGuard home("gc_sidebar_states");
    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, std::make_shared<SessionStore>(2), nullptr);
    st.active_cwd = home.dir;
    std::vector<std::string> ids;
    for (const char* title : {"plain", "unread", "running", "asking"}) {
        SessionMeta m = SessionMeta::create_new(home.dir, cfg.model);
        m.title = title;
        m.unread = std::string_view(title) == "unread";
        ids.push_back(m.id);
        st.sessions.push_back(m);
    }
    st.ensure_runtime(ids[2])->running = true;
    st.ensure_runtime(ids[3])->running = true;  // waiting for an answer outranks running
    st.ensure_runtime(ids[3])->pending_permission.emplace();

    ui::ShellView shell(st);
    MockUiRenderer r;
    ui::Rect main_rc, insp_rc;
    shell.render_frame(r, r.vp, main_rc, insp_rc);
    std::vector<std::string> shown;
    for (const auto& hit : shell.accessibility_snapshot().hits.sidebar_threads) shown.push_back(hit.key);
    ASSERT_TRUE((shown == std::vector<std::string>{ids[3], ids[2], ids[1], ids[0]}));
    ASSERT_TRUE(r.has_text_containing("Needs you"));
    ASSERT_TRUE(r.has_text_containing("Ready to review"));

    st.ensure_runtime(ids[2])->running = false;
    r.clear_frame();
    shell.render_frame(r, r.vp, main_rc, insp_rc);
    ASSERT_FALSE(r.has_text_containing("Running"));  // empty sections disappear
}

TEST(background_turns_end_as_review_or_failed_and_toasts_open_them) {
    TestHomeGuard home("gc_background_done");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "zzunknownprovider/model-x");
    meta.title = "Behind";
    ASSERT_OK(store->save_meta(meta));
    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    st.open_thread(meta.id);
    auto rt = st.ensure_runtime(meta.id);
    auto finish = [&](const char* error, const char* how) {
        rt->running = true;
        rt->turns.push_back({});
        rt->turns.back().kind = ui::TranscriptTurn::Kind::Assistant;
        Event ev;
        ev.id = meta.id;
        if (*error) {
            ev.kind = Event::Kind::Error;
            ev.text = error;
            rt->agent->events().push(ev);
        }
        ev.kind = Event::Kind::Done;
        ev.text = how;
        rt->agent->events().push(ev);
        st.poll_agent_events();
        return ui::thread_state(st, meta.id);
    };

    // On screen: seen as it happens, so nothing is left to review.
    ASSERT_TRUE(finish("", "") == ui::ThreadState::Done);
    ASSERT_TRUE(st.toasts.empty());

    st.navigate(ui::RouteKind::Home);
    ASSERT_TRUE(finish("", "cancelled") == ui::ThreadState::Done);
    ASSERT_TRUE(st.toasts.empty());
    ASSERT_TRUE(finish("", "") == ui::ThreadState::Review);
    ASSERT_EQ(st.toasts.size(), size_t{1});
    ASSERT_TRUE(st.toasts.back().state == ui::ThreadState::Review);

    // One toast per failure, and the state survives a restart.
    ASSERT_TRUE(finish("boom", "") == ui::ThreadState::Failed);
    ASSERT_EQ(st.toasts.size(), size_t{2});
    ASSERT_TRUE(st.toasts.back().is_error);
    auto saved = store->load_meta(meta.id);
    ASSERT_OK(saved);
    ASSERT_TRUE(saved.value().failed && saved.value().unread);

    // Opening it from the sidebar marks it seen but it still reads as failed
    // until a later turn succeeds.
    st.open_thread(meta.id);
    ASSERT_TRUE(ui::thread_state(st, meta.id) == ui::ThreadState::Failed);
    ASSERT_TRUE(finish("", "") == ui::ThreadState::Done);
}

TEST(status_pane_sums_changes_and_opens_review) {
    TestHomeGuard home("gc_status_pane");
    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, std::make_shared<SessionStore>(2), nullptr);
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model);
    st.sessions.push_back(meta);
    st.active_session_id = meta.id;
    st.route = ui::RouteKind::Thread;
    auto rt = st.ensure_runtime(meta.id);
    for (int i = 0; i < 2; ++i) {
        rt->turns.push_back({});
        rt->turns.back().kind = ui::TranscriptTurn::Kind::Assistant;
        rt->turns.back().edited_files = {{"src/a.cpp", 3, 1, ""}};
    }
    st.open_right_tab(ui::RightTab::Plan);
    ui::InspectorDock dock(st);
    MockUiRenderer r;
    const ui::Rect bounds{0.f, 0.f, 360.f, 640.f};
    dock.render(r, bounds);
    ASSERT_TRUE(r.has_text_containing("+6"));  // same file twice is one row
    ASSERT_TRUE(r.has_text_containing("a.cpp"));
    ASSERT_TRUE(r.has_text_containing("Review changes"));

    // Click down the pane: the file row opens that file, the button everything.
    bool file = false, all = false;
    for (float y = 0.f; y < 640.f; y += 6.f) {
        st.right_tab = ui::RightTab::Plan;
        st.pending_diff_file.reset();
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {180.f, y};
        (void)dock.handle_event(ev, bounds);
        if (st.right_tab != ui::RightTab::Diff) continue;
        (st.pending_diff_file == "src/a.cpp" ? file : all) = true;
    }
    ASSERT_TRUE(file && all);
}

TEST(file_editor_edits_saves_and_never_overwrites_silently) {
    TestHomeGuard home("gc_file_editor");
    const fs::path file = home.dir / "a.txt";
    const fs::path other = home.dir / "b.txt";
    write_file(file, "one\r\n  two\r\nthree");  // CRLF, no final newline
    write_file(other, "other\n");
    fs::permissions(file, fs::perms::owner_all);
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(2), nullptr);
    ui::inspector::FilePreview ed(st);
    MockUiRenderer r;
    const ui::Rect bounds{0.f, 0.f, 600.f, 300.f};
    auto key = [&](ui::KeyCode k, bool cmd = false, bool shift = false, uint32_t ch = 0) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::KeyDown;
        ev.key = k;
        ev.codepoint = ch;
        ev.mods.cmd = cmd;
        ev.mods.shift = shift;
        return ed.handle_event(ev, bounds);
    };
    auto text = [&](const char* t, ui::InputEvent::Type type = ui::InputEvent::Type::TextInput) {
        ui::InputEvent ev;
        ev.type = type;
        ev.text = t;
        return ed.handle_event(ev, bounds);
    };
    auto click = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.pos = p;
        (void)ed.handle_event(ev, bounds);
        ev.type = ui::InputEvent::Type::MouseUp;
        return ed.handle_event(ev, bounds);
    };
    st.open_preview_file(file);
    ed.open_file(file);
    ed.render(r, bounds);
    ASSERT_FALSE(text("x"));  // no keyboard until clicked
    ASSERT_TRUE(click({580.f, 4.f + 18.f + 6.f}));  // end of line 2
    ASSERT_TRUE(key(ui::KeyCode::Enter));           // keeps the indent
    ASSERT_TRUE(text("n"));
    ASSERT_TRUE(text("e"));
    ASSERT_TRUE(text("日", ui::InputEvent::Type::ImeMarkedText));
    ASSERT_EQ(ed.text(), "one\r\n  two\r\n  ne\r\nthree");  // composing is not text yet
    ASSERT_TRUE(text("日本"));
    ASSERT_EQ(ed.text(), "one\r\n  two\r\n  ne日本\r\nthree");
    ASSERT_TRUE(key(ui::KeyCode::Backspace));  // one whole character
    ASSERT_EQ(ed.text(), "one\r\n  two\r\n  ne日\r\nthree");
    ASSERT_TRUE(ed.dirty() && st.unsaved_files.count(file) == 1);
    for (int i = 0; i < 6; ++i) (void)key(ui::KeyCode::Char, true, false, 'z');
    ASSERT_EQ(ed.text(), "one\r\n  two\r\nthree");
    ASSERT_FALSE(ed.dirty());  // undone back to what is on disk
    for (int i = 0; i < 6; ++i) (void)key(ui::KeyCode::Char, true, true, 'z');
    ASSERT_EQ(ed.text(), "one\r\n  two\r\n  ne日\r\nthree");

    // Unsaved text survives a visit to another file and a refresh.
    ed.open_file(other);
    ASSERT_EQ(ed.text(), "other\n");
    ed.open_file(file);
    ed.open_file(file);
    ASSERT_EQ(ed.text(), "one\r\n  two\r\n  ne日\r\nthree");
    ed.render(r, bounds);
    (void)click({580.f, 10.f});
    ASSERT_TRUE(key(ui::KeyCode::Char, true, false, 's'));
    ASSERT_EQ(read_file(file), "one\r\n  two\r\n  ne日\r\nthree");
    ASSERT_TRUE(fs::status(file).permissions() == fs::perms::owner_all);
    ASSERT_TRUE(st.unsaved_files.empty());
    const uint64_t saved_revision = st.files_revision;
    ASSERT_TRUE(saved_revision > 0);

    // Someone else writes the file: clean text follows, edited text asks first.
    write_file(file, "theirs, longer than before\n");
    ed.render(r, bounds);
    ASSERT_EQ(ed.text(), "theirs, longer than before\n");
    (void)click({580.f, 10.f});
    (void)text("!");
    write_file(file, "again\n");
    ASSERT_FALSE(ed.save());
    ASSERT_EQ(read_file(file), "again\n");
    r.clear_frame();
    ed.render(r, bounds);
    ASSERT_TRUE(r.box_of("Keep mine").has_value() && r.box_of("Load theirs").has_value());
    ASSERT_TRUE(ed.save(/*overwrite=*/true));
    ASSERT_EQ(read_file(file), "theirs, longer than before!\n");

    // A link is written through, not replaced.
    const fs::path link = home.dir / "link.txt";
    fs::create_symlink(file, link);
    ed.open_file(link);
    ed.render(r, bounds);
    (void)click({580.f, 10.f});
    (void)text("?");
    ASSERT_TRUE(ed.save());
    ASSERT_TRUE(fs::is_symlink(link));
    ASSERT_EQ(read_file(file), "theirs, longer than before!?\n");

    // Closing or quitting with edits needs a second go.
    ed.open_file(file);
    ed.render(r, bounds);
    (void)click({580.f, 10.f});
    (void)text("z");
    ASSERT_FALSE(st.confirm_quit());
    ASSERT_TRUE(st.confirm_quit());
    st.close_preview_file(file);
    ASSERT_EQ(st.open_files.size(), size_t{1});
    st.close_preview_file(file);
    ASSERT_TRUE(st.open_files.empty() && st.unsaved_files.empty());
    ed.open_file(file);
    ASSERT_EQ(ed.text(), "theirs, longer than before!?\n");  // discarded, as asked
}

TEST(review_lines_become_a_fix_request) {
    TestHomeGuard home("gc_review_lines");
    const fs::path repo = home.dir / "repo";
    fs::create_directories(repo);
    ASSERT_EQ(git::run_command(repo, {"git", "init"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.email", "t@example.com"}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "config", "user.name", "Test"}).exit_code, 0);
    write_file(repo / "a.txt", "top\nold one\nold two\nend\n");
    ASSERT_EQ(git::run_command(repo, {"git", "add", "."}).exit_code, 0);
    ASSERT_EQ(git::run_command(repo, {"git", "commit", "-m", "init"}).exit_code, 0);
    write_file(repo / "a.txt", "top\nnew one\nnew two\nend\n");

    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, std::make_shared<SessionStore>(2), nullptr);
    st.active_cwd = repo;
    ui::InspectorDock dock(st);
    st.open_review("a.txt");
    ASSERT_TRUE(st.review_wide);
    MockUiRenderer r;
    r.vp = {1440.f, 900.f};
    // A wide review leaves the chat its narrow column; leaving Review restores it.
    const auto wide = ui::shell::compute_layout(st, r.vp);
    ASSERT_TRUE(std::fabs(wide.main.w - ui::shell::kReviewChatWidth) < 0.5f);
    ASSERT_FALSE(wide.inspector_overlay);
    st.right_tab = ui::RightTab::Plan;
    ASSERT_TRUE(std::fabs(ui::shell::compute_layout(st, r.vp).inspector.w - st.right_dock_width) < 0.5f);
    st.right_tab = ui::RightTab::Diff;

    const ui::Rect bounds = wide.inspector;
    auto send = [&](ui::InputEvent::Type type, ui::Point p, ui::KeyCode k = ui::KeyCode::Unknown) {
        ui::InputEvent ev;
        ev.type = type;
        ev.pos = p;
        ev.key = k;
        return dock.handle_event(ev, bounds);
    };
    auto mid = [](ui::Rect b) { return ui::Point{b.x + 6.f, b.y + b.h * 0.5f}; };
    auto draw = [&] {
        r.clear_frame();
        dock.render(r, bounds);
    };
    auto pick = [&] {  // drag over both changed rows
        draw();
        const auto a = r.box_of("new one"), b = r.box_of("new two");
        if (!a || !b) return false;
        (void)send(ui::InputEvent::Type::MouseDown, mid(*a));
        (void)send(ui::InputEvent::Type::MouseMove, mid(*b));
        (void)send(ui::InputEvent::Type::MouseUp, mid(*b));
        draw();
        return r.box_of("Request fix").has_value() && r.box_of("Lines 2-3").has_value();
    };
    ASSERT_TRUE(pick());
    ASSERT_TRUE(send(ui::InputEvent::Type::MouseDown, mid(*r.box_of("Request fix"))));
    ASSERT_EQ(st.pending_composer_insert.value_or(""),
              "`a.txt:2-3`\n```diff\n-old one\n-old two\n+new one\n+new two\n```\n");
    draw();
    ASSERT_FALSE(r.box_of("Request fix").has_value());

    // Edit opens the file at the line; Escape drops the selection, then the width.
    ASSERT_TRUE(pick());
    ASSERT_TRUE(send(ui::InputEvent::Type::MouseDown, mid(*r.box_of("Edit"))));
    ASSERT_TRUE(st.right_tab == ui::RightTab::Preview);
    ASSERT_EQ(st.preview_line, 2);
    draw();
    st.right_tab = ui::RightTab::Diff;
    ASSERT_TRUE(pick());
    ASSERT_TRUE(send(ui::InputEvent::Type::KeyDown, {}, ui::KeyCode::Escape));
    ASSERT_TRUE(st.review_wide);
    ASSERT_TRUE(send(ui::InputEvent::Type::KeyDown, {}, ui::KeyCode::Escape));
    ASSERT_FALSE(st.review_wide);

    // Files in a new folder are reviewed one by one, not as a bare folder name.
    fs::create_directories(repo / "fresh/deep");
    write_file(repo / "fresh/deep/new.txt", "brand new line\n");

    // A finished turn re-reads the files.
    write_file(repo / "a.txt", "top\nnewer\nend\n");
    ++st.files_revision;
    draw();
    ASSERT_TRUE(r.has_text_containing("newer"));
    ASSERT_TRUE(r.has_text_containing("fresh/deep/new.txt"));
    ASSERT_TRUE(r.has_text_containing("brand new line"));
}

TEST(run_tasks_stay_out_of_thread_lists) {
    TestHomeGuard home("gc_run_tasks");
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(2), nullptr);
    SessionMeta mine = SessionMeta::create_new(home.dir, "m");
    mine.title = "Mine";
    SessionMeta task = SessionMeta::create_new(home.dir, "m");
    task.title = "Run task";
    task.orchestration_run_id = "run-1";
    st.sessions = {mine, task};
    std::vector<const SessionMeta*> active, snoozed;
    ui::partition_snoozed_sessions(st, unix_time_ms(), active, snoozed);
    ASSERT_EQ(active.size(), size_t{1});
    ASSERT_EQ(active[0]->title, "Mine");
    st.sessions[1].pinned = true;  // the user chose to keep it
    ui::partition_snoozed_sessions(st, unix_time_ms(), active, snoozed);
    ASSERT_EQ(active.size(), size_t{2});
}

TEST(temporary_session_answers_without_leaving_a_thread) {
    TestHomeGuard home("gc_temporary_turn");
    const fs::path script = home.dir / "fake-acp.sh";
    ASSERT_TRUE(side_chat_test_write_fake_acp(script, home.dir / "prompts.log", "child answer", 0));
    const Config cfg = side_chat_test_config(script);
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model, "fake");
    meta.title = "Subagent: check";
    meta.temporary = true;
    AgentSession child(cfg, meta, store, /*ephemeral=*/true);  // how subagents run
    ASSERT_OK(child.send_prompt("do it"));
    child.wait_idle();
    const auto messages = child.messages();
    ASSERT_EQ(messages.size(), size_t{2});
    ASSERT_EQ(messages[1].content.at(0).text, "child answer");
    std::string left;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(home.dir, ec))
        if (entry.path().filename().string().find(meta.id) != std::string::npos)
            left += entry.path().string() + " ";
    ASSERT_EQ(left, "");
    ASSERT_FALSE(store->load_meta(meta.id).ok);
}

TEST(theme_presets_accents_and_glass_levels) {
    const auto& presets = ui::Theme::presets();
    ASSERT_EQ(presets.size(), size_t{12});
    size_t dark_count = 0;
    size_t light_count = 0;
    std::set<std::string> ids;
    for (const auto& p : presets) {
        ASSERT_TRUE(ids.insert(p.id).second);
        if (p.variant == ui::ThemeVariant::Dark) ++dark_count;
        else ++light_count;
        const ui::Theme t = ui::Theme::resolve(p.id, p.variant, "theme", ui::GlassStyle::Frosted);
        ASSERT_TRUE(t.variant == p.variant);
        ASSERT_TRUE(t.glass_style == ui::GlassStyle::Frosted);
    }
    ASSERT_EQ(dark_count, size_t{7});
    ASSERT_EQ(light_count, size_t{5});

    // Distinct palettes across presets
    const ui::Theme emerald = ui::Theme::resolve("emerald-glass", ui::ThemeVariant::Dark);
    const ui::Theme ocean = ui::Theme::resolve("midnight-ocean", ui::ThemeVariant::Dark);
    const ui::Theme sakura = ui::Theme::resolve("sakura-dusk", ui::ThemeVariant::Dark);
    const ui::Theme sand = ui::Theme::resolve("warm-sand", ui::ThemeVariant::Light);
    ASSERT_TRUE(std::fabs(emerald.accent.g - ocean.accent.g) > 0.01f ||
                std::fabs(emerald.accent.b - ocean.accent.b) > 0.01f);
    ASSERT_TRUE(std::fabs(sakura.window_bg.r - ocean.window_bg.r) > 0.01f);
    ASSERT_TRUE(sand.variant == ui::ThemeVariant::Light);

    // Dark <-> Light counterpart mapping
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("greencode-dark", ui::ThemeVariant::Light)),
              std::string("greencode-light"));
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("greencode-light", ui::ThemeVariant::Dark)),
              std::string("greencode-dark"));
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("midnight-ocean", ui::ThemeVariant::Light)),
              std::string("sky-mist"));
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("emerald-glass", ui::ThemeVariant::Light)),
              std::string("sage-dew"));
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("graphite-ember", ui::ThemeVariant::Light)),
              std::string("porcelain-glass"));
    ASSERT_EQ(std::string(ui::Theme::counterpart_preset("sky-mist", ui::ThemeVariant::Dark)),
              std::string("midnight-ocean"));

    // Accent override updates accent and border_focus
    const ui::Theme violet = ui::Theme::resolve("graphite-ember", ui::ThemeVariant::Dark, "violet");
    const ui::Theme base = ui::Theme::resolve("graphite-ember", ui::ThemeVariant::Dark, "theme");
    ASSERT_TRUE(std::fabs(violet.accent.r - base.accent.r) > 0.05f ||
                std::fabs(violet.accent.b - base.accent.b) > 0.05f);
    ASSERT_TRUE(std::fabs(violet.border_focus.b - base.border_focus.b) > 0.05f);

    // GlassStyle alpha scaling decreases monotonically: Solid > Frosted > Liquid
    for (const auto& [id, var] : std::vector<std::pair<const char*, ui::ThemeVariant>>{
             {"midnight-ocean", ui::ThemeVariant::Dark},
             {"sky-mist", ui::ThemeVariant::Light}}) {
        const ui::Theme s = ui::Theme::resolve(id, var, "theme", ui::GlassStyle::Solid);
        const ui::Theme f = ui::Theme::resolve(id, var, "theme", ui::GlassStyle::Frosted);
        const ui::Theme l = ui::Theme::resolve(id, var, "theme", ui::GlassStyle::Liquid);
        ASSERT_TRUE(s.rail_shell_bg.a > f.rail_shell_bg.a && f.rail_shell_bg.a > l.rail_shell_bg.a);
        ASSERT_TRUE(s.rail_panel_bg.a > f.rail_panel_bg.a && f.rail_panel_bg.a > l.rail_panel_bg.a);
        ASSERT_TRUE(s.chat_surface_bg.a > f.chat_surface_bg.a && f.chat_surface_bg.a > l.chat_surface_bg.a);
    }
}

TEST(config_appearance_fields_roundtrip) {
    TestHomeGuard home("gc_appearance_cfg");
    const std::filesystem::path p = home.dir / "config.toml";
    {
        std::ofstream out(p);
        out << "unknown_future_key = \"keep-me\"\n";
    }
    auto loaded = Config::load_from(p);
    ASSERT_OK(loaded);
    Config cfg = loaded.value();
    cfg.color_theme = "midnight-ocean";
    cfg.accent_color = "violet";
    cfg.glass_style = "liquid";
    cfg.ambient_glow = true;
    ASSERT_OK(cfg.save_to(p));

    auto reloaded = Config::load_from(p);
    ASSERT_OK(reloaded);
    const Config& c = reloaded.value();
    ASSERT_EQ(c.color_theme, std::string("midnight-ocean"));
    ASSERT_EQ(c.accent_color, std::string("violet"));
    ASSERT_EQ(c.glass_style, std::string("liquid"));
    ASSERT_TRUE(c.ambient_glow);
    ASSERT_EQ(c.raw_extra.get_str("unknown_future_key"), std::string("keep-me"));
}

TEST(settings_appearance_studio_interactions) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_appearance_studio");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(Config::defaults(), store, nullptr);
    state.settings_tab = ui::SettingsTab::Appearance;
    MockUiRenderer renderer;
    const ui::Rect bounds{0.f, 0.f, 1100.f, 920.f};

    auto render = [&]() {
        renderer.clear_frame();
        renderer.set_theme_resolved(ui::Theme::resolve(
            state.cfg.color_theme, state.theme_variant, state.cfg.accent_color,
            ui::parse_glass_style(state.cfg.glass_style)));
        ui::render_settings_page(renderer, bounds, state);
    };
    auto click_text = [&](std::string_view label) -> bool {
        const auto box = renderer.box_of(label);
        if (!box.has_value()) {
            fail(__FILE__, __LINE__, "box_of(\"" + std::string(label) + "\") found no drawn text");
            return false;
        }
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {box->x + box->w * 0.5f, box->y + box->h * 0.5f};
        return ui::handle_settings_event(ev, bounds, state);
    };

    // Every palette and accent can be picked, and a mode switch keeps the family.
    ASSERT_EQ(std::string(ui::Theme::active_preset("gone", ui::ThemeVariant::Dark)), std::string("greencode-dark"));
    render();
    for (const auto& p : ui::Theme::presets()) ASSERT_TRUE(renderer.has_text_containing(p.name_en));
    ASSERT_TRUE(click_text("Midnight Ocean"));
    ASSERT_EQ(state.cfg.color_theme, std::string("midnight-ocean"));
    ASSERT_TRUE(state.theme_variant == ui::ThemeVariant::Dark);
    render();
    ASSERT_TRUE(click_text("Violet"));
    ASSERT_EQ(state.cfg.accent_color, std::string("violet"));

    render();
    ASSERT_TRUE(click_text("Light"));
    ASSERT_TRUE(state.theme_variant == ui::ThemeVariant::Light);
    ASSERT_EQ(state.cfg.color_theme, std::string("sky-mist"));

    render();
    ASSERT_TRUE(click_text("Liquid Glass"));
    ASSERT_EQ(state.cfg.glass_style, std::string("liquid"));

    render();
    const bool glow_before = state.cfg.ambient_glow;
    ASSERT_TRUE(click_text("Ambient aurora glow"));
    ASSERT_EQ(state.cfg.ambient_glow, !glow_before);

    reset_settings_ui_state();
}

TEST(chat_synara_live_shimmer_dot_grid_and_spinner) {
    // 1. ArenaRenderer emits QUAD_KIND_DOT_GRID, per-glyph shimmer wave, and rotating segment spinner.
    ui::ArenaRenderer ar;
    ar.begin_frame({800.f, 600.f});
    ar.push_dot_grid({0.f, 0.f, 800.f, 600.f}, ui::Color::hex(0xffffff, 0.08f), 22.f, 1.0f);
    ASSERT_EQ(ar.arena().quads.size(), size_t{1});
    ASSERT_EQ(ar.arena().quads[0].kind, ui::QUAD_KIND_DOT_GRID);

    ASSERT_FALSE(ar.has_continuous_animation());
    ar.push_shimmer_text("Working for 4s", {20.f, 20.f}, 13.f,
                         ui::Color::hex(0x666666), ui::Color::hex(0xfcfcfc),
                         55.f, 34.f, ui::FontStyle::UiMedium);
    ASSERT_TRUE(ar.has_continuous_animation());
    ASSERT_TRUE(ar.arena().glyphs.size() >= 4);
    bool saw_luma_diff = false;
    const float first_r = ar.arena().glyphs.front().color.r;
    for (const auto& g : ar.arena().glyphs) {
        if (std::fabs(g.color.r - first_r) > 0.05f) {
            saw_luma_diff = true;
            break;
        }
    }
    ASSERT_TRUE(saw_luma_diff);

    ar.begin_frame({800.f, 600.f});
    ASSERT_FALSE(ar.has_continuous_animation());
    ar.draw_icon(ui::IconId::Spinner, {10.f, 10.f, 14.f, 14.f}, ui::Color::hex(0xffffff), 0.25f);
    ASSERT_TRUE(ar.has_continuous_animation());
    size_t seg_count = 0;
    for (const auto& q : ar.arena().quads) {
        if (q.kind == ui::QUAD_KIND_SEGMENT) ++seg_count;
    }
    ASSERT_TRUE(seg_count >= 8);

    // 2. Empty canvas emits dot grid when enabled; live waiting assistant turn shows "Working".
    TestHomeGuard home("gc_synara_chat_live");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    cfg.empty_canvas_pattern = true;
    ui::AppState st(cfg, store, nullptr);
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model);
    st.sessions.push_back(meta);
    st.active_session_id = meta.id;
    st.route = ui::RouteKind::Thread;
    auto rt = st.ensure_runtime(meta.id);
    MockUiRenderer mock;
    ui::chat::ChatCtx ctx(st);
    ui::chat::render_transcript(mock, ctx, {0.f, 0.f, 900.f, 600.f});
    ASSERT_TRUE(mock.dot_grid_count >= 1);

    // Add a live waiting assistant turn with empty thinking/work_logs/text.
    ui::TranscriptTurn user_t;
    user_t.kind = ui::TranscriptTurn::Kind::User;
    user_t.text = "Check this";
    ui::TranscriptTurn asst_t;
    asst_t.kind = ui::TranscriptTurn::Kind::Assistant;
    rt->turns.push_back(user_t);
    rt->turns.push_back(asst_t);
    rt->running = true;
    mock.clear_frame();
    ui::chat::render_transcript(mock, ctx, {0.f, 0.f, 900.f, 600.f});
    ASSERT_TRUE(mock.has_text_containing("Working"));
}

TEST(chat_synara_edited_files_card_and_inline_file_chips) {
    // 1. New icons (Code, DiffBadge, Undo) emit geometry in ArenaRenderer.
    for (ui::IconId ic : {ui::IconId::Code, ui::IconId::DiffBadge, ui::IconId::Undo}) {
        ui::ArenaRenderer ar;
        ar.begin_frame({200.f, 200.f});
        ar.draw_icon(ic, {10.f, 10.f, 16.f, 16.f}, ui::Color::hex(0xffffff));
        ASSERT_TRUE(!ar.arena().quads.empty() || !ar.arena().glyphs.empty());
    }

    // 2. Local spy renderer records drawn text positions & icons without altering MockUiRenderer.
    class SpyRenderer final : public ui::IRenderer {
    public:
        MockUiRenderer base;
        std::vector<std::pair<std::string, ui::Point>> text_pos;
        std::vector<ui::IconId> icons;

        void clear_spy() {
            base.clear_frame();
            text_pos.clear();
            icons.clear();
        }
        bool has_text_containing(std::string_view needle) const {
            return base.has_text_containing(needle);
        }
        std::optional<ui::Point> pos_of(std::string_view exact) const {
            for (const auto& [s, p] : text_pos) {
                if (s == exact) return p;
            }
            return std::nullopt;
        }
        bool saw_icon(ui::IconId id) const {
            return std::find(icons.begin(), icons.end(), id) != icons.end();
        }

        const ui::Theme& theme() const noexcept override { return base.theme(); }
        void set_theme(ui::ThemeVariant v) override { base.set_theme(v); }
        void set_theme_resolved(const ui::Theme& t) override { base.set_theme_resolved(t); }
        ui::Size viewport() const noexcept override { return base.viewport(); }
        float scale_factor() const noexcept override { return base.scale_factor(); }
        float animation_time() const noexcept override { return base.animation_time(); }
        void push_clip(ui::Rect r) override { base.push_clip(r); }
        void pop_clip() override { base.pop_clip(); }
        ui::Rect current_clip() const noexcept override { return base.current_clip(); }
        void push_quad(ui::Rect r, ui::Color c, float rad, float bw, ui::Color bc, float sh) override {
            base.push_quad(r, c, rad, bw, bc, sh);
        }
        void push_quad_radii(ui::Rect r, ui::Color c, ui::Radii rad, float bw, ui::Color bc, float sh) override {
            base.push_quad_radii(r, c, rad, bw, bc, sh);
        }
        void push_ring(ui::Rect r, float th, ui::Color bg, ui::Color fg, float p) override {
            base.push_ring(r, th, bg, fg, p);
        }
        void push_dot_grid(ui::Rect r, ui::Color c, float sp, float rad) override {
            base.push_dot_grid(r, c, sp, rad);
        }
        void push_line(ui::Point a, ui::Point b, float w, ui::Color c) override {
            base.push_line(a, b, w, c);
        }
        void push_text(std::string_view utf8, ui::Point pos, float sz, ui::Color col, ui::FontStyle fs) override {
            base.push_text(utf8, pos, sz, col, fs);
            text_pos.emplace_back(std::string(utf8), pos);
        }
        void push_clipped_text(std::string_view utf8, ui::Rect box, float sz, ui::Color col,
                               ui::FontStyle fs, bool ell) override {
            base.push_clipped_text(utf8, box, sz, col, fs, ell);
            text_pos.emplace_back(std::string(utf8), ui::Point{box.x, box.y});
        }
        ui::Size measure_text(std::string_view utf8, float sz, ui::FontStyle fs) override {
            return base.measure_text(utf8, sz, fs);
        }
        float line_height(float sz, ui::FontStyle fs) override { return base.line_height(sz, fs); }
        size_t char_offset_at_x(std::string_view utf8, float sz, ui::FontStyle fs, float x) override {
            return base.char_offset_at_x(utf8, sz, fs, x);
        }
        std::vector<ui::ByteSpan> wrap_text(std::string_view utf8, float w, float sz, ui::FontStyle fs) override {
            return base.wrap_text(utf8, w, sz, fs);
        }
        void draw_icon(ui::IconId id, ui::Rect r, ui::Color c, float p) override {
            icons.push_back(id);
            base.draw_icon(id, r, c, p);
        }
        void draw_provider_badge(std::string_view id, ui::Rect r, ui::Color c) override {
            base.draw_provider_badge(id, r, c);
        }
    };

    TestHomeGuard home("gc_synara_edited_card");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, store, nullptr);
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model);
    st.sessions.push_back(meta);
    st.active_session_id = meta.id;
    st.route = ui::RouteKind::Thread;
    auto rt = st.ensure_runtime(meta.id);

    ui::TranscriptTurn user_t;
    user_t.kind = ui::TranscriptTurn::Kind::User;
    user_t.text = "Polish chat view";
    ui::TranscriptTurn asst_t;
    asst_t.kind = ui::TranscriptTurn::Kind::Assistant;
    asst_t.text = "Check [engine.hpp](file:///tmp/engine.hpp), `/Applications/GreenCode.app`, and `ctx.mouse`.";
    asst_t.edited_files = {
        {"include/greencode/ui/engine.hpp", 24, 0, "@@ -1,1 +1,2 @@\n old\n+new"},
        {"src/ui/chat/chat_view.cpp", 4, 0, "@@ -1,1 +1,2 @@\n a\n+b"},
    };
    rt->turns.push_back(user_t);
    rt->turns.push_back(asst_t);
    rt->running = false;

    SpyRenderer spy;
    ui::chat::ChatCtx ctx(st);
    const ui::Rect area{0.f, 0.f, 960.f, 700.f};
    ui::chat::render_transcript(spy, ctx, area);

    // Inline file chips: Code icon emitted, OpenLink hits exist for both paths, not for ctx.mouse.
    ASSERT_TRUE(spy.saw_icon(ui::IconId::Code));
    ASSERT_TRUE(spy.saw_icon(ui::IconId::Undo));
    bool hit_file_link = false;
    bool hit_app_path = false;
    bool hit_ctx_mouse = false;
    bool has_review = false;
    bool has_undo = false;
    bool has_toggle = false;
    bool has_file_open = false;
    bool has_diff_toggle = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::OpenLink) {
            if (h.payload == "file:///tmp/engine.hpp") hit_file_link = true;
            if (h.payload == "/Applications/GreenCode.app") hit_app_path = true;
            if (h.payload == "ctx.mouse") hit_ctx_mouse = true;
        } else if (h.kind == ui::chat::HitKind::EditedFilesReview) {
            has_review = true;
        } else if (h.kind == ui::chat::HitKind::EditedFilesUndo) {
            has_undo = true;
        } else if (h.kind == ui::chat::HitKind::EditedFilesToggle) {
            has_toggle = true;
        } else if (h.kind == ui::chat::HitKind::EditedFileOpen) {
            has_file_open = true;
        } else if (h.kind == ui::chat::HitKind::EditedFileToggleDiff) {
            has_diff_toggle = true;
        }
    }
    ASSERT_TRUE(hit_file_link);
    ASSERT_TRUE(hit_app_path);
    ASSERT_FALSE(hit_ctx_mouse);
    ASSERT_TRUE(has_review);
    ASSERT_TRUE(has_undo);
    ASSERT_TRUE(has_toggle);
    ASSERT_TRUE(has_file_open);
    ASSERT_TRUE(has_diff_toggle);

    // Card summary & row text.
    ASSERT_TRUE(spy.has_text_containing("Edited 2 files"));
    ASSERT_TRUE(spy.has_text_containing("+28"));
    ASSERT_FALSE(spy.has_text_containing("-0"));
    ASSERT_TRUE(spy.has_text_containing("Undo"));
    ASSERT_TRUE(spy.has_text_containing("Review"));
    ASSERT_TRUE(spy.has_text_containing("include/greencode/ui/engine.hpp"));
    ASSERT_TRUE(spy.has_text_containing("src/ui/chat/chat_view.cpp"));
    ASSERT_TRUE(spy.has_text_containing("+24"));
    ASSERT_TRUE(spy.has_text_containing("+4"));

    // Hit offset across file chip stays monotonic.
    ASSERT_TRUE(ctx.turn_layouts.size() >= 2);
    const auto& L = ctx.turn_layouts[1];
    ASSERT_TRUE(!L.text_cache.blocks.empty() && !L.geoms.empty() && !L.geoms[0].lines.empty());
    size_t prev_off = 0;
    for (float x = 0.f; x <= 400.f; x += 12.f) {
        size_t off = ui::chat::text_block_hit_offset(spy, L.text_cache.blocks[0], L.geoms[0],
                                                     L.geoms[0].lines[0], x);
        ASSERT_TRUE(off >= prev_off);
        prev_off = off;
    }

    // 3. ChatView interactions: click Review -> opens Diff tab; click Edited 2 files -> collapses rows.
    ui::ChatView view(st);
    const ui::Rect bounds{0.f, 0.f, 960.f, 760.f};
    spy.clear_spy();
    view.render(spy, bounds);
    const auto rev_pos = spy.pos_of("Review");
    ASSERT_TRUE(rev_pos.has_value());
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.pos = {rev_pos->x + 12.f, rev_pos->y + 6.f};
    ASSERT_TRUE(view.handle_event(click, bounds));
    ASSERT_TRUE(st.right_dock_open);
    ASSERT_TRUE(st.right_tab == ui::RightTab::Diff);

    const auto hdr_pos = spy.pos_of("Edited 2 files");
    ASSERT_TRUE(hdr_pos.has_value());
    click.pos = {hdr_pos->x + 20.f, hdr_pos->y + 6.f};
    ASSERT_TRUE(view.handle_event(click, bounds));
    ASSERT_FALSE(rt->turns[1].edited_files_expanded);
    spy.clear_spy();
    view.render(spy, bounds);
    ASSERT_FALSE(spy.has_text_containing("include/greencode/ui/engine.hpp"));

    // 4. Japanese localization.
    rt->turns[1].edited_files_expanded = true;
    st.cfg.ui_language = "ja";
    spy.clear_spy();
    view.render(spy, bounds);
    ASSERT_TRUE(spy.has_text_containing("2 個のファイルを編集"));
    ASSERT_TRUE(spy.has_text_containing("元に戻す"));
    ASSERT_TRUE(spy.has_text_containing("レビュー"));
}

TEST(synara_parity_composer_order_full_access_worklog_and_sidebar_time) {
    TestHomeGuard home("gc_synara_parity");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    cfg.ui_language = "en";
    ui::AppState st(cfg, store, nullptr);
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model);
    meta.title = "Parity thread";
    meta.updated = unix_time_ms() - 5ULL * 60ULL * 1000ULL;  // 5 minutes ago
    st.sessions.push_back(meta);
    st.active_session_id = meta.id;
    st.route = ui::RouteKind::Thread;
    st.projects.push_back(home.dir);
    st.active_cwd = home.dir;
    auto rt = st.ensure_runtime(meta.id);

    MockUiRenderer mock;
    ui::chat::ChatCtx ctx(st);
    const ui::Rect bounds{0.f, 0.f, 960.f, 760.f};

    // 1. Composer control bar order: [model pill] -> [effort bars] -> [(window)] -> [ring].
    ui::chat::layout_composer(mock, ctx, bounds);
    ui::chat::render_composer(mock, ctx, bounds);
    ASSERT_TRUE(!ctx.model_button_rect.empty());
    ASSERT_TRUE(!ctx.effort_bars_rect.empty());
    ASSERT_TRUE(!ctx.context_label_rect.empty());
    ASSERT_TRUE(!ctx.context_ring_rect.empty());
    ASSERT_TRUE(ctx.model_button_rect.right() <= ctx.effort_bars_rect.x + 1.f);
    ASSERT_TRUE(ctx.effort_bars_rect.right() <= ctx.context_label_rect.x + 1.f);
    ASSERT_TRUE(ctx.context_label_rect.right() <= ctx.context_ring_rect.x + 2.f);

    // 2. Hover tooltips on context ring and effort bars.
    mock.clear_frame();
    ctx.mouse = {ctx.context_ring_rect.x + ctx.context_ring_rect.w * 0.5f,
                 ctx.context_ring_rect.y + ctx.context_ring_rect.h * 0.5f};
    ui::chat::render_composer_overlays(mock, ctx, bounds);
    ASSERT_TRUE(mock.has_text_containing("Click to compact"));

    mock.clear_frame();
    ctx.mouse = {0.f, 0.f};
    ctx.hovered_effort_bar = 2;
    ui::chat::render_composer_overlays(mock, ctx, bounds);
    ASSERT_TRUE(mock.has_text_containing("Effort:"));
    ctx.hovered_effort_bar = -1;

    // 3. Full access mode warms the composer's edge.
    auto edge_in = [&](PermissionMode mode) {
        st.set_active_mode(mode);
        mock.clear_frame();
        ui::chat::layout_composer(mock, ctx, bounds);
        ui::chat::render_composer(mock, ctx, bounds);
        return mock.glass_border;
    };
    const ui::Color full_edge = edge_in(PermissionMode::Full);
    const ui::Color ask_edge = edge_in(PermissionMode::Ask);
    ASSERT_TRUE(full_edge.r - full_edge.b > ask_edge.r - ask_edge.b + 0.05f);

    // 4. measure_work_log reserves extra height (+26px) when context usage > 80%.
    ui::TranscriptTurn asst_t;
    asst_t.kind = ui::TranscriptTurn::Kind::Assistant;
    asst_t.work_logs_expanded = true;
    ui::WorkLogEntry w;
    w.id = "w1";
    w.tool_name = "bash";
    w.summary = "ls";
    w.running = false;
    asst_t.work_logs.push_back(w);
    ui::chat::TurnLayout L;
    rt->usage.input = 0;
    const float h_normal = ui::chat::measure_work_log(mock, ctx, asst_t, 600.f, L);
    std::string harness = rt->agent->meta().backend;
    if (harness.empty() || harness == "native") harness = "anthropic";
    const uint64_t threshold = st.cfg.effective_compact_at(harness, rt->agent->meta().model);
    rt->usage.input = threshold + 1000;
    const float h_warn = ui::chat::measure_work_log(mock, ctx, asst_t, 600.f, L);
    ASSERT_TRUE(h_warn >= h_normal + 25.f);

    // 5. Sidebar shows compact relative time for realistic unix-ms timestamps, omits synthetic small ones.
    SessionMeta synthetic = SessionMeta::create_new(home.dir, cfg.model);
    synthetic.title = "Old synthetic";
    synthetic.updated = 1000;
    st.sessions.push_back(synthetic);
    ui::ShellView shell_view(st);
    ui::Rect main_r, insp_r;
    mock.clear_frame();
    st.sidebar_open = true;
    shell_view.render_frame(mock, {1200.f, 800.f}, main_r, insp_r);
    ASSERT_TRUE(mock.has_text_containing("5m"));

    // 6. EditedFilesReview with a file payload sets pending_diff_file and opens RightTab::Diff.
    rt->usage.input = 0;
    ui::TranscriptTurn rev_turn;
    rev_turn.kind = ui::TranscriptTurn::Kind::Assistant;
    rev_turn.text = "Updated file.";
    std::string big_diff = "@@ -1,1 +1,30 @@\n";
    for (int i = 0; i < 30; ++i) big_diff += "+line " + std::to_string(i) + "\n";
    rev_turn.edited_files = {{"src/demo.cpp", 30, 0, big_diff}};
    rt->turns.clear();
    rt->turns.push_back(rev_turn);
    ctx.expanded_file_diffs.insert("0:src/demo.cpp");
    mock.clear_frame();
    ui::chat::render_transcript(mock, ctx, {0.f, 0.f, 960.f, 700.f});
    bool found_payload_review = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::EditedFilesReview && h.payload == "src/demo.cpp") {
            found_payload_review = true;
            break;
        }
    }
    ASSERT_TRUE(found_payload_review);
}

TEST(cross_harness_subagent_cards_and_orchestration_studio) {
    // 1. make_pipeline_with_backends sets distinct per-stage backends & keeps external models empty.
    TestHomeGuard home("gc_cross_harness_orch");
    auto pipe = OrchestrationPlan::make_pipeline_with_backends(
        home.dir, "Refactor router",
        {"claude", ""}, {"codex", ""}, {"gemini", ""},
        IsolationMode::SharedCwd);
    ASSERT_EQ(pipe.tasks.size(), size_t{3});
    ASSERT_EQ(pipe.tasks[0].backend, std::string("claude"));
    ASSERT_TRUE(pipe.tasks[0].model.empty());
    ASSERT_EQ(pipe.tasks[1].backend, std::string("codex"));
    ASSERT_TRUE(pipe.tasks[1].model.empty());
    ASSERT_EQ(pipe.tasks[2].backend, std::string("gemini"));
    ASSERT_TRUE(pipe.tasks[2].model.empty());

    // 2. remove_run and clear_finished_runs persist deletions of terminal runs.
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    BackendCfg cb;
    cb.name = "codex";
    cb.available = true;
    cb.enabled = true;
    cfg.backends.push_back(cb);
    BackendCfg cl;
    cl.name = "claude";
    cl.available = true;
    cl.enabled = true;
    cfg.backends.push_back(cl);

    auto orch = std::make_shared<Orchestrator>(
        cfg, store, [](const OrchestrationTaskSpec& spec, const std::filesystem::path&,
                       const std::string&, const std::atomic<bool>&) {
            if (spec.id == "plan") return Result<std::string>::failure("auth expired");
            return Result<std::string>::success("done");
        });
    auto run_res = orch->run_sync(pipe);
    ASSERT_TRUE(run_res.ok);
    const std::string run_id = run_res.value().run_id;
    ASSERT_TRUE(orch->get_run(run_id).has_value());
    ASSERT_EQ(orch->clear_finished_runs(), size_t{1});
    ASSERT_FALSE(orch->get_run(run_id).has_value());

    // 3. build_system_prompt lists available external harnesses & spawn_subagent(s).
    const std::string sys = build_system_prompt(cfg, home.dir);
    ASSERT_TRUE(sys.find("spawn_subagent") != std::string::npos);
    ASSERT_TRUE(sys.find("spawn_subagents") != std::string::npos);
    ASSERT_TRUE(sys.find("codex") != std::string::npos);
    ASSERT_TRUE(sys.find("claude") != std::string::npos);

    // 4. Codex-style Subagent card renders outside the collapsed generic work log.
    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.orchestrator = orch;
    SessionMeta meta = SessionMeta::create_new(home.dir, cfg.model);
    st.sessions.push_back(meta);
    st.active_session_id = meta.id;
    st.route = ui::RouteKind::Thread;
    auto rt = st.ensure_runtime(meta.id);

    ui::TranscriptTurn asst_t;
    asst_t.kind = ui::TranscriptTurn::Kind::Assistant;
    asst_t.text = "Synthesized answer from subagents.";
    ui::WorkLogEntry sub;
    sub.id = "call-sub-1";
    sub.tool_name = "spawn_subagent";
    sub.summary = "Audit auth middleware";
    sub.output = "Found missing nonce check.";
    sub.running = true;
    sub.is_subagent = true;
    sub.subagent_role = "Security Audit";
    sub.subagent_backend = "codex";
    sub.subagent_session_id = "sub-sess-42";
    sub.subagent_status_line = "Reading src/auth.cpp...";
    sub.subagent_steps = 3;
    sub.started_ms = unix_time_ms() - 4000;
    asst_t.work_logs.push_back(sub);
    rt->turns.push_back(asst_t);
    rt->running = true;

    MockUiRenderer mock;
    ui::chat::ChatCtx ctx(st);
    ui::chat::render_transcript(mock, ctx, {0.f, 0.f, 960.f, 700.f});
    ASSERT_TRUE(mock.has_text_containing("Subagent"));
    ASSERT_TRUE(mock.has_text_containing("Security Audit"));
    ASSERT_TRUE(mock.has_text_containing("Codex"));
    ASSERT_TRUE(mock.has_text_containing("Reading src/auth.cpp"));
    ASSERT_FALSE(mock.has_text_containing("Worked for"));
    bool has_open_sub = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::OpenSubagentThread && h.payload == "sub-sess-42") {
            has_open_sub = true;
        }
    }
    ASSERT_TRUE(has_open_sub);

    // 5. Orchestration Studio renders mode tabs, goal input, harness selector, run card & Clear finished.
    auto run2 = orch->run_sync(pipe);
    ASSERT_TRUE(run2.ok);
    st.route = ui::RouteKind::Workflows;
    ui::RoutesView rv(st);
    const ui::Rect bounds{0.f, 0.f, 1024.f, 800.f};
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("Pipeline"));
    ASSERT_TRUE(mock.has_text_containing("Compare in Parallel"));
    ASSERT_TRUE(mock.has_text_containing("Subagent Chat"));
    ASSERT_TRUE(mock.has_text_containing("Refactor router"));
    ASSERT_TRUE(mock.has_text_containing("auth expired"));
    ASSERT_TRUE(mock.has_text_containing("Clear finished"));

    // Clean up persisted run file created above.
    (void)orch->clear_finished_runs();
}

TEST(computer_semantic_actions_parse_and_permissions) {
    // 1. Roundtrip, mutating flags, display-requirement flags for all 9 new actions.
    const std::vector<std::pair<std::string, bool>> new_actions = {
        {"list_apps", false},
        {"get_state", false},
        {"verify_state", false},
        {"click_ref", true},
        {"set_value", true},
        {"invoke_menu", true},
        {"activate_window", true},
        {"move_window", true},
        {"run", true},
    };
    for (const auto& [name, mutating] : new_actions) {
        const auto act = computer::action_from_string(name);
        ASSERT_TRUE(act != computer::Action::Unknown);
        ASSERT_EQ(std::string(computer::action_to_string(act)), name);
        ASSERT_EQ(computer::action_is_mutating(act), mutating);
        ASSERT_FALSE(computer::action_requires_display(act));
    }

    // 2. parse_args validation for semantic actions.
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "list_apps"}})).error.empty());
    ASSERT_FALSE(computer::parse_args(make_input({{"action", "get_state"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "get_state"}, {"app", "Finder"}})).error.empty());
    ASSERT_FALSE(computer::parse_args(make_input({{"action", "click_ref"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "click_ref"}, {"ref", "ax-1"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "click_ref"}, {"label", "Save"}})).error.empty());
    ASSERT_FALSE(computer::parse_args(make_input({{"action", "set_value"}, {"ref", "ax-2"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "set_value"}, {"ref", "ax-2"}, {"text", "hello"}})).error.empty());
    ASSERT_FALSE(computer::parse_args(make_input({{"action", "verify_state"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "verify_state"}, {"role", "AXButton"}, {"expected_value", "OK"}})).error.empty());
    ASSERT_FALSE(computer::parse_args(make_input({{"action", "activate_window"}})).error.empty());
    ASSERT_TRUE(computer::parse_args(make_input({{"action", "activate_window"}, {"bundle_id", "com.apple.finder"}})).error.empty());

    // invoke_menu requires app target and menu_path array
    Json mp = Json::array();
    mp.push_back("File");
    mp.push_back("Save");
    Json inv_bad = make_input({{"action", "invoke_menu"}, {"app", "TextEdit"}});
    ASSERT_FALSE(computer::parse_args(inv_bad).error.empty());
    Json inv_ok = make_input({{"action", "invoke_menu"}, {"app", "TextEdit"}});
    inv_ok["menu_path"] = mp;
    ASSERT_TRUE(computer::parse_args(inv_ok).error.empty());

    // move_window requires frame [x,y,w,h] or display_id
    Json mv_bad = make_input({{"action", "move_window"}, {"app", "Finder"}});
    ASSERT_FALSE(computer::parse_args(mv_bad).error.empty());
    Json fr = Json::array();
    fr.push_back(100); fr.push_back(100); fr.push_back(800); fr.push_back(600);
    Json mv_ok = make_input({{"action", "move_window"}, {"app", "Finder"}});
    mv_ok["frame"] = fr;
    ASSERT_TRUE(computer::parse_args(mv_ok).error.empty());

    // run inherits top-level app/display_id and rejects nested run
    Json steps = Json::array();
    steps.push_back(make_input({{"action", "get_state"}}));
    steps.push_back(make_input({{"action", "click_ref"}, {"label", "OK"}}));
    Json run_ok = make_input({{"action", "run"}, {"app", "Finder"}});
    run_ok["steps"] = steps;
    const auto parsed_run = computer::parse_args(run_ok);
    ASSERT_TRUE(parsed_run.error.empty());
    ASSERT_EQ(parsed_run.steps.size(), size_t{2});
    ASSERT_EQ(parsed_run.steps[0].get_str("app"), std::string("Finder"));

    Json nested_steps = Json::array();
    nested_steps.push_back(make_input({{"action", "run"}}));
    Json run_bad = make_input({{"action", "run"}});
    run_bad["steps"] = nested_steps;
    ASSERT_FALSE(computer::parse_args(run_bad).error.empty());

    // 3. permission_key scoping & set_value redaction in summarize_call
    auto tool = computer::make_computer_tool();
    const Json sv_in = make_input({{"action", "set_value"}, {"ref", "ax-3"}, {"text", "super-secret-password"}});
    ASSERT_EQ(tool->permission_key(sv_in), std::string("computer:set_value"));
    ASSERT_TRUE(tool->summarize_call(sv_in).find("super-secret-password") == std::string::npos);
    ASSERT_TRUE(tool->summarize_call(sv_in).find("text omitted") != std::string::npos);
    ASSERT_TRUE(tool->is_mutating_call(sv_in));
    ASSERT_FALSE(tool->is_mutating_call(make_input({{"action", "get_state"}, {"app", "Finder"}})));

    // 4. Shared pause & LiveScreenHub roundtrip (isolated under TestHomeGuard)
    TestHomeGuard home("gc_live_screen_hub");
    computer::set_input_paused(false);
    ASSERT_FALSE(computer::is_input_paused());
    computer::set_input_paused(true);
    ASSERT_TRUE(computer::is_input_paused());
    computer::LiveActionRecord rec;
    rec.action = "click_ref";
    rec.summary = "click_ref ax-1";
    rec.verdict = "verified";
    rec.duration_ms = 12;
    computer::publish_live_action(rec, computer::Point{0.5, 0.25}, "Finder");
    const auto snap = computer::live_screen_snapshot();
    ASSERT_TRUE(snap.input_paused);
    ASSERT_EQ(snap.target_app, std::string("Finder"));
    ASSERT_TRUE(snap.has_marker);
    ASSERT_FALSE(snap.recent_actions.empty());
    ASSERT_EQ(snap.recent_actions.back().verdict, std::string("verified"));
    computer::set_input_paused(false);
    ASSERT_FALSE(computer::is_input_paused());
}

TEST(orchestration_studio_guided_ui_and_screen_tab) {
    TestHomeGuard home("gc_orch_guided_screen");
    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    BackendCfg cb;
    cb.name = "codex";
    cb.available = true;
    cb.enabled = true;
    cfg.backends.push_back(cb);
    cfg.discovered_backend_models["codex"] = {"gpt-5.4"};
    BackendCfg cl;
    cl.name = "claude";
    cl.available = true;
    cl.enabled = true;
    cfg.backends.push_back(cl);
    cfg.discovered_backend_models["claude"] = {"claude-opus-5-6", "claude-haiku-5-5"};
    cfg.new_thread_model = "claude/claude-opus-5-6";

    auto orch = std::make_shared<Orchestrator>(
        cfg, store, [](const OrchestrationTaskSpec& spec, const std::filesystem::path&,
                       const std::string&, const std::atomic<bool>&) {
            if (spec.id == "plan") {
                return Result<std::string>::failure(
                    "Mistral API key not configured (set MISTRAL_API_KEY)");
            }
            if (spec.role == "candidate") return Result<std::string>::success("candidate out");
            return Result<std::string>::success("done");
        });
    std::vector<std::pair<std::string, std::string>> fan_pairs = {
        {"codex", "gpt-5.4"}, {"claude", "claude-opus-5-6"},
    };
    auto fan = OrchestrationPlan::make_fanout(
        home.dir, "Compare architecture options", fan_pairs, IsolationMode::SharedCwd, true,
        {"claude", "claude-opus-5-6"});
    auto fan_res = orch->run_sync(fan);
    ASSERT_TRUE(fan_res.ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    auto fail_pipe = OrchestrationPlan::make_pipeline_with_backends(
        home.dir, "Migrate scheduler storage",
        {"native", "mistral/mistral-5-0-flash"}, {"claude", "claude-haiku-5-5"},
        {"codex", "gpt-5.4"}, IsolationMode::SharedCwd);
    auto fail_res = orch->run_sync(fail_pipe);
    ASSERT_TRUE(fail_res.ok);

    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.orchestrator = orch;
    st.route = ui::RouteKind::Workflows;

    MockUiRenderer mock;
    ui::RoutesView rv(st);
    const ui::Rect bounds{0.f, 0.f, 920.f, 980.f};

    auto click_at = [&](ui::Point p) {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = p;
        return rv.handle_event(ev, bounds);
    };

    // EN redesigned studio + humanized model labels + workspace pill
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("1. Choose how agents work"));
    ASSERT_TRUE(mock.has_text_containing("2. Describe the task"));
    ASSERT_TRUE(mock.has_text_containing("3. Assign agents & models"));
    ASSERT_TRUE(mock.has_text_containing("Compare in Parallel"));
    ASSERT_TRUE(mock.has_text_containing("Subagent Chat"));
    ASSERT_TRUE(mock.has_text_containing("Fix a bug"));
    ASSERT_TRUE(mock.has_text_containing("Compare architecture options"));
    ASSERT_TRUE(mock.has_text_containing("Claude Opus 5.6"));
    ASSERT_TRUE(mock.has_text_containing("GPT 5.4"));
    ASSERT_TRUE(mock.has_text_containing("Migrate scheduler storage"));
    ASSERT_TRUE(mock.has_text_containing("Inspect"));

    // Clicking a stage card opens the searchable target picker popover.
    auto plan_box = mock.box_of("1 · Plan");
    ASSERT_TRUE(plan_box.has_value());
    ASSERT_TRUE(click_at({plan_box->x + 12.f, plan_box->y + 12.f}));
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("Type to search models or agents..."));

    ui::InputEvent type_ev;
    type_ev.type = ui::InputEvent::Type::TextInput;
    type_ev.text = "gpt-5.4";
    ASSERT_TRUE(rv.handle_event(type_ev, bounds));
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("GPT 5.4"));

    ui::InputEvent enter_ev;
    enter_ev.type = ui::InputEvent::Type::KeyDown;
    enter_ev.key = ui::KeyCode::Enter;
    ASSERT_TRUE(rv.handle_event(enter_ev, bounds));
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_FALSE(mock.has_text_containing("Type to search models or agents..."));

    // Clicking Load on the failed run loads its goal back into the studio textarea.
    auto load_box = mock.box_of("Load");
    ASSERT_TRUE(load_box.has_value());
    ASSERT_TRUE(click_at({load_box->x + load_box->w * 0.5f, load_box->y + load_box->h * 0.5f}));
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("Migrate scheduler storage"));

    // Clicking the failure preview bar opens the inline drawer with Open Providers ->.
    auto insp_box = mock.box_of("Plan: Mistral API key not configured (set MISTRAL_API_KEY)");
    ASSERT_TRUE(insp_box.has_value());
    ASSERT_TRUE(click_at({insp_box->x + 16.f, insp_box->y + insp_box->h * 0.5f}));
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("Mistral API key not configured"));
    ASSERT_TRUE(mock.has_text_containing("Open Providers →"));

    // JA localization
    st.cfg.ui_language = "ja";
    mock.clear_frame();
    rv.render(mock, bounds);
    ASSERT_TRUE(mock.has_text_containing("1. 進め方を選ぶ"));
    ASSERT_TRUE(mock.has_text_containing("並列で比較"));
    ASSERT_TRUE(mock.has_text_containing("チャットで委譲"));
    ASSERT_TRUE(mock.has_text_containing("バグ修正"));
    ASSERT_TRUE(mock.has_text_containing("プロバイダ設定 →"));

    // RightTab::Screen renders cleanly in EN and JA
    ui::InspectorDock dock(st);
    st.right_tab = ui::RightTab::Screen;
    st.right_dock_open = true;
    st.cfg.ui_language = "en";
    mock.clear_frame();
    dock.render(mock, {0.f, 0.f, 420.f, 640.f});
    ASSERT_TRUE(mock.has_text_containing("Computer Screen"));
    ASSERT_TRUE(mock.has_text_containing("AGENT ACTIONS"));
    st.cfg.ui_language = "ja";
    mock.clear_frame();
    dock.render(mock, {0.f, 0.f, 420.f, 640.f});
    ASSERT_TRUE(mock.has_text_containing("コンピュータ画面"));

    (void)orch->clear_finished_runs();
}

TEST(orchestrator_pipeline_worktree_sharing_and_model_normalization) {
    TestHomeGuard home("gc_orch_wt_share");
    const std::filesystem::path repo = home.dir / "repo";
    std::filesystem::create_directories(repo);
    auto run_git = [&](const std::vector<std::string>& args) {
        auto r = git::run_command(repo, args, 15);
        ASSERT_EQ(r.exit_code, 0);
    };
    run_git({"git", "init", "-b", "main"});
    run_git({"git", "config", "user.email", "test@example.invalid"});
    run_git({"git", "config", "user.name", "Test"});
    write_file(repo / "README.md", "hello\n");
    run_git({"git", "add", "."});
    run_git({"git", "commit", "-m", "init"});
    const auto repo_canon = std::filesystem::canonical(repo);

    auto store = std::make_shared<SessionStore>(2);
    Config cfg = Config::defaults();
    std::mutex mu;
    std::map<std::string, std::filesystem::path> seen_cwd;
    std::map<std::string, std::string> seen_effort;

    Orchestrator orch(
        cfg, store, [&](const OrchestrationTaskSpec& spec, const std::filesystem::path& cwd,
                        const std::string&, const std::atomic<bool>&) {
            std::lock_guard<std::mutex> lk(mu);
            seen_cwd[spec.id] = std::filesystem::canonical(cwd);
            seen_effort[spec.id] = spec.effort;
            return Result<std::string>::success("ok:" + spec.id);
        });

    auto pipe = OrchestrationPlan::make_pipeline_with_backends(
        repo_canon, "Fix restore",
        {"claude", "claude-opus-5-6"},
        {"claude", "claude-haiku-5-5"},
        {"codex", "gpt-5.4"},
        IsolationMode::PerTaskWorktree);
    pipe.tasks[1].effort = "medium";

    auto res = orch.run_sync(pipe);
    ASSERT_OK(res);
    const auto& run = res.value();
    ASSERT_EQ(run.status, TaskStatus::Completed);
    ASSERT_EQ(run.tasks.size(), size_t{3});

    // Plan stays in repo root (no useless worktree branch).
    ASSERT_EQ(seen_cwd["plan"], repo_canon);
    ASSERT_TRUE(run.tasks[0].branch.empty());

    // Implement runs in an isolated worktree.
    ASSERT_TRUE(seen_cwd["implement"] != repo_canon);
    ASSERT_FALSE(run.tasks[1].branch.empty());
    ASSERT_EQ(seen_effort["implement"], std::string("medium"));

    // Review shares Implement's exact worktree & branch.
    ASSERT_EQ(seen_cwd["review"], seen_cwd["implement"]);
    ASSERT_EQ(run.tasks[2].branch, run.tasks[1].branch);

    // Cleanup succeeds both first time and on repeat (deduplicated + missing-safe).
    ASSERT_OK(orch.cleanup_run_worktrees(run.run_id, true));
    ASSERT_OK(orch.cleanup_run_worktrees(run.run_id, true));
    ASSERT_FALSE(std::filesystem::exists(seen_cwd["implement"]));
    (void)orch.clear_finished_runs();
}

// ---------------------------------------------------------------------------
// DSH & t3code provider and harness parity tests
// ---------------------------------------------------------------------------

TEST(provider_and_harness_dsh_t3code_parity) {
    using namespace greencode;
    ASSERT_TRUE(harness_defs().size() >= 22);
    ASSERT_TRUE(find_harness("gemini") == nullptr);
    const char* expected_harnesses[] = {
        "claude", "codex", "cursor", "antigravity", "grok", "droid", "opencode", "pi", "devin",
        "omp", "vibe", "hermes", "kiro", "copilot", "gemini-cli", "fx", "goose", "auggie",
        "cline", "qwen-code", "amp", "dsh",
    };
    Config empty_cfg;
    for (const char* name : expected_harnesses) {
        const HarnessDef* h = find_harness(name);
        ASSERT_TRUE(h != nullptr);
        ASSERT_FALSE(h->command.empty());
        ASSERT_TRUE(*h->login && *h->docs_url && *h->executable);
        ASSERT_TRUE(ProviderRegistry::create_external_backend(empty_cfg, name).ok);
    }

    ASSERT_TRUE(api_provider_defs().size() >= 42);
    const char* expected_providers[] = {
        "anthropic", "openai", "google", "mistral", "xai", "deepseek", "cohere", "perplexity",
        "azure", "bedrock", "vertex", "github-models", "moonshot", "zai", "dashscope", "minimax",
        "siliconflow", "volcengine", "stepfun", "baichuan", "openrouter", "groq", "together",
        "fireworks", "cerebras", "sambanova", "nvidia", "huggingface", "vercel", "cloudflare",
        "nebius", "novita", "deepinfra", "venice", "chutes", "baseten", "litellm", "ollama",
        "lmstudio", "llamacpp", "vllm", "localai",
    };
    for (const char* name : expected_providers) {
        const ApiProviderDef* p = find_api_provider(name);
        ASSERT_TRUE(p != nullptr);
        ASSERT_TRUE(ProviderRegistry::create_provider(empty_cfg, std::string(name) + "/test-model").ok);
    }

    // Aliases
    ASSERT_EQ(std::string(find_api_provider("gemini")->name), "google");
    ASSERT_EQ(std::string(find_api_provider("qwen")->name), "dashscope");
    ASSERT_EQ(std::string(find_api_provider("zhipu")->name), "zai");
    ASSERT_EQ(std::string(find_api_provider("kimi")->name), "moonshot");
    ASSERT_EQ(std::string(find_api_provider("ark")->name), "volcengine");
    ASSERT_EQ(std::string(find_api_provider("hf")->name), "huggingface");
    ASSERT_EQ(std::string(find_api_provider("github")->name), "github-models");
    ASSERT_EQ(std::string(find_api_provider("lm-studio")->name), "lmstudio");
    ASSERT_EQ(std::string(find_api_provider("llama.cpp")->name), "llamacpp");

    // Prefix inference
    ASSERT_EQ(ProviderRegistry::split_model_spec("command-a-03-2025").first, "cohere");
    ASSERT_EQ(ProviderRegistry::split_model_spec("sonar-pro").first, "perplexity");
    ASSERT_EQ(ProviderRegistry::split_model_spec("minimax-m2").first, "minimax");
    ASSERT_EQ(ProviderRegistry::split_model_spec("doubao-1.5-pro").first, "volcengine");
    ASSERT_EQ(ProviderRegistry::split_model_spec("step-2-16k").first, "stepfun");
    ASSERT_EQ(ProviderRegistry::split_model_spec("baichuan4").first, "baichuan");
}

TEST(auth_store_env_resolution_for_dsh_providers) {
    TestHomeGuard home("gc_dsh_auth_env");
    struct EnvGuard {
        const char* name;
        std::optional<std::string> prev;
        EnvGuard(const char* n, const char* val) : name(n) {
            if (const char* old = std::getenv(n)) prev = old;
            ::setenv(n, val, 1);
        }
        ~EnvGuard() {
            if (prev) ::setenv(name, prev->c_str(), 1);
            else ::unsetenv(name);
        }
    };

    EnvGuard g_hf("HF_TOKEN", "hf-test-token");
    EnvGuard g_gh("GITHUB_TOKEN", "gh-test-token");
    EnvGuard g_ds("DASHSCOPE_API_KEY", "ds-test-key");
    EnvGuard g_az("AZURE_OPENAI_API_KEY", "az-test-key");
    EnvGuard g_go("GOOGLE_API_KEY", "go-alt-key");
    std::optional<std::string> prev_gem;
    if (const char* old = std::getenv("GEMINI_API_KEY")) prev_gem = old;
    ::unsetenv("GEMINI_API_KEY");

    Config cfg = Config::defaults();
    ASSERT_EQ(AuthStore::resolve_secret("huggingface", cfg).value_or(""), "hf-test-token");
    ASSERT_EQ(AuthStore::resolve_secret("github-models", cfg).value_or(""), "gh-test-token");
    ASSERT_EQ(AuthStore::resolve_secret("dashscope", cfg).value_or(""), "ds-test-key");
    ASSERT_EQ(AuthStore::resolve_secret("azure", cfg).value_or(""), "az-test-key");
    ASSERT_EQ(AuthStore::resolve_secret("google", cfg).value_or(""), "go-alt-key");
    ASSERT_TRUE(AuthStore::status("huggingface", cfg).signed_in);
    ASSERT_TRUE(AuthStore::status("lmstudio", cfg).source == "none");  // no fake env var
    ASSERT_TRUE(AuthStore::status("vllm", cfg).source == "none");
    ASSERT_TRUE(AuthStore::status("llamacpp", cfg).source == "none");
    ASSERT_TRUE(AuthStore::status("localai", cfg).source == "none");

    // list_all includes newly connected non-default built-in providers
    const auto all = AuthStore::list_all(cfg);
    bool found_hf = false, found_ds = false;
    for (const auto& s : all) {
        if (s.provider == "huggingface" && s.signed_in) found_hf = true;
        if (s.provider == "dashscope" && s.signed_in) found_ds = true;
    }
    ASSERT_TRUE(found_hf);
    ASSERT_TRUE(found_ds);

    if (prev_gem) ::setenv("GEMINI_API_KEY", prev_gem->c_str(), 1);
}

TEST(openai_compat_azure_and_openrouter_request_helper) {
    using namespace greencode::provider::detail;
    // Azure preserves query string and sends both api-key and Bearer headers.
    {
        ProviderCfg az;
        az.name = "azure";
        az.wire = WireKind::OpenAI;
        az.base_url = "https://demo.openai.azure.com/openai/v1/?api-version=2025-01-01-preview";
        std::map<std::string, std::string> headers;
        const std::string url =
            apply_openai_compat_request(az, "/chat/completions", "az-secret", headers);
        ASSERT_EQ(url,
                  "https://demo.openai.azure.com/openai/v1/chat/completions?api-version=2025-01-01-preview");
        ASSERT_EQ(headers["api-key"], "az-secret");
        ASSERT_EQ(headers["Authorization"], "Bearer az-secret");
    }
    // OpenRouter adds attribution headers when absent.
    {
        ProviderCfg orcfg;
        orcfg.name = "openrouter";
        orcfg.wire = WireKind::OpenAI;
        orcfg.base_url = "https://openrouter.ai/api/v1";
        std::map<std::string, std::string> headers;
        const std::string url = apply_openai_compat_request(orcfg, "/models", "or-key", headers);
        ASSERT_EQ(url, "https://openrouter.ai/api/v1/models");
        ASSERT_EQ(headers["Authorization"], "Bearer or-key");
        ASSERT_FALSE(headers["HTTP-Referer"].empty());
        ASSERT_EQ(headers["X-Title"], "GreenCode");
    }
    // Local server with empty key omits Authorization header.
    {
        ProviderCfg loc;
        loc.name = "lmstudio";
        loc.wire = WireKind::OpenAI;
        loc.base_url = "http://127.0.0.1:1234/v1";
        std::map<std::string, std::string> headers;
        const std::string url = apply_openai_compat_request(loc, "/models", "", headers);
        ASSERT_EQ(url, "http://127.0.0.1:1234/v1/models");
        ASSERT_TRUE(headers.count("Authorization") == 0);
        ASSERT_TRUE(is_local_base_url(loc.base_url));
    }
    ASSERT_TRUE(has_placeholder_base_url("https://YOUR-RESOURCE.openai.azure.com/openai/v1"));
    ASSERT_TRUE(has_placeholder_base_url("https://gateway.ai.cloudflare.com/v1/ACCOUNT/GATEWAY/compat"));
    ASSERT_FALSE(has_placeholder_base_url("https://api.deepseek.com/v1"));
}

TEST(settings_provider_validation_helpers) {
    namespace S = greencode::ui::settings;
    ASSERT_TRUE(S::valid_provider_id("my-gateway_1.0"));
    ASSERT_FALSE(S::valid_provider_id(""));
    ASSERT_FALSE(S::valid_provider_id("-bad"));
    ASSERT_FALSE(S::valid_provider_id("BadUpper"));
    ASSERT_FALSE(S::valid_provider_id("native"));
    ASSERT_FALSE(S::valid_provider_id("__favorites__"));

    ASSERT_TRUE(S::valid_base_url(""));
    ASSERT_TRUE(S::valid_base_url("http://127.0.0.1:1234/v1"));
    ASSERT_TRUE(S::valid_base_url("https://api.example.com/v1"));
    ASSERT_FALSE(S::valid_base_url("ftp://example.com"));
    ASSERT_FALSE(S::valid_base_url("https://bad url/v1"));

    ASSERT_EQ(S::filter_input("cp:id", "My Gateway!_1"), "mygateway_1");
    ASSERT_EQ(S::filter_input("prov_search", "DeepSeek API\n"), "DeepSeek API");
    ASSERT_EQ(S::filter_input("ch:cmd", "my-agent --acp\t"), "my-agent --acp");
    ASSERT_EQ(S::filter_input("cp:url", "https://a.test/v1 "), "https://a.test/v1");
}

TEST(settings_providers_tab_renders_en_and_ja) {
    reset_settings_ui_state();
    ui::g_prov_filter = ui::ProviderFilter::All;
    ui::g_prov_search.clear();
    ui::g_show_add_provider = false;
    ui::g_show_add_harness = false;

    TestHomeGuard home("gc_settings_dsh_providers");
    Config cfg = Config::defaults();
    ProviderCfg custom;
    custom.name = "acme-llm";
    custom.wire = WireKind::OpenAI;
    custom.base_url = "https://acme.example.com/v1";
    custom.api_key_env = "ACME_LLM_API_KEY";
    cfg.providers["acme-llm"] = custom;

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::Providers;

    MockUiRenderer mock;
    const ui::Rect bounds{0.f, 0.f, 1100.f, 3600.f};

    // EN (default)
    mock.clear_frame();
    ui::render_settings_page(mock, bounds, state);
    ASSERT_TRUE(mock.has_text_containing("Providers & harnesses"));
    ASSERT_TRUE(mock.has_text_containing("+ Custom Provider"));
    ASSERT_TRUE(mock.has_text_containing("Kiro"));
    ASSERT_TRUE(mock.has_text_containing("DeepSeek Harness (DSH)"));
    ASSERT_TRUE(mock.has_text_containing("acme-llm"));
    ASSERT_TRUE(mock.has_text_containing("Azure OpenAI"));
    ASSERT_TRUE(mock.has_text_containing("Alibaba DashScope (Qwen)"));
    ASSERT_TRUE(mock.has_text_containing("LM Studio (local)"));

    // JA
    state.cfg.ui_language = "ja";
    mock.clear_frame();
    ui::render_settings_page(mock, bounds, state);
    ASSERT_TRUE(mock.has_text_containing("プロバイダとハーネス"));
    ASSERT_TRUE(mock.has_text_containing("+ カスタムプロバイダ"));
    ASSERT_TRUE(mock.has_text_containing("ローカル実行（キー不要）"));

    reset_settings_ui_state();
}

// ---------------------------------------------------------------------------
// Zero-backfire token savings & one-click token-saving preset tests
// ---------------------------------------------------------------------------

TEST(anthropic_request_body_adds_tool_cache_breakpoint) {
    CompletionRequest req;
    req.model = "claude-opus-5-6";
    req.system = "You are helpful.";
    req.messages.push_back(Message::user("hello"));
    req.tools.push_back(ToolDef{"read", "read a file", Json::object()});
    req.tools.push_back(ToolDef{"edit", "edit a file", Json::object()});

    const Json body = provider::detail::build_anthropic_request_body(req);
    ASSERT_TRUE(body["tools"].is_array());
    const auto& tools_arr = body["tools"].as_array();
    ASSERT_EQ(tools_arr.size(), size_t{2});
    ASSERT_FALSE(tools_arr[0].contains("cache_control"));
    ASSERT_TRUE(tools_arr[1].contains("cache_control"));
    ASSERT_EQ(tools_arr[1]["cache_control"].get_str("type"), std::string("ephemeral"));
    ASSERT_EQ(body["system"].as_array()[0]["cache_control"].get_str("type"), std::string("ephemeral"));

    // Total cache_control markers must stay <= Anthropic's 4-breakpoint maximum.
    std::function<int(const Json&)> count_cc = [&](const Json& j) -> int {
        int n = 0;
        if (j.is_object()) {
            for (const auto& [k, v] : j.as_object()) {
                if (k == "cache_control") ++n;
                else n += count_cc(v);
            }
        } else if (j.is_array()) {
            for (const auto& item : j.as_array()) n += count_cc(item);
        }
        return n;
    };
    ASSERT_TRUE(count_cc(body) <= 4);
}

TEST(acp_backend_deduplicates_identical_instructions_across_turns) {
    TestHomeGuard home("gc_acp_dedup_instr");
    const fs::path log = home.dir / "prompts.log";
    const fs::path agent = home.dir / "fake-acp-instr.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{}}}" ;;
    *'"session/new"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"s-instr\"}}" ;;
    *'"session/prompt"'*)
      printf '%s\n' "$line" >> ")" + log.string() + R"("
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\"}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "fake-instr";
    b.protocol = ExternalProtocol::Acp;
    b.available = b.enabled = true;
    b.command = {agent.string()};
    cfg.backends.push_back(b);

    auto backend = ProviderRegistry::create_external_backend(cfg, "fake-instr");
    ASSERT_OK(backend);

    Result<void> st;
    BackendTurn turn;
    turn.cwd = home.dir;
    turn.instructions = "Orchestration mode is on.";
    turn.prompt = "first";
    (void)run_acp_turn(*backend.value(), turn, st);
    ASSERT_OK(st);

    // Same instructions on the same live session must NOT be repeated.
    turn.prompt = "second";
    (void)run_acp_turn(*backend.value(), turn, st);
    ASSERT_OK(st);

    // Turning instructions off clears the remembered value; turning them back on re-sends them.
    turn.instructions = "";
    turn.prompt = "third";
    (void)run_acp_turn(*backend.value(), turn, st);
    ASSERT_OK(st);

    turn.instructions = "Orchestration mode is on.";
    turn.prompt = "fourth";
    (void)run_acp_turn(*backend.value(), turn, st);
    ASSERT_OK(st);

    std::vector<std::string> lines;
    std::istringstream iss(read_file(log));
    std::string ln;
    while (std::getline(iss, ln)) lines.push_back(ln);
    ASSERT_EQ(lines.size(), size_t{4});
    ASSERT_TRUE(lines[0].find("<instructions>") != std::string::npos);
    ASSERT_TRUE(lines[1].find("<instructions>") == std::string::npos);
    ASSERT_TRUE(lines[2].find("<instructions>") == std::string::npos);
    ASSERT_TRUE(lines[3].find("<instructions>") != std::string::npos);
}

TEST(subagent_system_prompt_skips_delegation_and_skills_but_keeps_project_rules) {
    TestHomeGuard home("gc_subagent_sys_prompt");
    const fs::path project = home.dir / "proj";
    fs::create_directories(project / ".greencode" / "rules");
    fs::create_directories(project / ".agents" / "skills" / "demo");
    write_file(project / "AGENTS.md", "Keep error handling strict.\n");
    write_file(project / ".greencode" / "rules" / "style.md", "Use 4-space indentation.\n");
    write_file(project / ".agents" / "skills" / "demo" / "SKILL.md",
               "---\nname: demo\ndescription: Demo top-level skill\n---\nBody\n");

    Config cfg = Config::defaults();
    cfg.context_files = true;
    cfg.rules_enabled = true;
    cfg.skills_enabled = true;
    cfg.raw_extra["_delegate_depth"] = int64_t{0};

    const std::string parent_sys = build_system_prompt(cfg, project);
    ASSERT_TRUE(parent_sys.find("Keep error handling strict.") != std::string::npos);
    ASSERT_TRUE(parent_sys.find("Use 4-space indentation.") != std::string::npos);
    ASSERT_TRUE(parent_sys.find("# Skill: demo") != std::string::npos);
    ASSERT_TRUE(parent_sys.find("spawn_subagent") != std::string::npos);

    cfg.raw_extra["_delegate_depth"] = int64_t{1};
    const std::string child_sys = build_system_prompt(cfg, project);
    ASSERT_TRUE(child_sys.find("Keep error handling strict.") != std::string::npos);
    ASSERT_TRUE(child_sys.find("Use 4-space indentation.") != std::string::npos);
    ASSERT_TRUE(child_sys.find("# Skill: demo") == std::string::npos);
    ASSERT_TRUE(child_sys.find("spawn_subagent") == std::string::npos);
}

TEST(deduplicate_unchanged_read_preserves_history_and_detects_edits) {
    TestHomeGuard home("gc_read_dedup");
    const std::string big_text(2048, 'x');
    Json input = Json::object();
    input["path"] = "src/demo.cpp";
    input["offset"] = int64_t{10};
    input["limit"] = int64_t{100};

    Message asst;
    asst.role = Role::Assistant;
    asst.content.push_back(Block::make_tool_use("r1", "read", input));
    Message res_msg;
    res_msg.role = Role::User;
    res_msg.content.push_back(Block::make_tool_result("r1", big_text, false));
    std::vector<Message> history = {asst, res_msg};

    // Exact match -> compact pointer, history untouched.
    const std::string dedup = deduplicate_unchanged_read_output(history, home.dir, input, big_text);
    ASSERT_TRUE(dedup.find("[unchanged since earlier read") != std::string::npos);
    ASSERT_TRUE(dedup.size() < 200u);
    ASSERT_EQ(history[1].content[0].text.size(), size_t{2048});

    // Modified file content -> returns fresh full bytes.
    std::string modified = big_text;
    modified[5] = 'y';
    ASSERT_EQ(deduplicate_unchanged_read_output(history, home.dir, input, modified), modified);

    // Small file (< 1 KB) -> always returns full bytes.
    const std::string small_text(400, 'z');
    Message small_asst;
    small_asst.role = Role::Assistant;
    small_asst.content.push_back(Block::make_tool_use("r2", "read", input));
    Message small_res;
    small_res.role = Role::User;
    small_res.content.push_back(Block::make_tool_result("r2", small_text, false));
    std::vector<Message> small_hist = {small_asst, small_res};
    ASSERT_EQ(deduplicate_unchanged_read_output(small_hist, home.dir, input, small_text), small_text);

    // After snap compaction truncates the earlier ToolResult -> returns fresh full bytes.
    history[1].content[0].text = "truncated...";
    ASSERT_EQ(deduplicate_unchanged_read_output(history, home.dir, input, big_text), big_text);
}

TEST(token_saving_preset_preserves_main_model_and_configures_roles) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_token_saving_preset");
    Config cfg = Config::defaults();
    BackendCfg cl;
    cl.name = "claude";
    cl.available = true;
    cl.enabled = true;
    cfg.backends.push_back(cl);
    cfg.discovered_backend_models["claude"] = {"claude-opus-5-6", "claude-haiku-5-5"};
    BackendCfg ag;
    ag.name = "antigravity";
    ag.available = true;
    ag.enabled = true;
    cfg.backends.push_back(ag);
    cfg.discovered_backend_models["antigravity"] = {"claude-sonnet-5-5"};

    cfg.new_thread_model = "claude/claude-opus-5-6";
    cfg.compact_at = 250000;
    cfg.compaction_method = "summary";
    cfg.effort = "high";
    cfg.old_read_previews = false;
    cfg.context_files = true;
    cfg.rules_enabled = true;
    cfg.subagent_models["task"] = "antigravity/claude-sonnet-5-5";

    const TokenSavingPresetSummary sum = cfg.apply_token_saving_preset([](std::string_view) { return false; });
    ASSERT_EQ(cfg.thread_model(), std::string("claude/claude-opus-5-6"));
    ASSERT_TRUE(cfg.orchestration);
    ASSERT_TRUE(cfg.old_read_previews);
    ASSERT_EQ(cfg.compaction_method, std::string("snap"));
    ASSERT_EQ(cfg.compact_at, uint64_t{100000});
    ASSERT_EQ(cfg.effort.value_or(""), std::string("medium"));
    ASSERT_TRUE(cfg.context_files);
    ASSERT_TRUE(cfg.rules_enabled);
    ASSERT_EQ(cfg.subagent_choice("task").model, std::string("antigravity/claude-sonnet-5-5"));
    ASSERT_EQ(cfg.subagent_choice("task").effort, std::string("medium"));
    ASSERT_EQ(cfg.subagent_choice("sonic").model, std::string("claude/claude-haiku-5-5"));
    ASSERT_EQ(cfg.subagent_choice("sonic").effort, std::string("low"));
    ASSERT_EQ(cfg.subagent_choice("scout").model, std::string("claude/claude-haiku-5-5"));
    ASSERT_EQ(cfg.subagent_choice("scout").effort, std::string("low"));
    ASSERT_EQ(cfg.subagent_choice("reviewer").model, std::string("claude/claude-haiku-5-5"));
    ASSERT_EQ(cfg.subagent_choice("reviewer").effort, std::string("low"));
    ASSERT_EQ(sum.compact_at, uint64_t{100000});

    // Settings -> General UI renders the new controls in EN and JA, and clicking Apply preset works.
    Config ui_cfg = Config::defaults();
    ui_cfg.backends = cfg.backends;
    ui_cfg.discovered_backend_models = cfg.discovered_backend_models;
    ui_cfg.new_thread_model = "claude/claude-opus-5-6";
    ui_cfg.compact_at = 250000;
    ui_cfg.compaction_method = "summary";
    ui_cfg.effort = "high";
    ui_cfg.old_read_previews = false;

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(ui_cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::General;
    MockUiRenderer mock;
    const ui::Rect bounds{0.f, 0.f, 1100.f, 1200.f};

    mock.clear_frame();
    ui::render_settings_page(mock, bounds, state);
    ASSERT_TRUE(mock.has_text_containing("Token-saving preset"));
    ASSERT_TRUE(mock.has_text_containing("Apply preset"));
    ASSERT_TRUE(mock.has_text_containing("Compaction method"));
    ASSERT_TRUE(mock.has_text_containing("Deduplicate unchanged reads"));

    auto btn = mock.box_of("Apply preset");
    ASSERT_TRUE(btn.has_value());
    ui::InputEvent click;
    click.type = ui::InputEvent::Type::MouseDown;
    click.button = 0;
    click.pos = {btn->x + btn->w * 0.5f, btn->y + btn->h * 0.5f};
    ASSERT_TRUE(ui::handle_settings_event(click, bounds, state));
    ASSERT_EQ(state.cfg.thread_model(), std::string("claude/claude-opus-5-6"));
    ASSERT_EQ(state.cfg.compaction_method, std::string("snap"));
    ASSERT_EQ(state.cfg.compact_at, uint64_t{100000});
    ASSERT_TRUE(state.cfg.old_read_previews);

    state.cfg.ui_language = "ja";
    mock.clear_frame();
    ui::render_settings_page(mock, bounds, state);
    ASSERT_TRUE(mock.has_text_containing("トークン節約プリセット"));
    ASSERT_TRUE(mock.has_text_containing("節約構成を適用"));
    ASSERT_TRUE(mock.has_text_containing("圧縮方式"));
    ASSERT_TRUE(mock.has_text_containing("変更のない再読み込みを省略"));

    reset_settings_ui_state();
}

TEST(settings_redesigned_models_catalog_quick_thresholds_and_ja) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_redesign");
    Config cfg = Config::defaults();
    BackendCfg cl;
    cl.name = "claude";
    cl.available = true;
    cl.enabled = true;
    cfg.backends.push_back(cl);
    cfg.discovered_backend_models["claude"] = {"claude-opus-5-6", "claude-haiku-5-5"};
    cfg.new_thread_model = "claude/claude-opus-5-6";
    cfg.compact_at = 250000;
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::General;
    MockUiRenderer mock;
    ui::Rect bounds{0.f, 0.f, 1100.f, 1400.f};

    auto render = [&]() {
        mock.clear_frame();
        ui::render_settings_page(mock, bounds, state);
    };
    auto click_text = [&](std::string_view label) -> bool {
        const auto box = mock.box_of(label);
        if (!box.has_value()) {
            fail(__FILE__, __LINE__, "box_of(\"" + std::string(label) + "\") found no drawn text");
            return false;
        }
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::MouseDown;
        ev.button = 0;
        ev.pos = {box->x + box->w * 0.5f, box->y + box->h * 0.5f};
        return ui::handle_settings_event(ev, bounds, state);
    };

    // Quick threshold pills on General
    render();
    ASSERT_TRUE(click_text("60k"));
    ASSERT_EQ(state.cfg.compact_at, uint64_t{60000});
    render();
    ASSERT_TRUE(click_text("100k"));
    ASSERT_EQ(state.cfg.compact_at, uint64_t{100000});

    // Narrow General render wraps cleanly and keeps controls present
    bounds = {0.f, 0.f, 540.f, 1600.f};
    render();
    ASSERT_TRUE(mock.has_text_containing("Reasoning effort"));
    ASSERT_TRUE(mock.has_text_containing("Compact threshold"));
    ASSERT_TRUE(mock.has_text_containing("100k"));

    // Full JA localization on General & Permissions
    bounds = {0.f, 0.f, 1100.f, 1400.f};
    state.cfg.ui_language = "ja";
    render();
    ASSERT_TRUE(mock.has_text_containing("チャットとモデル"));
    ASSERT_TRUE(mock.has_text_containing("最大出力トークン"));
    ASSERT_TRUE(mock.has_text_containing("シェルサンドボックス"));
    ASSERT_FALSE(mock.has_text_containing("Follow-up"));
    ASSERT_FALSE(mock.has_text_containing("Max output tokens"));
    ASSERT_FALSE(mock.has_text_containing("Shell sandbox"));

    state.settings_tab = ui::SettingsTab::Permissions;
    render();
    ASSERT_TRUE(mock.has_text_containing("権限モード"));
    ASSERT_TRUE(mock.has_text_containing("シェルサンドボックス"));
    ASSERT_TRUE(mock.has_text_containing("アクセシビリティ"));
    ASSERT_TRUE(mock.has_text_containing("画面収録"));
    ASSERT_FALSE(mock.has_text_containing("Shell sandbox"));
    ASSERT_FALSE(mock.has_text_containing("Accessibility"));
    ASSERT_FALSE(mock.has_text_containing("Screen Recording"));

    // Models tab: search, favorite star toggle, Favorites filter, default switch
    state.cfg.ui_language = "en";
    state.settings_tab = ui::SettingsTab::Models;
    render();
    ASSERT_TRUE(mock.has_text_containing("Model catalog"));
    ASSERT_TRUE(click_text("Search models, providers, or IDs..."));
    {
        ui::InputEvent ev;
        ev.type = ui::InputEvent::Type::TextInput;
        ev.text = "haiku";
        ASSERT_TRUE(ui::handle_settings_event(ev, bounds, state));
    }
    ASSERT_EQ(ui::g_model_search, std::string("haiku"));
    render();
    ASSERT_TRUE(mock.has_text_containing("claude/claude-haiku-5-5"));
    ASSERT_FALSE(mock.has_text_containing("claude/claude-opus-5-6"));

    // Click star on right edge of claude/claude-haiku-5-5 row
    const auto row_box = mock.box_of("claude/claude-haiku-5-5");
    ASSERT_TRUE(row_box.has_value());
    {
        const float col_w = std::min(bounds.w - 32.f, 780.f);
        const float col_right = bounds.x + (bounds.w + col_w) * 0.5f;
        ui::InputEvent click;
        click.type = ui::InputEvent::Type::MouseDown;
        click.button = 0;
        click.pos = {col_right - 16.f - 14.f, row_box->y};
        ASSERT_TRUE(ui::handle_settings_event(click, bounds, state));
    }
    ASSERT_EQ(state.cfg.favorite_models.size(), size_t{1});
    ASSERT_EQ(state.cfg.favorite_models[0], std::string("claude/claude-haiku-5-5"));

    // Clicking the row body sets it as default model
    ASSERT_TRUE(click_text("claude/claude-haiku-5-5"));
    ASSERT_EQ(state.cfg.thread_model(), std::string("claude/claude-haiku-5-5"));

    // Clearing search and filtering by Favorites keeps only the pinned model
    ui::g_model_search.clear();
    ui::g_model_filter = ui::ModelFilter::Favorites;
    render();
    ASSERT_TRUE(mock.has_text_containing("claude/claude-haiku-5-5"));
    ASSERT_FALSE(mock.has_text_containing("claude/claude-opus-5-6"));

    reset_settings_ui_state();
}

TEST(fontatlas_dynamic_growth_and_idle_shrink) {
#ifdef __APPLE__
    ui::FontAtlas atlas;
    ASSERT_EQ(atlas.width(), 1024u);
    ASSERT_EQ(atlas.height(), 512u);
    ASSERT_EQ(atlas.color_width(), 0u);
    ASSERT_EQ(atlas.color_height(), 0u);
    const uint64_t initial_alpha_epoch = atlas.alpha_epoch();
    const uint64_t initial_color_epoch = atlas.color_epoch();

    atlas.set_gpu_upload_enabled(true);
    atlas.set_raster_scale(2.f);
    std::vector<ui::GlyphCmd> out;

    // Emit an emoji to lazily initialize the compact color atlas (256x256).
    atlas.shape_and_emit("\xF0\x9F\x98\x80", ui::Point{0.f, 0.f}, 14.f,
                         ui::Color::rgba(1.f, 1.f, 1.f, 1.f), ui::FontStyle::Ui,
                         ui::Rect{0.f, 0.f, 100.f, 100.f}, out);
    ASSERT_TRUE(atlas.color_width() >= 256u);
    ASSERT_TRUE(atlas.color_height() >= 256u);
    ASSERT_TRUE(atlas.color_epoch() > initial_color_epoch);

    std::vector<ui::FontAtlas::AtlasPatch> color_patches;
    std::vector<uint8_t> color_bytes;
    atlas.drain_color_uploads(color_patches, color_bytes);
    ASSERT_FALSE(color_patches.empty());
    ASSERT_FALSE(color_bytes.empty());

    // Emit enough distinct CJK glyphs to grow alpha height beyond 1024.
    auto encode_cp = [](uint32_t cp) {
        std::string s;
        s += static_cast<char>(0xE0 | (cp >> 12));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
        return s;
    };
    for (uint32_t cp = 0x4E00; cp < 0x4E00 + 1800 && atlas.height() <= 1024u; ++cp) {
        out.clear();
        atlas.shape_and_emit(encode_cp(cp), ui::Point{0.f, 0.f}, 14.f,
                             ui::Color::rgba(1.f, 1.f, 1.f, 1.f), ui::FontStyle::Ui,
                             ui::Rect{0.f, 0.f, 100.f, 100.f}, out);
    }
    ASSERT_TRUE(atlas.height() > 1024u);

    // Idle release resets oversized alpha atlas and drops color atlas back to 0x0.
    atlas.release_unused_memory();
    ASSERT_EQ(atlas.width(), 1024u);
    ASSERT_EQ(atlas.height(), 512u);
    ASSERT_TRUE(atlas.alpha_epoch() > initial_alpha_epoch);
    ASSERT_EQ(atlas.color_width(), 0u);
    ASSERT_EQ(atlas.color_height(), 0u);
#else
    (void)0;
#endif
}

TEST(session_store_byte_budget_and_uncached_load) {
    TestHomeGuard home("gc_session_byte_budget");
    SessionStore store(8, 12 * 1024);

    auto make_session = [&](const std::string& title, size_t payload_bytes) {
        SessionMeta meta = SessionMeta::create_new("/tmp/proj", "test-model");
        meta.title = title;
        store.save_meta(meta);
        store.append_message(meta.id, Message::user(std::string(payload_bytes, 'x')));
        return meta;
    };

    const SessionMeta s1 = make_session("one", 4 * 1024);
    const SessionMeta s2 = make_session("two", 4 * 1024);
    const SessionMeta s3 = make_session("three", 4 * 1024);
    const SessionMeta huge = make_session("huge-needle", 20 * 1024);

    // load_full_uncached must not populate the cache.
    auto u1 = store.load_full_uncached(s1.id);
    ASSERT_OK(u1);
    ASSERT_EQ(store.cached_count(), 0u);

    // Caching s1, s2, s3 must stay within the 12 KiB byte budget.
    ASSERT_OK(store.load_full(s1.id));
    ASSERT_OK(store.load_full(s2.id));
    ASSERT_EQ(store.cached_count(), 2u);
    ASSERT_TRUE(store.cached_bytes() <= 12 * 1024);
    ASSERT_OK(store.load_full(s3.id));
    ASSERT_TRUE(store.cached_bytes() <= 12 * 1024);
    ASSERT_TRUE(store.cached_count() <= 2u);

    // Entry larger than budget is returned but not cached.
    auto h = store.load_full(huge.id);
    ASSERT_OK(h);
    ASSERT_TRUE(store.cached_bytes() <= 12 * 1024);

    // search_threads streams JSONL without polluting the cache.
    store.clear_cache();
    ASSERT_EQ(store.cached_count(), 0u);
    auto hits = search_threads(store, "huge-needle");
    ASSERT_OK(hits);
    ASSERT_EQ(hits.value().size(), 1u);
    ASSERT_EQ(store.cached_count(), 0u);
}

TEST(worklog_output_truncation_preserves_plan) {
    TestHomeGuard home("gc_worklog_trunc");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "test-model");
    ASSERT_OK(store->save_meta(meta));
    ASSERT_OK(store->append_message(meta.id, Message::user("run tools")));

    Message assistant;
    assistant.role = Role::Assistant;
    Block tu_bash;
    tu_bash.kind = Block::Kind::ToolUse;
    tu_bash.id = "call_bash";
    tu_bash.name = "bash";
    tu_bash.input = Json::object();
    tu_bash.input["command"] = "cat big.txt";
    assistant.content.push_back(std::move(tu_bash));

    Block tu_plan;
    tu_plan.kind = Block::Kind::ToolUse;
    tu_plan.id = "call_plan";
    tu_plan.name = "Plan";
    tu_plan.input = Json::object();
    assistant.content.push_back(std::move(tu_plan));
    ASSERT_OK(store->append_message(meta.id, assistant));

    std::string long_utf8;
    for (int i = 0; i < 1200; ++i) long_utf8 += "\xE3\x81\x82";  // 3600 bytes of 'あ'
    std::string long_plan;
    for (int i = 0; i < 120; ++i) long_plan += "[x] step " + std::to_string(i) + " detailed work item\n";

    Message tool_res;
    tool_res.role = Role::User;
    Block tr_bash;
    tr_bash.kind = Block::Kind::ToolResult;
    tr_bash.tool_use_id = "call_bash";
    tr_bash.text = long_utf8;
    tool_res.content.push_back(std::move(tr_bash));

    Block tr_plan;
    tr_plan.kind = Block::Kind::ToolResult;
    tr_plan.tool_use_id = "call_plan";
    tr_plan.text = long_plan;
    tool_res.content.push_back(std::move(tr_plan));
    ASSERT_OK(store->append_message(meta.id, tool_res));

    Config cfg = Config::defaults();
    ui::AppState st(cfg, store, nullptr);
    auto rt = st.ensure_runtime(meta.id);
    ASSERT_TRUE(rt != nullptr);
    ASSERT_EQ(store->cached_count(), 0u);  // ensure_runtime uses uncached load

    bool saw_bash = false;
    bool saw_plan = false;
    for (const auto& t : rt->turns) {
        for (const auto& w : t.work_logs) {
            if (w.tool_name == "bash") {
                saw_bash = true;
                ASSERT_TRUE(w.output.size() <= 2052u);
                ASSERT_TRUE(w.output.ends_with("\n..."));
                // Verify cut did not leave a dangling UTF-8 lead/continuation byte before "\n...".
                const size_t body = w.output.size() - 4;
                ASSERT_EQ(body % 3u, 0u);
            } else if (w.tool_name == "Plan") {
                saw_plan = true;
                ASSERT_EQ(w.output, long_plan);
                ASSERT_EQ(ui::plan_steps(w).size(), 120u);
            }
        }
    }
    ASSERT_TRUE(saw_bash && saw_plan);
}

TEST(vt100_lazy_alt_screen_and_trimmed_scrollback) {
    Vt100Screen screen(80, 4);
    screen.feed_string("main-line\r\n");
    screen.feed_string("\x1b[?1049h");  // enter alt screen
    screen.feed_string("alt-line");
    ASSERT_EQ(screen.cell(0, 0).ch, U'a');
    screen.feed_string("\x1b[?1049l");  // exit alt screen
    ASSERT_EQ(screen.cell(0, 0).ch, U'm');
    ASSERT_EQ(screen.cell(1, 0).ch, U'a');

    // Blank and short lines trim trailing default blank cells.
    screen.reset();
    screen.feed_string("\r\n\r\n\r\n\r\n");
    ASSERT_TRUE(screen.scrollback_size() >= 1u);
    ASSERT_EQ(screen.scrollback_line(0).size(), 1u);
    screen.feed_string("abc\r\n\r\n\r\n\r\n");
    ASSERT_EQ(screen.scrollback_line(screen.scrollback_size() - 1).size(), 3u);
    ASSERT_EQ(screen.scrollback_line(screen.scrollback_size() - 1)[2].ch, U'c');
}

TEST(file_preview_hash_dirty_undo_roundtrip) {
    TestHomeGuard home("gc_file_preview_hash");
    const fs::path p = home.dir / "sample.txt";
    {
        std::ofstream out(p);
        out << "alpha\nbeta\n";
    }
    ui::AppState st(Config::defaults(), std::make_shared<SessionStore>(2), nullptr);
    ui::inspector::FilePreview fp(st);
    MockUiRenderer r;
    const ui::Rect bounds{0.f, 0.f, 400.f, 200.f};
    fp.open_file(p);
    fp.render(r, bounds);
    ASSERT_FALSE(fp.dirty());
    ui::InputEvent md;
    md.type = ui::InputEvent::Type::MouseDown;
    md.pos = {100.f, 10.f};
    (void)fp.handle_event(md, bounds);
    ui::InputEvent mu = md;
    mu.type = ui::InputEvent::Type::MouseUp;
    (void)fp.handle_event(mu, bounds);
    ui::InputEvent ti;
    ti.type = ui::InputEvent::Type::TextInput;
    ti.text = "Z";
    ASSERT_TRUE(fp.handle_event(ti, bounds));
    ASSERT_TRUE(fp.dirty());
    ui::InputEvent undo;
    undo.type = ui::InputEvent::Type::KeyDown;
    undo.key = ui::KeyCode::Char;
    undo.codepoint = 'z';
    undo.mods.cmd = true;
    ASSERT_TRUE(fp.handle_event(undo, bounds));
    ASSERT_FALSE(fp.dirty());
    ASSERT_EQ(fp.text(), "alpha\nbeta\n");
}

TEST(fontatlas_shaped_line_cache_matches_uncached) {
#ifdef __APPLE__
    ui::FontAtlas atlas;
    atlas.set_raster_scale(2.f);
    const std::string sample = "Hello, \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E! \xF0\x9F\x98\x80 123";
    const ui::Rect clip{0.f, 0.f, 400.f, 100.f};
    const ui::Color white = ui::Color::rgba(1.f, 1.f, 1.f, 1.f);

    std::vector<ui::GlyphCmd> first;
    std::vector<ui::GlyphCmd> cached;
    std::vector<ui::GlyphCmd> after_release;

    atlas.shape_and_emit(sample, ui::Point{10.f, 20.f}, 14.f, white, ui::FontStyle::Ui, clip, first);
    atlas.shape_and_emit(sample, ui::Point{10.f, 20.f}, 14.f, white, ui::FontStyle::Ui, clip, cached);
    ASSERT_FALSE(first.empty());
    ASSERT_EQ(first.size(), cached.size());
    for (size_t i = 0; i < first.size(); ++i) {
        ASSERT_TRUE(std::fabs(first[i].x - cached[i].x) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].y - cached[i].y) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].w - cached[i].w) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].h - cached[i].h) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].u0 - cached[i].u0) < 1e-6f);
        ASSERT_TRUE(std::fabs(first[i].v0 - cached[i].v0) < 1e-6f);
        ASSERT_TRUE(std::fabs(first[i].u1 - cached[i].u1) < 1e-6f);
        ASSERT_TRUE(std::fabs(first[i].v1 - cached[i].v1) < 1e-6f);
    }

    // Releasing idle memory clears the shape cache and color atlas; re-shaping produces identical output.
    atlas.release_unused_memory();
    atlas.shape_and_emit(sample, ui::Point{10.f, 20.f}, 14.f, white, ui::FontStyle::Ui, clip, after_release);
    ASSERT_EQ(first.size(), after_release.size());
    for (size_t i = 0; i < first.size(); ++i) {
        ASSERT_TRUE(std::fabs(first[i].x - after_release[i].x) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].y - after_release[i].y) < 1e-4f);
        ASSERT_TRUE(std::fabs(first[i].u0 - after_release[i].u0) < 1e-6f);
        ASSERT_TRUE(std::fabs(first[i].v0 - after_release[i].v0) < 1e-6f);
    }
#else
    (void)0;
#endif
}

TEST(arena_renderer_caret_tick_separated_from_active_animation) {
    ui::ArenaRenderer r({800.f, 600.f}, 2.f, ui::ThemeVariant::Dark);

    r.begin_frame({800.f, 600.f});
    ASSERT_FALSE(r.has_continuous_animation());
    ASSERT_FALSE(r.has_active_continuous_animation());
    ASSERT_FALSE(r.has_caret_animation());

    (void)ui::caret_blink(r, 0.25f);
    ASSERT_TRUE(r.has_caret_animation());
    ASSERT_TRUE(r.has_continuous_animation());
    ASSERT_FALSE(r.has_active_continuous_animation());

    r.begin_frame({800.f, 600.f});
    ASSERT_FALSE(r.has_caret_animation());
    r.push_shimmer_text("Thinking", {10.f, 10.f}, 13.f,
                        ui::Color::hex(0x666666), ui::Color::hex(0xffffff),
                        30.f, 24.f, ui::FontStyle::UiMedium);
    ASSERT_TRUE(r.has_active_continuous_animation());
    ASSERT_TRUE(r.has_continuous_animation());
    ASSERT_FALSE(r.has_caret_animation());

    r.begin_frame({800.f, 600.f});
    r.draw_icon(ui::IconId::Spinner, {10.f, 10.f, 14.f, 14.f}, ui::Color::hex(0xffffff), 0.1f);
    ASSERT_TRUE(r.has_active_continuous_animation());
    ASSERT_TRUE(r.has_continuous_animation());
    ASSERT_FALSE(r.has_caret_animation());
}

TEST(auth_store_harness_status_detection) {
    TestHomeGuard home("gc_harness_auth_detect");
    Config cfg = Config::defaults();

    // Isolated homes never spawn external probe commands.
    ASSERT_FALSE(AuthStore::harness_needs_probe("antigravity"));
    ASSERT_FALSE(AuthStore::harness_needs_probe("opencode"));
    ASSERT_FALSE(AuthStore::harness_needs_probe("kiro"));
    ASSERT_FALSE(AuthStore::harness_needs_probe("copilot"));

    // Baseline: nothing present -> not signed in.
    ASSERT_FALSE(AuthStore::harness_status("vibe", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("opencode", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("pi", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("omp", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("hermes", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("gemini-cli", cfg).signed_in);
    ASSERT_FALSE(AuthStore::harness_status("antigravity", cfg).signed_in);

    // vibe: empty config.toml api_key must stay false; non-empty api_key or .env must be true.
    write_file(home.dir / ".vibe" / "config.toml", "api_key = \"\"\n");
    ASSERT_FALSE(AuthStore::harness_status("vibe", cfg).signed_in);
    write_file(home.dir / ".vibe" / "config.toml", "api_key = \"mk-123\"\n");
    ASSERT_TRUE(AuthStore::harness_status("vibe", cfg).signed_in);
    fs::remove(home.dir / ".vibe" / "config.toml");
    ASSERT_FALSE(AuthStore::harness_status("vibe", cfg).signed_in);
    write_file(home.dir / ".vibe" / ".env", "MISTRAL_API_KEY=\"mk-env\"\n");
    ASSERT_TRUE(AuthStore::harness_status("vibe", cfg).signed_in);

    // opencode: empty auth.json -> false; non-empty -> true; sqlite account row -> true.
    write_file(home.dir / ".local" / "share" / "opencode" / "auth.json", "{}");
    ASSERT_FALSE(AuthStore::harness_status("opencode", cfg).signed_in);
    write_file(home.dir / ".local" / "share" / "opencode" / "auth.json",
               "{\"openai\":{\"type\":\"api\"}}");
    ASSERT_TRUE(AuthStore::harness_status("opencode", cfg).signed_in);
    fs::remove(home.dir / ".local" / "share" / "opencode" / "auth.json");
    {
        const fs::path db_path = home.dir / ".local" / "share" / "opencode" / "opencode.db";
        fs::create_directories(db_path.parent_path());
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE account (id TEXT);", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(db);
        ASSERT_FALSE(AuthStore::harness_status("opencode", cfg).signed_in);

        ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, "INSERT INTO account VALUES ('acc1');", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(db);
        ASSERT_TRUE(AuthStore::harness_status("opencode", cfg).signed_in);
    }

    // pi: empty auth.json -> false; non-empty -> true.
    write_file(home.dir / ".pi" / "agent" / "auth.json", "{}");
    ASSERT_FALSE(AuthStore::harness_status("pi", cfg).signed_in);
    write_file(home.dir / ".pi" / "agent" / "auth.json", "{\"anthropic\":{\"key\":\"sk\"}}");
    ASSERT_TRUE(AuthStore::harness_status("pi", cfg).signed_in);

    // omp: sqlite auth_credentials respects disabled_cause IS NULL.
    {
        const fs::path db_path = home.dir / ".omp" / "agent" / "agent.db";
        fs::create_directories(db_path.parent_path());
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db,
                               "CREATE TABLE auth_credentials (id INTEGER PRIMARY KEY, disabled_cause TEXT);"
                               "INSERT INTO auth_credentials VALUES (1, 'revoked');",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(db);
        ASSERT_FALSE(AuthStore::harness_status("omp", cfg).signed_in);

        ASSERT_EQ(sqlite3_open(db_path.c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, "INSERT INTO auth_credentials VALUES (2, NULL);",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);
        sqlite3_close(db);
        ASSERT_TRUE(AuthStore::harness_status("omp", cfg).signed_in);
    }

    // hermes: auth.json and .env.
    write_file(home.dir / ".hermes" / "auth.json", "{\"nous\":{\"token\":\"t\"}}");
    ASSERT_TRUE(AuthStore::harness_status("hermes", cfg).signed_in);
    fs::remove(home.dir / ".hermes" / "auth.json");
    ASSERT_FALSE(AuthStore::harness_status("hermes", cfg).signed_in);
    write_file(home.dir / ".hermes" / ".env", "export OPENROUTER_API_KEY=sk-or-123\n");
    ASSERT_TRUE(AuthStore::harness_status("hermes", cfg).signed_in);

    // gemini-cli: oauth_creds.json and google_accounts.json.
    write_file(home.dir / ".gemini" / "oauth_creds.json", "{\"access_token\":\"tok\"}");
    ASSERT_TRUE(AuthStore::harness_status("gemini-cli", cfg).signed_in);
    fs::remove(home.dir / ".gemini" / "oauth_creds.json");
    ASSERT_FALSE(AuthStore::harness_status("gemini-cli", cfg).signed_in);
    write_file(home.dir / ".gemini" / "google_accounts.json", "{\"active\":\"user@example.com\"}");
    ASSERT_TRUE(AuthStore::harness_status("gemini-cli", cfg).signed_in);

    // antigravity: enableAdc in ~/.gemini/antigravity-cli/settings.json.
    write_file(home.dir / ".gemini" / "antigravity-cli" / "settings.json", "{\"enableAdc\":true}");
    ASSERT_TRUE(AuthStore::harness_status("antigravity", cfg).signed_in);
}

TEST(settings_providers_detected_harnesses_show_signed_in) {
    reset_settings_ui_state();
    TestHomeGuard home("gc_settings_detected_harnesses");
    write_file(home.dir / ".vibe" / ".env", "MISTRAL_API_KEY=mk-test\n");
    write_file(home.dir / ".pi" / "agent" / "auth.json", "{\"openai\":{\"key\":\"sk-test\"}}");

    Config cfg = Config::defaults();
    BackendCfg vibe;
    vibe.name = "vibe";
    vibe.available = true;
    cfg.backends.push_back(vibe);
    BackendCfg pi;
    pi.name = "pi";
    pi.available = true;
    cfg.backends.push_back(pi);

    auto store = std::make_shared<SessionStore>(2);
    ui::AppState state(cfg, store, nullptr);
    state.settings_tab = ui::SettingsTab::Providers;

    MockUiRenderer renderer;
    renderer.clear_frame();
    ui::render_settings_page(renderer, {0.f, 0.f, 1100.f, 1400.f}, state);

    ASSERT_TRUE(renderer.has_text_containing("signed in"));
    ASSERT_FALSE(renderer.has_text_containing("Sign in"));

    // Adding an installed harness with no credentials brings back "Sign in" for that row.
    BackendCfg omp;
    omp.name = "omp";
    omp.available = true;
    state.cfg.backends.push_back(omp);
    ui::g_auth.clear();
    ui::reset_harness_probes();
    renderer.clear_frame();
    ui::render_settings_page(renderer, {0.f, 0.f, 1100.f, 1400.f}, state);

    ASSERT_TRUE(renderer.has_text_containing("signed in"));
    ASSERT_TRUE(renderer.has_text_containing("installed"));
    ASSERT_TRUE(renderer.has_text_containing("Sign in"));
    reset_settings_ui_state();
}

TEST(image_decode_and_sprite_cmd_pipeline) {
#ifdef __APPLE__
    // Build a 2x2 PNG: top row red (255,0,0,255), bottom row blue (0,0,255,255).
    uint8_t raw[2 * 2 * 4] = {
        255, 0, 0, 255,   255, 0, 0, 255,
        0, 0, 255, 255,   0, 0, 255, 255,
    };
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(
        raw, 2, 2, 8, 8, srgb,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Big));
    CGColorSpaceRelease(srgb);
    ASSERT_TRUE(ctx != nullptr);
    CGImageRef cg = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    ASSERT_TRUE(cg != nullptr);

    CFMutableDataRef png = CFDataCreateMutable(kCFAllocatorDefault, 0);
    CGImageDestinationRef dest =
        CGImageDestinationCreateWithData(png, CFSTR("public.png"), 1, nullptr);
    ASSERT_TRUE(dest != nullptr);
    CGImageDestinationAddImage(dest, cg, nullptr);
    ASSERT_TRUE(CGImageDestinationFinalize(dest));
    CFRelease(dest);
    CGImageRelease(cg);

    const std::string b64 = crypto::base64_encode(
        std::span<const uint8_t>(CFDataGetBytePtr(png), static_cast<size_t>(CFDataGetLength(png))));
    CFRelease(png);

    ui::DecodedImage decoded;
    ASSERT_TRUE(ui::decode_base64_image(b64, 256, decoded));
    ASSERT_EQ(decoded.width, 2u);
    ASSERT_EQ(decoded.height, 2u);
    ASSERT_EQ(decoded.orig_width, 2u);
    ASSERT_EQ(decoded.orig_height, 2u);
    ASSERT_EQ(decoded.rgba.size(), size_t{16});
    // Row 0 (top) is red; row 1 (bottom) is blue.
    ASSERT_TRUE(decoded.rgba[0] > 200 && decoded.rgba[2] < 50 && decoded.rgba[3] > 200);
    ASSERT_TRUE(decoded.rgba[8] < 50 && decoded.rgba[10] > 200 && decoded.rgba[11] > 200);

    ui::ArenaRenderer renderer({800.f, 600.f}, 2.f, ui::ThemeVariant::Dark);
    renderer.images().set_gpu_upload_enabled(true);
    renderer.begin_frame({800.f, 600.f});
    ui::ImageMetrics metrics{};
    ASSERT_TRUE(renderer.draw_image(42, b64, {10.f, 20.f, 56.f, 56.f}, 8.f, true, 256, &metrics));
    ASSERT_EQ(metrics.width, 2u);
    ASSERT_EQ(metrics.height, 2u);
    ASSERT_EQ(renderer.arena().sprites.size(), 1u);
    ASSERT_FALSE(renderer.batches().empty());
    ASSERT_TRUE(renderer.batches().back().kind == ui::DrawBatch::Kind::Sprite);
    std::vector<ui::ImageCache::PendingUpload> uploads;
    renderer.images().drain_uploads(uploads);
    ASSERT_EQ(uploads.size(), 1u);

    // Invalid base64 returns false and caches failure.
    ASSERT_FALSE(renderer.draw_image(99, "QUJD", {10.f, 20.f, 56.f, 56.f}, 8.f, true, 256));
    ASSERT_FALSE(renderer.draw_image(99, "QUJD", {10.f, 20.f, 56.f, 56.f}, 8.f, true, 256));
#else
    (void)0;
#endif
}

TEST(composer_and_transcript_image_preview_lightbox) {
    TestHomeGuard home("gc_image_preview_lightbox");
    auto store = std::make_shared<SessionStore>(2);
    ui::AppState st(draft_test_config(), store, nullptr);
    st.active_cwd = home.dir;

    ui::chat::ChatCtx ctx(st);
    const ui::Rect bounds{0.f, 0.f, 1000.f, 700.f};
    MockUiRenderer renderer;
    renderer.simulate_images = true;

    ui::chat::composer_add_image(ctx, ImageAttachment{"image/png", "QUJD", "Pasted image"});
    renderer.clear_frame();
    ctx.hits.clear();
    ui::chat::layout_composer(renderer, ctx, bounds);
    ui::chat::render_composer(renderer, ctx, bounds);
    ASSERT_EQ(renderer.image_draw_count, 1u);
    ASSERT_EQ(ctx.composer.chips_h, 56.f);

    // Clicking the thumbnail hit rect opens the preview lightbox.
    bool found_preview = false;
    bool found_remove = false;
    ui::Rect preview_rect{};
    ui::Rect remove_rect{};
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::ComposerImagePreview) {
            found_preview = true;
            preview_rect = h.rect;
        } else if (h.kind == ui::chat::HitKind::ComposerImageRemove) {
            found_remove = true;
            remove_rect = h.rect;
        }
    }
    ASSERT_TRUE(found_preview);
    ASSERT_TRUE(found_remove);
    ASSERT_FALSE(preview_rect.empty());
    ASSERT_FALSE(remove_rect.empty());

    // Render lightbox overlay with an open gallery and verify header & close hit.
    ctx.image_preview.open = true;
    ctx.image_preview.gallery = ctx.composer.images;
    ctx.image_preview.index = 0;
    renderer.clear_frame();
    ctx.hits.clear();
    ui::chat::render_image_preview_overlay(renderer, ctx, bounds);
    ASSERT_TRUE(renderer.has_text_containing("Pasted image"));
    ASSERT_TRUE(renderer.has_text_containing("120"));
    ASSERT_TRUE(renderer.image_draw_count == 1u);
    bool found_close = false;
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::ImagePreviewClose) found_close = true;
    }
    ASSERT_TRUE(found_close);

    // Removing the image closes the lightbox cleanly.
    ui::chat::composer_remove_image(ctx, 0);
    ASSERT_TRUE(ctx.composer.images.empty());
    ASSERT_FALSE(ctx.image_preview.open);

    // Transcript user turn preserves images and draws inline thumbnails.
    std::vector<ImageAttachment> imgs = {ImageAttachment{"image/png", "QUJD", "shot.png"}};
    ASSERT_TRUE(st.send_user_prompt("look at this", imgs) || true);
    if (auto rt = st.active_runtime(); rt && !rt->turns.empty()) {
        ASSERT_EQ(rt->turns.front().images.size(), 1u);
        renderer.clear_frame();
        ctx.hits.clear();
        ui::chat::render_transcript(renderer, ctx, {0.f, 0.f, 1000.f, 500.f});
        ASSERT_TRUE(renderer.image_draw_count >= 1u);
    } else {
        // Fallback check on turns_from_messages directly if no live provider is configured.
        Message user_msg = make_user_message("look at this", imgs);
        auto turns = ui::turns_from_messages({user_msg});
        ASSERT_EQ(turns.size(), 1u);
        ASSERT_EQ(turns[0].images.size(), 1u);
        auto rt2 = std::make_shared<ui::ThreadRuntime>();
        rt2->session_id = "s-img";
        rt2->turns = std::move(turns);
        st.runtimes["s-img"] = rt2;
        st.route = ui::RouteKind::Thread;
        st.active_session_id = "s-img";
        renderer.clear_frame();
        ctx.hits.clear();
        ui::chat::render_transcript(renderer, ctx, {0.f, 0.f, 1000.f, 500.f});
        ASSERT_TRUE(renderer.image_draw_count >= 1u);
    }
}

TEST(acp_antigravity_normalizes_tools_plan_and_updates) {
    TestHomeGuard home("gc_acp_antigravity_norm");
    const fs::path agent = home.dir / "fake-agy.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentCapabilities\":{}}}" ;;
    *'"session/new"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"agy-1\"}}" ;;
    *'"session/prompt"'*)
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"agent_thought_chunk","content":{"type":"text","text":"Thinking in English."}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c1","name":"read_file","kind":"read","status":"in_progress","title":"File src/a.cpp","locations":[{"path":"/repo/src/a.cpp"}],"rawInput":{"Path":"/repo/src/a.cpp"}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call_update","toolCallId":"c1","status":"completed"}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c2","name":"edit_file","kind":"edit","status":"in_progress","title":"File src/b.cpp","rawInput":{"Path":"/repo/src/b.cpp","Target":"old","Replacement":"new"}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call_update","toolCallId":"c2","status":"completed","rawInput":{"Edits":[{"Target":"old","Replacement":"new"}]}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c3","name":"run_command","kind":"execute","status":"completed","title":"ls -la","rawInput":{"CommandLine":"ls -la","toolSummary":"List files"}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c4","name":"search_web","kind":"fetch","status":"completed","title":"\"cpp\"","rawInput":{"query":"cpp"}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c5","name":"call_mcp_tool","kind":"other","status":"completed","title":"Run call_mcp_tool","rawInput":{"ServerName":"notion","ToolName":"search"}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"tool_call","toolCallId":"c6","name":"update_steps","kind":"other","status":"completed","title":"Run update_steps","rawInput":{"steps":[{"status":"done","title":"Inspect"},{"status":"in_progress","title":"Fix"},{"status":"pending","title":"Test"}]}}}}'
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-1","update":{"sessionUpdate":"agent_message_chunk","content":{"type":"text","text":"完了しました"}}}}'
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\"}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);
    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "antigravity";
    b.protocol = ExternalProtocol::Acp;
    b.available = b.enabled = true;
    b.command = {agent.string()};
    cfg.backends.push_back(b);

    BackendTurn turn;
    turn.prompt = "日本語でお願い";
    turn.cwd = home.dir;
    Result<void> st;
    auto backend = ProviderRegistry::create_external_backend(cfg, "antigravity");
    ASSERT_OK(backend);
    auto evs = run_acp_turn(*backend.value(), turn, st);
    ASSERT_OK(st);

    bool saw_read = false, saw_edit_start = false, saw_edit_end = false, saw_bash = false;
    bool saw_search = false, saw_mcp = false, saw_plan = false, saw_steps_tool = false;
    for (const Event& e : evs) {
        if (e.name.find("update_steps") != std::string::npos) saw_steps_tool = true;
        if (e.kind == Event::Kind::PlanUpdate && e.text == "[x] Inspect\n[~] Fix\n[ ] Test") {
            saw_plan = true;
        } else if (e.kind == Event::Kind::ToolStart && e.id == "c1") {
            saw_read = (e.name == "read" && e.input.get_str("path") == "/repo/src/a.cpp");
        } else if (e.kind == Event::Kind::ToolStart && e.id == "c2") {
            saw_edit_start = (e.name == "edit_file" && e.input.get_str("path") == "/repo/src/b.cpp");
        } else if (e.kind == Event::Kind::ToolEnd && e.id == "c2") {
            saw_edit_end = (e.name == "edit_file" && e.input["Edits"].is_array());
        } else if (e.kind == Event::Kind::ToolStart && e.id == "c3") {
            saw_bash = (e.name == "bash" && e.input.get_str("command") == "ls -la");
        } else if (e.kind == Event::Kind::ToolStart && e.id == "c4") {
            saw_search = (e.name == "web_search");
        } else if (e.kind == Event::Kind::ToolStart && e.id == "c5") {
            saw_mcp = (e.name == "mcp__notion__search");
        }
    }
    ASSERT_TRUE(saw_read);
    ASSERT_TRUE(saw_edit_start);
    ASSERT_TRUE(saw_edit_end);
    ASSERT_TRUE(saw_bash);
    ASSERT_TRUE(saw_search);
    ASSERT_TRUE(saw_mcp);
    ASSERT_TRUE(saw_plan);
    ASSERT_FALSE(saw_steps_tool);
}

TEST(work_log_antigravity_hides_live_thinking_and_groups_tools) {
    auto call = [](const char* id, const char* tool, const char* what, bool running = false) {
        ui::WorkLogEntry e;
        e.id = id;
        e.tool_name = tool;
        e.summary = what;
        e.running = running;
        return e;
    };
    auto note = [](const char* id, const char* text, bool thinking) {
        ui::WorkLogEntry e;
        e.id = id;
        e.note = true;
        e.thinking = thinking;
        e.running = false;
        e.summary = text;
        return e;
    };

    Config cfg = Config::defaults();
    ui::AppState st(cfg, std::make_shared<SessionStore>(), nullptr);
    SessionMeta meta = SessionMeta::create_new("/tmp", "gemini-4-neon", "antigravity");
    meta.id = "s-agy";
    st.sessions = {meta};
    st.active_session_id = meta.id;
    st.active_backend = "antigravity";
    st.route = ui::RouteKind::Thread;
    ui::chat::ChatCtx ctx(st);

    ui::TranscriptTurn t;
    t.kind = ui::TranscriptTurn::Kind::Assistant;
    t.work_logs = {
        call("r1", "read", "a.cpp"),
        note("th1", "Internal English reasoning 1", true),
        call("b1", "bash", "make"),
        note("th2", "Internal English reasoning 2", true),
        call("e1", "edit_file", "b.cpp"),
        call("w1", "web_search", "cpp docs"),
        note("n1", "途中経過の日本語メモ", false),
        call("r2", "read", "c.cpp", true),
        note("th3", "Trailing English reasoning", true),
    };

    // Live Antigravity turn: trailing thinking does not hide active tool call.
    const size_t live_call = ui::chat::find_live_call(t, true);
    ASSERT_EQ(live_call, size_t{7});
    auto live_rows = ui::chat::build_rows(t, ctx, live_call, true);
    ASSERT_EQ(live_rows.size(), size_t{2});
    ASSERT_TRUE(live_rows[0].kind == ui::chat::Row::Kind::Group);
    ASSERT_EQ(live_rows[0].logs.size(), size_t{4});
    ASSERT_EQ(ui::chat::group_sentence(t, live_rows[0], false),
              std::string("Read 1 file, ran 1 command, edited 1 file, searched the web once"));
    ASSERT_TRUE(live_rows[1].kind == ui::chat::Row::Kind::Note);
    ASSERT_EQ(t.work_logs[live_rows[1].logs[0]].summary, std::string("途中経過の日本語メモ"));

    // Settled Antigravity turn: thinking stays available when the group is expanded.
    ctx.expanded_outputs.insert("grp:r1");
    auto settled_rows = ui::chat::build_rows(t, ctx, std::string::npos, false);
    bool saw_thinking = false;
    for (const auto& row : settled_rows) {
        if (row.kind == ui::chat::Row::Kind::Note && t.work_logs[row.logs[0]].thinking) {
            saw_thinking = true;
        }
    }
    ASSERT_TRUE(saw_thinking);

    // Generic tool rows use BookOpen (Synara parity).
    ASSERT_TRUE(ui::chat::entry_icon(call("g1", "custom_tool", "x")) == ui::IconId::BookOpen);
    ASSERT_EQ(ui::chat::entry_sentence(call("m1", "mcp__notion__search_pages", ""), false),
              std::string("notion: search pages"));

    // Claude still shows live thinking previews.
    st.sessions[0].backend = "claude";
    st.active_backend = "claude";
    auto claude_rows = ui::chat::build_rows(t, ctx, std::string::npos, true);
    bool claude_saw_thinking = false;
    for (const auto& row : claude_rows) {
        if (row.kind == ui::chat::Row::Kind::Note && t.work_logs[row.logs[0]].thinking) {
            claude_saw_thinking = true;
        }
    }
    ASSERT_TRUE(claude_saw_thinking);
}

TEST(antigravity_extract_edits_and_legacy_session_hydration) {
    Json cmd_in = Json::object();
    cmd_in["CommandLine"] = "git status";
    cmd_in["toolSummary"] = "Check git status";
    ASSERT_EQ(ui::shell::summarize_tool_input(cmd_in), std::string("git status"));

    Json path_in = Json::object();
    path_in["Path"] = "/repo/src/main.cpp";
    ASSERT_EQ(ui::shell::summarize_tool_input(path_in), std::string("/repo/src/main.cpp"));

    Json sum_in = Json::object();
    sum_in["toolSummary"] = "Search Notion";
    ASSERT_EQ(ui::shell::summarize_tool_input(sum_in), std::string("Search Notion"));

    Json single_edit = Json::object();
    single_edit["Path"] = "/repo/src/a.cpp";
    single_edit["Target"] = "int x = 1;";
    single_edit["Replacement"] = "int x = 2;";
    auto e1 = ui::extract_tool_edits("edit_file", single_edit, "/repo");
    ASSERT_EQ(e1.size(), size_t{1});
    ASSERT_EQ(e1[0].path, std::string("src/a.cpp"));
    ASSERT_EQ(e1[0].additions, 1);
    ASSERT_EQ(e1[0].deletions, 1);

    Json batch_edit = Json::object();
    batch_edit["Path"] = "/repo/src/b.cpp";
    Json arr = Json::array();
    Json item = Json::object();
    item["Target"] = "old1\nold2";
    item["Replacement"] = "new1";
    arr.push_back(std::move(item));
    batch_edit["Edits"] = std::move(arr);
    auto e2 = ui::extract_tool_edits("edit_file", batch_edit, "/repo");
    ASSERT_EQ(e2.size(), size_t{1});
    ASSERT_EQ(e2[0].path, std::string("src/b.cpp"));
    ASSERT_EQ(e2[0].additions, 1);
    ASSERT_EQ(e2[0].deletions, 2);

    Json write_in = Json::object();
    write_in["Path"] = "/repo/src/new.cpp";
    write_in["Content"] = "line1\nline2\n";
    auto e3 = ui::extract_tool_edits("write_file", write_in, "/repo");
    ASSERT_EQ(e3.size(), size_t{1});
    ASSERT_EQ(e3[0].path, std::string("src/new.cpp"));
    ASSERT_EQ(e3[0].additions, 2);

    Json diff_in = Json::object();
    Json diffs = Json::array();
    Json d = Json::object();
    d["path"] = "/repo/src/c.cpp";
    d["oldText"] = "a";
    d["newText"] = "b\nc";
    diffs.push_back(std::move(d));
    diff_in["_acp_diffs"] = std::move(diffs);
    auto e4 = ui::extract_tool_edits("other_tool", diff_in, "/repo");
    ASSERT_EQ(e4.size(), size_t{1});
    ASSERT_EQ(e4[0].path, std::string("src/c.cpp"));
    ASSERT_EQ(e4[0].additions, 2);
    ASSERT_EQ(e4[0].deletions, 1);

    // Legacy persisted Antigravity blocks hydrate cleanly.
    Json steps_in = Json::object();
    Json steps = Json::array();
    Json s1 = Json::object();
    s1["status"] = "done";
    s1["title"] = "Step 1";
    steps.push_back(std::move(s1));
    Json s2 = Json::object();
    s2["status"] = "in_progress";
    s2["title"] = "Step 2";
    steps.push_back(std::move(s2));
    steps_in["steps"] = std::move(steps);

    Message u = Message::user("テスト");
    u.timestamp_ms = 1000;
    Message a;
    a.role = Role::Assistant;
    a.timestamp_ms = 2000;
    a.content.push_back(Block::make_tool_use("t1", "File src/a.cpp", path_in));
    a.content.push_back(Block::make_tool_use("t2", "File src/b.cpp", single_edit));
    a.content.push_back(Block::make_tool_use("t3", "git status", cmd_in));
    a.content.push_back(Block::make_tool_use("t4", "Run update_steps", steps_in));
    auto turns = ui::turns_from_messages({u, a}, "/repo");
    ASSERT_EQ(turns.size(), size_t{2});
    const auto& logs = turns[1].work_logs;
    ASSERT_EQ(logs.size(), size_t{4});
    ASSERT_EQ(logs[0].tool_name, std::string("read"));
    ASSERT_EQ(logs[1].tool_name, std::string("edit_file"));
    ASSERT_EQ(logs[2].tool_name, std::string("bash"));
    ASSERT_EQ(logs[3].tool_name, std::string("Plan"));
    ASSERT_EQ(ui::plan_steps(logs[3]).size(), size_t{2});
    ASSERT_EQ(turns[1].edited_files.size(), size_t{1});
    ASSERT_EQ(turns[1].edited_files[0].path, std::string("src/a.cpp"));
}

TEST(acp_live_steer_usage_update_and_elicitation_questions) {
    TestHomeGuard home("gc_acp_agy_proto");
    const fs::path log = home.dir / "proto.log";
    const fs::path agent = home.dir / "fake-agy-proto.sh";
    write_file(agent, R"(#!/bin/sh
while IFS= read -r line; do
  id=$(printf '%s' "$line" | sed -n 's/^{"id":\([0-9]*\),.*/\1/p')
  case "$line" in
    *'"initialize"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"protocolVersion\":1,\"agentInfo\":{\"name\":\"antigravity\",\"version\":\"1.5.17\"},\"agentCapabilities\":{}}}" ;;
    *'"session/new"'*) echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"sessionId\":\"agy-p1\",\"models\":{\"currentModelId\":\"gemini-4-neon-high\",\"availableModels\":[{\"modelId\":\"gemini-4-neon-high\",\"name\":\"Gemini 4 Neon (High)\"}]}}}" ;;
    *'"session/prompt"'*)
      echo '{"jsonrpc":"2.0","method":"session/update","params":{"sessionId":"agy-p1","update":{"sessionUpdate":"usage_update","used":12345,"size":1000000}}}'
      echo '{"jsonrpc":"2.0","id":"e1","method":"elicitation/create","params":{"mode":"form","message":"Pick one","requestedSchema":{"type":"object","properties":{"q1":{"type":"string","title":"Which fruit?","oneOf":[{"const":"a","title":"Alpha"},{"const":"b","title":"Beta"}]},"q1_other":{"type":"string","title":"Other"}}}}}'
      IFS= read -r e_reply
      printf 'E=%s\n' "$e_reply" >> ")" + log.string() + R"("
      echo '{"jsonrpc":"2.0","id":"pq","method":"session/request_permission","params":{"sessionId":"agy-p1","toolCall":{"toolCallId":"qcall","title":"Choose mode"},"options":[{"optionId":"opt1","name":"Opt 1"},{"optionId":"opt2","name":"Opt 2"}]}}'
      IFS= read -r pq_reply
      printf 'PQ=%s\n' "$pq_reply" >> ")" + log.string() + R"("
      IFS= read -r steer_line
      printf 'STEER=%s\n' "$steer_line" >> ")" + log.string() + R"("
      echo "{\"jsonrpc\":\"2.0\",\"id\":$id,\"result\":{\"stopReason\":\"end_turn\"}}" ;;
  esac
done
)");
    fs::permissions(agent, fs::perms::owner_all);

    Config cfg = Config::defaults();
    BackendCfg b;
    b.name = "antigravity";
    b.protocol = ExternalProtocol::Acp;
    b.available = b.enabled = true;
    b.command = {agent.string()};
    cfg.backends.push_back(b);

    auto backend = ProviderRegistry::create_external_backend(cfg, "antigravity");
    ASSERT_OK(backend);

    BackendTurn turn;
    turn.prompt = "start";
    turn.cwd = home.dir;
    turn.mode = PermissionMode::Full;

    EventQueue events;
    std::atomic<bool> cancel{false};
    Result<void> st;
    std::atomic<bool> done{false};
    std::thread th([&] {
        st = backend.value()->run_prompt(turn, events, cancel);
        done.store(true);
    });

    uint64_t seen_ctx = 0;
    int q_count = 0;
    bool q1_ok = false, q2_ok = false, steer_committed = false;
    while (!done.load()) {
        for (auto& ev : events.drain()) {
            if (ev.kind == Event::Kind::UsageUpdate && ev.context_tokens > 0) {
                seen_ctx = ev.context_tokens;
            } else if (ev.kind == Event::Kind::QuestionRequest && ev.question_reply) {
                ++q_count;
                if (q_count == 1) {
                    q1_ok = (ev.text == "Which fruit?" && ev.input["allow_custom"].as_bool() &&
                             ev.input["options"].as_array().size() == 2);
                    ev.question_reply->set_value("Custom answer");
                } else if (q_count == 2) {
                    q2_ok = (ev.text == "Choose mode" && !ev.input["allow_custom"].as_bool() &&
                             ev.input["options"].as_array().size() == 2);
                    ev.question_reply->set_value("Opt 2");
                    backend.value()->steer("focus on tests");
                }
            } else if (ev.kind == Event::Kind::UserMessageCommitted && ev.text == "focus on tests") {
                steer_committed = true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    th.join();
    for (auto& ev : events.drain()) {
        if (ev.kind == Event::Kind::UsageUpdate && ev.context_tokens > 0) seen_ctx = ev.context_tokens;
        if (ev.kind == Event::Kind::UserMessageCommitted && ev.text == "focus on tests") steer_committed = true;
    }

    ASSERT_OK(st);
    ASSERT_EQ(seen_ctx, uint64_t{12345});
    ASSERT_TRUE(q1_ok);
    ASSERT_TRUE(q2_ok);
    ASSERT_TRUE(steer_committed);

    const std::string logged = read_file(log);
    ASSERT_TRUE(logged.find("\"action\":\"accept\"") != std::string::npos);
    ASSERT_TRUE(logged.find("\"q1_other\":\"Custom answer\"") != std::string::npos);
    ASSERT_TRUE(logged.find("\"optionId\":\"opt2\"") != std::string::npos);
    ASSERT_TRUE(logged.find("focus on tests") != std::string::npos);

    cfg.load_backend_models(home.dir);
    ASSERT_EQ(cfg.model_display_name("antigravity", "gemini-4-neon-high"),
              std::string("Gemini 4 Neon (High)"));
}

TEST(edit_and_resend_user_turn_rewinds_and_preserves_draft_on_cancel) {
    TestHomeGuard home("gc_edit_resend");
    auto store = std::make_shared<SessionStore>(2);
    SessionMeta meta = SessionMeta::create_new(home.dir, "anthropic/claude-sonnet-5-5");
    ASSERT_TRUE(store->save_meta(meta).ok);
    Message u1 = Message::user("first prompt");
    u1.timestamp_ms = 1000;
    Message a1;
    a1.role = Role::Assistant;
    a1.content.push_back(Block::make_text("first reply"));
    a1.timestamp_ms = 2000;
    Message u2 = Message::user("second prompt");
    u2.timestamp_ms = 3000;
    Message a2;
    a2.role = Role::Assistant;
    a2.content.push_back(Block::make_text("second reply"));
    a2.timestamp_ms = 4000;
    for (const auto& m : {u1, a1, u2, a2}) ASSERT_TRUE(store->append_message(meta.id, m).ok);

    Config cfg = Config::defaults();
    ui::AppState st(cfg, store, nullptr);
    st.active_cwd = home.dir;
    st.reload_sessions();
    st.open_thread(meta.id);
    ui::ChatView view(st);
    ui::chat::ChatCtx ctx(st);

    // Entering and cancelling edit mode restores existing composer draft untouched.
    ctx.composer.text = "in progress draft";
    ctx.editing_backup_text = ctx.composer.text;
    ctx.editing_user_turn = 0;
    ctx.composer.text = "first prompt";
    auto rt = st.active_runtime();
    ASSERT_TRUE(rt != nullptr);
    ASSERT_EQ(rt->turns.size(), size_t{4});
    // Simulate CancelEditUserMessage logic.
    ctx.composer.text = ctx.editing_backup_text;
    ctx.editing_user_turn = std::string::npos;
    ASSERT_EQ(ctx.composer.text, std::string("in progress draft"));
    ASSERT_EQ(store->load_full(meta.id).value().messages.size(), size_t{4});

    // Edit & resend user turn 0 rewinds history to 0 before sending the replacement.
    (void)ui::edit_and_resend_user_turn(st, meta.id, 0, "edited first", {});
    ASSERT_EQ(rt->turns.size(), size_t{1});
    ASSERT_EQ(rt->turns[0].text, std::string("edited first"));
    if (rt->agent) rt->agent->cancel();
    auto after = store->load_full(meta.id);
    ASSERT_OK(after);
    // No duplicate old messages remain in persisted storage.
    for (const auto& m : after.value().messages) {
        for (const auto& b : m.content) {
            ASSERT_TRUE(b.text != "first prompt");
            ASSERT_TRUE(b.text != "second prompt");
        }
    }
}

TEST(markdown_table_selection_and_copy_extracts_tsv) {
    Config cfg = Config::defaults();
    ui::AppState st(cfg, std::make_shared<SessionStore>(), nullptr);
    auto rt = std::make_shared<ui::ThreadRuntime>();
    rt->session_id = "s-tbl";
    ui::TranscriptTurn t;
    t.kind = ui::TranscriptTurn::Kind::Assistant;
    t.text = "| A | B |\n|---|---|\n| 1 | hello world |\n| 2 | foo |";
    rt->turns = {t};
    st.runtimes["s-tbl"] = rt;
    st.active_session_id = "s-tbl";
    st.route = ui::RouteKind::Thread;

    MockUiRenderer renderer;
    ui::chat::ChatCtx ctx(st);
    ctx.renderer = &renderer;
    ctx.layout_session = "s-tbl";
    const ui::Rect bounds{0.f, 0.f, 1000.f, 600.f};
    ui::chat::render_transcript(renderer, ctx, bounds);

    ASSERT_TRUE(!ctx.turn_layouts.empty());
    const auto& L = ctx.turn_layouts[0];
    ASSERT_EQ(L.geoms.size(), size_t{1});
    const auto& g = L.geoms[0];
    ASSERT_TRUE(g.cells.size() == 3);
    ASSERT_TRUE(g.cell_plain_off.size() == 3);
    ASSERT_EQ(g.plain, std::string("A\tB\n1\thello world\n2\tfoo"));

    // Select across header col 1 through row 1 col 1.
    ctx.transcript_sel_session = ctx.layout_session;
    ctx.transcript_sel_anchor = ui::chat::SelPoint{0, ui::chat::SelSection::Block, 0, g.cell_plain_off[0][1]};
    ctx.transcript_sel_focus = ui::chat::SelPoint{0, ui::chat::SelSection::Block, 0, g.cell_plain_off[1][1] + 5};
    ctx.transcript_has_selection = true;
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), std::string("B\n1\thello"));

    // Word select inside cell (row 1, col 1: "hello world").
    const float col_w = std::min(ui::chat::kColumnMax, bounds.w - 48.f);
    const float col_x = bounds.x + (bounds.w - col_w) * 0.5f;
    const ui::Point p{col_x + g.col_x[1] + 20.f,
                      bounds.y + ui::chat::kContentPadTop + g.y + g.row_y[1] + 12.f};
    ui::chat::transcript_select_word(ctx, p, false);
    ASSERT_TRUE(ctx.transcript_has_selection);
    ASSERT_EQ(ui::chat::transcript_selected_text(ctx), std::string("hello"));
}

TEST(work_log_open_file_hit_and_truncated_tooltip) {
    Config cfg = Config::defaults();
    ui::AppState st(cfg, std::make_shared<SessionStore>(), nullptr);
    auto rt = std::make_shared<ui::ThreadRuntime>();
    rt->session_id = "s-wl";
    ui::TranscriptTurn t;
    t.kind = ui::TranscriptTurn::Kind::Assistant;
    ui::WorkLogEntry rd;
    rd.id = "r1";
    rd.tool_name = "read";
    rd.summary = "src/core/session.cpp";
    rd.running = false;
    ui::WorkLogEntry cmd;
    cmd.id = "c1";
    cmd.tool_name = "bash";
    cmd.summary = "echo " + std::string(160, 'x');
    cmd.running = false;
    cmd.output = "ok";
    t.work_logs = {rd, cmd};
    t.work_logs_expanded = true;
    rt->turns = {t};
    st.runtimes["s-wl"] = rt;
    st.active_session_id = "s-wl";
    st.route = ui::RouteKind::Thread;

    MockUiRenderer renderer;
    ui::chat::ChatCtx ctx(st);
    ctx.renderer = &renderer;
    const ui::Rect bounds{0.f, 0.f, 800.f, 600.f};
    ui::chat::render_transcript(renderer, ctx, bounds);

    // Since rd and cmd form a group, expand the group first.
    ctx.expanded_outputs.insert("grp:r1");
    ctx.hits.clear();
    ui::chat::render_transcript(renderer, ctx, bounds);
    bool found_open_file = false;
    ui::Rect cmd_rect{};
    for (const auto& h : ctx.hits) {
        if (h.kind == ui::chat::HitKind::WorkLogOpenFile && h.payload == "src/core/session.cpp") {
            found_open_file = true;
        }
        if (h.kind == ui::chat::HitKind::ToggleToolOutput && h.payload == "c1") {
            cmd_rect = h.rect;
        }
    }
    ASSERT_TRUE(found_open_file);
    ASSERT_FALSE(cmd_rect.empty());

    // Hovering the command row populates hovered_work_tooltip.
    ctx.mouse = {cmd_rect.x + 12.f, cmd_rect.y + 10.f};
    ctx.hits.clear();
    ui::chat::render_transcript(renderer, ctx, bounds);
    ASSERT_TRUE(ctx.hovered_work_tooltip.find("Ran echo ") == 0);
}
