// POST /v1/load when the load itself downloads and that download moves the model's
// files. With default_model_source=auto the load restarts a running model itself, once.
// The route must not hold a prepared load while it downloads for a running model, because
// another request's update waits for every one. It must hold one for every other download,
// so that a delete waits for it.

#include <lemon/backends/backend_descriptor_registry.h>
#include <lemon/backends/hf_cache_util.h>
#include <lemon/config_file.h>
#include <lemon/model_manager.h>
#include <lemon/models/artifact_layout.h>
#include <lemon/models/fetchable_repository.h>
#include <lemon/registry_files.h>
#include <lemon/router.h>
#include <lemon/runtime_config.h>
#include <lemon/server/model_loader.h>
#include <lemon/server/pin_service.h>
#include <lemon/server/route_registry.h>
#include <lemon/server/server_context.h>
#include <lemon/utils/path_utils.h>

#include "support/test_state_isolation.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace std::chrono_literals;

namespace lemon {

void register_lemonade_load_routes(RouteRegistry& registry, ServerContext& ctx);
void register_lemonade_models_routes(RouteRegistry& registry, ServerContext& ctx);

// What the stand-in backend was asked to do, in order.
struct BackendLog {
    std::mutex mutex;
    std::atomic<int> largest_ctx_that_fits{std::numeric_limits<int>::max()};
    std::vector<std::string> starts;
    std::vector<std::string> loaded_paths;
    int unloads = 0;
};

class RecordingServer : public WrappedServer {
public:
    RecordingServer(const std::string& recipe, std::shared_ptr<BackendLog> log)
        : WrappedServer("stub", "error", nullptr, nullptr), log_(std::move(log)) {
        set_descriptor(backends::descriptor_for(recipe));
    }

    DeviceType effective_device(const RecipeOptions&) const override { return DEVICE_CPU; }

    void load(const std::string& name, const ModelInfo& info, const RecipeOptions& options,
              bool) override {
        std::lock_guard<std::mutex> lock(log_->mutex);
        const int ctx_size = options.get_option("ctx_size").get<int>();
        log_->starts.push_back(name + " " + std::to_string(ctx_size));
        if (ctx_size > log_->largest_ctx_that_fits) throw std::runtime_error("out of memory");
        log_->loaded_paths.push_back(info.resolved_path());
    }

    void unload() override {
        std::lock_guard<std::mutex> lock(log_->mutex);
        ++log_->unloads;
    }

    bool is_backend_alive() const override { return !crashed; }

    std::atomic<bool> crashed{false};

private:
    std::shared_ptr<BackendLog> log_;
};

struct RouterModelLifecycleTestHook {
    static void set_backend(Router& router, std::shared_ptr<BackendLog> log) {
        router.backend_server_factory_ = [log = std::move(log)](const ModelInfo& info) {
            return std::make_unique<RecordingServer>(info.recipe, log);
        };
    }

    static void crash(Router& router, const std::string& model_name) {
        static_cast<RecordingServer*>(resident(router, model_name))->crashed = true;
    }

    static WrappedServer* resident(Router& router, const std::string& model_name) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        return router.find_server_by_model_name(model_name);
    }

    // True once a delete has claimed the model and waits for its prepared loads.
    static bool mutation_waiting(Router& router, const std::string& model_name) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        const auto pending = router.pending_reload_states_.find(model_name);
        return pending != router.pending_reload_states_.end() &&
               pending->second.phase == Router::PendingReloadPhase::Cancelled;
    }
};

struct models::ModelIngestTestHook {
    // Each download of a repository, running or waiting, holds one more reference to its lock.
    static long downloads_in_progress(ModelManager& models, const std::string& repo_id) {
        ModelIngest& ingest = *models.ingest_;
        std::lock_guard<std::mutex> guard(ingest.download_locks_mutex_);
        const auto lock = ingest.download_locks_.find("huggingface:" + repo_id);
        return lock == ingest.download_locks_.end() ? 0 : lock->second.use_count() - 1;
    }
};

} // namespace lemon

namespace {

using namespace lemon;
using namespace lemon::models;

// Far above what a call here needs, and below the CTest limit, so that a call that
// waits on itself fails with its name.
constexpr auto kDeadline = 20s;

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) ++failures;
}

// A blocked call cannot be cancelled, and it holds locks that every destructor
// here needs, so the process ends.
[[noreturn]] void give_up(const std::string& what) {
    check(false, what + " (still blocked)");
    std::_Exit(1);
}

