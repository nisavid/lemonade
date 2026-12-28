// Admission through the Router: what a load may displace, and what it is charged.
// The backends are stubs and the memory figures are injected, so no GPU is needed.

#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/config_file.h"
#include "lemon/gguf_reader.h"
#include "lemon/model_manager.h"
#include "lemon/router.h"
#include "support/test_state_isolation.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lemon {

struct StubRecord {
    int loads = 0;
    int unloads = 0;
    int failures_left = 0;
};

class StubServer : public WrappedServer {
public:
    StubServer(std::shared_ptr<StubRecord> record, DeviceType device, const std::string& recipe)
        : WrappedServer("stub", "error", nullptr, nullptr),
          record_(std::move(record)), device_(device) {
        set_descriptor(backends::descriptor_for(recipe));
    }

    DeviceType effective_device(const RecipeOptions&) const override { return device_; }

    void load(const std::string&, const ModelInfo&, const RecipeOptions&, bool) override {
        ++record_->loads;
        if (record_->failures_left > 0) {
            --record_->failures_left;
            throw std::runtime_error("stub backend ran out of memory");
        }
    }

    void unload() override { ++record_->unloads; }
    bool is_backend_alive() const override { return true; }

    void become_ready(const std::string& name, const RecipeOptions& options, ModelType type) {
        set_model_metadata(name, "", type, device_, options);
        set_state(ModelState::READY);
    }

private:
    std::shared_ptr<StubRecord> record_;
    DeviceType device_;
};

struct RouterModelLifecycleTestHook {
    static void set_memory(Router& router, double capacity_gb) {
        router.total_gpu_capacity_sampler_ = [capacity_gb] { return capacity_gb; };
        router.available_memory_sampler_ =
            [capacity_gb](DeviceType, GpuMemoryVendor, const std::string&) { return capacity_gb; };
    }

    static void set_backend(Router& router, std::shared_ptr<StubRecord> record, DeviceType device) {
        router.backend_server_factory_ = [record, device](const ModelInfo& info) {
            return std::make_unique<StubServer>(record, device, info.recipe);
        };
    }

    static WrappedServer* add_resident(Router& router, const std::string& name,
                                       const std::string& recipe, DeviceType device,
                                       double occupancy_gb = 0.0,
                                       ModelType type = ModelType::LLM,
                                       json options = json::object()) {
        auto server = std::make_unique<StubServer>(
            std::make_shared<StubRecord>(), device, recipe);
        server->become_ready(name, RecipeOptions(recipe, std::move(options)), type);
        server->set_gpu_memory_occupancy_gb(occupancy_gb);
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        router.loaded_servers_.push_back(std::move(server));
        return router.loaded_servers_.back().get();
    }

    static double estimate(const Router& router, const ModelInfo& info, json options) {
        return router.estimate_gpu_memory_occupancy_gb(
            info, RecipeOptions(info.recipe, std::move(options)));
    }
};

}  // namespace lemon

namespace {

namespace fs = std::filesystem;
using Hook = lemon::RouterModelLifecycleTestHook;
using lemon::json;

int failures = 0;

void check(bool ok, const std::string& label) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n';
    if (!ok) ++failures;
}

bool same(double a, double b) { return std::abs(a - b) < 1e-6; }

// A Router needs seconds to stop its monitors, so the tests keep theirs and main()
// stops them all at once.
std::vector<std::unique_ptr<lemon::Router>> routers;

lemon::Router& new_router(lemon::RuntimeConfig& config) {
    routers.push_back(std::make_unique<lemon::Router>(&config, nullptr, nullptr));
    return *routers.back();
}

void stop_routers() {
    std::vector<std::thread> stopping;
    for (auto& router : routers) stopping.emplace_back([&router] { router.reset(); });
    for (auto& thread : stopping) thread.join();
}

