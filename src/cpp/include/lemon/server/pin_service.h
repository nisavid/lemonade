#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "lemon/model_load_tracker.h"

namespace lemon {

class ModelManager;
class Router;
class RuntimeConfig;

// Owns the persistent pins in config.json's `pinned_models`: the list itself, the models
// restored from it at startup, and the last load error of each. Router owns the pin of a live
// process; this class keeps the two in step.
class PinService {
public:
    struct Pin {
        std::string model_name;  // the public name
        bool loaded = false;
        std::string load_error;  // empty when the last load succeeded or none was tried
    };

    // Marks a model as loading, so a pin set or removed meanwhile lands on the process that the
    // load publishes. finish() applies it; the destructor finishes a load that threw.
    class LoadScope {
    public:
        LoadScope(LoadScope&& other) noexcept;
        LoadScope(const LoadScope&) = delete;
        LoadScope& operator=(const LoadScope&) = delete;
        LoadScope& operator=(LoadScope&&) = delete;
        ~LoadScope();

        void finish();

    private:
        friend class PinService;
        LoadScope(PinService* pins, std::string canonical_model_name)
            : pins_(pins), canonical_model_name_(std::move(canonical_model_name)) {}

        PinService* pins_;
        std::string canonical_model_name_;
    };

    PinService(Router* router, ModelManager* model_manager, RuntimeConfig* config,
               std::string config_dir);
    ~PinService();

    std::vector<Pin> list() const;

    // Returns false when the model is neither loaded, loading, nor awaiting an automatic reload.
    bool pin(const std::string& model_name);

    // Removes the persistent pin and the live one. The model stays loaded.
    void unpin(const std::string& model_name);

    bool is_config_pinned(const std::string& model_name) const;

    // Pins a model that was just loaded when config.json lists it, and clears its load error.
    void apply_config_pin(const std::string& model_name);

    // Records why a model listed in config.json is not loaded; does nothing for any other model.
    void record_load_failure(const std::string& model_name, const std::string& error);

    [[nodiscard]] LoadScope track_load(const std::string& model_name);

    // Reloads a loaded, pinned model whose files changed. Returns false when the caller must
    // evict the running process instead.
    bool reload_updated_model(const std::string& model_name);

    // Loads the models that config.json pins, one after another, on a background thread.
    void start_restore();

    // Keeps the restore thread from starting another load, and waits for the current one.
    void stop();

private:
    void restore(const std::string& model_name);
    void finish_load(const std::string& canonical_model_name);
    void save(const std::vector<std::string>& pinned_models);
    void remove_from_config(const std::string& canonical_model_name);
    void set_load_error(const std::string& model_name, const std::string& error);
    void clear_load_error(const std::string& model_name);

    Router* router_;
    ModelManager* model_manager_;
    RuntimeConfig* config_;
    std::string config_dir_;

    // Serializes read-modify-write of the config list.
    mutable std::mutex pins_mutex_;
    mutable std::mutex errors_mutex_;
    std::map<std::string, std::string> load_errors_;
    ModelLoadTracker loads_;

    std::atomic<bool> stopping_{false};
    std::mutex restore_mutex_;
    std::thread restore_thread_;
};

} // namespace lemon