template <typename Call>
auto start(Call call) {
    std::packaged_task<decltype(call())()> task(std::move(call));
    auto result = task.get_future();
    std::thread(std::move(task)).detach();
    return result;
}

template <typename T>
T finish(std::future<T>& result, const std::string& what) {
    if (result.wait_for(kDeadline) != std::future_status::ready) give_up(what);
    check(true, what);
    return result.get();
}

template <typename Condition>
void wait_until(Condition condition, const std::string& what) {
    const auto until = std::chrono::steady_clock::now() + kDeadline;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > until) give_up(what);
        std::this_thread::yield();
    }
}

// A registry download that a test can hold open.
struct Gate {
    std::promise<void> entered;
    std::promise<void> opened;
    std::shared_future<void> open = opened.get_future().share();
    std::atomic<bool> taken{false};
    std::atomic<bool> armed{true};
    std::shared_ptr<Gate> for_the_next_download;
    std::atomic<int> revision{1};

    void pass() {
        if (!armed) return;
        if (!taken.exchange(true)) {
            entered.set_value();
        } else if (for_the_next_download) {
            for_the_next_download->pass();
            return;
        }
        open.wait();
    }
};

const std::vector<std::string> kStagedFiles = {"model.gguf", "other.gguf"};

// One repository per id, each holding kStagedFiles, served from a staged tree.
class StagedRepository : public FetchableRepository {
public:
    StagedRepository(const ArtifactRef& ref, std::string stage, std::shared_ptr<Gate> gate)
        : FetchableRepository(ref, SourcePlacement{}), stage_(std::move(stage)),
          gate_(std::move(gate)) {}

    ArtifactKind kind() const override { return ArtifactKind::Registry; }
    std::string resolve() const override { return present().path; }
    Presence present() const override {
        const fs::path snapshot = backends::hf_cache::active_snapshot_path(
            utils::path_from_utf8(utils::get_hf_cache_dir()) / cache_dir_name(ref_.repo_id));
        if (snapshot.empty() || !fs::exists(snapshot / ref_.variant)) return {};
        return Presence{true, utils::path_to_utf8(snapshot / ref_.variant), ""};
    }
    Acquisition acquisition() const override { return {}; }
    Deletion deletion() const override { return Deletion{Deletion::Kind::CacheDir, ""}; }
    RegistryId id() const override { return ref_.registry.value_or(RegistryId("huggingface")); }
    Revision default_revision() const override { return {"main", false}; }

    RepoListing list(const std::string& repo_id, const std::string&) const override {
        if (gate_) gate_->pass();
        RepoListing listing;
        listing.repo_id = repo_id;
        listing.revision = {"snap-" + std::to_string(gate_ ? gate_->revision.load() : 1), false};
        listing.download_revision = "main";
        for (const auto& name : kStagedFiles) {
            RegistryFile file;
            file.path = name;
            file.size = 0;
            listing.files.push_back(file);
        }
        return listing;
    }

    std::string file_url(const RepoRef& ref) const override {
        return "file://" + stage_ + "/" + ref.path;
    }

    bool can_go_stale() const override { return true; }
    Revision active_revision(const LocalRef&) const override { return {}; }
    void set_active_revision(const LocalRef&, const Revision&) override {}
    Staleness compare(const LocalRef&, const RepoListing&) const override { return {}; }
    void commit(const LocalRef&, const Revision&) override {}
    std::string cache_dir_name(const std::string& repo_id) const override {
        return registry_repo_cache_dir_name(repo_id, id());
    }

private:
    std::string stage_;
    std::shared_ptr<Gate> gate_;
};

json server_config() {
    json values = ConfigFile::get_defaults();
    values["max_loaded_models"] = 4;
    values["log_level"] = "error";
    values["no_fetch_executables"] = true;
    values["disable_model_filtering"] = true;
    // Not a path, so a load that names this backend is refused before admission.
    values["llamacpp"]["vulkan_bin"] = 7;
    return values;
}

ModelManagerConfig manager_config(const fs::path& stage, std::shared_ptr<Gate> gate,
                                  std::function<bool()> automatic) {
    ModelManagerConfig config;
    config.default_model_source = [] { return std::string("huggingface"); };
    config.automatic_model_source = std::move(automatic);
    config.repository_for = [stage = stage.generic_string(),
                             gate = std::move(gate)](const ArtifactRef& ref) {
        return std::make_unique<StagedRepository>(ref, stage, gate);
    };
    return config;
}

