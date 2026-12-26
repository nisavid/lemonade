#include <lemon/utils/aixlog.hpp>

#include "lemon/model_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/pin_service.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

const RouteArg kModelName{"model_name", ArgIn::Path, {{"type", "string"}, {"pattern", ".+"}}, true, Support::Available,
                          "The pinned model, as listed by [`GET /v1/pins`](#get-v1pins). Percent-encode "
                          "characters that a URL path reserves."};

class PinsDeleteRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.pins_delete";
        s.methods = {"DELETE"};
        s.paths = {"pins/{model_name}"};
        s.summary = "Remove a persistent model pin";
        s.description =
            "Removes a model from the `pinned_models` setting of `config.json` and unpins its "
            "running process. The model stays loaded, and may be unloaded later to make room for "
            "another one. Succeeds when the model is not pinned.";
        s.notes = {
            "A `pinned: true` saved as a recipe option with "
            "[`POST /v1/load`](#post-v1load) is kept: the model's next load pins it again.",
        };
        s.args = {kModelName};

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["status", "model_name"],
            "properties": {
                "status": {"const": "success", "description": "Always `success`."},
                "model_name": {"type": "string", "description": "The unpinned model."}
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.setup = {{"lemonade.pins_create", ""}};
        example.args = {{"model_name", "Qwen3-0.6B-GGUF"}};
        s.examples = {example};
        s.errors = {kUnexpectedException};
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        try {
            const std::string canonical_name =
                ctx_.model_manager->resolve_model_name(req.arg(kModelName).get<std::string>());
            ctx_.pins->unpin(canonical_name);

            json response = {
                {"status", "success"},
                {"model_name", ctx_.model_manager->get_public_model_name(canonical_name)}
            };
            res.set_content(response.dump(), "application/json");
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Failed to unpin a model: " << e.what() << std::endl;
            write_plain_error(res, kUnexpectedException, e.what());
        }
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_pins_delete_route(ServerContext& ctx) {
    return std::make_unique<PinsDeleteRoute>(ctx);
}

} // namespace lemon
