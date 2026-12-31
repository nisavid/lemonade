#pragma once

#include <string>
#include <string_view>
#include <nlohmann/json.hpp>

namespace lemon {
namespace utils {

using json = nlohmann::json;

class JsonUtils {
public:
    // Load JSON from file
    static json load_from_file(const std::string& file_path);

    // Save JSON to file
    static void save_to_file(const json& j, const std::string& file_path);

    // Parse JSON from string
    static json parse(const std::string& json_str);

    static constexpr int kMaxNesting = 256;
    static constexpr const char* kNestingError = "JSON must not nest deeper than 256 levels";

    static bool exceeds_max_nesting(std::string_view json_str) {
        int depth = 0;
        bool in_string = false;
        for (size_t i = 0; i < json_str.size(); ++i) {
            const char c = json_str[i];
            if (in_string) {
                if (c == '\\') {
                    ++i;
                } else if (c == '"') {
                    in_string = false;
                }
            } else if (c == '"') {
                in_string = true;
            } else if (c == '[' || c == '{') {
                if (++depth > kMaxNesting) {
                    return true;
                }
            } else if ((c == ']' || c == '}') && depth > 0) {
                --depth;
            }
        }
        return false;
    }

    // Copying, printing, or comparing a deeply nested value recurses and can exhaust the
    // stack, so text from another host is refused before it becomes a value.
    static json parse_remote(std::string_view text, bool allow_exceptions = true) {
        if (!exceeds_max_nesting(text)) {
            return json::parse(text, nullptr, allow_exceptions);
        }
        if (allow_exceptions) {
            throw json::parse_error::create(101, std::size_t{0}, kNestingError, nullptr);
        }
        return json(json::value_t::discarded);
    }

    static json load_remote_file(const std::string& file_path);

    // Convert JSON to pretty string
    static std::string to_string(const json& j, int indent = 2);

    // Merge two JSON objects
    static json merge(const json& base, const json& overlay);

    // Prune keys from overlay that match base values (and recursively prune empty child objects)
    static void prune_matching(json& overlay, const json& base);

    // OpenAI compatibility: mirror max_completion_tokens to legacy max_tokens
    // when the request does not already provide max_tokens.
    static void add_legacy_max_tokens_alias(json& request);
    static json with_legacy_max_tokens_alias(const json& request);

    // Check if JSON has key
    static bool has_key(const json& j, const std::string& key);

    // Get value with default
    template<typename T>
    static T get_or_default(const json& j, const std::string& key, const T& default_value) {
        if (j.contains(key) && !j[key].is_null()) {
            return j[key].get<T>();
        }
        return default_value;
    }

    // Encode binary data to base64 string
    static std::string base64_encode(const std::string& input);

    // Decode base64 string to binary data
    static std::string base64_decode(const std::string& input);
};

} // namespace utils
} // namespace lemon