fs::path make_stage() {
    const fs::path stage = test::make_scratch_dir("load_route_stage");
    for (const auto& name : kStagedFiles) {
        std::ofstream(stage / name, std::ios::binary) << "GGUF" << std::string(2048, 'x');
    }
    return stage;
}

// The parts of a server that /v1/load and /v1/delete reach, wired as Server wires them.
struct LoadServer {
    explicit LoadServer(std::shared_ptr<Gate> gate = nullptr,
                        std::function<bool()> automatic = [] { return true; })
        : log(std::make_shared<BackendLog>()),
          models(manager_config(make_stage(), std::move(gate), std::move(automatic))),
          router(&config.value, &models, nullptr),
          pins(&router, &models, &config.value, ""),
          loader(&router, &models, &pins) {
        RouterModelLifecycleTestHook::set_backend(router, log);
        // Server's own subscriber.
        models.on_model_updated([this](const std::string& model_name) {
            ++update_reports;
            if (router.is_model_loaded(model_name)) {
                if (pins.reload_updated_model(model_name)) return;
                router.unload_model(model_name);
            }
        });
        ctx.router = &router;
        ctx.model_manager = &models;
        ctx.config = &config.value;
        ctx.pins = &pins;
        ctx.model_loader = &loader;
        ctx.registry = &registry;
        register_lemonade_load_routes(registry, ctx);
        register_lemonade_models_routes(registry, ctx);
    }

    json post(const std::string& path, const json& body) {
        httplib::Request req;
        req.method = "POST";
        req.path = path;
        req.body = body.dump();
        req.set_header("Content-Type", "application/json");
        httplib::Response res;
        if (!registry.dispatch(req, res)) return {{"error", "no route"}};
        return json::parse(res.body, nullptr, false);
    }

    json load(const std::string& model_name, json options = json::object()) {
        json body = {{"model_name", model_name}, {"llamacpp_backend", "cpu"}, {"ctx_size", 4096}};
        body.update(options);
        return post("/v1/load", body);
    }

    bool is_pinned(const std::string& model_name) {
        const auto residents = router.snapshot_loaded_models();
        const auto resident = residents.find(model_name);
        return resident != residents.end() && resident->second;
    }

    std::vector<std::string> loaded_paths() {
        std::lock_guard<std::mutex> lock(log->mutex);
        return log->loaded_paths;
    }

    std::vector<std::string> starts() {
        std::lock_guard<std::mutex> lock(log->mutex);
        return log->starts;
    }

    int unloads() {
        std::lock_guard<std::mutex> lock(log->mutex);
        return log->unloads;
    }

    struct GlobalConfig {
        GlobalConfig() : value(server_config()) { RuntimeConfig::set_global(&value); }
        ~GlobalConfig() { RuntimeConfig::set_global(nullptr); }
        RuntimeConfig value;
    };

    GlobalConfig config;
    std::shared_ptr<BackendLog> log;
    ModelManager models;
    Router router;
    PinService pins;
    ModelLoader loader;
    RouteRegistry registry;
    ServerContext ctx;
    std::atomic<int> update_reports{0};
};

bool succeeded(const json& response) {
    return response.is_object() && response.value("status", "") == "success";
}

bool is_under(const std::string& path, const fs::path& dir) {
    const fs::path relative = utils::path_from_utf8(path).lexically_relative(dir);
    return !relative.empty() && *relative.begin() != "..";
}

json definition(const std::string& repo_id, const std::string& file = "model.gguf") {
    return {{"type", "llm"},
            {"recipe", "llamacpp"},
            {"checkpoints", {{"main", repo_id + ":" + file}}}};
}

// Sets the models directory the way a change of `models_dir` does.
fs::path use_new_models_dir(ModelManager& models) {
    const fs::path dir = test::make_scratch_dir("load_route_models");
    utils::set_models_dir(utils::path_to_utf8(dir));
    models.invalidate_models_cache();
    return dir;
}