// A GGUF header with the keys the estimate reads: 32 layers of 8 heads, 64 wide.
void write_gguf(const fs::path& path) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const auto put = [&out](auto value) {
        out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto text = [&](const std::string& value) {
        put(static_cast<std::uint64_t>(value.size()));
        out << value;
    };
    const auto int32 = [&](const std::string& key, std::int32_t value) {
        text(key);
        put(std::uint32_t{5});
        put(value);
    };
    out << "GGUF";
    put(std::uint32_t{3});
    put(std::uint64_t{0});  // tensors
    put(std::uint64_t{6});  // key-value pairs
    text("general.architecture");
    put(std::uint32_t{8});
    text("llama");
    int32("llama.block_count", 32);
    int32("llama.embedding_length", 4096);
    int32("llama.attention.head_count", 32);
    int32("llama.attention.head_count_kv", 8);
    int32("llama.attention.key_length", 64);
}

lemon::ModelInfo model(const std::string& name, const std::string& recipe,
                       lemon::DeviceType device, double size_gb = 1.0) {
    lemon::ModelInfo info;
    info.model_name = name;
    info.recipe = recipe;
    info.type = lemon::ModelType::LLM;
    info.device = device;
    info.size = size_gb;
    return info;
}

// The error a load ends with, or an empty string when it succeeds.
std::string load(lemon::Router& router, const lemon::ModelInfo& info,
                 json options = json{{"ctx_size", 4096}},
                 lemon::Router::ExistingModelPolicy policy =
                     lemon::Router::ExistingModelPolicy::ReuseExisting) {
    try {
        router.load_prepared_model(
            router.prepare_model_load(info.model_name, lemon::LoadPurpose::UserInference, policy),
            info, lemon::RecipeOptions(info.recipe, std::move(options)));
    } catch (const std::exception& e) {
        return e.what()[0] ? e.what() : "an error without text";
    }
    return "";
}

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

void test_estimate_counts_every_parallel_request(lemon::RuntimeConfig& config,
                                                 const fs::path& gguf) {
    lemon::Router& router = new_router(config);
    auto info = model("estimate.chat", "llamacpp", lemon::DEVICE_GPU, 4.0);
    info.resolved_paths["main"] = gguf.string();
    info.max_context_window = 131072;

    lemon::GgufMetadata metadata;
    check(lemon::read_gguf_metadata(metadata, gguf.string()) && metadata.block_count == 32,
          "the test's GGUF header is readable");
    const double cache_gb =
        8192.0 * lemon::compute_weighted_kv_cache_bytes_per_token(metadata) / kGiB;
    check(cache_gb > 0.0, "the test's GGUF header gives a cache cost per token");

    const double unset = Hook::estimate(router, info, {{"ctx_size", 8192}});
    const double zero =
        Hook::estimate(router, info, {{"ctx_size", 8192}, {"parallel_requests", 0}});
    const double one =
        Hook::estimate(router, info, {{"ctx_size", 8192}, {"parallel_requests", 1}});
    const double four =
        Hook::estimate(router, info, {{"ctx_size", 8192}, {"parallel_requests", 4}});
    check(same(unset, one) && same(zero, one),
          "an unset or zero parallel_requests is charged one cache");
    check(same(four - one, 3.0 * cache_gb),
          "four parallel requests are charged three more caches of an explicit ctx_size");

    check(same(Hook::estimate(router, info, {{"ctx_size", -1}, {"parallel_requests", 4}}),
               Hook::estimate(router, info, {{"ctx_size", -1}, {"parallel_requests", 1}})),
          "an automatic context is one total, whatever parallel_requests says");

    auto embedding = info;
    embedding.type = lemon::ModelType::EMBEDDING;
    auto reranking = info;
    reranking.type = lemon::ModelType::RERANKING;
    auto decision = info;
    decision.labels.push_back("systemone");
    for (const auto& [refused, label] :
         {std::pair{embedding, "embedding"}, {reranking, "reranking"}, {decision, "decision"}}) {
        check(same(Hook::estimate(router, refused, {{"ctx_size", 16384}, {"parallel_requests", 4}}),
                   Hook::estimate(router, refused, {{"ctx_size", 16384}, {"parallel_requests", 1}})),
              std::string("a model that takes one request at a time is charged once: ") + label);
    }
}

