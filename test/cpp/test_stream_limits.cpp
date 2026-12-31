#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "lemon/anthropic_conversion.h"
#include "lemon/backends/cloud/cloud_server.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/collection_orchestrator.h"
#include "lemon/config_file.h"
#include "lemon/model_manager.h"
#include "lemon/models/backend_availability.h"
#include "lemon/route_decision_response.h"
#include "lemon/router.h"
#include "lemon/server/gateway_conversion.h"
#include "lemon/server_capabilities.h"
#include "lemon/stream_limits.h"
#include "lemon/streaming_proxy.h"

using json = nlohmann::json;
using lemon::kMaxBufferedStreamBytes;

static int g_failures = 0;

static void check(bool condition, const std::string& name) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name.c_str());
    if (!condition) ++g_failures;
}

static bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

namespace {

constexpr std::size_t kBlock = 64 * 1024;
constexpr std::size_t kFarPastLimit = 40 * 1024 * 1024;

class StandInBackend {
public:
    StandInBackend() {
        server_.set_tcp_nodelay(true);
        server_.Post(".*", [this](const httplib::Request&, httplib::Response& res) {
            res.status = status;
            res.set_chunked_content_provider("text/event-stream", [this](size_t, httplib::DataSink& sink) {
                reply(sink);
                if (!drop_connection) sink.done();
                std::lock_guard<std::mutex> lock(mutex_);
                finished_ = true;
                finished_cv_.notify_all();
                return false;
            });
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this]() { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }

    ~StandInBackend() {
        server_.stop();
        thread_.join();
    }

    int port() const { return port_; }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

    void send_then_never_end(const std::string& complete, const std::string& unfinished,
                             std::size_t bytes = kFarPastLimit) {
        closed_early = false;
        reply = [this, complete, unfinished, bytes](httplib::DataSink& sink) {
            if (!sink.write(complete.data(), complete.size())) return;
            if (!sink.write(unfinished.data(), unfinished.size())) return;
            const std::string block(kBlock, 'x');
            for (std::size_t sent = 0; sent < bytes; sent += block.size()) {
                if (!sink.write(block.data(), block.size())) {
                    closed_early = true;
                    return;
                }
            }
        };
    }

    void wait_until_finished() {
        std::unique_lock<std::mutex> lock(mutex_);
        finished_cv_.wait_for(lock, std::chrono::seconds(10), [this]() { return finished_; });
        finished_ = false;
    }

    std::function<void(httplib::DataSink&)> reply;
    std::atomic<int> status{200};
    std::atomic<bool> closed_early{false};
    std::atomic<bool> drop_connection{false};

private:
    httplib::Server server_;
    int port_ = 0;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable finished_cv_;
    bool finished_ = false;
};

struct Client {
    std::string text;
    int done = 0;
    std::atomic<std::size_t> received{0};
    httplib::DataSink sink;

    Client() {
        sink.write = [this](const char* data, size_t length) {
            text.append(data, length);
            received = text.size();
            return true;
        };
        sink.done = [this]() { ++done; };
        sink.is_writable = []() { return true; };
    }
};

class LocalServer : public lemon::WrappedServer,
                    public lemon::ITextToSpeechServer {
public:
    LocalServer(int port, const std::string& name, lemon::ModelType type)
        : WrappedServer("stand-in", "error", nullptr, nullptr) {
        port_ = port;
        set_model_metadata(name, "", type, lemon::DEVICE_CPU,
                           lemon::RecipeOptions("llamacpp", json::object()));
        set_state(lemon::ModelState::READY);
    }

    void load(const std::string&, const lemon::ModelInfo&, const lemon::RecipeOptions&, bool) override {}
    void unload() override {}
    bool is_backend_alive() const override { return true; }

    json chat_completion(const json& request) override {
        const json& last = request["messages"].back();
        json message = {{"role", "assistant"}, {"content", last.value("content", "")}};
        if (last.value("role", "") != "tool") {
            message["tool_calls"] = json::array(
                {{{"id", "call"},
                  {"type", "function"},
                  {"function", {{"name", "text_to_speech"}, {"arguments", R"({"input":"hello"})"}}}}});
        }
        return {{"choices", json::array({{{"index", 0}, {"message", message}, {"finish_reason", "stop"}}})}};
    }
    json completion(const json&) override { return json::object(); }

    void audio_speech(const json& request, httplib::DataSink& sink) override {
        lemon::StreamingProxy::forward_byte_stream(get_base_url() + "/v1/audio/speech", request.dump(), sink, 10);
    }
};

class CloudModel : public lemon::backends::CloudServer {
public:
    explicit CloudModel(lemon::CloudProviderRegistry& registry)
        : CloudServer("standin", "error", nullptr, nullptr, &registry) {
        lemon::ModelInfo info;
        info.cloud_provider = "standin";
        info.checkpoints["main"] = "upstream-model";
        const lemon::RecipeOptions options("cloud", json::object());
        load("cloud.model", info, options);
        set_model_metadata("cloud.model", "upstream-model", lemon::ModelType::LLM, lemon::DEVICE_NONE, options);
        set_state(lemon::ModelState::READY);
    }
};

}  // namespace

namespace lemon {
struct RouterModelLifecycleTestHook {
    static void add(Router& router, std::unique_ptr<WrappedServer> server) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        router.loaded_servers_.push_back(std::move(server));
    }
};
}  // namespace lemon

static void test_line_buffer_terminators() {
    const std::string text = "lf\ncrlf\r\ncr\r\r\n\nlast";
    const std::vector<std::string> expected = {"lf", "crlf", "cr", "", ""};
    for (std::size_t first = 0; first <= text.size(); ++first) {
        for (std::size_t second = first; second <= text.size(); ++second) {
            lemon::StreamLineBuffer buffer;
            std::vector<std::string> lines;
            const auto collect = [&lines](const std::string& line) { lines.push_back(line); };
            const bool fits = buffer.feed(text.data(), first, collect) &&
                              buffer.feed(text.data() + first, second - first, collect) &&
                              buffer.feed(text.data() + second, text.size() - second, collect);
            if (!fits || lines != expected || buffer.take_rest() != "last") {
                check(false, "line buffer: split at " + std::to_string(first) + " and " + std::to_string(second));
                return;
            }
        }
    }
    check(true, "line buffer: LF, CRLF, and CR end a line wherever the stream is split");
}

static void test_line_buffer_limit() {
    const std::string block(kBlock, 'x');
    for (const int offset : {-1, 0, 1}) {
        lemon::StreamLineBuffer buffer;
        std::vector<std::string> lines;
        const auto collect = [&lines](const std::string& line) { lines.push_back(line); };
        bool fits = buffer.feed("before\n", 7, collect);
        for (std::size_t sent = 0; sent < kMaxBufferedStreamBytes - kBlock; sent += kBlock) {
            fits = buffer.feed(block.data(), block.size(), collect) && fits;
        }
        const std::string tail(kBlock + offset, 'x');
        fits = buffer.feed(tail.data(), tail.size(), collect) && fits;
        buffer.feed("\r", 1, collect);
        buffer.feed("\nafter\n", 7, collect);

        const std::string name = "line buffer: limit " + std::to_string(offset);
        check(fits == (offset <= 0), name + ": only a longer line is refused");
        const std::size_t kept = offset <= 0 ? kMaxBufferedStreamBytes + offset : 0;
        check(lines.size() == (kept ? 3u : 2u) && lines.front() == "before" && lines.back() == "after" &&
                  (!kept || lines[1].size() == kept),
              name + ": the lines around it are delivered");
    }

    std::string many;
    while (many.size() <= kMaxBufferedStreamBytes) many += block.substr(1) + "\n";
    std::size_t bytes = 0;
    check(lemon::StreamLineBuffer().feed(many.data(), many.size(),
                                         [&bytes](const std::string& line) { bytes += line.size() + 1; }) &&
              bytes == many.size(),
          "line buffer: complete lines do not add up");
}

static void test_budget() {
    lemon::StreamBudget budget;
    check(budget.take(kMaxBufferedStreamBytes - 1) && budget.take(1), "budget: allows exactly the limit");
    check(!budget.take(1), "budget: refuses one byte more");
    lemon::StreamBudget gap;
    std::string kept;
    gap.append(kept, std::string(kMaxBufferedStreamBytes + 1, 'x'));
    gap.append(kept, "later");
    check(kept.empty(), "budget: keeps nothing after a refused piece");
}

namespace {

const std::string kChatEvent =
    R"(data: {"object":"chat.completion.chunk","choices":[{"index":0,"delta":{"content":"Hello"}}]})" "\n\n";
const std::string kCompletionEvent =
    R"(data: {"object":"text_completion","choices":[{"index":0,"text":"Hello","delta":{"content":"Hello"}}]})" "\n\n";
const std::string kResponsesEvent =
    "event: response.output_text.delta\n"
    R"(data: {"type":"response.output_text.delta","delta":"Hello"})" "\n\n";

using Stream = std::function<void(httplib::DataSink&)>;

void expect_ends_at_limit(const std::string& name, StandInBackend& backend, const std::string& complete,
                          const std::string& error, const Stream& stream) {
    backend.send_then_never_end(complete, "data: {\"choices\":[{\"text\":\"");
    Client client;
    stream(client.sink);
    backend.wait_until_finished();
    check(contains(client.text, "Hello"), name + ": the complete event arrives");
    const auto at = client.text.find(error);
    check(at != std::string::npos && client.text.find(error, at + 1) == std::string::npos &&
              contains(client.text.substr(at), lemon::kStreamLimitMessage),
          name + ": the stream ends with one error");
    check(!contains(client.text, "[DONE]") && !contains(client.text, "\"done\":true") &&
              !contains(client.text, "message_stop"),
          name + ": nothing claims success");
    check(client.done == 1, name + ": the response is closed");
    check(backend.closed_early, name + ": the backend connection is closed");
}

std::string body(const std::string& model) {
    return json{{"model", model},
                {"stream", true},
                {"prompt", "hi"},
                {"input", "hi"},
                {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}}
        .dump();
}

// Passes everything on, but fails once after the first content, as a failed allocation would.
struct FailsOnce {
    httplib::DataSink sink;
    bool failed = false;