void reload_of_a_running_model_moves_it(bool pinned) {
    const std::string who = pinned ? "a pinned model: " : "an unpinned model: ";
    const std::string name = "user.Moved";
    LoadServer server;
    const fs::path old_dir = use_new_models_dir(server.models);
    server.models.register_model(name, definition("vendor/moved"), false, false, true);

    auto first = start([&] { return server.load(name, {{"pinned", pinned}}); });
    check(succeeded(finish(first, who + "the first load returns")), who + "the first load succeeds");
    check(server.loaded_paths().size() == 1 && is_under(server.loaded_paths().front(), old_dir),
          who + "it runs from the first models directory");
    check(server.is_pinned(name) == pinned, who + "it has the pin state the load asked for");

    const fs::path new_dir = use_new_models_dir(server.models);
    check(server.router.is_model_loaded(name) && !server.models.is_model_downloaded(name),
          who + "it still runs, and its files are not in the new directory");

    auto second = start([&] { return server.load(name); });
    check(succeeded(finish(second, who + "the load that downloads it again returns")),
          who + "that load succeeds");
    const auto paths = server.loaded_paths();
    check(server.unloads() == 1 && paths.size() == 2,
          who + "the old process is unloaded once and one new process starts");
    check(is_under(paths.back(), new_dir), who + "the new process runs from the new directory");
    check(server.router.is_model_loaded(name) && server.is_pinned(name) == pinned,
          who + "its pin is unchanged");

    auto again = start([&] { server.loader.ensure_loaded(name); return true; });
    finish(again, who + "an automatic load of it returns");
    check(server.loaded_paths().size() == 2, who + "the automatic load reuses the new process");
    auto unload_all = start([&] { server.router.unload_model(); return true; });
    finish(unload_all, who + "unloading every model returns");
    check(!server.router.is_model_loaded(), who + "nothing is left running");
}

void delete_waits_for_a_download(bool running) {
    const std::string who = running ? "a running model: " : "a model that is not running: ";
    const std::string name = "user.Deleted";
    auto gate = std::make_shared<Gate>();
    auto entered = gate->entered.get_future();
    // With auto, the route does not hold a running model.
    LoadServer server(gate, [running] { return !running; });
    use_new_models_dir(server.models);
    server.models.register_model(name, definition("vendor/deleted"), false, false, true);
    if (running) {
        gate->armed = false;
        auto first = start([&] { return server.load(name); });
        check(succeeded(finish(first, who + "the first load returns")),
              who + "the first load succeeds");
        gate->armed = true;
        use_new_models_dir(server.models);
    }

    auto load = start([&] { return server.load(name); });
    if (entered.wait_for(kDeadline) != std::future_status::ready) {
        give_up(who + "the load starts its download");
    }
    auto removal = start([&] { return server.post("/v1/delete", {{"model_name", name}}); });

    // The delete either claims the model and waits, or finishes under the download.
    const auto claimed = [&] {
        return RouterModelLifecycleTestHook::mutation_waiting(server.router, name);
    };
    const auto until = std::chrono::steady_clock::now() + kDeadline;
    while (!claimed() && removal.wait_for(5ms) != std::future_status::ready &&
           std::chrono::steady_clock::now() < until) {
    }
    check(removal.wait_for(500ms) == std::future_status::timeout && claimed(),
          who + "a delete waits while it downloads");
    check(server.models.model_exists(name), who + "the waiting delete has removed nothing");

    gate->opened.set_value();
    check(!succeeded(finish(load, who + "the load returns once its download ends")),
          who + "the load reports that the delete cancelled it");
    check(succeeded(finish(removal, who + "the delete then returns")), who + "the delete succeeds");
    check(!server.models.model_exists(name) && !server.router.is_model_loaded(name),
          who + "it is gone and not running");
    check(server.loaded_paths().size() == (running ? 1u : 0u),
          who + "the cancelled load started no process");
}

// One server for most cases, because stopping a server takes about six seconds.
struct SharedServer {
    SharedServer() {
        downloads->taken = true;
        downloads->opened.set_value();
        server.models.register_model(name, definition("vendor/updated"), false, false, true);
        server.models.register_model(idle, definition("vendor/idle"), false, false, true);
    }

    void clear() {
        downloads->for_the_next_download = nullptr;
        downloads->revision = 1;
        automatic = true;
        server.router.unload_model();
        server.log->largest_ctx_that_fits = std::numeric_limits<int>::max();
        use_new_models_dir(server.models);
    }

    const std::string name = "user.Updated";
    const std::string idle = "user.Idle";
    std::shared_ptr<Gate> downloads = std::make_shared<Gate>();
    std::atomic<bool> automatic{true};
    LoadServer server{downloads, [this] { return automatic.load(); }};
};