void test_budget_refuses_more_requests_than_fit(lemon::RuntimeConfig& config,
                                                const fs::path& gguf) {
    auto info = model("budget.chat", "llamacpp", lemon::DEVICE_GPU, 4.0);
    info.resolved_paths["main"] = gguf.string();
    const auto options = [](int requests) {
        return json{{"ctx_size", 8192}, {"parallel_requests", requests},
                    {"llamacpp_backend", "vulkan"}};
    };

    lemon::Router& router = new_router(config);
    const double one = Hook::estimate(router, info, options(1));
    const double four = Hook::estimate(router, info, options(4));
    Hook::set_memory(router, (one + four) / 2.0);
    auto record = std::make_shared<lemon::StubRecord>();
    Hook::set_backend(router, record, lemon::DEVICE_GPU);
    Hook::add_resident(router, "budget.idle", "llamacpp", lemon::DEVICE_GPU, 0.25);

    const std::string refusal = load(router, info, options(4));
    check(mentions(refusal, "cannot fit within effective capacity"),
          "a budget that fits one request refuses the load at four: " + refusal);
    check(router.is_model_loaded("budget.idle") && record->loads == 0,
          "the refused load leaves the idle resident loaded and starts no backend");
    check(load(router, info, options(1)).empty() && router.is_model_loaded("budget.chat"),
          "the same budget admits the load at one request");
}

void test_budget_displaces_only_idle_unpinned(lemon::RuntimeConfig& config) {
    const auto incoming = model("gpu.incoming", "llamacpp", lemon::DEVICE_GPU, 5.0);  // about 7 GB
    const json options = {{"ctx_size", 4096}, {"llamacpp_backend", "vulkan"}};

    for (const std::string protection : {"idle", "pinned", "busy"}) {
        lemon::Router& router = new_router(config);
        Hook::set_memory(router, 10.0);
        auto record = std::make_shared<lemon::StubRecord>();
        Hook::set_backend(router, record, lemon::DEVICE_GPU);
        auto* resident =
            Hook::add_resident(router, "gpu.resident", "llamacpp", lemon::DEVICE_GPU, 6.0);
        if (protection == "pinned") resident->set_pinned(true);
        if (protection == "busy") resident->acquire_for_inference();

        const std::string error = load(router, incoming, options);
        if (protection == "idle") {
            check(error.empty() && router.is_model_loaded("gpu.incoming") &&
                      !router.is_model_loaded("gpu.resident"),
                  "the budget evicts an idle resident to admit a model: " + error);
            continue;
        }
        check(mentions(error, "cannot fit within effective capacity") && record->loads == 0,
              "the budget refuses a model that only a " + protection +
                  " resident could make room for: " + error);
        check(router.is_model_loaded("gpu.resident"),
              "the " + protection + " GPU resident stays loaded");
        if (protection == "busy") resident->release_inference();
    }
}

// A streaming model is charged at least its stated working set, and never less than
// its size alone would cost.
void test_budget_charges_a_streaming_working_set(lemon::RuntimeConfig& config) {
    struct Case {
        const char* label;
        const char* recipe;
        double size_gb;
        double working_set_gb;
        double charge_gb;
    };
    for (const Case& c :
         {Case{"a working set above the size's charge", "ds4", 22.9, 32.0, 33.0},
          Case{"a working set below the size's charge", "ds4", 81.0, 16.0, 98.2},
          Case{"a working set and no known size", "ds4", 0.0, 32.0, 33.0},
          Case{"a recipe that does not stream", "llamacpp", 22.9, 32.0, 28.48}}) {
        const std::string label = c.label;
        auto info = model("stream.incoming", c.recipe, lemon::DEVICE_GPU, c.size_gb);
        info.min_resident_gb = c.working_set_gb;
        json options = {{"ctx_size", 4096}};
        if (info.recipe == "llamacpp") options["llamacpp_backend"] = "vulkan";

        lemon::Router& router = new_router(config);
        auto record = std::make_shared<lemon::StubRecord>();
        Hook::set_backend(router, record, lemon::DEVICE_GPU);
        check(same(Hook::estimate(router, info, options), c.charge_gb),
              "the charge is right for " + label);

        Hook::set_memory(router, c.charge_gb - 0.05);
        const std::string refusal = load(router, info, options);
        check(mentions(refusal, "cannot fit within effective capacity") && record->loads == 0,
              "a capacity just below the charge refuses " + label + ": " + refusal);
        Hook::set_memory(router, c.charge_gb + 0.05);
        const std::string error = load(router, info, options);
        check(error.empty() && router.is_model_loaded("stream.incoming"),
              "a capacity just above the charge admits " + label + ": " + error);
    }
}