    explicit FailsOnce(httplib::DataSink& inner) {
        sink.write = [this, &inner](const char* data, size_t length) {
            const bool written = inner.write(data, length);
            if (!failed && contains(std::string(data, length), "Hello")) {
                failed = true;
                throw std::bad_alloc();
            }
            return written;
        };
        sink.done = inner.done;
        sink.is_writable = inner.is_writable;
    }
};

void stream_ollama(lemon::Router& router, const std::string& model, bool chat, httplib::DataSink& sink,
                   bool fails = false) {
    lemon::stream_sse_to_ndjson(
        body(model), sink,
        [](const json& chunk) { return json{{"response", chunk["choices"][0]["delta"]["content"]}}; },
        [](int, int) { return json{{"done", true}}; },
        [&](const std::string& request, httplib::DataSink& inner) {
            FailsOnce failing(inner);
            httplib::DataSink& target = fails ? failing.sink : inner;
            chat ? router.chat_completion_stream(request, target) : router.completion_stream(request, target);
        });
}

void stream_anthropic(lemon::Router& router, const std::string& model, httplib::DataSink& sink,
                      bool fails = false) {
    lemon::stream_openai_sse_to_anthropic_sse(
        body(model), sink, model, {},
        [&](const std::string& request, httplib::DataSink& inner) {
            FailsOnce failing(inner);
            router.chat_completion_stream(request, fails ? failing.sink : inner);
        });
}

std::size_t count(const std::string& haystack, const std::string& needle) {
    std::size_t found = 0;
    for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + 1)) ++found;
    return found;
}

}  // namespace

