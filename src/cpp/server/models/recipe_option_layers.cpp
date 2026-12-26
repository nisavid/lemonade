#include <lemon/models/model_info.h>
#include <lemon/models/recipe_option_layers.h>
#include <lemon/models/zerank_defaults.h>
#include <lemon/utils/json_utils.h>

namespace lemon::models {

RecipeOptions build_recipe_options(const ModelInfo& info, const nlohmann::json& authored,
                                   const std::string& saved_key,
                                   const nlohmann::json& saved_options) {
    nlohmann::json user_saved = utils::JsonUtils::has_key(saved_options, saved_key)
                                    ? saved_options[saved_key]
                                    : nlohmann::json(nullptr);

    nlohmann::json model_layer = authored;
    if (is_zerank_2_model_info(info)) {
        merge_zeroentropy_logit_score_recipe_options(model_layer);
    }

    return RecipeOptions::merge_precedence_layers(info.recipe, {model_layer, user_saved});
}

}  // namespace lemon::models
