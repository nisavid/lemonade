#include <lemon/utils/aixlog.hpp>

#include "lemon/server/api_route.h"
#include "lemon/server/pin_service.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

class PinsListRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.pins_list";
        s.methods = {"GET"};
        s.paths = {"pins"};
        s.summary = "List persistent model pins";
        s.description =
            "Lists the models in the `pinned_models` setting of `config.json`. Lemonade loads "
            "them when it starts, and never unloads a loaded one to make room for another model. "
            "A model pinned only for its current process, with "
            "[`POST /v1/load`](#post-v1load) or [`POST /internal/pin`](./internal.md#post-internalpin), "
            "is not listed.";

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["data"],
            "properties": {
                "data": {
                    "type": "array",
                    "description": "One entry per pinned model.",
                    "items": {
                        "type": "object",
                        "required": ["model_name", "loaded", "load_error"],
                        "properties": {
                            "model_name": {"type": "string", "description": "The pinned model."},
                            "loaded": {"type": "boolean", "description": "Whether the model is loaded now."},
                            "load_error": {"type": ["string", "null"], "description": "Why the model's last load failed, or `null`."}
                        }
                    }
                }
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.setup = {{"lemonade.pins_create", ""}};
        example.args = json::object();
        s.examples = {example};
        s.errors = {kUnexpectedException};
        return s;
    }

    void handle(RouteRequest&, httplib::Response& res) override {
        try {
            json response = {{"data", json::array()}};
            for (const auto& pin : ctx_.pins->list()) {
                response["data"].push_back({
                    {"model_name", pin.model_name},
                    {"loaded", pin.loaded},
                    {"load_error", pin.load_error.empty() ? json(nullptr) : json(pin.load_error)}
                });
            }
            res.set_content(response.dump(), "application/json");
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Failed to list pins: " << e.what() << std::endl;
            write_plain_error(res, kUnexpectedException, e.what());
        }
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_pins_list_route(ServerContext& ctx) {
    return std::make_unique<PinsListRoute>(ctx);
}

} // namespace lemon