static void test_endpoints(lemon::Router& router, StandInBackend& backend) {
    const std::string sse_error = "\n\ndata: {\"error\":";

    for (const std::string model : {"local.model", "cloud.model"}) {
        expect_ends_at_limit(model + " chat", backend, kChatEvent, sse_error, [&](httplib::DataSink& sink) {
            router.chat_completion_stream(body(model), sink);
        });
        expect_ends_at_limit(model + " completions", backend, kCompletionEvent, sse_error,
                             [&](httplib::DataSink& sink) { router.completion_stream(body(model), sink); });
        for (const bool chat : {true, false}) {
            expect_ends_at_limit(
                model + (chat ? " Ollama chat" : " Ollama completions"), backend,
                chat ? kChatEvent : kCompletionEvent, "{\"error\":\"",
                [&](httplib::DataSink& sink) { stream_ollama(router, model, chat, sink); });
        }
        expect_ends_at_limit(model + " Anthropic", backend, kChatEvent, "event: error\ndata: ",
                             [&](httplib::DataSink& sink) { stream_anthropic(router, model, sink); });
    }
    expect_ends_at_limit("local.model Responses", backend, kResponsesEvent, sse_error,
                         [&](httplib::DataSink& sink) { router.responses_stream(body("local.model"), sink); });

    const json decision = {{"route_to", "local.model"}};
    const auto routed_stream = [&](const std::string& model, Client& client) {
        lemon::stream_with_route_decision(client.sink, decision, [&](httplib::DataSink& sink) {
            router.responses_stream(body(model), sink);
        });
    };
    {
        std::string comments;
        while (comments.size() < kBlock) comments += ":" + std::string(1000, 'x') + "\n";
        backend.reply = [&](httplib::DataSink& sink) {
            backend.closed_early = false;
            for (std::size_t sent = 0; sent < kFarPastLimit; sent += comments.size()) {
                if (!sink.write(comments.data(), comments.size())) {
                    backend.closed_early = true;
                    return;
                }
            }
        };
        Client client;
        routed_stream("local.model", client);
        backend.wait_until_finished();
        check(contains(client.text, lemon::kStreamLimitMessage) && client.done == 1 && backend.closed_early,
              "routed: an event that never ends stops the stream with an error");
    }

    const std::string image = "event: response.image_generation_call.partial_image\ndata: {\"b64\":\"" +
                              std::string(20 * 1024 * 1024, 'A') + "\"}\n\n";
    const std::string last = "event: response.completed\ndata: {\"type\":\"response.completed\"}\n\n";
    for (const std::string& first :
         {kResponsesEvent, std::string("data: {\"type\":\"response.created\",\"text\":\"Hello\"}\n\n")}) {
        const std::string all = first + image + last;
        for (const bool routed : {false, true}) {
            Client client;
            std::atomic<bool> arrived_first{false};
            backend.reply = [&](httplib::DataSink& sink) {
                sink.write(first.data(), first.size());
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (client.received == 0 && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                arrived_first = client.received > 0;
                sink.write(image.data(), image.size());
                sink.write(last.data(), last.size());
            };
            routed ? routed_stream("cloud.model", client)
                   : router.responses_stream(body("cloud.model"), client.sink);
            backend.wait_until_finished();
            const std::string name = std::string("cloud.model Responses") + (routed ? " routed" : "") +
                                     " starting with " + first.substr(0, 5);
            check(arrived_first, name + ": events arrive as they are sent");
            const std::string tail = image + last + "data: [DONE]\n\n";
            check(client.text.size() >= tail.size() &&
                      client.text.compare(client.text.size() - tail.size(), tail.size(), tail) == 0 &&
                      (routed ? contains(client.text, "x_lemonade_route") : client.text == first + tail),
                  name + ": an event over the limit is relayed unchanged");
        }
    }
}

static void test_converters_behind_a_relay(lemon::Router& router, StandInBackend& backend) {
    for (const std::string first : {"\n", " ", "event: x\n", "id: 1\n", "{"}) {
        backend.send_then_never_end(first, "x");
        Client client;
        stream_ollama(router, "cloud.model", false, client.sink);
        backend.wait_until_finished();
        check(client.text == json{{"error", lemon::kStreamLimitMessage}}.dump() + "\n" && client.done == 1 &&
                  backend.closed_early,
              "cloud.model Ollama completions: an endless line after " + json(first).dump() + " ends with one error");
    }

    const std::string event = "data: " +
                        json{{"choices", {{{"index", 0},
                                           {"text", ""},
                                           {"delta", {{"content", "Hello" + std::string(kBlock, 'y')}}}}}}}
                            .dump() +
                        "\r\r";
    const std::size_t events = 20 * 1024 * 1024 / event.size();
    backend.reply = [&](httplib::DataSink& sink) {
        for (std::size_t i = 0; i < events; ++i) sink.write(event.data(), event.size());
    };
    for (const std::string model : {"local.model", "cloud.model"}) {
        for (const std::string api : {"Ollama chat", "Ollama completions", "Anthropic"}) {
            Client client;
            api == "Anthropic" ? stream_anthropic(router, model, client.sink)
                               : stream_ollama(router, model, api == "Ollama chat", client.sink);
            backend.wait_until_finished();
            check(count(client.text, "Hello") == events && !contains(client.text, "error") && client.done == 1,
                  model + " " + api + ": every event of a stream without a line feed arrives");
        }
    }
}

static json own_error_event(const std::string& text) {
    const auto at = text.find("\n\ndata: {\"error\"");
    if (at == std::string::npos) return json();
    return json::parse(text.substr(at + 8), nullptr, false);
}

static void test_cloud_error_after_half_an_event(lemon::Router& router, StandInBackend& backend) {
    for (const std::string half : {"data: {\"id\":\"c1\",\n", "event: x\n"}) {
        backend.send_then_never_end(kCompletionEvent + half, "data: ");
        Client client;
        router.completion_stream(body("cloud.model"), client.sink);
        backend.wait_until_finished();
        const json event = own_error_event(client.text);
        check(event.is_object() && event["error"]["status_code"] == 502,
              "cloud.model completions: the limit error is an event of its own after " + json(half).dump());
    }

    backend.drop_connection = true;
    backend.reply = [](httplib::DataSink& sink) {
        const std::string half = kResponsesEvent + kResponsesEvent.substr(0, kResponsesEvent.size() - 1);
        sink.write(half.data(), half.size());
    };
    Client client;
    router.responses_stream(body("cloud.model"), client.sink);
    backend.wait_until_finished();
    backend.drop_connection = false;
    check(own_error_event(client.text).is_object() && client.done == 1,
          "cloud.model Responses: the error is an event of its own when the provider stops inside an event");

    backend.status = 404;
    backend.reply = [](httplib::DataSink& sink) { sink.write("deployment not found", 20); };
    Client refused;
    router.responses_stream(body("cloud.model"), refused.sink);
    backend.wait_until_finished();
    backend.status = 200;
    const json event = own_error_event(refused.text);
    check(event.is_object() && event["error"]["status_code"] == 404 && refused.done == 1,
          "cloud.model Responses: the error is an event of its own after a refusal in plain text");
}

static void test_local_error_after_half_an_event(StandInBackend& backend) {
    const auto stream = [&backend](const std::string& endpoint, const std::string& text, bool drop, bool sse) {
        backend.drop_connection = drop;
        backend.reply = [&text](httplib::DataSink& sink) { sink.write(text.data(), text.size()); };
        LocalServer server(backend.port(), "local.model", lemon::ModelType::LLM);
        Client client;
        server.forward_streaming_request(endpoint, "{}", client.sink, sse, 10);
        backend.wait_until_finished();
        backend.drop_connection = false;
        return client.text;
    };
    const std::vector<std::pair<std::string, std::string>> endpoints = {
        {"/v1/chat/completions", kChatEvent}, {"/v1/completions", kCompletionEvent}, {"/v1/responses", kResponsesEvent}};
    for (const auto& [endpoint, event] : endpoints) {
        const std::string half = event.substr(0, event.size() - 10);
        const json stopped = own_error_event(stream(endpoint, event + half, true, true));
        check(stopped.is_object() && stopped["error"]["details"]["code"] == "backend_watchdog_reset",
              "local.model " + endpoint + ": the error is an event of its own when the backend stops inside an event");
        const json empty = own_error_event(stream(endpoint, half, false, true));
        check(empty.is_object() && empty["error"]["status_code"] == 502,
              "local.model " + endpoint + ": the error is an event of its own when the backend ends inside its first event");
    }
    check(contains(stream("/v1/audio/speech", "audio", true, false), "audiodata: {\"error\""),
          "local.model audio: a stream that isn't SSE gets no blank line");
}

static void test_cloud_error_body(lemon::Router& router, StandInBackend& backend) {
    backend.status = 401;
    backend.reply = [](httplib::DataSink& sink) {
        const std::string body = R"({"error":{"message":"bad key"}})";
        sink.write(body.data(), body.size());
    };
    Client client;
    router.responses_stream(R"({"model":"cloud.model","stream":true,"input":"hi"})", client.sink);
    backend.wait_until_finished();
    backend.status = 200;
    const json event = json::parse(client.text.substr(std::min<std::size_t>(6, client.text.size())), nullptr, false);
    check(event.is_object() && event["error"]["type"] == "backend_error" &&
              event["error"]["status_code"] == 401 && client.done == 1,
          "cloud.model Responses: a provider's error status reaches the client");
}

static void test_stop_is_not_a_disconnect(StandInBackend& backend) {
    backend.reply = [](httplib::DataSink& sink) { sink.write(kChatEvent.data(), kChatEvent.size()); };
    for (const bool writable : {true, false}) {
        httplib::DataSink sink;
        bool refused = false;
        sink.write = [&refused](const char*, size_t) {
            refused = true;
            return false;
        };
        sink.done = []() {};
        sink.is_writable = [&refused, writable]() { return writable || !refused; };
        lemon::StreamingProxy::TelemetryData seen;
        lemon::StreamingProxy::forward_sse_stream(
            backend.url() + "/v1/chat/completions", "{}", sink,
            [&seen](const lemon::StreamingProxy::TelemetryData& telemetry) { seen = telemetry; }, 10);
        backend.wait_until_finished();
        check(seen.client_disconnected == !writable &&
                  (seen.error_message == lemon::kStreamStoppedMessage) == writable,
              writable ? "a stream that Lemonade stopped is not recorded as a disconnect"
                       : "a client that went away is recorded as a disconnect");
    }
}

static void test_stop_ends_with_an_error(lemon::Router& router, StandInBackend& backend) {
    const auto expect_error = [&backend](const std::string& name, const std::string& event,
                                         const std::string& error, const Stream& stream) {
        backend.reply = [&event](httplib::DataSink& sink) {
            for (int i = 0; i < 3; ++i) sink.write(event.data(), event.size());
        };
        Client client;
        stream(client.sink);
        backend.wait_until_finished();
        check(contains(client.text, "Hello") && count(client.text, error) == 1 &&
                  contains(client.text, lemon::kStreamStoppedMessage) && client.done == 1,
              name + ": a stream that Lemonade stops ends with one error");
        check(!contains(client.text, "[DONE]") && !contains(client.text, "\"done\":true") &&
                  !contains(client.text, "message_stop"),
              name + ": a stream that Lemonade stops doesn't claim success");
    };
    const std::string sse_error = "\n\ndata: {\"error\":";
    for (const std::string model : {"local.model", "cloud.model"}) {
        expect_error(model + " chat", kChatEvent, sse_error, [&](httplib::DataSink& sink) {
            FailsOnce failing(sink);
            router.chat_completion_stream(body(model), failing.sink);
        });
        expect_error(model + " completions", kCompletionEvent, sse_error, [&](httplib::DataSink& sink) {
            FailsOnce failing(sink);
            router.completion_stream(body(model), failing.sink);
        });
        expect_error(model + " Responses", kResponsesEvent, sse_error, [&](httplib::DataSink& sink) {
            FailsOnce failing(sink);
            router.responses_stream(body(model), failing.sink);
        });
        expect_error(model + " Ollama chat", kChatEvent, "{\"error\":", [&](httplib::DataSink& sink) {
            stream_ollama(router, model, true, sink, true);
        });
        expect_error(model + " Ollama completions", kCompletionEvent, "{\"error\":", [&](httplib::DataSink& sink) {
            stream_ollama(router, model, false, sink, true);
        });
        expect_error(model + " Anthropic", kChatEvent, "event: error\ndata: ", [&](httplib::DataSink& sink) {
            stream_anthropic(router, model, sink, true);
        });
    }
}

static void test_collection(lemon::Router& router, StandInBackend& backend) {
    lemon::ModelManagerConfig any_host;
    any_host.availability = [](const std::map<std::string, lemon::ModelInfo>&) {
        lemon::models::BackendAvailability availability;
        availability.filtering_disabled = true;
        return availability;
    };
    lemon::ModelManager models(any_host);
    lemon::CollectionOrchestrator orchestrator(router, models, [](const std::string&) {});
    lemon::ModelInfo collection;
    collection.model_name = "collection";
    collection.components = {"local.model", "kokoro-v1"};
    const json request = {{"model", "collection"},
                          {"messages", json::array({{{"role", "user"}, {"content", "Read this aloud"}}})}};

    backend.reply = [](httplib::DataSink& sink) { sink.write("audio", 5); };
    Client short_answer;
    orchestrator.chat_completion_stream(request, collection, short_answer.sink);
    backend.wait_until_finished();
    check(contains(short_answer.text, "data:audio/mpeg;base64,YXVkaW8="), "collection: short audio arrives");

    const std::string audio(20 * 1024 * 1024 + 1, 'a');
    backend.reply = [&audio](httplib::DataSink& sink) { sink.write(audio.data(), audio.size()); };
    Client long_answer;
    orchestrator.chat_completion_stream(request, collection, long_answer.sink);
    backend.wait_until_finished();
    check(long_answer.received > audio.size() / 3 * 4 && !contains(long_answer.text, "Error:"),
          "collection: 20 MiB of audio arrives");

    backend.send_then_never_end("", "", lemon::kMaxCollectionSpeechBytes + kFarPastLimit);
    Client client;
    orchestrator.chat_completion_stream(request, collection, client.sink);
    backend.wait_until_finished();
    check(contains(client.text, "Error: Text-to-speech produced more than 128 MiB of audio") &&
              !contains(client.text, "audio/mpeg") && client.done == 1,
          "collection: endless audio is reported as a tool error");
    check(backend.closed_early, "collection: the backend connection is closed");
}

static void test_anthropic_deferred_events() {
    std::vector<std::string> events;
    lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
        "model", {}, "msg", [&events](const std::string& event, const json&) {
            events.push_back(event);
            return true;
        });
    const auto tool_delta = [](int index, const std::string& arguments) {
        return "data: " +
               json{{"choices", {{{"delta", {{"tool_calls", {{{"index", index},
                                                             {"id", "id"},
                                                             {"function", {{"name", "f"}, {"arguments", arguments}}}}}}}}}}}}
                   .dump() +
               "\n\n";
    };
    const std::string first = tool_delta(0, "{");
    const std::string second = tool_delta(1, std::string(1024 * 1024, 'x'));
    bool accepted = adapter.feed(first.data(), first.size());
    int fed = 0;
    while (accepted && fed < 20) {
        accepted = adapter.feed(second.data(), second.size());
        ++fed;
    }
    check(!accepted && fed == 16 && events.back() == "error",
          "Anthropic: held tool arguments stop at the limit with an error");
}

