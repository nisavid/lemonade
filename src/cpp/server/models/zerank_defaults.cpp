#include <lemon/models/zerank_defaults.h>

#include <lemon/backends/llamacpp_reranking_adapter.h>
#include <lemon/gguf_reader.h>
#include <lemon/models/model_info.h>

#include <algorithm>

namespace lemon {
namespace models {

namespace {

const std::set<std::string>& chat_labels() {
    static const std::set<std::string> labels = {
        "chat", "chat-transcription", "reasoning", "tool-calling", "tools", "vision",
    };
    return labels;
}

}  // namespace

bool is_zerank_2_model_id(const std::string& value) {
    return gguf_reader_detail::contains_ignore_case(value, "zerank-2");
}

bool is_zerank_2_model_info(const ModelInfo& info) {
    return info.recipe == "llamacpp" &&
           (is_zerank_2_model_id(info.model_name) || is_zerank_2_model_id(info.checkpoint()) ||
            is_zerank_2_model_id(info.resolved_path("main")));
}

void normalize_zerank_2_labels(ModelInfo& info) {
    if (!is_zerank_2_model_info(info)) {
        return;
    }
    info.labels.erase(std::remove_if(info.labels.begin(), info.labels.end(),
                                     [](const std::string& label) {
                                         return chat_labels().count(label) > 0;
                                     }),
                      info.labels.end());
    if (std::find(info.labels.begin(), info.labels.end(), "reranking") == info.labels.end()) {
        info.labels.push_back("reranking");
    }
}

void normalize_zerank_2_labels(std::set<std::string>& labels) {
    for (const auto& label : chat_labels()) {
        labels.erase(label);
    }
    labels.insert("reranking");
}

void merge_zeroentropy_logit_score_recipe_options(nlohmann::json& recipe_options) {
    if (!recipe_options.is_object()) {
        recipe_options = nlohmann::json::object();
    }
    // The 5.0 scale keeps returned scores in a useful sigmoid range while preserving
    // the rank of the raw logits.
    const nlohmann::json defaults = {
        {"llamacpp_reranking_adapter", backends::ZEROENTROPY_LOGIT_SCORE_ADAPTER},
        {"llamacpp_reranking_true_token_id", backends::ZEROENTROPY_TRUE_TOKEN_ID},
        {"llamacpp_reranking_logit_scale", backends::ZEROENTROPY_LOGIT_SCALE},
    };
    for (const auto& [key, value] : defaults.items()) {
        if (!recipe_options.contains(key)) {
            recipe_options[key] = value;
        }
    }
}

}  // namespace models
}  // namespace lemon
