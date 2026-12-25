#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <lemon/auto_tune.h>
#include <lemon/backends/backend_utils.h>
#include <lemon/backends/llamacpp/llamacpp_executable_binding.h>
#include <lemon/config_file.h>
#include <lemon/model_manager.h>
#include <lemon/models/catalog.h>
#include <lemon/recipe_options.h>
#include <lemon/router.h>
#include <lemon/runtime_config.h>
#include <lemon/server/model_loader.h>
#include <lemon/server/model_options.h>
#include <lemon/server/server_context.h>
#include <lemon/utils/path_utils.h>
#include <nlohmann/json.hpp>

#include "test_config_helpers.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using lemon::backends::llamacpp::BindingLayer;
using lemon::backends::llamacpp::BindingState;
using lemon::backends::llamacpp::ExecutableBindings;
using test_helpers::check;

namespace lemon {

struct StubBackendState {
    std::atomic<int> loads{0};
    std::atomic<int> unloads{0};
    std::atomic<bool> fail_load{false};
    bool read_shared_bin = false;
    std::string last_backend;
    json last_ctx_size;
};

class StubLlamaServer : public WrappedServer {
public:
    explicit StubLlamaServer(std::shared_ptr<StubBackendState> state)
        : WrappedServer("stub", "error", nullptr, nullptr), state_(std::move(state)) {}

    void load(const std::string& name, const ModelInfo&, const RecipeOptions& options,
              bool) override {
        ++state_->loads;
        const json backend = options.get_option("llamacpp_backend");
        state_->last_backend = backend.is_string() ? backend.get<std::string>() : "";
        state_->last_ctx_size = options.get_option("ctx_size");
        if (state_->read_shared_bin &&
            !backends::llamacpp::executable_bindings()->bound(name)) {
            (void)backends::BackendUtils::get_bin_config_value("llamacpp", state_->last_backend);
        }
        if (state_->fail_load.load()) {
            throw std::runtime_error("llama-server failed to start");
        }
    }

    void unload() override { ++state_->unloads; }

    bool is_backend_alive() const override { return true; }

private:
    std::shared_ptr<StubBackendState> state_;
};

struct LlamaCppExecutableBindingTestHook {
    static void set_backend(Router& router, std::shared_ptr<StubBackendState> state,
                            double free_gib = 64.0) {
        router.backend_server_factory_ = [state = std::move(state)](const ModelInfo&) {
            return std::make_unique<StubLlamaServer>(state);
        };
        router.available_memory_sampler_ =
            [free_gib](DeviceType, GpuMemoryVendor, const std::string&) { return free_gib; };
    }

    static void add_ready_server(Router& router, const std::string& model_name,
                                 std::shared_ptr<StubBackendState> state) {
        auto server = std::make_unique<StubLlamaServer>(std::move(state));
        server->set_model_metadata(model_name, "", ModelType::LLM, DEVICE_CPU,
                                   RecipeOptions("llamacpp", json::object()));
        server->set_state(ModelState::READY);
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        router.loaded_servers_.push_back(std::move(server));
    }
};

}  // namespace lemon