static void test_anthropic_long_held_blocks() {
    constexpr int kDeltas = 400000;
    for (const bool text_after_tool : {false, true}) {
        std::map<int, std::string> kept;
        std::map<int, int> deltas;
        std::string last;
        lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
            "model", {}, "msg", [&](const std::string& event, const json& data) {
                last = event;
                if (event != "content_block_delta") return true;
                const json& delta = data["delta"];
                ++deltas[data["index"].get<int>()];
                kept[data["index"].get<int>()] +=
                    delta[delta["type"] == "text_delta" ? "text" : "partial_json"].get<std::string>();
                return true;
            });
        const std::string start =
            R"(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"f","arguments":"{}"}}]}}]})"
            "\n\n";
        bool accepted = adapter.feed(start.data(), start.size());
        std::string expected;
        for (int i = 0; i < kDeltas && accepted; ++i) {
            const std::string token = std::to_string(i % 1000);
            expected += token;
            const std::string chunk =
                (text_after_tool
                     ? R"(data: {"choices":[{"delta":{"content":")" + token + "\"}}]}"
                     : R"(data: {"choices":[{"delta":{"tool_calls":[{"index":1,"function":{"arguments":")" + token +
                           "\"}}]}}]}") +
                "\n\n";
            accepted = adapter.feed(chunk.data(), chunk.size());
        }
        adapter.finish([]() {});
        check(accepted && last == "message_stop" && deltas[1] == kDeltas && kept[1] == expected,
              std::string("Anthropic: 400,000 short ") + (text_after_tool ? "text deltas after a tool" : "deltas of a second tool") +
                  " arrive one by one");
    }
}

