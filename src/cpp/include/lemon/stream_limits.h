#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace lemon {

// Bounds what is held of a stream at one time, not the length of the stream.
inline constexpr std::size_t kMaxBufferedStreamBytes = 16 * 1024 * 1024;

// Bounds the whole answer: about 93 minutes of MP3 at 192 kbps.
inline constexpr std::size_t kMaxCollectionSpeechBytes = 128 * 1024 * 1024;
inline constexpr const char* kCollectionSpeechLimitMessage =
    "Text-to-speech produced more than 128 MiB of audio";

inline constexpr const char* kStreamLimitMessage =
    "The backend sent more than 16 MiB without completing a line or an event";
inline constexpr const char* kWaitingContentLimitMessage =
    "Too much content had to wait before it could be sent (the limit is 16 MiB)";

// A backend's error can be a whole event, and a JSON parse error can quote one.
inline constexpr std::size_t kMaxLoggedStreamError = 1024;

// For a write that was refused although the client can still be written to.
inline constexpr const char* kStreamStoppedMessage =
    "Lemonade stopped the stream before the backend finished it";

// The leading blank line ends whatever the client has already received of the
// oversized event, so the error is not read as its continuation.
inline std::string stream_limit_error_event() {
    return std::string("\n\ndata: {\"error\":{\"message\":\"") + kStreamLimitMessage +
           "\",\"type\":\"backend_error\",\"status_code\":502}}\n\n";
}

// Without it, the end of the response would look like the end of the answer.
inline std::string stream_stopped_error_event() {
    return std::string("\n\ndata: {\"error\":{\"message\":\"") + kStreamStoppedMessage +
           "\",\"type\":\"streaming_error\"}}\n\n";
}

class StreamLineBuffer {
public:
    // Returns false when a line passed the limit. That line is dropped, and the
    // lines around it are still delivered.
    template <typename OnLine>
    bool feed(const char* data, std::size_t length, OnLine&& on_line) {
        bool within_limit = true;
        std::string_view rest(data, length);
        while (!rest.empty()) {
            if (std::exchange(after_cr_, false) && rest.front() == '\n') {
                rest.remove_prefix(1);
                continue;
            }
            const std::size_t end = rest.find_first_of("\r\n");
            const std::string_view part = rest.substr(0, end);
            if (!dropping_ && part.size() > kMaxBufferedStreamBytes - line_.size()) {
                std::string().swap(line_);
                dropping_ = true;
                within_limit = false;
            }
            if (!dropping_) line_.append(part);
            if (end == std::string_view::npos) break;
            after_cr_ = rest[end] == '\r';
            rest.remove_prefix(end + 1);
            if (!std::exchange(dropping_, false)) {
                const std::string line = std::exchange(line_, std::string());
                on_line(line);
            }
        }
        return within_limit;
    }

    std::string take_rest() { return std::exchange(line_, std::string()); }

private:
    std::string line_;
    bool after_cr_ = false;
    bool dropping_ = false;
};

// One limit shared by everything that is kept from a stream. Once a piece does
// not fit, later pieces are refused too, so what was kept has no gaps.
class StreamBudget {
public:
    explicit StreamBudget(std::size_t limit = kMaxBufferedStreamBytes) : left_(limit) {}

    bool take(std::size_t bytes) {
        if (bytes > left_) {
            left_ = 0;
            return false;
        }
        left_ -= bytes;
        return true;
    }

    void append(std::string& kept, const std::string& piece) {
        if (take(piece.size())) kept += piece;
    }

private:
    std::size_t left_;
};

} // namespace lemon