// Halogen shares the machine with no other model, in either load order.
void test_host_exclusive_never_displaces_protected(lemon::RuntimeConfig& config) {
    struct Order {
        const char* resident_recipe;
        const char* incoming_recipe;
    };
    for (const Order& order : {Order{"llamacpp", "halogen"}, Order{"halogen", "llamacpp"}}) {
        for (const std::string protection : {"idle", "pinned", "busy"}) {
            const std::string label = std::string(order.incoming_recipe) + " over a " +
                                      protection + " " + order.resident_recipe + " resident";
            lemon::Router& router = new_router(config);
            auto record = std::make_shared<lemon::StubRecord>();
            Hook::set_backend(router, record, lemon::DEVICE_CPU);
            auto* resident = Hook::add_resident(router, "host.resident", order.resident_recipe,
                                                lemon::DEVICE_CPU);
            Hook::add_resident(router, "host.bystander", order.resident_recipe,
                               lemon::DEVICE_CPU, 0.0, lemon::ModelType::EMBEDDING);
            if (protection == "pinned") resident->set_pinned(true);
            if (protection == "busy") resident->acquire_for_inference();

            const std::string error =
                load(router, model("host.incoming", order.incoming_recipe, lemon::DEVICE_CPU));
            if (protection == "idle") {
                check(error.empty() && router.is_model_loaded("host.incoming") &&
                          !router.is_model_loaded("host.resident") &&
                          !router.is_model_loaded("host.bystander"),
                      "host-exclusive admission clears the machine: " + label + ": " + error);
                continue;
            }
            check(mentions(error, "model cannot be evicted for admission: host.resident"),
                  "host-exclusive admission refuses: " + label + ": " + error);
            check(router.is_model_loaded("host.resident") &&
                      router.is_model_loaded("host.bystander") && record->loads == 0,
                  "the refusal evicts nothing: " + label);
            if (protection == "busy") resident->release_inference();
        }
    }
}

void test_npu_exclusive_never_displaces_protected(lemon::RuntimeConfig& config) {
    for (const std::string protection : {"idle", "pinned", "busy"}) {
        lemon::Router& router = new_router(config);
        Hook::set_memory(router, 64.0);
        auto record = std::make_shared<lemon::StubRecord>();
        Hook::set_backend(router, record, lemon::DEVICE_NPU);
        auto* resident = Hook::add_resident(router, "npu.flm", "flm", lemon::DEVICE_NPU);
        if (protection == "pinned") resident->set_pinned(true);
        if (protection == "busy") resident->acquire_for_inference();

        const std::string error =
            load(router, model("npu.incoming", "ryzenai-llm", lemon::DEVICE_NPU));
        if (protection == "idle") {
            check(error.empty() && !router.is_model_loaded("npu.flm"),
                  "an exclusive NPU model takes the NPU from an idle FLM model: " + error);
            continue;
        }
        check(mentions(error, "model cannot be evicted for admission: npu.flm") &&
                  router.is_model_loaded("npu.flm") && record->loads == 0,
              "an exclusive NPU model never displaces a " + protection + " FLM model: " + error);
        if (protection == "busy") resident->release_inference();
    }
}

void test_option_change_never_reloads_a_busy_model(lemon::RuntimeConfig& config) {
    const auto info = model("options.model", "llamacpp", lemon::DEVICE_CPU);
    const auto reconcile = lemon::Router::ExistingModelPolicy::ReconcileOptions;
    const json changed = {{"ctx_size", 8192}, {"llamacpp_backend", "cpu"}};

    lemon::Router& router = new_router(config);
    auto record = std::make_shared<lemon::StubRecord>();
    Hook::set_backend(router, record, lemon::DEVICE_CPU);
    auto* resident =
        Hook::add_resident(router, "options.model", "llamacpp", lemon::DEVICE_CPU, 0.0,
                           lemon::ModelType::LLM,
                           {{"ctx_size", 4096}, {"llamacpp_backend", "cpu"}});
    resident->acquire_for_inference();
    const std::string error = load(router, info, changed, reconcile);
    check(mentions(error, "In-use model cannot be evicted for admission: options.model") &&
              router.is_model_loaded("options.model") && record->loads == 0,
          "changed options never reload a model that is in use: " + error);
    resident->release_inference();
    check(load(router, info, changed, reconcile).empty() && record->loads == 1,
          "changed options reload the model once it is idle");
}