static void test_anthropic_alternating_held_blocks() {
    std::string message;
    lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
        "model", {}, "msg", [&message](const std::string& event, const json& data) {
            if (event == "error") message = data["error"]["message"];
            return true;
        });
    const std::string tool =
        R"(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"f","arguments":"{"}}]}}]})"
        "\n\n";
    const std::string text = R"(data: {"choices":[{"delta":{"content":"a"}}]})" "\n\n";
    const std::string reasoning = R"(data: {"choices":[{"delta":{"reasoning_content":"b"}}]})" "\n\n";
    bool accepted = adapter.feed(tool.data(), tool.size());
    int switches = 0;
    while (accepted && switches < 10000) {
        const std::string& next = switches++ % 2 ? reasoning : text;
        accepted = adapter.feed(next.data(), next.size());
    }
    check(!accepted && message == lemon::kWaitingContentLimitMessage,
          "Anthropic: many tiny blocks that have to wait stop at the limit");
}

static void test_anthropic_held_whitespace() {
    std::string last;
    lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
        "model", {}, "msg", [&last](const std::string& event, const json& data) {
            last = event == "error" ? data["error"]["message"].get<std::string>() : event;
            return true;
        });
    const std::string blank =
        "data: " +
        json{{"choices", {{{"delta", {{"reasoning_content", std::string(1024 * 1024, ' ')}}}}}}}.dump() + "\n\n";
    int accepted = 0;
    while (accepted < 20 && adapter.feed(blank.data(), blank.size())) ++accepted;
    check(accepted == 16 && last == lemon::kWaitingContentLimitMessage,
          "Anthropic: held whitespace stops at the limit with an error");
}