struct Overlap {
    std::string what;
    std::string first;
    std::string second;
    bool first_pulls;
    bool second_pulls;
    bool automatic;
};

// The second request waits for the first one's download of the same repository. Its own
// download then finds what the first one fetched in place, and must still account for a
// change of its model that nobody reported.
void overlapping_requests_answer_each_update_once(SharedServer& shared, bool pinned,
                                                  const Overlap& overlap) {
    const std::string who = (pinned ? "pinned, " : "unpinned, ") + overlap.what + ": ";
    const std::set<std::string> names = {overlap.first, overlap.second};
    LoadServer& server = shared.server;
    auto first_gate = std::make_shared<Gate>();
    auto second_gate = std::make_shared<Gate>();
    first_gate->for_the_next_download = second_gate;
    auto first_entered = first_gate->entered.get_future();
    auto second_entered = second_gate->entered.get_future();

    shared.clear();
    for (const auto& name : names) {
        auto load = start([&] { return server.load(name, {{"pinned", pinned}}); });
        check(succeeded(finish(load, who + "a load of " + name + " returns")),
              who + "it succeeds");
    }
    const fs::path new_dir = use_new_models_dir(server.models);
    const int unloads = server.unloads();
    const std::size_t starts = server.loaded_paths().size();
    server.update_reports = 0;
    shared.automatic = overlap.automatic;
    shared.downloads->for_the_next_download = first_gate;

    const auto send = [&](const std::string& name, bool pulls) {
        if (!pulls) return succeeded(server.load(name));
        server.models.download_model(name, json::object(), false, nullptr, utils::CancelToken(),
                                     true);
        return true;
    };
    auto first = start([&] { return send(overlap.first, overlap.first_pulls); });
    if (first_entered.wait_for(kDeadline) != std::future_status::ready) {
        give_up(who + "the first request starts its download");
    }
    auto second = start([&] { return send(overlap.second, overlap.second_pulls); });
    wait_until([&] {
        return ModelIngestTestHook::downloads_in_progress(server.models, "vendor/overlap") == 2;
    }, who + "the second request waits for that download");
    first_gate->opened.set_value();
    check(finish(first, who + "the first request returns"), who + "the first request succeeds");
    if (second_entered.wait_for(kDeadline) != std::future_status::ready) {
        give_up(who + "the second request starts its own download");
    }
    second_gate->opened.set_value();
    check(finish(second, who + "the second request returns"), who + "the second request succeeds");

    // A pull stops an unpinned model, and the next request for it starts it.
    const bool runs = pinned || !overlap.second_pulls;
    // With auto, a load restarts its model itself.
    const std::size_t reports = overlap.automatic ? 0 : names.size();
    check(server.update_reports == static_cast<int>(reports),
          who + "each update that no load took over is reported once");
    check(server.unloads() - unloads == static_cast<int>(names.size()),
          who + "each old process is stopped once");
    check(server.loaded_paths().size() - starts == (runs ? names.size() : 0),
          who + (runs ? "each model starts once more" : "no model starts"));
    for (const auto& name : names) {
        check(server.models.is_model_downloaded(name) &&
                  is_under(server.models.get_model_info(name).resolved_path(), new_dir),
              who + name + " is listed with its new files");
        check(server.router.is_model_loaded(name) == runs &&
                  server.is_pinned(name) == pinned,
              who + name + (runs ? " runs, and its pin is unchanged" : " does not run"));
    }
}

void overlapping_requests(SharedServer& shared) {
    const std::string model = "user.Overlap";
    const std::string other_file = "user.Overlap-other-file";
    const std::string same_file = "user.Overlap-same-file";
    ModelManager& models = shared.server.models;
    models.register_model(model, definition("vendor/overlap"), false, false, true);
    models.register_model(same_file, definition("vendor/overlap"), false, false, true);
    models.register_model(other_file, definition("vendor/overlap", "other.gguf"), false, false,
                          true);
    const std::vector<Overlap> overlaps = {
        {"two loads of one model", model, model, false, false, true},
        {"loads of two models with two files", model, other_file, false, false, true},
        {"loads of two models with one file", model, same_file, false, false, true},
        {"pulls of two models with one file", model, same_file, true, true, false},
        // With a fixed source, a load's download reports nothing.
        {"a pull during a load of its model", model, model, false, true, false},
    };
    for (const bool pinned : {false, true}) {
        for (const auto& overlap : overlaps) {
            overlapping_requests_answer_each_update_once(shared, pinned, overlap);
        }
    }
}

