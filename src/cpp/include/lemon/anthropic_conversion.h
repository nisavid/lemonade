#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/anthropic_error.h"
#include "lemon/stream_limits.h"
#include "lemon/utils/json_utils.h"

namespace lemon {
namespace anthropic {

using SseEventWriter = std::function<bool(const std::string& event, const nlohmann::json& data)>;

inline bool has_non_whitespace(const std::string& text) {
    return std::any_of(text.begin(), text.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    });
}

inline std::string make_message_id() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return "msg_" + std::to_string(millis);
}

inline std::string map_stop_reason(const nlohmann::json& choice) {
    std::string finish_reason = choice.value("finish_reason", "stop");
    if (finish_reason == "length") {
        return "max_tokens";
    }
    if (finish_reason == "tool_calls") {
        return "tool_use";
    }
    return "end_turn";
}

inline nlohmann::json extract_reasoning_block(const nlohmann::json& openai_message) {
    if (!openai_message.is_object() || !openai_message.contains("reasoning_content") ||
        !openai_message["reasoning_content"].is_string()) {
        return nullptr;
    }
    const std::string reasoning = openai_message["reasoning_content"].get<std::string>();
    if (!has_non_whitespace(reasoning)) {
        return nullptr;
    }
    return nlohmann::json{
        {"type", "thinking"},
        {"thinking", reasoning},
        {"signature", ""},
    };
}

inline void populate_anthropic_content_blocks(const nlohmann::json& openai_message,
                                              const std::string& response_text,
                                              nlohmann::json& content_blocks) {
    nlohmann::json merged = nlohmann::json::array();
    if (auto thinking = extract_reasoning_block(openai_message); !thinking.is_null()) {
        merged.push_back(std::move(thinking));
    }
    if (!response_text.empty() || (merged.empty() && content_blocks.empty())) {
        merged.push_back({{"type", "text"}, {"text", response_text}});
    }
    for (const auto& block : content_blocks) {
        merged.push_back(block);
    }
    content_blocks = std::move(merged);
}

class OpenAiToAnthropicStreamAdapter {
public:
    OpenAiToAnthropicStreamAdapter(std::string model,
                                   std::vector<std::string> warnings,
                                   std::string message_id,
                                   SseEventWriter write_event)
        : model_(std::move(model)),
          warnings_(std::move(warnings)),
          message_id_(std::move(message_id)),
          write_event_(std::move(write_event)) {}

    bool feed(const char* data, size_t len) {
        if (sent_error_ || write_failed_) {
            return false;
        }
        bool stopped = false;
        const bool within_limit = sse_buffer_.feed(data, len, [&](const std::string& line) {
            if (stopped || line.empty()) {
                return;
            }
            if (line.front() == ':') {
                stopped = !send_event("ping", nlohmann::json{{"type", "ping"}});
                return;
            }
            if (line.find("data: ") != 0) {
                return;
            }

            std::string json_str = line.substr(6);
            if (json_str == "[DONE]") {
                return;
            }

            try {
                auto chunk = utils::JsonUtils::parse_remote(json_str);
                stopped = !process_chunk(chunk);
            } catch (const std::exception& e) {
                std::cerr << "[OllamaApi] Failed to parse Anthropic stream chunk: "
                          << std::string(e.what()).substr(0, kMaxLoggedStreamError) << std::endl;
            }
        });
        if (stopped) {
            return false;
        }
        return within_limit || fail_over_limit();
    }

    void finish(const std::function<void()>& on_done) {
        // The error event already terminated the stream; skip closing frames.
        if (sent_error_ || write_failed_) {
            on_done();
            return;
        }

        if (!ensure_message_start(nullptr)) {
            on_done();
            return;
        }

        if (!close_thinking_if_open()) {
            on_done();
            return;
        }

        if (next_block_index_ == 0) {
            text_block_index_ = next_block_index_++;
            nlohmann::json content_start = {
                {"type", "content_block_start"},
                {"index", text_block_index_},
                {"content_block", {{"type", "text"}, {"text", ""}}},
            };
            if (!write_content_event(content_start)) {
                on_done();
                return;
            }
        }

        if (!close_text_if_open()) {
            on_done();
            return;
        }

        for (size_t idx = 0; idx < started_tool_blocks_.size(); ++idx) {
            if (started_tool_blocks_[idx] && !stopped_tool_blocks_[idx]) {
                nlohmann::json tool_stop = {
                    {"type", "content_block_stop"},
                    {"index", tool_block_indices_[idx]},
                };
                if (!write_content_event(tool_stop)) {
                    on_done();
                    return;
                }
                stopped_tool_blocks_[idx] = true;
            }
        }

        if (next_output_index_ != next_block_index_) {
            on_done();
            return;
        }

        if (stop_reason_ == "end_turn") {
            for (bool started : started_tool_blocks_) {
                if (started) {
                    stop_reason_ = "tool_use";
                    break;
                }
            }
        }

        nlohmann::json message_delta = {
            {"type", "message_delta"},
            {"delta", {
                {"stop_reason", stop_reason_},
                {"stop_sequence", nullptr},
            }},
            {"usage", {
                {"input_tokens", input_tokens_},
                {"output_tokens", output_tokens_},
            }},
        };
        if (!warnings_.empty()) {
            message_delta["warnings"] = warnings_;
        }
        if (!send_event("message_delta", message_delta)) {
            on_done();
            return;
        }

        send_event("message_stop", nlohmann::json{{"type", "message_stop"}});
        on_done();
    }

private:
    bool send_event(const std::string& event, const nlohmann::json& data) {
        if (write_failed_) {
            return false;
        }
        if (!write_event_(event, data)) {
            write_failed_ = true;
            return false;
        }
        last_event_at_ = std::chrono::steady_clock::now();
        return true;
    }