void test_failed_load_recovery_never_clears_protected(lemon::RuntimeConfig& config) {
    for (const std::string protection : {"idle", "pinned", "busy"}) {
        lemon::Router& router = new_router(config);
        auto record = std::make_shared<lemon::StubRecord>();
        record->failures_left = 1;
        Hook::set_backend(router, record, lemon::DEVICE_CPU);
        auto* resident = Hook::add_resident(router, "retry.resident", "llamacpp",
                                            lemon::DEVICE_CPU, 0.0, lemon::ModelType::EMBEDDING);
        if (protection == "pinned") resident->set_pinned(true);
        if (protection == "busy") resident->acquire_for_inference();

        const std::string error = load(router, model("retry.incoming", "llamacpp", lemon::DEVICE_CPU),
                                       {{"ctx_size", 4096}, {"llamacpp_backend", "cpu"}});
        if (protection == "idle") {
            check(error.empty() && record->loads == 2 &&
                      !router.is_model_loaded("retry.resident"),
                  "a failed load clears idle models and tries again: " + error);
            continue;
        }
        check(mentions(error, "model cannot be evicted by automatic recovery: retry.resident") &&
                  router.is_model_loaded("retry.resident") && record->loads == 1,
              "a failed load never clears a " + protection + " model: " + error);
        if (protection == "busy") resident->release_inference();
    }
}

void test_count_limit_counts_pinned_and_never_picks_it(lemon::RuntimeConfig& config) {
    lemon::Router& router = new_router(config);
    auto record = std::make_shared<lemon::StubRecord>();
    Hook::set_backend(router, record, lemon::DEVICE_CPU);
    auto* resident =
        Hook::add_resident(router, "count.resident", "llamacpp", lemon::DEVICE_CPU);
    resident->set_pinned(true);
    const auto incoming = model("count.incoming", "llamacpp", lemon::DEVICE_CPU);
    const json options = {{"ctx_size", 4096}, {"llamacpp_backend", "cpu"}};
    const std::string error = load(router, incoming, options);
    check(!error.empty() && router.is_model_loaded("count.resident") && record->loads == 0,
          "max_loaded_models counts a pinned model and never evicts it: " + error);
    resident->set_pinned(false);
    check(load(router, incoming, options).empty() && !router.is_model_loaded("count.resident"),
          "once unpinned, the same model is the one evicted");
}

}  // namespace

int main() {
    json values = lemon::ConfigFile::get_defaults();
    values["max_loaded_models"] = 4;
    values["log_level"] = "error";
    values["offline"] = true;
    values["no_fetch_executables"] = true;
    lemon::RuntimeConfig config(values);
    lemon::RuntimeConfig::set_global(&config);
    values["max_loaded_models"] = 1;
    lemon::RuntimeConfig one_model_config(values);

    const fs::path scratch = lemon::test::make_scratch_dir("router-admission");
    const fs::path gguf = scratch / "model.gguf";
    write_gguf(gguf);

    test_estimate_counts_every_parallel_request(config, gguf);
    test_budget_refuses_more_requests_than_fit(config, gguf);
    test_budget_displaces_only_idle_unpinned(config);
    test_budget_charges_a_streaming_working_set(config);
    test_host_exclusive_never_displaces_protected(config);
    test_npu_exclusive_never_displaces_protected(config);
    test_option_change_never_reloads_a_busy_model(config);
    test_failed_load_recovery_never_clears_protected(config);
    lemon::RuntimeConfig::set_global(&one_model_config);
    test_count_limit_counts_pinned_and_never_picks_it(one_model_config);

    stop_routers();
    lemon::RuntimeConfig::set_global(nullptr);
    std::error_code ignored;
    fs::remove_all(scratch, ignored);
    std::cout << (failures == 0 ? "All router admission checks passed\n"
                                : "Router admission checks failed\n");
    return failures == 0 ? 0 : 1;
}