// A model that runs with 8192 tokens of context, which no longer fit, and whose files are gone
// from a new models directory. An idle, unpinned model runs beside it.
struct MovedModel {
    MovedModel(SharedServer& shared, bool pinned, const std::string& what)
        : who(std::string(pinned ? "pinned, " : "unpinned, ") + what + ": "),
          name(shared.name), idle(shared.idle), server(shared.server),
          entered(gate->entered.get_future()) {
        shared.clear();
        for (const auto& [model, options] : std::vector<std::pair<std::string, json>>{
                 {name, {{"ctx_size", 8192}, {"pinned", pinned}}}, {idle, json::object()}}) {
            auto load = start([&] { return server.load(model, options); });
            check(succeeded(finish(load, who + "a load of " + model + " returns")),
                  who + "it succeeds");
        }
        new_dir = use_new_models_dir(server.models);
        server.log->largest_ctx_that_fits = 4096;
        server.log->starts.clear();
        server.log->unloads = 0;
        server.update_reports = 0;
        shared.downloads->for_the_next_download = gate;
    }

    void wait_for_the_download() {
        if (entered.wait_for(kDeadline) != std::future_status::ready) {
            give_up(who + "a download starts");
        }
    }

    void expect_running(std::vector<std::string> contexts, bool pinned) {
        for (auto& context : contexts) context = name + " " + context;
        check(server.starts() == contexts, who + "only the expected processes start");
        check(server.router.is_model_loaded(name) && server.is_pinned(name) == pinned,
              who + "the model runs, " + (pinned ? "pinned" : "unpinned"));
        check(is_under(server.loaded_paths().back(), new_dir), who + "it runs from its new files");
        check(server.router.is_model_loaded(idle), who + "the idle model still runs");
    }

    const std::string who;
    const std::string name;
    const std::string idle;
    LoadServer& server;
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    std::future<void> entered;
    fs::path new_dir;
};

void a_load_restarts_the_model_once_with_its_own_options(SharedServer& shared, bool pinned,
                                                         const json& requested_pin) {
    MovedModel moved(shared, pinned, "a load with \"pinned\": " + requested_pin.dump());
    moved.gate->opened.set_value();
    auto load = start([&] { return moved.server.load(moved.name, {{"pinned", requested_pin}}); });
    check(succeeded(finish(load, moved.who + "it returns")), moved.who + "it succeeds");
    moved.expect_running({"4096"}, requested_pin.is_boolean() ? requested_pin.get<bool>() : pinned);
    check(moved.server.unloads() == 1, moved.who + "the old process is stopped once");
}

void a_refused_load_leaves_the_update_to_the_server(SharedServer& shared, bool pinned) {
    MovedModel moved(shared, pinned, "a load that is refused after its download");
    moved.server.log->largest_ctx_that_fits = 8192;
    moved.gate->opened.set_value();
    auto load = start([&] {
        return moved.server.load(moved.name, {{"llamacpp_backend", "vulkan"}});
    });
    check(!succeeded(finish(load, moved.who + "it returns")), moved.who + "it fails");
    check(moved.server.update_reports == 1, moved.who + "the update is reported once");
    if (pinned) {
        moved.expect_running({"8192"}, true);
    } else {
        check(!moved.server.router.is_model_loaded(moved.name) && moved.server.starts().empty(),
              moved.who + "the model is stopped, as after any other update");
        check(moved.server.router.is_model_loaded(moved.idle),
              moved.who + "the idle model still runs");
    }
}

void a_change_during_the_download_is_kept(SharedServer& shared, bool pinned,
                                          const std::string& what,
                                          const std::function<void(MovedModel&)>& change) {
    MovedModel moved(shared, pinned, what + " during the download");
    auto load = start([&] { return moved.server.load(moved.name); });
    moved.wait_for_the_download();
    auto changed = start([&] { change(moved); return true; });
    finish(changed, moved.who + "it does not wait for the download");
    moved.gate->opened.set_value();
    check(succeeded(finish(load, moved.who + "the load returns")), moved.who + "the load succeeds");
    moved.expect_running({"4096"}, false);
}