    static constexpr int kMaxToolCalls = 1024;

    // About what one held event takes in memory besides its text.
    static constexpr std::size_t kHeldEventOverhead = 1024;

    bool fail_over_limit(const std::string& message = kStreamLimitMessage) {
        held_blocks_.clear();
        const nlohmann::json error = {
            {"message", message}, {"type", "backend_error"}, {"status_code", 502}};
        sent_error_ = true;
        send_event("error", build_anthropic_error(error, backend_error_http_status(error)));
        return false;
    }

    // Deltas are held as joined text and lengths: as an event of its own, each
    // token would take hundreds of times the memory that the limit counts.
    struct HeldEvents {
        nlohmann::json event;
        std::string text;
        std::vector<std::uint32_t> lengths;
    };

    static std::string* delta_text(nlohmann::json& event) {
        if (event["type"] != "content_block_delta") return nullptr;
        for (auto& item : event["delta"].items()) {
            if (item.key() != "type") return item.value().get_ptr<std::string*>();
        }
        return nullptr;
    }

    bool hold(std::vector<HeldEvents>& block, nlohmann::json event) {
        std::string* const delta = delta_text(event);
        const std::string text = delta ? std::exchange(*delta, std::string()) : std::string();
        const bool new_entry = !delta || block.empty() || block.back().event != event;
        const std::size_t size = delta ? text.size() : event.dump().size();
        if (!held_budget_.take(size + (new_entry ? kHeldEventOverhead : 0))) return false;
        if (new_entry) {
            block.push_back({std::move(event), {}, {}});
        }
        if (delta) {
            block.back().text += text;
            block.back().lengths.push_back(static_cast<std::uint32_t>(text.size()));
        }
        return true;
    }

    bool send_held(HeldEvents& held) {
        const std::string type = held.event["type"].get<std::string>();
        if (held.lengths.empty()) return send_event(type, held.event);
        std::size_t at = 0;
        for (const std::uint32_t length : held.lengths) {
            *delta_text(held.event) = held.text.substr(at, length);
            at += length;
            if (!send_event(type, held.event)) return false;
        }
        return true;
    }

    // OpenAI can interleave tool arguments. Anthropic SDK callbacks expect
    // each content block to finish before the next one starts.
    bool write_content_event(const nlohmann::json& data) {
        const int index = data["index"].get<int>();
        if (index > next_output_index_) {
            if (!hold(held_blocks_[index], data)) return fail_over_limit(kWaitingContentLimitMessage);
            if (std::chrono::steady_clock::now() - last_event_at_ >= std::chrono::seconds(5)) {
                return send_event("ping", nlohmann::json{{"type", "ping"}});
            }
            return true;
        }
        if (index < next_output_index_) {
            write_failed_ = true;
            return false;
        }
        if (!send_event(data["type"].get_ref<const std::string&>(), data)) {
            return false;
        }
        if (data["type"] != "content_block_stop") {
            return true;
        }
        for (++next_output_index_;; ++next_output_index_) {
            auto pending = held_blocks_.find(next_output_index_);
            if (pending == held_blocks_.end()) {
                return true;
            }
            const bool stopped = pending->second.back().event["type"] == "content_block_stop";
            for (auto& held : pending->second) {
                if (!send_held(held)) {
                    return false;
                }
            }
            held_blocks_.erase(pending);
            if (!stopped) {
                return true;
            }
        }
    }

