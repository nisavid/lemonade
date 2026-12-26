#include <lemon/utils/aixlog.hpp>

#include "lemon/model_manager.h"
#include "lemon/server/api_route.h"
#include "lemon/server/model_loader.h"
#include "lemon/server/pin_service.h"
#include "lemon/server/shared_args.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

const RouteError kCollection{400, "", "The model is a collection; pin its loaded components instead"};
const RouteError kNotLoadedOrLoading{
    400, "model_not_loaded_or_loading",
    "The model is neither loaded, loading, nor awaiting an automatic reload"};

class PinsCreateRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.pins_create";
        s.methods = {"POST"};
        s.paths = {"pins"};
        s.summary = "Pin a model persistently";
        s.description =
            "Pins a loaded or loading model and adds it to the `pinned_models` setting of "
            "`config.json`, so Lemonade loads it again when it restarts. A pinned model is never "
            "unloaded to make room for another one.";
        s.args = {model_management::kModelName};

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["status", "model_name"],
            "properties": {
                "status": {"const": "success", "description": "Always `success`."},
                "model_name": {"type": "string", "description": "The pinned model."}
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.setup = {{"lemonade.load", "model"}};
        example.args = {{"model_name", "Qwen3-0.6B-GGUF"}};
        s.examples = {example};
        s.errors = {kBodyNotJson, kArgMissing, kArgInvalid, ModelLoader::kModelNotSupported,
                    ModelLoader::kModelNotFound, kCollection, kNotLoadedOrLoading,
                    kUnexpectedException};
        s.request_format = RequestFormat::Json;
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        try {
            const std::string model_name = req.arg(model_management::kModelName).get<std::string>();
            if (!ctx_.model_manager->model_exists(model_name)) {
                ctx_.model_loader->write_load_error(res, model_name, "Model not found");
                return;
            }
            if (is_model_collection_recipe(ctx_.model_manager->get_model_info(model_name).recipe)) {
                write_plain_error(res, kCollection,
                                  "Collections cannot be pinned. Pin loaded component models instead.");
                return;
            }
            if (!ctx_.pins->pin(model_name)) {
                write_openai_error(res, kNotLoadedOrLoading,
                                   "Only loaded, loading, or awaiting automatic reload models can be pinned");
                return;
            }

            const std::string canonical_name = ctx_.model_manager->resolve_model_name(model_name);
            json response = {
                {"status", "success"},
                {"model_name", ctx_.model_manager->get_public_model_name(canonical_name)}
            };
            res.set_content(response.dump(), "application/json");
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Failed to pin a model: " << e.what() << std::endl;
            write_plain_error(res, kUnexpectedException, e.what());
        }
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_pins_create_route(ServerContext& ctx) {
    return std::make_unique<PinsCreateRoute>(ctx);
}

} // namespace lemon