static void test_anthropic_logged_error() {
    std::string message;
    lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
        "model", {}, "msg", [&message](const std::string& event, const json& data) {
            if (event == "error") message = data["error"]["message"];
            return true;
        });
    const std::string text(1024 * 1024, 'x');
    const std::string error = "data: " + json{{"error", {{"message", text}}}}.dump() + "\n\n";
    std::ostringstream log;
    std::streambuf* const cerr_buffer = std::cerr.rdbuf(log.rdbuf());
    adapter.feed(error.data(), error.size());
    std::cerr.rdbuf(cerr_buffer);
    check(message == text, "Anthropic: a long backend error reaches the client whole");
    check(contains(log.str(), "xxx") && log.str().size() < 2 * lemon::kMaxLoggedStreamError,
          "Anthropic: a long backend error is cut in the log");
}

static void test_anthropic_tool_index() {
    const auto feed = [](const std::string& index, std::string& last) {
        lemon::anthropic::OpenAiToAnthropicStreamAdapter adapter(
            "model", {}, "msg", [&last](const std::string& event, const json&) {
                last = event;
                return true;
            });
        const std::string text = R"(data: {"choices":[{"delta":{"tool_calls":[{"index":)" + index +
                                 R"(,"id":"id","function":{"name":"f","arguments":"{}"}}]}}]})" "\n\n";
        return adapter.feed(text.data(), text.size());
    };
    for (const std::string index : {"0", "1023"}) {
        std::string last;
        check(feed(index, last) && last == "content_block_delta", "Anthropic: tool index " + index + " is accepted");
    }
    for (const std::string index : {"1024", "2147483647", "4294967296", "1e300", "1024.5"}) {
        std::string last;
        check(!feed(index, last) && last == "error", "Anthropic: tool index " + index + " ends the stream");
    }
    for (const std::string index : {"-1", "-1e300", "\"5\"", "null"}) {
        std::string last;
        check(feed(index, last) && last == "message_start", "Anthropic: tool index " + index + " is skipped");
    }
}