    bool process_chunk(const nlohmann::json& chunk) {
        if (chunk.is_object() && chunk.contains("error") && !chunk["error"].is_null()) {
            const auto& error = chunk["error"];
            std::cerr << "[OllamaApi] Backend error in Anthropic stream: "
                      << error.dump().substr(0, kMaxLoggedStreamError) << std::endl;
            sent_error_ = true;
            send_event("error", build_anthropic_error(error, backend_error_http_status(error)));
            return false;
        }

        if (!ensure_message_start(&chunk)) {
            return false;
        }

        if (chunk.contains("usage") && chunk["usage"].is_object()) {
            const auto& usage = chunk["usage"];
            input_tokens_ = usage.value("prompt_tokens", input_tokens_);
            output_tokens_ = usage.value("completion_tokens", output_tokens_);
        }

        if (!chunk.contains("choices") || !chunk["choices"].is_array() ||
            chunk["choices"].empty()) {
            return true;
        }

        const auto& choice = chunk["choices"][0];
        if (choice.contains("delta") && choice["delta"].is_object()) {
            const auto& delta = choice["delta"];
            if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                if (!handle_reasoning_delta(delta["reasoning_content"].get<std::string>())) {
                    return false;
                }
            }
            if (delta.contains("content") && delta["content"].is_string()) {
                if (!handle_text_delta(delta["content"].get<std::string>())) {
                    return false;
                }
            }
            if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                if (!handle_tool_calls(delta["tool_calls"])) {
                    return false;
                }
            }
        }

        if (choice.contains("finish_reason") && !choice["finish_reason"].is_null()) {
            stop_reason_ = map_stop_reason(choice);
        }
        return true;
    }

    bool ensure_message_start(const nlohmann::json* chunk) {
        if (sent_message_start_) {
            return true;
        }
        if (chunk && chunk->contains("id") && (*chunk)["id"].is_string()) {
            message_id_ = (*chunk)["id"].get<std::string>();
        }
        nlohmann::json message_start = {
            {"type", "message_start"},
            {"message", {
                {"id", message_id_},
                {"type", "message"},
                {"role", "assistant"},
                {"model", model_},
                {"content", nlohmann::json::array()},
                {"stop_reason", nullptr},
                {"stop_sequence", nullptr},
                {"usage", {{"input_tokens", 0}, {"output_tokens", 0}}},
            }},
        };
        if (!send_event("message_start", message_start)) {
            return false;
        }
        sent_message_start_ = true;
        return true;
    }

    bool handle_reasoning_delta(const std::string& delta_reasoning) {
        if (delta_reasoning.empty()) {
            return true;
        }

        // Buffer whitespace-only chunks (e.g., Qwen3 /no_think empty <think> tags)
        // so we do not emit an empty thinking block when no reasoning follows.
        if (thinking_block_index_ < 0 || thinking_block_stopped_) {
            if (!has_non_whitespace(delta_reasoning)) {
                if (delta_reasoning.size() > kMaxBufferedStreamBytes - pending_thinking_whitespace_.size()) {
                    return fail_over_limit(kWaitingContentLimitMessage);
                }
                pending_thinking_whitespace_ += delta_reasoning;
                return true;
            }
            if (!close_text_if_open()) {
                return false;
            }
            thinking_block_index_ = next_block_index_++;
            thinking_block_stopped_ = false;
            nlohmann::json thinking_start = {
                {"type", "content_block_start"},
                {"index", thinking_block_index_},
                {"content_block", {{"type", "thinking"}, {"thinking", ""}, {"signature", ""}}},
            };
            if (!write_content_event(thinking_start)) {
                return false;
            }
        }

        std::string payload = pending_thinking_whitespace_ + delta_reasoning;
        pending_thinking_whitespace_.clear();
        nlohmann::json thinking_delta = {
            {"type", "content_block_delta"},
            {"index", thinking_block_index_},
            {"delta", {{"type", "thinking_delta"}, {"thinking", payload}}},
        };
        return write_content_event(thinking_delta);
    }

    bool close_thinking_if_open() {
        if (thinking_block_index_ < 0 || thinking_block_stopped_) {
            return true;
        }
        nlohmann::json sig_delta = {
            {"type", "content_block_delta"},
            {"index", thinking_block_index_},
            {"delta", {{"type", "signature_delta"}, {"signature", ""}}},
        };
        if (!write_content_event(sig_delta)) {
            return false;
        }
        nlohmann::json thinking_stop = {
            {"type", "content_block_stop"},
            {"index", thinking_block_index_},
        };
        if (!write_content_event(thinking_stop)) {
            return false;
        }
        thinking_block_stopped_ = true;
        return true;
    }

    bool handle_text_delta(const std::string& delta_text) {
        if (delta_text.empty()) {
            return true;
        }
        pending_thinking_whitespace_.clear();
        if (!close_thinking_if_open()) {
            return false;
        }
        if (text_block_index_ < 0 || text_block_stopped_) {
            text_block_index_ = next_block_index_++;
            text_block_stopped_ = false;
            nlohmann::json content_start = {
                {"type", "content_block_start"},
                {"index", text_block_index_},
                {"content_block", {{"type", "text"}, {"text", ""}}},
            };
            if (!write_content_event(content_start)) {
                return false;
            }
        }
        nlohmann::json content_delta = {
            {"type", "content_block_delta"},
            {"index", text_block_index_},
            {"delta", {{"type", "text_delta"}, {"text", delta_text}}},
        };
        return write_content_event(content_delta);
    }

    bool close_text_if_open() {
        if (text_block_index_ < 0 || text_block_stopped_) {
            return true;
        }
        nlohmann::json content_stop = {
            {"type", "content_block_stop"},
            {"index", text_block_index_},
        };
        if (!write_content_event(content_stop)) {
            return false;
        }
        text_block_stopped_ = true;
        return true;
    }

    bool handle_tool_calls(const nlohmann::json& tool_calls) {
        for (const auto& tool_delta : tool_calls) {
            if (!tool_delta.is_object()) {
                continue;
            }

            const double openai_tool_index = tool_delta.value("index", 0.0);
            if (openai_tool_index < 0) {
                continue;
            }
            if (openai_tool_index >= kMaxToolCalls) {
                return fail_over_limit("The backend sent a tool call with an index of " +
                                       std::to_string(kMaxToolCalls) + " or more");
            }
            pending_thinking_whitespace_.clear();
            if (!close_thinking_if_open() || !close_text_if_open()) {
                return false;
            }

            size_t idx = static_cast<size_t>(openai_tool_index);
            if (started_tool_blocks_.size() <= idx) {
                started_tool_blocks_.resize(idx + 1, false);
                stopped_tool_blocks_.resize(idx + 1, false);
                tool_block_indices_.resize(idx + 1, -1);
            }

            if (!started_tool_blocks_[idx]) {
                std::string id;
                std::string name;
                if (tool_delta.contains("id") && tool_delta["id"].is_string()) {
                    id = tool_delta["id"].get<std::string>();
                }
                if (tool_delta.contains("function") && tool_delta["function"].is_object()) {
                    const auto& fn = tool_delta["function"];
                    if (fn.contains("name") && fn["name"].is_string()) {
                        name = fn["name"].get<std::string>();
                    }
                }
                if (id.empty()) {
                    id = make_message_id();
                }
                if (name.empty()) {
                    name = "unknown_tool";
                }
                tool_block_indices_[idx] = next_block_index_++;
                nlohmann::json tool_block_start = {
                    {"type", "content_block_start"},
                    {"index", tool_block_indices_[idx]},
                    {"content_block", {
                        {"type", "tool_use"},
                        {"id", id},
                        {"name", name},
                        {"input", nlohmann::json::object()},
                    }},
                };
                if (!write_content_event(tool_block_start)) {
                    return false;
                }
                started_tool_blocks_[idx] = true;
            }

            if (tool_delta.contains("function") && tool_delta["function"].is_object()) {
                const auto& fn = tool_delta["function"];
                if (fn.contains("arguments") && fn["arguments"].is_string()) {
                    std::string args_delta = fn["arguments"].get<std::string>();
                    if (!args_delta.empty()) {
                        nlohmann::json tool_input_delta = {
                            {"type", "content_block_delta"},
                            {"index", tool_block_indices_[idx]},
                            {"delta", {
                                {"type", "input_json_delta"},
                                {"partial_json", args_delta},
                            }},
                        };
                        if (!write_content_event(tool_input_delta)) {
                            return false;
                        }
                    }
                }
            }
        }
        return true;
    }

    std::string model_;
    std::vector<std::string> warnings_;
    std::string message_id_;
    SseEventWriter write_event_;
    StreamLineBuffer sse_buffer_;
    bool sent_message_start_ = false;
    bool sent_error_ = false;
    bool write_failed_ = false;
    int next_block_index_ = 0;
    int next_output_index_ = 0;
    std::map<int, std::vector<HeldEvents>> held_blocks_;
    StreamBudget held_budget_;
    std::chrono::steady_clock::time_point last_event_at_ = std::chrono::steady_clock::now();
    int thinking_block_index_ = -1;
    bool thinking_block_stopped_ = false;
    std::string pending_thinking_whitespace_;
    int text_block_index_ = -1;
    bool text_block_stopped_ = false;
    std::vector<bool> started_tool_blocks_;
    std::vector<bool> stopped_tool_blocks_;
    std::vector<int> tool_block_indices_;
    std::string stop_reason_ = "end_turn";
    int input_tokens_ = 0;
    int output_tokens_ = 0;
};

}  // namespace anthropic
}  // namespace lemon
