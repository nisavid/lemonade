#include "lemon/server/pin_service.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include <lemon/utils/aixlog.hpp>

#include "lemon/config_file.h"
#include "lemon/model_manager.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"

namespace lemon {

using json = nlohmann::json;

namespace {

bool contains(const std::vector<std::string>& names, const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

PinService::LoadScope::LoadScope(LoadScope&& other) noexcept
    : pins_(std::exchange(other.pins_, nullptr)),
      canonical_model_name_(std::move(other.canonical_model_name_)) {}

PinService::LoadScope::~LoadScope() {
    try {
        finish();
    } catch (const std::exception& e) {
        LOG(WARNING, "Server") << "Failed to apply the pin of '" << canonical_model_name_
                               << "': " << e.what() << std::endl;
    } catch (...) {
        LOG(WARNING, "Server") << "Failed to apply the pin of '" << canonical_model_name_
                               << "'" << std::endl;
    }
}

void PinService::LoadScope::finish() {
    if (PinService* pins = std::exchange(pins_, nullptr)) {
        pins->finish_load(canonical_model_name_);
    }
}

PinService::PinService(Router* router, ModelManager* model_manager, RuntimeConfig* config,
                       std::string config_dir)
    : router_(router), model_manager_(model_manager), config_(config),
      config_dir_(std::move(config_dir)) {}

PinService::~PinService() {
    stop();
}

std::vector<PinService::Pin> PinService::list() const {
    std::vector<Pin> pins;
    for (const auto& model_name : config_->pinned_models()) {
        Pin pin;
        pin.model_name = model_manager_->get_public_model_name(model_name);
        pin.loaded = router_->is_model_loaded(model_name);
        const std::string canonical_name = model_manager_->resolve_model_name(model_name);
        {
            std::lock_guard<std::mutex> lock(errors_mutex_);
            const auto it = load_errors_.find(canonical_name);
            if (it != load_errors_.end()) pin.load_error = it->second;
        }
        pins.push_back(std::move(pin));
    }
    return pins;
}

bool PinService::pin(const std::string& model_name) {
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    // The router resolves its argument, so it takes the requested name.
    if (!loads_.is_loading(canonical_name) && !router_->is_model_tracked(model_name)) {
        return false;
    }

    bool added = false;
    {
        std::lock_guard<std::mutex> lock(pins_mutex_);
        auto pinned_models = config_->pinned_models();
        if (!contains(pinned_models, canonical_name)) {
            pinned_models.push_back(canonical_name);
            save(pinned_models);
            added = true;
        }
    }

    try {
        if (!loads_.set_pin_override_if_loading(canonical_name, true)) {
            // The load may have ended, or the process may have been unloaded, since the check.
            if (!router_->is_model_tracked(canonical_name)) {
                if (added) remove_from_config(canonical_name);
                return false;
            }
            router_->set_model_pinned(canonical_name, true);
        }
    } catch (...) {
        if (added) remove_from_config(canonical_name);
        throw;
    }
    clear_load_error(canonical_name);
    return true;
}

void PinService::unpin(const std::string& model_name) {
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    remove_from_config(canonical_name);
    if (!loads_.set_pin_override_if_loading(canonical_name, false) &&
        router_->is_model_tracked(canonical_name)) {
        router_->set_model_pinned(canonical_name, false);
    }
    clear_load_error(canonical_name);
}

bool PinService::is_config_pinned(const std::string& model_name) const {
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    std::lock_guard<std::mutex> lock(pins_mutex_);
    return contains(config_->pinned_models(), canonical_name);
}

void PinService::apply_config_pin(const std::string& model_name) {
    if (!is_config_pinned(model_name)) return;
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    router_->set_model_pinned(canonical_name, true);
    clear_load_error(canonical_name);
}

void PinService::record_load_failure(const std::string& model_name, const std::string& error) {
    // list() resolves the pinned key once more, so store the error under the name it will read.
    if (is_config_pinned(model_name)) {
        set_load_error(model_manager_->resolve_model_name(model_name), error);
    }
}

PinService::LoadScope PinService::track_load(const std::string& model_name) {
    std::string canonical_name = model_manager_->resolve_model_name(model_name);
    loads_.begin(canonical_name);
    return LoadScope(this, std::move(canonical_name));
}

void PinService::finish_load(const std::string& canonical_model_name) {
    const auto pin_override = loads_.finish(canonical_model_name);
    if (!pin_override.has_value() || !router_->is_model_tracked(canonical_model_name)) return;
    router_->set_model_pinned(canonical_model_name, *pin_override);
    if (*pin_override) clear_load_error(canonical_model_name);
}

bool PinService::reload_updated_model(const std::string& model_name) {
    if (stopping_) return false;

    ModelInfo info;
    try {
        info = model_manager_->get_model_info(model_name);
    } catch (const std::exception&) {
        return false;
    }

    try {
        if (!router_->reload_pinned_model_after_update(model_name, info)) return false;
        clear_load_error(model_name);
    } catch (const std::exception& e) {
        LOG(WARNING, "Server") << "Failed to reload updated pinned model '" << model_name
                               << "': " << e.what() << std::endl;
        record_load_failure(model_name, e.what());
        // A refused unload leaves the old runtime serving replaced files, so the caller must
        // still evict it.
        return !router_->is_model_loaded(model_name);
    }
    return true;
}

void PinService::start_restore() {
    std::lock_guard<std::mutex> lock(restore_mutex_);
    if (stopping_ || restore_thread_.joinable()) return;

    const auto pinned_models = config_->pinned_models();
    if (pinned_models.empty()) return;

    restore_thread_ = std::thread([this, pinned_models]() {
        for (const auto& model_name : pinned_models) {
            if (stopping_) return;
            try {
                // A pin removed since the thread started is not restored.
                if (is_config_pinned(model_name)) restore(model_name);
            } catch (const std::exception& e) {
                set_load_error(model_name, e.what());
                LOG(WARNING, "Server") << "Failed to load pinned model '" << model_name
                                       << "': " << e.what() << std::endl;
            } catch (...) {
                set_load_error(model_name, "Unknown error");
                LOG(WARNING, "Server") << "Failed to load pinned model '" << model_name
                                       << "' with unknown error" << std::endl;
            }
        }
    });
}

void PinService::stop() {
    stopping_ = true;
    std::lock_guard<std::mutex> lock(restore_mutex_);
    if (restore_thread_.joinable()) restore_thread_.join();
}

void PinService::restore(const std::string& model_name) {
    if (!model_manager_->model_exists(model_name)) {
        throw std::runtime_error("Pinned model is not available: " + model_name);
    }

    auto preparation = router_->prepare_model_load(
        model_name, LoadPurpose::UserInference,
        Router::ExistingModelPolicy::UpdatePinAndResidency);
    const ModelInfo info = model_manager_->get_model_info(model_name);
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);

    if (is_model_collection_recipe(info.recipe)) {
        throw std::runtime_error("Pinned model cannot be a collection: " + model_name);
    }
    if (!info.downloaded) {
        throw std::runtime_error("Pinned model is not downloaded: " + model_name);
    }

    router_->load_prepared_model(std::move(preparation), info,
                                 RecipeOptions(info.recipe, json::object()),
                                 /*do_not_upgrade=*/true, /*pinned=*/true);
    if (!is_config_pinned(canonical_name)) {
        router_->set_model_pinned(canonical_name, false);
        return;
    }
    clear_load_error(canonical_name);
}

void PinService::save(const std::vector<std::string>& pinned_models) {
    const json overrides = {{"pinned_models", pinned_models}};
    config_->set(overrides);
    if (config_dir_.empty()) return;
    try {
        ConfigFile::save_overrides(config_dir_, overrides);
    } catch (const std::exception& e) {
        LOG(WARNING, "Server") << "Failed to persist config.json: " << e.what() << std::endl;
    }
}

void PinService::remove_from_config(const std::string& canonical_model_name) {
    std::lock_guard<std::mutex> lock(pins_mutex_);
    auto pinned_models = config_->pinned_models();
    const auto end = std::remove(pinned_models.begin(), pinned_models.end(), canonical_model_name);
    if (end == pinned_models.end()) return;
    pinned_models.erase(end, pinned_models.end());
    save(pinned_models);
}

void PinService::set_load_error(const std::string& model_name, const std::string& error) {
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    std::lock_guard<std::mutex> lock(errors_mutex_);
    load_errors_[canonical_name] = error;
}

void PinService::clear_load_error(const std::string& model_name) {
    const std::string canonical_name = model_manager_->resolve_model_name(model_name);
    std::lock_guard<std::mutex> lock(errors_mutex_);
    load_errors_.erase(canonical_name);
}

} // namespace lemon