namespace {

unsigned long current_process_id() {
#ifdef _WIN32
    return static_cast<unsigned long>(_getpid());
#else
    return static_cast<unsigned long>(getpid());
#endif
}

void set_env_var(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

class ScopedRouterConfig {
public:
    ScopedRouterConfig(lemon::RuntimeConfig& config, const char* env_name)
        : previous_config_(lemon::RuntimeConfig::global()),
          previous_bindings_(lemon::backends::llamacpp::executable_bindings()),
          env_name_(env_name) {
        if (const char* value = std::getenv(env_name_)) {
            previous_env_ = value;
        }
        set_env_var(env_name_, nullptr);
        lemon::RuntimeConfig::set_global(&config);
        lemon::backends::llamacpp::set_executable_bindings(nullptr);
    }

    ~ScopedRouterConfig() {
        lemon::backends::llamacpp::set_executable_bindings(previous_bindings_);
        lemon::RuntimeConfig::set_global(previous_config_);
        set_env_var(env_name_, previous_env_ ? previous_env_->c_str() : nullptr);
    }

private:
    lemon::RuntimeConfig* previous_config_;
    std::shared_ptr<const ExecutableBindings> previous_bindings_;
    const char* env_name_;
    std::optional<std::string> previous_env_;
};

std::string utf8(const fs::path& path) {
    return lemon::utils::path_to_utf8(path);
}

// A backend that has a llama.cpp support row on every CI host OS.
std::string host_backend() {
#ifdef __APPLE__
    return "metal";
#else
    return "vulkan";
#endif
}

json entry(const std::string& executable, const std::string& backend) {
    return json::object({{"executable", executable}, {"backend", backend}});
}

json fragment(const std::string& key, const json& value) {
    json doc;
    doc["llamacpp"]["model_executables"][key] = value;
    return doc;
}

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

void write_json(const fs::path& path, const json& doc) {
    write_text(path, doc.dump(2));
}

BindingLayer layer(const json& value, const std::string& source) {
    BindingLayer result;
    result.present = true;
    result.value = value;
    result.source = source;
    return result;
}

bool has_state(const ExecutableBindings& bindings,
               const std::string& model,
               BindingState state) {
    const auto* found = bindings.find(model);
    return found && found->state == state;
}


lemon::ModelInfo model_info(const std::string& name, const std::string& recipe = "llamacpp") {
    lemon::ModelInfo info;
    info.model_name = name;
    info.recipe = recipe;
    info.type = lemon::ModelType::LLM;
    info.device = lemon::DEVICE_CPU;
    info.recipe_options = lemon::RecipeOptions(recipe, json::object());
    return info;
}

// Returns the load error, or "" when the load succeeded.
std::string try_load(lemon::Router& router, const std::string& name,
                 const json& request = json::object(),
                 const std::string& recipe = "llamacpp") {
    try {
        auto preparation = router.prepare_model_load(name, lemon::LoadPurpose::UserInference);
        const auto info = model_info(name, recipe);
        router.load_prepared_model(std::move(preparation), info,
                                   lemon::RecipeOptions(recipe, request));
        return "";
    } catch (const std::exception& e) {
        const std::string message = e.what();
        return message.empty() ? "(empty error)" : message;
    }
}

bool has_text(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string backend_of(const lemon::RecipeOptions& options) {
    const json value = options.get_option("llamacpp_backend");
    return value.is_string() ? value.get<std::string>() : "";
}

std::string args_of(const lemon::RecipeOptions& options) {
    const json value = options.get_option("llamacpp_args");
    return value.is_string() ? value.get<std::string>() : "";
}

void install_bindings(const json& config_map) {
    lemon::backends::llamacpp::set_executable_bindings(
        std::make_shared<ExecutableBindings>(
            ExecutableBindings::resolve({}, "", layer(config_map, "config.json"))));
}

const char* shared_bin_env(const std::string& backend) {
    return backend == "metal" ? "LEMONADE_LLAMACPP_METAL_BIN" : "LEMONADE_LLAMACPP_VULKAN_BIN";
}

json malformed_shared_bin_config(const std::string& backend, int limit) {
    json values = lemon::ConfigFile::base_defaults();
    values["max_loaded_models"] = limit;
    values["log_level"] = "error";
    values["auto_evict"] = false;
    values["inhibit_suspend"] = false;
    values["offline"] = true;
    values["no_fetch_executables"] = true;
    values["llamacpp"][backend + "_bin"] = 7;
    return values;
}

void run_shared_bin_preserves_residents_test(const std::string& backend) {
    for (const int limit : {1, 2}) {
        lemon::RuntimeConfig config(malformed_shared_bin_config(backend, limit));
        ScopedRouterConfig restore(config, shared_bin_env(backend));
        lemon::Router router(&config, nullptr, nullptr);
        auto incoming = std::make_shared<lemon::StubBackendState>();
        incoming->read_shared_bin = true;
        lemon::LlamaCppExecutableBindingTestHook::set_backend(router, incoming);
        auto resident = std::make_shared<lemon::StubBackendState>();
        lemon::LlamaCppExecutableBindingTestHook::add_ready_server(
            router, "Resident", resident);

        const std::string error = try_load(
            router, "Malformed-Shared-Bin",
            {{"llamacpp_backend", backend}, {"ctx_size", 1024}});
        const std::string context = limit == 1 ? "at the count limit" : "with a spare slot";
        check(has_text(error, "llamacpp." + backend + "_bin") &&
                  has_text(error, "must be a string"),
              ("malformed shared binary configuration reports its field " + context).c_str());
        check(resident->unloads.load() == 0 && router.is_model_loaded("Resident"),
              ("malformed shared binary configuration preserves the resident " + context).c_str());
        check(!router.is_model_loaded("Malformed-Shared-Bin"),
              ("malformed shared binary configuration leaves the incoming model absent " + context).c_str());
        check(incoming->loads.load() <= 1,
              ("malformed shared binary configuration is never retried " + context).c_str());

        json corrected = json::object();
        corrected["llamacpp"][backend + "_bin"] = "builtin";
        config.set(corrected);
        check(try_load(router, "Malformed-Shared-Bin",
                       {{"llamacpp_backend", backend}, {"ctx_size", 1024}}).empty() &&
                  router.is_model_loaded("Malformed-Shared-Bin"),
              ("a corrected shared binary configuration loads the model " + context).c_str());
    }
}

void run_bound_load_ignores_shared_bin_test(const fs::path& runtime, const std::string& backend) {
    lemon::RuntimeConfig config(malformed_shared_bin_config(backend, 2));
    ScopedRouterConfig restore(config, shared_bin_env(backend));

    const fs::path executable = runtime / "shared-bin-bound-llama-server";
    write_text(executable, "#!/bin/sh\n");
    std::error_code perms_ec;
    fs::permissions(executable, fs::perms::owner_exec | fs::perms::owner_read,
                    fs::perm_options::add, perms_ec);
    json bindings = json::object();
    bindings["Bound-Shared-Bin"] = entry(utf8(executable), backend);
    install_bindings(bindings);

    lemon::Router router(&config, nullptr, nullptr);
    auto state = std::make_shared<lemon::StubBackendState>();
    state->read_shared_bin = true;
    lemon::LlamaCppExecutableBindingTestHook::set_backend(router, state);

    check(try_load(router, "Bound-Shared-Bin", {{"ctx_size", 1024}}).empty() &&
              router.is_model_loaded("Bound-Shared-Bin"),
          "a bound model loads despite a malformed shared binary configuration");
    check(state->last_backend == backend,
          "a bound model keeps its bound backend beside a malformed shared binary configuration");
}

void run_system_backend_ignores_shared_bin_test() {
    lemon::RuntimeConfig config(malformed_shared_bin_config("system", 2));
    ScopedRouterConfig restore(config, "LEMONADE_LLAMACPP_SYSTEM_BIN");
    lemon::Router router(&config, nullptr, nullptr);
    auto state = std::make_shared<lemon::StubBackendState>();
    lemon::LlamaCppExecutableBindingTestHook::set_backend(router, state);

    check(try_load(router, "System-Shared-Bin",
                   {{"llamacpp_backend", "system"}, {"ctx_size", 1024}}).empty() &&
              router.is_model_loaded("System-Shared-Bin"),
          "a system-backend model loads despite a malformed shared binary configuration");
    check(state->last_backend == "system",
          "a system-backend model keeps the system backend beside a malformed shared binary configuration");
}

// A bound executable is not known to bound its sliding-window cache, so the load
// sizes an automatic context for the full cache.
void run_bound_sliding_window_context_test(const fs::path& runtime, const std::string& backend) {
    json values = lemon::ConfigFile::base_defaults();
    values["max_loaded_models"] = 2;
    values["log_level"] = "error";
    values["offline"] = true;
    values["no_fetch_executables"] = true;
    lemon::RuntimeConfig config(values);
    ScopedRouterConfig restore(config, shared_bin_env(backend));
    for (const char* name : {"LLAMA_ARG_N_PARALLEL", "LLAMA_ARG_SWA_FULL", "LLAMA_ARG_UBATCH",
                             "LLAMA_ARG_CACHE_TYPE_K", "LLAMA_ARG_CACHE_TYPE_V",
                             "LLAMA_ARG_KV_UNIFIED", "LLAMA_ARG_DEVICE"}) {
        set_env_var(name, nullptr);
    }

    const fs::path executable = runtime / "sliding-window-llama-server";
    write_text(executable, "#!/bin/sh\n");
    std::error_code perms_ec;
    fs::permissions(executable, fs::perms::owner_exec | fs::perms::owner_read,
                    fs::perm_options::add, perms_ec);
    json bindings = json::object();
    bindings["Bound-Gemma3"] = entry(utf8(executable), backend);
    install_bindings(bindings);

    // Gemma 3 27B Q4: five of six layers slide over a 1024-token window.
    const auto gemma3 = [](const std::string& name) {
        lemon::ModelInfo info = model_info(name);
        info.size = 15.4;
        info.max_context_window = 131072;
        info.gguf.architecture = "gemma3";
        info.gguf.block_count = 62;
        info.gguf.head_count = 32;
        info.gguf.embedding_length = 5376;
        info.gguf.key_length = 128;
        info.gguf.value_length = 128;
        info.gguf.sliding_window = 1024;
        info.gguf.head_count_kv_per_layer.assign(62, 16);
        info.gguf.head_count_kv = 62 * 16;
        return info;
    };
    constexpr double kFreeGib = 23.4;
    lemon::Router router(&config, nullptr, nullptr);
    auto state = std::make_shared<lemon::StubBackendState>();
    lemon::LlamaCppExecutableBindingTestHook::set_backend(router, state, kFreeGib);
    const auto loaded_ctx = [&](const std::string& name) {
        state->last_ctx_size = nullptr;
        auto preparation = router.prepare_model_load(name, lemon::LoadPurpose::UserInference);
        router.load_prepared_model(
            std::move(preparation), gemma3(name),
            lemon::RecipeOptions("llamacpp", {{"llamacpp_backend", backend}}));
        return state->last_ctx_size;
    };

    const auto expected_ctx = [&](bool bounded_swa) {
        return lemon::compute_auto_context_size(gemma3("Expected"), kFreeGib, false, false, -1.0,
                                                bounded_swa, 1.0);
    };
    const int64_t bounded = expected_ctx(true);
    const int64_t full = expected_ctx(false);
    check(full > 0 && full < bounded && bounded < 131072,
          "the bounded and the full cache give this model different contexts");
    check(loaded_ctx("Bound-Gemma3") == json(full),
          "a bound sliding-window model is loaded with a context sized for the full cache");
    check(loaded_ctx("Managed-Gemma3") == json(bounded),
          "the same model on the managed build keeps the bounded cache's context");
}

// The options route for a built-in and the user model that shares its bare name, with
// only the user model bound. Two models that nothing shadows stand beside them: a bound
// built-in and a cloud model.
void run_shadowed_options_route_test(const fs::path& runtime, const std::string& backend) {
    json values = lemon::ConfigFile::base_defaults();
    values["offline"] = true;
    values["llamacpp"]["backend"] = "system";
    values["llamacpp"][backend + "_args"] = "--threads 3";
    lemon::RuntimeConfig config(values);
    ScopedRouterConfig restore(config, shared_bin_env(backend));
    json map = json::object();
    map["user.Shared-Name"] = entry(utf8(runtime / "llama-server"), backend);
    map["Bound-Builtin"] = entry(utf8(runtime / "llama-server"), backend);
    install_bindings(map);

    bool builtin_listed = true;
    lemon::ModelManagerConfig manager_config;
    manager_config.cache_dir = utf8(runtime);
    manager_config.extra_catalogs = {std::make_shared<lemon::models::EnumeratedCatalog>(
        lemon::models::CatalogDescriptor{"shadowed"},
        [&builtin_listed](const lemon::models::CatalogAccumulator&) {
            auto builtin = model_info("Shared-Name");
            builtin.checkpoints["main"] = "org/builtin:a.gguf";
            auto user = model_info("user.Shared-Name");
            user.checkpoints["main"] = "org/user:a.gguf";
            auto bound = model_info("Bound-Builtin");
            bound.checkpoints["main"] = "org/bound:a.gguf";
            auto cloud = model_info("acme.Cloud-Model", "cloud");
            cloud.cloud_provider = "acme";
            std::vector<lemon::ModelInfo> models{user, bound, cloud};
            if (builtin_listed) models.push_back(builtin);
            return models;
        })};
    manager_config.availability = [](const std::map<std::string, lemon::ModelInfo>&) {
        lemon::models::BackendAvailability declared;
        declared.system_ram_gb = 64.0;
        declared.largest_mem_pool_gb = 48.0;
        return declared;
    };
    lemon::ModelManager manager(manager_config);
    lemon::Router router(&config, &manager, nullptr);
    lemon::ModelLoader loader(&router, &manager, nullptr);
    lemon::ServerContext ctx;
    ctx.router = &router;
    ctx.model_manager = &manager;
    ctx.model_loader = &loader;

    const auto options_of = [&ctx](const std::string& id, const char* set = "effective") {
        httplib::Response res;
        lemon::respond_with_model_options(ctx, id, res, nullptr);
        return json::parse(res.body, nullptr, false).value(set, json::object());
    };
    const json builtin = options_of("builtin.Shared-Name");
    check(builtin.value("llamacpp_backend", "") == "system" &&
              builtin.value("llamacpp_args", "?").empty(),
          "a shadowed built-in's options ignore the user model's binding");
    const json user = options_of("Shared-Name");
    check(user.value("llamacpp_backend", "") == backend &&
              has_text(user.value("llamacpp_args", ""), "--threads 3"),
          "the shadowing user model's options show its binding");

    std::string alias_error;
    check(manager.set_alias("shared-alias", "builtin.Shared-Name", alias_error) &&
              options_of("shared-alias").value("llamacpp_backend", "") == "system",
          "an alias of the shadowed built-in shows the built-in's options");
    check(options_of("Bound-Builtin").value("llamacpp_backend", "") == backend &&
              options_of("Bound-Builtin", "defaults").value("llamacpp_backend", "") == backend,
          "a bound built-in's options and defaults show its binding");
    check(!options_of("acme.Cloud-Model").empty(), "a cloud model's options can be read");

    // A rebuild can drop the built-in after a request has found it.
    builtin_listed = false;
    manager.invalidate_models_cache();
    check(manager.get_lasting_model_name("Shared-Name") == "builtin.Shared-Name",
          "a built-in that has left the list is not taken for the user model");
}

void run_router_tests(const fs::path& runtime, const std::string& backend) {
    json values = lemon::ConfigFile::get_defaults();
    values["max_loaded_models"] = 1;
    values["log_level"] = "error";
    values["offline"] = true;
    values["no_fetch_executables"] = true;
    values["llamacpp"][backend + "_args"] = "--threads 3";
    lemon::RuntimeConfig config(values);
    lemon::RuntimeConfig::set_global(&config);

    const fs::path good_path = runtime / "bound-llama-server";
    write_text(good_path, "#!/bin/sh\n");
    std::error_code perms_ec;
    fs::permissions(good_path, fs::perms::owner_exec | fs::perms::owner_read,
                    fs::perm_options::add, perms_ec);
    const std::string good = utf8(good_path);
    const std::string conflicting = backend == "cpu" ? "vulkan" : "cpu";

    json bindings = json::object();
    bindings["Bad-Path"] = entry(utf8(runtime / "missing-llama-server"), backend);
    bindings["Good-Bound"] = entry(good, backend);
    bindings["Fail-Bound"] = entry(good, backend);
    bindings["Conflict-Bound"] = entry(good, backend);
    bindings["Unset-Bound"] = entry(good, backend);
    bindings["Foo"] = entry(good, backend);
    bindings["Rejected-Bound"] = entry("relative/llama-server", backend);
    bindings["Stub-Recipe"] = entry(good, backend);
    install_bindings(bindings);

    {
        lemon::Router router(&config, nullptr, nullptr);
        auto state = std::make_shared<lemon::StubBackendState>();
        lemon::LlamaCppExecutableBindingTestHook::set_backend(router, state);
        auto resident = std::make_shared<lemon::StubBackendState>();
        lemon::LlamaCppExecutableBindingTestHook::add_ready_server(
            router, "Resident", resident);

        const std::string bad = try_load(router, "Bad-Path");
        check(has_text(bad, "missing-llama-server"),
              "a missing bound executable fails the load with its path");
        check(state->loads.load() == 0, "a bad bound path never starts the backend");
        check(resident->unloads.load() == 0 && router.is_model_loaded("Resident"),
              "a bad bound path fails before admission evicts the resident");

        config.set({{"max_loaded_models", 4}});

        check(try_load(router, "Good-Bound").empty(), "a bound model loads");
        check(state->last_backend == backend,
              "the bound backend reaches the backend server");

        check(has_text(try_load(router, "Conflict-Bound", {{"llamacpp_backend", conflicting}}),
                       "conflicts"),
              "a request naming a different backend is rejected");
        check(!router.is_model_loaded("Conflict-Bound"), "the rejected load leaves nothing loaded");
        check(try_load(router, "Unset-Bound", {{"llamacpp_backend", "auto"}}).empty(),
              "an unset request backend proceeds");

        check(has_text(try_load(router, "Rejected-Bound"), "invalid"),
              "a rejected binding fails the named model's loads");
        check(has_text(try_load(router, "Stub-Recipe", json::object(), "stub"), "uses recipe"),
              "a binding on a non-llama.cpp model fails its loads");

        const int resident_unloads = resident->unloads.load();
        const int bound_unloads = state->unloads.load();
        state->fail_load = true;
        const std::string failed = try_load(router, "Fail-Bound");
        check(has_text(failed, "llama-server failed to start"),
              "a failed bound start reports the original error");
        check(resident->unloads.load() == resident_unloads &&
                  state->unloads.load() == bound_unloads &&
                  router.is_model_loaded("Resident") && router.is_model_loaded("Good-Bound"),
              "a failed bound start never evicts other models");

        try_load(router, "Fail-Unbound");
        check(resident->unloads.load() > resident_unloads,
              "an unbound failed start still takes the evict-all retry");
        state->fail_load = false;
    }

    {
        lemon::Router router(&config, nullptr, nullptr);
        const lemon::RecipeOptions no_request("llamacpp", json::object());
        const auto with_bindings =
            router.resolve_effective_options(model_info("Plain"), no_request, "Plain");
        const auto foo = router.resolve_effective_options(model_info("Foo"), no_request, "Foo");
        const auto user_foo =
            router.resolve_effective_options(model_info("user.Foo"), no_request, "user.Foo");
        const auto conflicting_request = router.resolve_effective_options(
            model_info("Foo"),
            lemon::RecipeOptions("llamacpp", {{"llamacpp_backend", conflicting}}), "Foo");
        check(backend_of(foo) == backend,
              "the binding forces the effective backend");
        check(has_text(args_of(foo), "--threads"),
              "the bound backend selects its llamacpp.<backend>_args");
        check(!has_text(args_of(user_foo), "--threads"),
              "an unbound model keeps the shared backend's args");
        check(backend_of(conflicting_request) == backend,
              "effective options never throw and keep the bound backend");

        // A listing names a shadowed built-in by its public ID, and the load
        // path names the winner's ModelInfo by the bare name it shares.
        const auto shadowed_builtin =
            router.resolve_effective_options(model_info("builtin.Foo"), no_request, "Foo");
        const auto shadowing_user =
            router.resolve_effective_options(model_info("Foo"), no_request, "user.Foo");
        check(backend_of(shadowed_builtin) == backend &&
                  has_text(args_of(shadowed_builtin), "--threads"),
              "the cache key, not the model name, selects a shadowed built-in's binding");
        check(shadowing_user.to_json() == user_foo.to_json(),
              "a cache key without a binding stays unbound whatever the model name");

        lemon::backends::llamacpp::set_executable_bindings(nullptr);
        const auto without_bindings =
            router.resolve_effective_options(model_info("Plain"), no_request, "Plain");
        const auto user_foo_unbound =
            router.resolve_effective_options(model_info("user.Foo"), no_request, "user.Foo");
        check(with_bindings.to_json() == without_bindings.to_json(),
              "an unbound model resolves exactly as with no bindings");
        check(user_foo.to_json() == user_foo_unbound.to_json(),
              "a user. model that shadows a bound built-in stays unbound");
    }

    const fs::path unnamed_fragments = runtime / "unnamed-bindings.d";
    fs::create_directories(unnamed_fragments);
    write_json(unnamed_fragments / "user..json", fragment("user.", entry(good, backend)));
    json unnamed_key = json::object();
    unnamed_key["user."] = entry(good, backend);
    const std::vector<std::pair<std::string, ExecutableBindings>> misconfigured = {
        {"a malformed config.json map",
         ExecutableBindings::resolve({}, "", layer(nullptr, "config.json"))},
        {"a config.json key that names no model",
         ExecutableBindings::resolve({}, "", layer(unnamed_key, "config.json"))},
        {"a fragment file name that names no model",
         ExecutableBindings::resolve({}, utf8(unnamed_fragments), {})},
        {"a fragment path that is not a directory",
         ExecutableBindings::resolve({}, good, {})},
    };
    for (const auto& [label, resolved] : misconfigured) {
        lemon::backends::llamacpp::set_executable_bindings(
            std::make_shared<ExecutableBindings>(resolved));
        lemon::Router router(&config, nullptr, nullptr);
        auto state = std::make_shared<lemon::StubBackendState>();
        lemon::LlamaCppExecutableBindingTestHook::set_backend(router, state);
        check(has_text(try_load(router, "Any-Llama"), "misconfigured"),
              (label + " fails every llama.cpp load").c_str());
        check(state->loads.load() == 0,
              (label + " never starts a llama.cpp backend").c_str());
        check(try_load(router, "Any-Other", json::object(), "stub").empty(),
              (label + " leaves other recipes loading").c_str());
    }

    lemon::backends::llamacpp::set_executable_bindings(nullptr);
    lemon::RuntimeConfig::set_global(nullptr);
}

}  // namespace

int main() {
    std::puts("=== RUNNING LLAMA.CPP EXECUTABLE BINDING TESTS ===");

    const fs::path root = fs::temp_directory_path() /
        ("lemonade_executable_binding_" + std::to_string(current_process_id()) +
         "_" + std::to_string(std::time(nullptr)));
    const fs::path fragments = root / "llamacpp-bindings.d";
    fs::create_directories(fragments);
    const fs::path runtime = root / "runtime";
    fs::create_directories(runtime);
    const std::string shared_exe = utf8(runtime / "llama-server");
    const std::string other_exe = utf8(runtime / "other-llama-server");
    write_text(runtime / "llama-server", "#!/bin/sh\n");
    write_text(runtime / "other-llama-server", "#!/bin/sh\n");
    const std::string backend = host_backend();

    run_shared_bin_preserves_residents_test(backend);
    run_bound_load_ignores_shared_bin_test(runtime, backend);
    run_bound_sliding_window_context_test(runtime, backend);
    run_system_backend_ignores_shared_bin_test();
    run_shadowed_options_route_test(runtime, backend);

    {
        const auto none = ExecutableBindings::resolve({}, "", {});
        check(none.empty(), "no layers and no fragments yield an empty table");
        check(none.to_json() == json::object(), "an empty table renders as {}");
        check(!none.bound("Anything").has_value(), "unknown models are unbound");
    }

    write_json(fragments / "Bound-Model.json",
               fragment("Bound-Model", entry(shared_exe, backend)));
    write_text(fragments / "Broken-Model.json", "{ not json");
    write_json(fragments / "builtin.Prefixed-Model.json",
               fragment("builtin.Prefixed-Model", entry(shared_exe, backend)));
    write_json(fragments / "Wrong-Key.json",
               fragment("Other-Key", entry(shared_exe, backend)));
    write_json(fragments / "Null-Entry.json", fragment("Null-Entry", nullptr));
    json extra_field = entry(shared_exe, backend);
    extra_field["args"] = "--foo";
    write_json(fragments / "Extra-Field.json", fragment("Extra-Field", extra_field));
    json extra_top = fragment("Extra-Top", entry(shared_exe, backend));
    extra_top["port"] = 1;
    write_json(fragments / "Extra-Top.json", extra_top);
    write_json(fragments / "Dup-Model.json",
               fragment("Dup-Model", entry(shared_exe, backend)));
    write_json(fragments / "builtin.Dup-Model.json",
               fragment("builtin.Dup-Model", entry(shared_exe, backend)));
    write_json(fragments / "user.Registered.json",
               fragment("user.Registered", entry(shared_exe, backend)));
    write_json(fragments / "Overridden.json",
               fragment("Overridden", entry(shared_exe, backend)));
    write_json(fragments / "Unbound-Later.json",
               fragment("Unbound-Later", entry(shared_exe, backend)));
    write_json(fragments / "Rejected-Later.json",
               fragment("Rejected-Later", entry(shared_exe, backend)));
    write_json(fragments / "Fixed-Later.json", fragment("Fixed-Later", nullptr));
    write_json(fragments / ".Hidden.json", fragment(".Hidden", entry(shared_exe, backend)));
    write_text(fragments / "README.txt", "not a fragment");

    {
        const auto bindings = ExecutableBindings::resolve({}, utf8(fragments), {});
        const auto bound = bindings.bound("Bound-Model");
        check(bound.has_value(), "a valid fragment binds its model");
        check(bound && bound->executable == shared_exe, "the bound executable is kept verbatim");
        check(bound && bound->backend == backend, "the bound backend is kept");
        check(bound && bound->source == utf8(fragments / "Bound-Model.json"),
              "the binding records its fragment as the source");
        check(has_state(bindings, "Broken-Model", BindingState::Rejected),
              "an unparseable fragment rejects the model its file name names");
        check(has_state(bindings, "Prefixed-Model", BindingState::Rejected),
              "a builtin.-prefixed file name is rejected and attributed to the bare name");
        check(bindings.find("builtin.Prefixed-Model") == nullptr,
              "the prefixed name never becomes a key");
        check(has_state(bindings, "Wrong-Key", BindingState::Rejected),
              "an entry key that differs from the file stem is rejected");
        check(has_state(bindings, "Null-Entry", BindingState::Rejected),
              "a fragment cannot unbind with null");
        check(has_state(bindings, "Extra-Field", BindingState::Rejected),
              "unknown entry fields are rejected");
        check(has_state(bindings, "Extra-Top", BindingState::Rejected),
              "keys outside llamacpp.model_executables are rejected");
        check(has_state(bindings, "Dup-Model", BindingState::Rejected),
              "two fragments naming one model reject that model");
        check(bindings.bound("user.Registered").has_value(),
              "a user. cache key binds through a fragment of the same name");
        check(bindings.find(".Hidden") == nullptr, "dot files are ignored");
        check(bindings.find("README") == nullptr, "non-.json files are ignored");
        check(bindings.map_error().empty(), "per-model fragment errors are not map errors");

        json view = bindings.to_json();
        check(view["Bound-Model"]["executable"] == json(shared_exe) &&
                  view["Bound-Model"]["backend"] == json(backend) &&
                  view["Bound-Model"].contains("source"),
              "the view shows a bound entry with its source");
        check(view["Broken-Model"].contains("error") && view["Broken-Model"].contains("source"),
              "the view shows a rejected entry with error and source");
    }

    {
        json config = json::object();
        config["Overridden"] = entry(other_exe, backend);
        config["Unbound-Later"] = nullptr;
        config["Rejected-Later"] = entry("relative/llama-server", backend);
        config["Fixed-Later"] = entry(other_exe, backend);
        config["Broken-Model"] = entry(other_exe, backend);
        config["builtin.Config-Only"] = entry(other_exe, backend);
        config["Twice"] = entry(other_exe, backend);
        config["builtin.Twice"] = entry(other_exe, backend);

        const auto bindings = ExecutableBindings::resolve(
            {}, utf8(fragments), layer(config, "config.json"));
        const auto overridden = bindings.bound("Overridden");
        check(overridden && overridden->executable == other_exe &&
                  overridden->source == "config.json",
              "a config.json entry replaces the fragment entry whole");
        check(has_state(bindings, "Unbound-Later", BindingState::Unbound),
              "a config.json null unbinds a fragment binding");
        check(!bindings.bound("Unbound-Later").has_value(),
              "an unbound model has no binding");
        check(has_state(bindings, "Rejected-Later", BindingState::Rejected),
              "a rejected config.json entry never falls back to the fragment");
        check(bindings.bound("Fixed-Later").has_value(),
              "a valid config.json entry outranks a malformed fragment");
        check(bindings.bound("Broken-Model").has_value(),
              "a valid config.json entry outranks an unparseable fragment");
        check(bindings.bound("Config-Only").has_value() &&
                  bindings.find("builtin.Config-Only") == nullptr,
              "a builtin. config.json key is normalized to the bare cache key");
        check(has_state(bindings, "Twice", BindingState::Rejected),
              "two config.json keys for one model reject that model");
        check(bindings.bound("Bound-Model").has_value(),
              "fragment bindings without a config.json entry still apply");
        check(bindings.to_json()["Unbound-Later"].is_null(),
              "the view shows a config.json unbinding as null");
    }

    {
        const auto bindings = ExecutableBindings::resolve(
            {}, utf8(fragments), layer(nullptr, "config.json"));
        check(!bindings.map_error().empty(), "a map-level null is malformed, not unbind-all");
        check(bindings.map_error_source() == "config.json", "the map error names config.json");
        json view = bindings.to_json();
        check(view.is_object() && view["error"].is_string() && view["source"] == json("config.json"),
              "the view reports the map-level error");

        const auto not_object = ExecutableBindings::resolve(
            {}, "", layer(json::array(), "config.json"));
        check(!not_object.map_error().empty(), "a non-object map is malformed");
    }

    {
        json defaults = json::object();
        defaults["Default-Bound"] = entry(shared_exe, backend);
        json config = json::object();
        config["Default-Fixed"] = entry(other_exe, backend);
        defaults["Default-Fixed"] = entry(shared_exe, backend);
        const auto bindings = ExecutableBindings::resolve(
            {layer(defaults, "defaults")}, "", layer(config, "config.json"));
        check(has_state(bindings, "Default-Bound", BindingState::Rejected),
              "the key is reserved in the defaults layers");
        check(bindings.bound("Default-Fixed").has_value(),
              "a config.json entry outranks a reserved-key violation for its model");
        check(bindings.map_error().empty(),
              "per-model reserved-key violations are not map errors");
    }

    {
        json upper = json::object();
        upper["Upper-Model"] = entry(shared_exe, backend);
        const auto bindings = ExecutableBindings::resolve(
            {layer(json::array(), "lower-defaults.json"), layer(upper, "upper-defaults.json")},
            "", {});
        check(!bindings.map_error().empty(),
              "a non-object section in a lower defaults layer fails every llama.cpp load "
              "even when a higher layer has an object section");
        check(bindings.map_error_source() == "lower-defaults.json",
              "the map error names the defaults layer that holds the non-object section");
        check(has_state(bindings, "Upper-Model", BindingState::Rejected),
              "the higher layer's entries are still rejected");
    }

    {
        const fs::path env_defaults = root / "env-defaults.json";
        json doc = json::object();
        doc["llamacpp"]["model_executables"] = json::array();
        write_json(env_defaults, doc);
        set_env_var("LEMONADE_DEFAULTS_PATH", utf8(env_defaults).c_str());
        set_env_var("LEMONADE_LLAMACPP_BINDINGS_DIR", utf8(root / "absent.d").c_str());

        const auto layers = lemon::ConfigFile::get_defaults_layers();
        check(!layers.empty() && layers.back().source == utf8(env_defaults),
              "LEMONADE_DEFAULTS_PATH is the highest defaults layer, named by its path");

        const fs::path config_dir = root / "defaults-layer-config";
        fs::create_directories(config_dir);
        const auto bindings = ExecutableBindings::load(utf8(config_dir));
        check(bindings.map_error_source() == utf8(env_defaults) ||
                  bindings.map_error().find(utf8(env_defaults)) != std::string::npos,
              "loading reports a non-object defaults section with its file path");

        set_env_var("LEMONADE_LLAMACPP_BINDINGS_DIR", nullptr);
        set_env_var("LEMONADE_DEFAULTS_PATH", nullptr);
    }

    {
        const json binding = entry(shared_exe, backend);
        const fs::path env_defaults = root / "binding-defaults.json";
        write_json(env_defaults, fragment("Kept-Model", binding));
        set_env_var("LEMONADE_DEFAULTS_PATH", utf8(env_defaults).c_str());

        const fs::path config_dir = root / "binding-prune-config";
        fs::create_directories(config_dir);
        write_json(config_dir / "config.json", fragment("Kept-Model", binding));

        json overrides = json::object();
        overrides["pinned_models"] = json::array({"Kept-Model"});
        lemon::ConfigFile::save_overrides(utf8(config_dir), overrides);

        json saved = lemon::ConfigFile::load_raw(utf8(config_dir));
        check(saved["pinned_models"] == overrides["pinned_models"],
              "saving an unrelated override keeps that override");
        check(saved["llamacpp"]["model_executables"]["Kept-Model"] == binding,
              "a defaults file that repeats a config.json binding entry never prunes it");

        set_env_var("LEMONADE_DEFAULTS_PATH", nullptr);
    }

    {
        auto rejects = [&](const json& value, const char* label) {
            json config = json::object();
            config["Candidate"] = value;
            const auto bindings = ExecutableBindings::resolve(
                {}, "", layer(config, "config.json"));
            check(has_state(bindings, "Candidate", BindingState::Rejected), label);
        };
        rejects(entry("relative/llama-server", backend), "a relative executable is rejected");
        rejects(entry(utf8(runtime / "sub" / ".." / "llama-server"), backend),
                "a non-normal executable path is rejected");
        rejects(entry(utf8(runtime / ""), backend), "a directory path is rejected");
        rejects(entry("", backend), "an empty executable is rejected");
        rejects(json::object({{"executable", 7}, {"backend", backend}}), "a non-string executable is rejected");
        rejects(entry(shared_exe, "auto"), "backend auto is rejected");
        rejects(entry(shared_exe, ""), "an empty backend is rejected");
        rejects(entry(shared_exe, "system"), "backend system is rejected");
        rejects(entry(shared_exe, "rocm-stable"), "a ROCm channel name is rejected");
        rejects(json::object({{"executable", shared_exe}}), "a missing backend is rejected");
        rejects(json::object({{"backend", backend}}), "a missing executable is rejected");
        rejects(json::array(), "a non-object entry is rejected");
#ifdef __APPLE__
        rejects(entry(shared_exe, "vulkan"), "a backend without a support row on this OS is rejected");
#else
        rejects(entry(shared_exe, "metal"), "a backend without a support row on this OS is rejected");
#endif
    }

    {
        json config = json::object();
        config["Missing-Exe"] = entry(utf8(runtime / "absent-llama-server"), backend);
        const auto bindings = ExecutableBindings::resolve({}, "", layer(config, "config.json"));
        check(bindings.bound("Missing-Exe").has_value(),
              "a missing executable only warns at startup");
        bool warned = false;
        for (const auto& line : bindings.warnings()) {
            warned = warned || line.find("absent-llama-server") != std::string::npos;
        }
        check(warned, "the missing executable is named in a startup warning");
    }

    {
        const auto missing_dir = ExecutableBindings::resolve({}, utf8(root / "absent.d"), {});
        check(missing_dir.empty(), "a missing fragment directory binds nothing");
        const auto file_dir = ExecutableBindings::resolve(
            {}, utf8(runtime / "llama-server"), {});
        check(!file_dir.map_error().empty(),
              "a fragment path that is not a directory fails every llama.cpp load");
    }

    for (const std::string stem : {"builtin.", "user.", "extra.", "builtin.user."}) {
        const fs::path unnamed = root / ("unnamed-" + std::to_string(stem.size()) + ".d");
        fs::create_directories(unnamed);
        write_json(unnamed / (stem + ".json"), fragment(stem, entry(shared_exe, backend)));
        const auto bindings = ExecutableBindings::resolve({}, utf8(unnamed), {});
        const std::string desc =
            "a fragment file name that names no model fails every llama.cpp load: " + stem +
            ".json";
        check(!bindings.map_error().empty() && bindings.entries().empty(), desc.c_str());
    }

    for (const std::string key : {"", "builtin.", "user.", "extra."}) {
        json config = json::object();
        config[key] = entry(shared_exe, backend);
        const auto bindings = ExecutableBindings::resolve({}, "", layer(config, "config.json"));
        const std::string desc =
            "a config.json key that names no model fails every llama.cpp load: '" + key + "'";
        check(!bindings.map_error().empty() && bindings.entries().empty(), desc.c_str());
    }

    {
        set_env_var("LEMONADE_LLAMACPP_BINDINGS_DIR", utf8(fragments).c_str());
        check(lemon::backends::llamacpp::fragments_dir_from_environment() == utf8(fragments),
              "LEMONADE_LLAMACPP_BINDINGS_DIR replaces the fragment directory");
        set_env_var("LEMONADE_LLAMACPP_BINDINGS_DIR", nullptr);
#ifndef _WIN32
        check(lemon::backends::llamacpp::fragments_dir_from_environment() ==
                  "/usr/share/lemonade/llamacpp-bindings.d",
              "the default fragment directory is the distro path");
#endif
    }

    {
        json config = json::object();
        config["Global-Model"] = entry(shared_exe, backend);
        lemon::backends::llamacpp::set_executable_bindings(
            std::make_shared<ExecutableBindings>(
                ExecutableBindings::resolve({}, "", layer(config, "config.json"))));
        check(lemon::backends::llamacpp::executable_bindings()->bound("Global-Model").has_value(),
              "the process-wide table returns the installed bindings");
        lemon::backends::llamacpp::set_executable_bindings(nullptr);
        check(lemon::backends::llamacpp::executable_bindings()->empty(),
              "clearing the process-wide table leaves an empty table");
    }

    run_router_tests(runtime, backend);

    std::error_code ec;
    fs::remove_all(root, ec);
    return test_helpers::report_results("llama.cpp executable binding");
}
