#pragma once

#include <nlohmann/json.hpp>

#include <set>
#include <string>

namespace lemon {

struct ModelInfo;

namespace models {

// zerank-2 is a causal model that ranks by one token's logit, so llama.cpp's own
// reranking endpoint cannot serve it. Every path that defines a model gives it the
// reranking mode and the selected-logit adapter options.
bool is_zerank_2_model_id(const std::string& value);
bool is_zerank_2_model_info(const ModelInfo& info);

// Replaces the chat labels of a zerank-2 model with `reranking`. Check the authored
// labels for a mode conflict first: this would hide one.
void normalize_zerank_2_labels(ModelInfo& info);
void normalize_zerank_2_labels(std::set<std::string>& labels);

// Fills in only the adapter options that `recipe_options` does not set.
void merge_zeroentropy_logit_score_recipe_options(nlohmann::json& recipe_options);

}  // namespace models
}  // namespace lemon