// The second load is past its own look for the files when the first one's download ends.
void a_load_prepared_before_the_download_ends_succeeds(SharedServer& shared, bool pinned) {
    MovedModel moved(shared, pinned, "a second load, prepared before the download ends");
    Router& router = moved.server.router;
    auto first = start([&] { return moved.server.load(moved.name); });
    moved.wait_for_the_download();
    auto preparation = router.prepare_model_load(moved.name, LoadPurpose::UserInference,
                                                 Router::ExistingModelPolicy::ReconcileOptions);
    moved.gate->opened.set_value();
    check(first.wait_for(500ms) == std::future_status::timeout,
          moved.who + "the first load waits for it");
    check(!RouterModelLifecycleTestHook::mutation_waiting(router, moved.name),
          moved.who + "the first load does not cancel it");
    std::string error;
    try {
        router.load_prepared_model(
            std::move(preparation), moved.server.models.get_model_info(moved.name),
            RecipeOptions("llamacpp", {{"llamacpp_backend", "cpu"}, {"ctx_size", 4096}}));
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty(), moved.who + "it succeeds " + error);
    check(succeeded(finish(first, moved.who + "the first load returns")),
          moved.who + "the first load succeeds");
    moved.expect_running({"4096"}, pinned);
}

// The server still answers another request's update, and the load does not repeat it.
void a_pull_beside_a_load_reports_its_own_update(SharedServer& shared, bool pinned) {
    MovedModel moved(shared, pinned, "a pull that a load waits for");
    moved.server.log->largest_ctx_that_fits = 8192;
    moved.gate->for_the_next_download = std::make_shared<Gate>();
    auto pull = start([&] {
        moved.server.models.download_model(moved.name, json::object(), false, nullptr,
                                           utils::CancelToken(), true);
        return true;
    });
    moved.wait_for_the_download();
    auto load = start([&] { return moved.server.load(moved.name); });
    wait_until([&] {
        return ModelIngestTestHook::downloads_in_progress(moved.server.models,
                                                          "vendor/updated") == 2;
    }, moved.who + "the load waits for the pull's download");
    moved.gate->opened.set_value();
    finish(pull, moved.who + "the pull returns");
    moved.gate->for_the_next_download->opened.set_value();
    check(succeeded(finish(load, moved.who + "the load returns")), moved.who + "the load succeeds");
    check(moved.server.update_reports == 1, moved.who + "the update is reported once");
    moved.expect_running(pinned ? std::vector<std::string>{"8192", "4096"}
                                : std::vector<std::string>{"4096"}, pinned);
}

void a_restart_waits_for_a_request_in_progress(SharedServer& shared, bool pinned) {
    MovedModel moved(shared, pinned, "a load while the model answers a request");
    WrappedServer* busy = RouterModelLifecycleTestHook::resident(moved.server.router, moved.name);
    check(busy->acquire_for_inference(), moved.who + "the request starts");
    moved.gate->opened.set_value();
    auto load = start([&] { return moved.server.load(moved.name); });
    check(load.wait_for(500ms) == std::future_status::timeout,
          moved.who + "the load waits for the request");
    check(moved.server.unloads() == 0, moved.who + "the request keeps its process");
    busy->release_inference();
    check(succeeded(finish(load, moved.who + "the load then returns")),
          moved.who + "the load succeeds");
    moved.expect_running({"4096"}, pinned);
}