int main() {
    test_line_buffer_terminators();
    test_line_buffer_limit();
    test_budget();
    test_anthropic_deferred_events();
    test_anthropic_long_held_blocks();
    test_anthropic_alternating_held_blocks();
    test_anthropic_held_whitespace();
    test_anthropic_tool_index();
    test_anthropic_logged_error();

    json values = lemon::ConfigFile::get_defaults();
    values["log_level"] = "error";
    values["offline"] = true;
    values["inhibit_suspend"] = false;
    values["no_fetch_executables"] = true;
    lemon::RuntimeConfig config(values);
    lemon::RuntimeConfig::set_global(&config);

    StandInBackend backend;
    lemon::CloudProviderRegistry registry;
    lemon::CloudProviderRegistry::InstallOptions options;
    options.allow_insecure_http = true;
    registry.install("standin", backend.url() + "/v1", options);
    registry.set_runtime_key("standin", "test-key");
    {
        lemon::Router router(&config, nullptr, nullptr);
        using Hook = lemon::RouterModelLifecycleTestHook;
        Hook::add(router, std::make_unique<LocalServer>(backend.port(), "local.model", lemon::ModelType::LLM));
        Hook::add(router, std::make_unique<LocalServer>(backend.port(), "kokoro-v1", lemon::ModelType::TTS));
        Hook::add(router, std::make_unique<CloudModel>(registry));
        test_endpoints(router, backend);
        test_converters_behind_a_relay(router, backend);
        test_cloud_error_after_half_an_event(router, backend);
        test_cloud_error_body(router, backend);
        test_collection(router, backend);
        test_stop_is_not_a_disconnect(backend);
        test_stop_ends_with_an_error(router, backend);
        test_local_error_after_half_an_event(backend);
    }
    lemon::RuntimeConfig::set_global(nullptr);

    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
