#include "lemon/utils/json_utils.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

using lemon::utils::JsonUtils;

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool condition, const std::string& name) {
        printf("[%s] %s\n", condition ? "PASS" : "FAIL", name.c_str());
        if (condition) {
            ++passed;
        } else {
            ++failed;
        }
    }
};

static std::string repeat(const std::string& text, int count) {
    std::string out;
    for (int i = 0; i < count; ++i) out += text;
    return out;
}

static std::string arrays(int depth) {
    return repeat("[", depth) + repeat("]", depth);
}

static std::string mixed(int pairs, const std::string& inner) {
    return repeat("{\"a\":[", pairs) + inner + repeat("]}", pairs);
}

template <typename Error, typename Read>
static bool refuses(Read read) {
    try {
        read();
    } catch (const Error& e) {
        return std::string(e.what()).find(JsonUtils::kNestingError) != std::string::npos;
    } catch (...) {
    }
    return false;
}

static void remote_text_tests(TestResult& r) {
    using nlohmann::json;
    const std::string deep = arrays(257);

    r.check(JsonUtils::parse_remote(arrays(256)).dump() == arrays(256), "256 remote levels are read");
    r.check(refuses<json::parse_error>([&] { JsonUtils::parse_remote(deep); }),
            "257 remote levels are a parse error");
    r.check(JsonUtils::parse_remote(deep, false).is_discarded(),
            "257 remote levels are discarded without exceptions");
    r.check(JsonUtils::parse_remote("{\"a\": nope", false).is_discarded(),
            "invalid remote JSON is discarded without exceptions");
    r.check(refuses<std::runtime_error>([&] { JsonUtils::parse(deep); }),
            "JsonUtils::parse refuses 257 levels");

    const auto path = std::filesystem::temp_directory_path() / "lemonade_test_json_nesting.json";
    const auto load = [&path](const std::string& text) {
        std::ofstream(path, std::ios::binary) << text;
        return JsonUtils::load_remote_file(path.string());
    };
    r.check(load(arrays(256)).dump() == arrays(256), "a remote file with 256 levels is read");
    r.check(refuses<std::runtime_error>([&] { load(deep); }), "a remote file with 257 is refused");
    std::filesystem::remove(path);
}

int main() {
    TestResult r;
    const auto too_deep = [](const std::string& text) {
        return JsonUtils::exceeds_max_nesting(text);
    };

    r.check(!too_deep(arrays(256)), "256 arrays pass");
    r.check(too_deep(arrays(257)), "257 arrays do not");
    r.check(!too_deep(mixed(128, "1")), "256 mixed objects and arrays pass");
    r.check(too_deep(mixed(128, "{}")), "257 mixed objects and arrays do not");
    r.check(!too_deep("[" + repeat("[{}],", 1000) + "1]"), "siblings do not add up");

    const std::string brackets = repeat("[{", 300);
    r.check(!too_deep("[\"" + brackets + "\"]"), "brackets in a string do not count");
    r.check(!too_deep("{\"" + brackets + "\":1}"), "brackets in a key do not count");
    r.check(!too_deep("[\"\\\"" + brackets + "\"]"), "an escaped quote does not end a string");
    r.check(too_deep("[\"\\\\\"," + arrays(256) + "]"), "a quote after an escaped backslash ends it");
    r.check(!too_deep("[\"" + brackets), "a string that never ends");
    r.check(!too_deep("[\"\\"), "text that ends in a backslash");

    r.check(!too_deep(""), "empty text");
    r.check(!too_deep("{\"a\": nope"), "invalid JSON is left to the parser");
    r.check(too_deep("]]}}" + arrays(257)), "closing brackets alone do not raise the limit");

    remote_text_tests(r);

    printf("\n%d passed, %d failed\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