// One file of the model is gone, and its repository has a newer revision. The process crashes
// during the download, and the next request restarts it on the old revision, which is still
// the listed one.
void a_process_restarted_during_the_download_is_replaced(SharedServer& shared, bool pinned) {
    const std::string who = std::string(pinned ? "pinned, " : "unpinned, ") +
                            "a crash and restart during the download: ";
    const std::string name = "user.Two-files";
    LoadServer& server = shared.server;
    shared.clear();
    const fs::path dir = use_new_models_dir(server.models);
    json two_files = definition("vendor/two-files");
    two_files["checkpoints"]["mmproj"] = "vendor/two-files:other.gguf";
    server.models.register_model(name, two_files, false, false, true);
    auto first = start([&] { return server.load(name, {{"pinned", pinned}}); });
    check(succeeded(finish(first, who + "the first load returns")), who + "it succeeds");

    std::vector<fs::path> gone;
    for (const auto& file : fs::recursive_directory_iterator(dir)) {
        if (file.path().filename() == "other.gguf") gone.push_back(file.path());
    }
    for (const auto& file : gone) fs::remove(file);
    server.models.invalidate_models_cache();
    auto gate = std::make_shared<Gate>();
    auto entered = gate->entered.get_future();
    shared.downloads->revision = 2;
    shared.downloads->for_the_next_download = gate;
    const int unloads = server.unloads();
    const std::size_t starts = server.loaded_paths().size();
    server.update_reports = 0;

    auto load = start([&] { return server.load(name); });
    if (entered.wait_for(kDeadline) != std::future_status::ready) {
        give_up(who + "a download starts");
    }
    RouterModelLifecycleTestHook::crash(server.router, name);
    auto chat = start([&] {
        return server.router.chat_completion({{"model", name}, {"messages", json::array()}});
    });
    finish(chat, who + "a chat request during the download returns");
    const auto restarted = server.loaded_paths();
    check(restarted.size() - starts == 1 &&
              restarted.back().find("snap-1") != std::string::npos,
          who + "it restarts the process on the old revision");
    gate->opened.set_value();
    check(succeeded(finish(load, who + "the load returns")), who + "the load succeeds");
    const auto paths = server.loaded_paths();
    check(paths.size() - starts == 2 && paths.back().find("snap-2") != std::string::npos &&
              paths.back() == server.models.get_model_info(name).resolved_path(),
          who + "the load starts it once, on the new revision");
    check(server.unloads() - unloads == 2, who + "both old processes are stopped");
    check(server.update_reports == 0, who + "no update is left for the server to answer");
    check(server.is_pinned(name) == pinned, who + "its pin is unchanged");
}

// The setting can become auto at any moment of a load. A model that the route still holds
// must then not be reported as updated, because the answer would wait for the route.
void a_source_change_during_a_load_never_blocks_it() {
    const std::string name = "user.Switched";
    std::atomic<int> reads{0};
    std::atomic<int> fixed_reads{std::numeric_limits<int>::max()};
    LoadServer server(nullptr, [&] { return reads++ >= fixed_reads; });
    use_new_models_dir(server.models);
    server.models.register_model(name, definition("vendor/switched"), false, false, true);
    auto first = start([&] { return server.load(name); });
    check(succeeded(finish(first, "a first load before any source change returns")),
          "the first load before any source change succeeds");

    // One load for each read that the change can come before, and one with no change.
    int unchanged = 0;
    do {
        use_new_models_dir(server.models);
        fixed_reads = unchanged;
        reads = 0;
        const std::string when = "a load whose source becomes auto after " +
                                 std::to_string(unchanged) + " reads";
        auto load = start([&] { return server.load(name); });
        check(succeeded(finish(load, when + " returns")), when + " succeeds");
    } while (reads > unchanged++);
    check(unchanged > 1, "those loads read the source");
}

} // namespace

int main() {
    reload_of_a_running_model_moves_it(/*pinned=*/false);
    reload_of_a_running_model_moves_it(/*pinned=*/true);
    delete_waits_for_a_download(/*running=*/false);
    delete_waits_for_a_download(/*running=*/true);
    {
        SharedServer shared;
        overlapping_requests(shared);
        for (const bool pinned : {false, true}) {
            a_process_restarted_during_the_download_is_replaced(shared, pinned);
            for (const json& requested_pin : {json(), json(false), json(true)}) {
                a_load_restarts_the_model_once_with_its_own_options(shared, pinned, requested_pin);
            }
            a_refused_load_leaves_the_update_to_the_server(shared, pinned);
            a_load_prepared_before_the_download_ends_succeeds(shared, pinned);
            a_pull_beside_a_load_reports_its_own_update(shared, pinned);
            a_restart_waits_for_a_request_in_progress(shared, pinned);
            a_change_during_the_download_is_kept(shared, pinned, "a runtime unpin",
                [](MovedModel& moved) { moved.server.router.set_model_pinned(moved.name, false); });
            a_change_during_the_download_is_kept(shared, pinned, "a saved unpin",
                [](MovedModel& moved) { moved.server.pins.unpin(moved.name); });
            a_change_during_the_download_is_kept(shared, pinned, "an unload",
                [](MovedModel& moved) { moved.server.router.unload_model(moved.name); });
        }
    }
    a_source_change_during_a_load_never_blocks_it();

    std::printf("%s\n", failures == 0 ? "All load route update tests passed"
                                      : "Load route update tests FAILED");
    return failures == 0 ? 0 : 1;
}
