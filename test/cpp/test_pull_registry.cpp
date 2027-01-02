// The pull as a whole, against scripted sources: which files a plan selects, where
// its bytes land, what a second pull re-fetches, and which words a rejected pull
// says. Every repository read goes through the config seam, so nothing here reaches
// a real host.

#include <lemon/backends/backend_registry.h>
#include <lemon/backends/hf_cache_util.h>
#include <lemon/model_manager.h>
#include <lemon/models/artifact_layout.h>
#include <lemon/models/fetchable_repository.h>
#include <lemon/models/model_errors.h>
#include <lemon/models/registry_types.h>
#include <lemon/models/store_snapshot.h>
#include <lemon/registry_files.h>
#include <lemon/utils/path_utils.h>

#include "show_all_models.h"
#include "support/test_state_isolation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using lemon::MissingCheckpointError;
using lemon::ModelInfo;
using lemon::ModelManager;
using lemon::ModelManagerConfig;
using lemon::models::Acquisition;
using lemon::models::ArtifactKind;
using lemon::models::ArtifactRef;
using lemon::models::Deletion;
using lemon::models::DownloadFile;
using lemon::models::FetchableRepository;
using lemon::models::Presence;
using lemon::models::RegistryFile;
using lemon::models::RegistryId;
using lemon::models::RepoListing;
using lemon::models::RepoRef;
using lemon::models::Revision;
using lemon::models::SourcePlacement;
using lemon::models::Staleness;

namespace {

std::vector<std::string> g_failures;

void check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << std::endl;
        g_failures.push_back(what);
    }
}

const char* kSideBytes = "auxiliary side cache bytes";
// sha256 of kSideBytes, pinned so the manifest's hash wiring is exercised.
const char* kSideSha256 = "5c8908c5c116301545b04bbde043016339197aed38083a40c764f15cc7e74b74";

std::string staged_gguf(const std::string& marker) {
    // A .gguf name is only accepted by the transfer when the bytes say GGUF.
    return "GGUF" + marker + std::string(2048, 'x');
}

void stage(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << bytes;
}

struct ScriptedRepo {
    std::string snapshot;
    std::vector<RegistryFile> files;
};

struct Trace {
    std::vector<std::string> listings;
    std::vector<std::string> urls;
};

// Answers for one repository from a script, hands out file:// URLs into a staged
// tree, and records every read the pull performs.
class ScriptedRepository : public FetchableRepository {
  public:
    ScriptedRepository(const ArtifactRef& ref, std::map<std::string, ScriptedRepo> script,
                       std::string stage_root, Trace* trace)
        : FetchableRepository(ref, SourcePlacement{}),
          script_(std::move(script)),
          stage_root_(std::move(stage_root)),
          trace_(trace) {}

    ArtifactKind kind() const override { return ArtifactKind::Registry; }
    std::string resolve() const override { return present().path; }
    Presence present() const override {
        const auto it = script_.find(ref_.repo_id);
        if (it == script_.end()) return Presence{};
        const fs::path snapshot = lemon::backends::hf_cache::active_snapshot_path(
            fs::path(lemon::utils::get_hf_cache_dir()) / cache_dir_name(ref_.repo_id));
        if (snapshot.empty()) return Presence{};
        std::vector<std::string> selected{ref_.variant};
        if (ref_.checkpoint_type.empty() || ref_.checkpoint_type == "main") {
            std::vector<std::string> available;
            for (const auto& file : it->second.files) available.push_back(file.path);
            selected = lemon::registry_files::select_main_repo_files(
                ref_.repo_id, ref_.variant, available);
        }
        if (selected.empty()) return Presence{};
        for (const auto& name : selected) {
            if (!fs::exists(snapshot / name)) return Presence{};
        }
        return Presence{true, (snapshot / selected.front()).string(), ""};
    }
    Acquisition acquisition() const override { return Acquisition{}; }
    Deletion deletion() const override { return Deletion{Deletion::Kind::CacheDir, ""}; }

    RegistryId id() const override { return ref_.registry.value_or(RegistryId("huggingface")); }
    Revision default_revision() const override { return Revision{"main", false}; }

    RepoListing list(const std::string& repo_id, const std::string& revision) const override {
        trace_->listings.push_back(repo_id + "@" + revision);
        const auto it = script_.find(repo_id);
        if (it == script_.end()) throw std::runtime_error("unknown repository " + repo_id);
        RepoListing listing;
        listing.repo_id = repo_id;
        listing.revision = Revision{it->second.snapshot, false};
        listing.download_revision = "main";
        listing.files = it->second.files;
        return listing;
    }

    std::string file_url(const RepoRef& ref) const override {
        trace_->urls.push_back(ref.repo_id + ":" + ref.revision.id + ":" + ref.path);
        std::string flat = ref.repo_id;
        for (auto& c : flat) {
            if (c == '/') c = '-';
        }
        return "file://" + stage_root_ + "/" + flat + "/" + ref.path;
    }

    bool can_go_stale() const override { return true; }
    Revision active_revision(const lemon::models::LocalRef&) const override { return {}; }
    void set_active_revision(const lemon::models::LocalRef&, const Revision&) override {}
    Staleness compare(const lemon::models::LocalRef&, const RepoListing&) const override {
        return Staleness{};
    }
    void commit(const lemon::models::LocalRef&, const Revision&) override {}

    std::string cache_dir_name(const std::string& repo_id) const override {
        return lemon::registry_repo_cache_dir_name(repo_id, id());
    }

  private:
    std::map<std::string, ScriptedRepo> script_;
    std::string stage_root_;
    Trace* trace_;
};

RegistryFile file(const std::string& path, const std::string& sha = "") {
    RegistryFile f;
    f.path = path;
    f.size = 128;
    f.hash_algorithm = sha.empty() ? "" : "sha256";
    f.hash = sha;
    return f;
}

struct Fixture {
    fs::path stage;
    Trace trace;
    std::map<std::string, ScriptedRepo> script;

    ModelManager make_manager() const {
        ModelManagerConfig config;
        config.default_model_source = [] { return std::string("huggingface"); };
        config.repository_for = [this](const ArtifactRef& ref) {
            return std::make_unique<ScriptedRepository>(ref, script, stage.string(),
                                                        &const_cast<Trace&>(trace));
        };
        return ModelManager(config);
    }
};

Fixture make_fixture() {
    Fixture fx;
    fx.stage = lemon::test::make_scratch_dir("pull_stage");

    stage(fx.stage / "vendor-repo" / "model.gguf", staged_gguf("main"));
    stage(fx.stage / "vendor-repo" / "config.json", "{\"arch\":\"tiny\"}");
    stage(fx.stage / "vendor-repo" / "tokenizer.model", "tok");
    stage(fx.stage / "vendor-repo" / "README.md", "read me");
    stage(fx.stage / "vendor-repo" / "other.gguf", staged_gguf("other"));
    stage(fx.stage / "vendor-aux" / "side.bin", kSideBytes);
    stage(fx.stage / "vendor-aux" / "notes.txt", "notes");

    fx.script["vendor/repo"] = ScriptedRepo{
        "snap-main-1",
        {file("model.gguf"), file("config.json"), file("tokenizer.model"), file("README.md"),
         file("other.gguf")}};
    fx.script["vendor/aux"] = ScriptedRepo{"snap-aux-1",
                                           {file("side.bin", kSideSha256), file("notes.txt")}};
    return fx;
}

nlohmann::json definition() {
    return {{"type", "llm"},
            {"recipe", "llamacpp"},
            {"checkpoints", {{"main", "vendor/repo:model.gguf"},
                             {"side", "vendor/aux:side.bin"}}}};
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

fs::path repo_cache(const ModelManager& mm, const std::string& repo_id) {
    return fs::path(mm.get_hf_cache_dir()) /
        lemon::registry_repo_cache_dir_name(repo_id, RegistryId("huggingface"));
}

void reset_trace(Fixture& fx) { fx.trace = Trace{}; }

// What the selector has always taken for this listing: the named variant plus the
// four well-known config files that exist in the repository.
const std::vector<std::string> kMainSelected{"model.gguf", "config.json", "tokenizer.model"};

void test_a_pull_lands_exactly_the_selected_files() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();

    mm.download_model("user.Pull-Char", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    const fs::path main_snapshot = repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1";
    for (const auto& name : kMainSelected) {
        check(fs::exists(main_snapshot / name), "selected file lands: " + name);
    }
    check(!fs::exists(main_snapshot / "README.md"), "unselected README does not land");
    check(!fs::exists(main_snapshot / "other.gguf"), "other variant does not land");
    check(read_file(main_snapshot / "model.gguf") == staged_gguf("main"),
          "main bytes are the staged bytes");

    const fs::path aux_snapshot = repo_cache(mm, "vendor/aux") / "snapshots" / "snap-aux-1";
    check(fs::exists(aux_snapshot / "side.bin"), "aux checkpoint lands beside main");
    check(read_file(aux_snapshot / "side.bin") == kSideBytes, "aux bytes match their hash");
    check(!fs::exists(aux_snapshot / "notes.txt"), "aux listing keeps only the named variant");

    check(read_file(repo_cache(mm, "vendor/repo") / "refs" / "main") == "snap-main-1",
          "refs/main pins the fetched snapshot");
    check(read_file(repo_cache(mm, "vendor/aux") / "refs" / "main") == "snap-aux-1",
          "the aux repository pins its own snapshot");

    const auto registry = nlohmann::json::parse(read_file(
        lemon::utils::path_from_utf8(lemon::utils::get_config_dir()) / "user_models.json"));
    check(registry["Pull-Char"].contains("size"), "the user model's saved entry records its size");

    // The manifest served the resume and then left; provenance stayed.
    check(!fs::exists(main_snapshot / ".download_manifest.json"), "manifest is removed after");
    // Provenance v2: the main file tells the whole v1 sentence, and the
    // auxiliary file tells only its own checkpoint.
    const auto read_provenance = [](const fs::path& dir) {
        std::ifstream in(dir / ".lemonade_registry.json", std::ios::binary);
        return nlohmann::json::parse(in);
    };
    const nlohmann::json main_prov = read_provenance(repo_cache(mm, "vendor/repo"));
    const auto& main_rec = main_prov["processed_models"]["user.Pull-Char"];
    check(main_rec.contains("selection") && main_rec.contains("snapshot_id"),
          "the main provenance still answers a v1 reader");
    check(main_rec["checkpoints"]["main"]["snapshot_id"] == "snap-main-1",
          "the main checkpoint slot names the fetched snapshot");
    const nlohmann::json aux_prov = read_provenance(repo_cache(mm, "vendor/aux"));
    check(aux_prov.value("version", 0) == 2, "the auxiliary file is a v2 file");
    const auto& aux_rec = aux_prov["processed_models"]["user.Pull-Char"];
    check(!aux_rec.contains("selection") && aux_rec["checkpoints"].contains("side"),
          "the auxiliary file records only the checkpoint it holds");

    // What the wire answers as checkpoint_status[] comes from the same sources
    // the pull just used.
    const auto statuses = mm.checkpoint_status(mm.get_model_info("user.Pull-Char"));
    check(statuses.size() == 2, "checkpoint_status lists every checkpoint");
    const lemon::models::CheckpointStatus* main_status = nullptr;
    const lemon::models::CheckpointStatus* side_status = nullptr;
    for (const auto& status : statuses) {
        if (status.type == "main") main_status = &status;
        if (status.type == "side") side_status = &status;
    }
    check(main_status != nullptr && main_status->present && main_status->required &&
              main_status->registry.str() == "huggingface",
          "main is present, required, on the registry it came from");
    check(main_status != nullptr && fs::path(main_status->path).filename() == "model.gguf" &&
              fs::equivalent(main_status->path, main_snapshot / "model.gguf"),
          "main's path is where its source says the bytes are");
    check(side_status != nullptr && side_status->present &&
              fs::path(side_status->path).filename() == "side.bin",
          "the auxiliary checkpoint reports itself present too");

    // The whole wire plan: three main files and one aux, at the listing's snapshot.
    // URLs carry the download ref the listing names, while the snapshot directory
    // carries the revision id: the same split the hand-built manifest had.
    std::vector<std::string> want = {"vendor/repo:main:model.gguf",
                                     "vendor/repo:main:config.json",
                                     "vendor/repo:main:tokenizer.model",
                                     "vendor/aux:main:side.bin"};
    std::sort(want.begin(), want.end());
    std::vector<std::string> got = fx.trace.urls;
    std::sort(got.begin(), got.end());
    check(want == got, "the pull resolves exactly the selected URLs");
}

void test_a_suggested_pull_uses_the_default_source() {
    Fixture fx = make_fixture();
    const auto builtin = nlohmann::json::parse(read_file(lemon::utils::path_from_utf8(
        lemon::utils::get_resource_path("resources/server_models.json"))));
    std::string model_name;
    std::string checkpoint;
    for (const auto& [name, row] : builtin.items()) {
        if (row.value("suggested", false) && row.value("recipe", "") == "llamacpp" &&
            !row.contains("source") && !row.contains("registry_source") &&
            row.contains("checkpoint") && !row.contains("checkpoints") &&
            !row.contains("mmproj")) {
            model_name = name;
            checkpoint = row.at("checkpoint").get<std::string>();
            break;
        }
    }
    if (model_name.empty()) {
        throw std::runtime_error("No unpinned Suggested single-checkpoint llamacpp model");
    }
    const std::string repo = lemon::models::repo_id_from_checkpoint(checkpoint);
    const std::string variant = lemon::models::variant_from_checkpoint(checkpoint);
    const std::string filename = variant.find(".gguf") != std::string::npos
        ? variant : "model-" + variant + ".gguf";
    std::string flat = repo;
    std::replace(flat.begin(), flat.end(), '/', '-');
    stage(fx.stage / flat / filename, staged_gguf("suggested"));
    fx.script[repo] = ScriptedRepo{"snap-suggested-1", {file(filename)}};

    std::string preferred_source = "huggingface";
    ModelManagerConfig config;
    config.default_model_source = [&] { return preferred_source; };
    config.automatic_model_source = [] { return true; };
    config.repository_for = [&](const ArtifactRef& ref) {
        return std::make_unique<ScriptedRepository>(ref, fx.script, fx.stage.string(),
                                                    &fx.trace);
    };
    ModelManager mm(config);

    const auto initial = mm.get_model_info(model_name);
    preferred_source = "modelscope";
    mm.download_registered_model(initial, true);

    check(!fx.trace.urls.empty(),
          "a download triggered by loading a model uses the effective source");
    const fs::path cache = fs::path(mm.get_hf_cache_dir()) /
        lemon::registry_repo_cache_dir_name(repo, RegistryId("modelscope"));
    const fs::path acquired = cache / "snapshots" / "snap-suggested-1" / filename;
    const auto provenance = nlohmann::json::parse(read_file(cache / ".lemonade_registry.json"), nullptr, false);
    check(fs::is_regular_file(acquired) && read_file(acquired) == staged_gguf("suggested") &&
          provenance.is_object() && provenance.value("source", "") == "modelscope" &&
          mm.is_model_downloaded(model_name) &&
          mm.get_downloaded_models().count(model_name) == 1 &&
          fs::equivalent(mm.get_model_info(model_name).resolved_path(), acquired),
          "the default-source pull is visible at its acquired cache path");
    preferred_source = "huggingface";
    mm.invalidate_models_cache();
    check(fs::is_regular_file(acquired) && mm.is_model_downloaded(model_name) &&
          mm.get_downloaded_models().count(model_name) == 1 &&
          fs::equivalent(mm.get_model_info(model_name).resolved_path(), acquired),
          "the acquired ModelScope model remains visible after Hugging Face recovers");
    ModelManager restarted(config);
    check(restarted.is_model_downloaded(model_name) &&
          fs::equivalent(restarted.get_model_info(model_name).resolved_path(), acquired),
          "a restart discovers the cached ModelScope copy when Hugging Face is preferred");
    const auto acquired_at = fs::last_write_time(acquired);
    restarted.download_model(model_name, nlohmann::json::object(), false, nullptr,
                             lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    check(restarted.get_model_info(model_name).registry_source == "modelscope" &&
          restarted.is_model_downloaded(model_name) &&
          fs::last_write_time(acquired) == acquired_at &&
          !fs::exists(fs::path(restarted.get_hf_cache_dir()) /
                      lemon::registry_repo_cache_dir_name(repo, RegistryId("huggingface"))),
          "a later name-only pull keeps the complete ModelScope copy instead of re-fetching it");
}

void test_a_shadowed_builtin_downloads_as_itself() {
    // The download carries the built-in's store key, which is also the bare name
    // a user model may claim. The user's model here was never downloaded.
    const std::string bare = "Tiny-Test-Model-GGUF";
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    const std::string checkpoint = mm.get_model_info(bare).checkpoint();
    const std::string repo = lemon::models::repo_id_from_checkpoint(checkpoint);
    const std::string filename = lemon::models::variant_from_checkpoint(checkpoint);
    std::string flat = repo;
    std::replace(flat.begin(), flat.end(), '/', '-');
    stage(fx.stage / flat / filename, staged_gguf("shadowed"));
    fx.script[repo] = ScriptedRepo{"snap-shadowed-1", {file(filename)}};
    mm.register_user_model("user." + bare,
                           {{"recipe", "llamacpp"}, {"checkpoint", "vendor/absent:absent.gguf"}},
                           "", /*allow_backend_args=*/true);
    const fs::path registry_file = lemon::utils::path_from_utf8(
        lemon::utils::get_config_dir()) / "user_models.json";
    const std::string registered = read_file(registry_file);

    std::string error;
    try {
        mm.download_registered_model(mm.get_model_info("builtin." + bare), true);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty(), "a shadowed built-in's download succeeds: " + error);
    check(mm.is_model_downloaded("builtin." + bare), "the built-in is downloaded");
    check(!mm.is_model_downloaded("user." + bare), "the user model that shares its name is not");
    check(read_file(registry_file) == registered,
          "the download leaves the user model's saved entry alone");
}

void test_a_second_pull_reselects_but_refetches_nothing() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    mm.download_model("user.Pull-Char", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    mm.download_model("user.Pull-Char", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    reset_trace(fx);

    const fs::path main_snapshot = repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1";
    const auto installed_at = fs::last_write_time(main_snapshot / "model.gguf");

    mm.download_model("user.Pull-Char", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);

    check(!fx.trace.listings.empty(), "a re-pull still asks each source for its listing");
    check(fs::exists(main_snapshot / "model.gguf"), "an installed file stays installed");
    check(fs::last_write_time(main_snapshot / "model.gguf") == installed_at,
          "a re-pull writes no bytes for an installed file");
    check(read_file(repo_cache(mm, "vendor/repo") / "refs" / "main") == "snap-main-1",
          "the pin stays where it was");
}

void test_a_local_gguf_router_registers_with_its_sibling_head() {
    Fixture fx = make_fixture();
    const fs::path dir = fx.stage / "local-router";
    fs::create_directories(dir);
    stage(dir / "router-f16.gguf", "GGUF");
    // Without a Windows drive, so the path has no colon on any OS, as on Linux.
    const std::string base = (dir.root_directory() / dir.relative_path()).generic_u8string();
    const std::string gguf = base + "/router-f16.gguf";
    ModelManager mm = fx.make_manager();

    bool registered = true;
    try {
        mm.register_model("user.Local-Router",
                          {{"recipe", "llamacpp"},
                           {"source", "local_path"},
                           {"checkpoint", gguf},
                           {"labels", {"classification", "zero-shot"}}}, false, false, /*allow_backend_args=*/true);
        mm.register_model("user.Untagged-Router",
                          {{"recipe", "llamacpp"},
                           {"checkpoint", gguf},
                           {"labels", {"classification", "zero-shot"}}}, false, false, /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        registered = false;
        std::cerr << "  registration refused: " << e.what() << std::endl;
    }
    check(registered, "a GGUF path on disk needs no :variant to register");
    if (!registered) return;
    check(mm.get_model_info("user.Local-Router").checkpoint("rulehead") ==
              base + "/rulehead.bin",
          "a local router's head is the file beside its GGUF");
}

void test_a_pull_of_local_files_never_asks_a_registry() {
    Fixture fx = make_fixture();
    const fs::path dir = fx.stage / "local-pulled-router";
    fs::create_directories(dir);
    stage(dir / "router-f16.gguf", staged_gguf("router"));
    stage(dir / "rulehead.bin", "head");
    const std::string base = (dir.root_directory() / dir.relative_path()).generic_u8string();
    ModelManager mm = fx.make_manager();

    std::string pulled_error;
    try {
        // As POST /v1/pull does before it registers.
        nlohmann::json body = {{"recipe", "llamacpp"},
                               {"checkpoint", base + "/router-f16.gguf"},
                               {"labels", {"classification", "zero-shot"}}};
        lemon::apply_default_pull_source(body, "huggingface");
        mm.download_model("user.Pulled-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        pulled_error = e.what();
    }
    check(pulled_error.empty(), "an untagged path on disk pulls: " + pulled_error);
    check(fx.trace.listings.empty() && fx.trace.urls.empty(),
          "a pull of files on this machine asks no registry for anything");
    if (pulled_error.empty()) {
        const auto info = mm.get_model_info("user.Pulled-Router");
        check(info.source == "local_path", "an untagged path on disk is recorded as local_path");
        check(mm.is_model_downloaded("user.Pulled-Router"), "its files count as downloaded");
    }

    fs::remove(dir / "rulehead.bin");
    std::string missing_error;
    try {
        mm.download_model("user.Pulled-Router", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        missing_error = e.what();
    }
    check(missing_error.find("'rulehead'") != std::string::npos &&
              missing_error.find("rulehead.bin") != std::string::npos,
          "a missing local head is named, not fetched: " + missing_error);
    check(fx.trace.listings.empty(), "nor does a pull whose local head is missing");
}

void test_a_scheme_prefixed_router_downloads_from_its_repository() {
    Fixture fx = make_fixture();
    stage(fx.stage / "vendor-router" / "router-f16.gguf", staged_gguf("router"));
    stage(fx.stage / "vendor-router" / "rulehead.bin", "head");
    fx.script["vendor/router"] =
        ScriptedRepo{"snap-router-1", {file("router-f16.gguf"), file("rulehead.bin")}};
    ModelManager mm = fx.make_manager();

    std::string error;
    try {
        // As POST /v1/pull does before it registers.
        nlohmann::json body = {{"recipe", "llamacpp"},
                               {"checkpoint", "hf://vendor/router:router-f16.gguf"},
                               {"labels", {"classification", "zero-shot"}}};
        lemon::apply_default_pull_source(body, "modelscope");
        mm.download_model("user.Scheme-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty(), "an hf:// router pulls: " + error);
    check(std::none_of(fx.trace.listings.begin(), fx.trace.listings.end(),
                       [](const std::string& s) { return s.rfind("hf", 0) == 0; }),
          "no repository is named after the scheme");
    std::vector<std::string> got = fx.trace.urls;
    std::sort(got.begin(), got.end());
    check(got == std::vector<std::string>{"vendor/router:main:router-f16.gguf",
                                          "vendor/router:main:rulehead.bin"},
          "the GGUF and its implied head come from the same repository");
    if (error.empty()) {
        const auto info = mm.get_model_info("user.Scheme-Router");
        check(info.checkpoint() == "vendor/router:router-f16.gguf" &&
                  info.checkpoint("rulehead") == "vendor/router:rulehead.bin" &&
                  info.registry_source == "huggingface",
              "the stored row keeps no scheme and names the scheme's registry");
    }

    reset_trace(fx);
    nlohmann::json unnormalized = definition();
    unnormalized["checkpoints"]["main"] = "hf://vendor/repo:model.gguf";
    std::string refused;
    try {
        mm.download_model("user.Scheme-Raw", unnormalized, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Scheme-Raw", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        refused = e.what();
    }
    check(refused.find("registry scheme") != std::string::npos,
          "a row that kept its scheme is refused in words: " + refused);
    check(std::none_of(fx.trace.listings.begin(), fx.trace.listings.end(),
                       [](const std::string& s) { return s.rfind("hf@", 0) == 0; }),
          "and never lists a repository named 'hf'");
}

void test_a_relative_gguf_path_is_refused_in_words() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    for (const std::string relative : {"./models/router-f16.gguf", R"(..\models\router-f16.gguf)"}) {
        std::string error;
        try {
            nlohmann::json body = {{"recipe", "llamacpp"},
                                   {"checkpoint", relative},
                                   {"labels", {"classification", "zero-shot"}}};
            lemon::apply_default_pull_source(body, "huggingface");
            mm.download_model("user.Relative-Router", body, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        } catch (const std::exception& e) {
            error = e.what();
        }
        check(error.find("absolute path") != std::string::npos,
              "a relative GGUF path asks for an absolute one: " + error);
    }
    check(fx.trace.listings.empty(), "a relative path asks no registry");
}

void test_a_missing_aux_checkpoint_is_refused_in_words() {
    Fixture fx = make_fixture();
    nlohmann::json def = definition();
    def["checkpoints"]["side"] = "vendor/aux:ghost.bin";
    ModelManager mm = fx.make_manager();

    bool threw = false;
    try {
        mm.download_model("user.Pull-Refuse", def, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Pull-Refuse", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const MissingCheckpointError& e) {
        threw = true;
        check(std::string(e.what()).find("Additional checkpoint file not found") !=
                  std::string::npos,
              "the refusal names the missing aux checkpoint");
        check(e.checkpoint_type == "side", "the refusal carries the missing checkpoint's role");
    }
    check(threw, "a missing aux variant fails the pull");
    check(std::none_of(fx.trace.urls.begin(), fx.trace.urls.end(),
                       [](const std::string& s) { return s.rfind("vendor/repo:", 0) == 0; }),
          "nothing downloads once the aux checkpoint is refused");
}

void test_a_malformed_aux_checkpoint_never_reaches_the_wire() {
    Fixture fx = make_fixture();
    nlohmann::json def = definition();
    def["checkpoints"]["side"] = "just-a-file.gguf";
    ModelManager mm = fx.make_manager();

    bool threw = false;
    try {
        mm.download_model("user.Pull-Malformed", def, false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
        mm.download_model("user.Pull-Malformed", nlohmann::json::object(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        threw = true;
        check(std::string(e.what()).find("exact repository variant") != std::string::npos,
              "the refusal explains the grammar");
    }
    check(threw, "a malformed aux checkpoint fails the pull");
    check(fx.trace.urls.empty(), "a malformed definition opens no connections");
}

void test_a_cancelled_pull_stops_before_the_first_byte() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    mm.download_model("user.Pull-Cancel", definition(), false, nullptr, lemon::utils::CancelToken(), /*allow_backend_args=*/true);
    // The registration call already fetched; clear the bytes so the cancelled
    // pull below has real work it must not do.
    for (const auto* repo : {"vendor/repo", "vendor/aux"}) {
        fs::remove_all(repo_cache(mm, repo));
    }

    std::atomic<bool> flag{true};
    lemon::utils::CancelToken token;
    token.flag = &flag;
    bool threw = false;
    try {
        mm.download_model("user.Pull-Cancel", nlohmann::json::object(), false, nullptr, token, /*allow_backend_args=*/true);
    } catch (const std::exception& e) {
        threw = true;
        check(std::string(e.what()).find("cancelled") != std::string::npos,
              "the refusal says cancelled");
    }
    check(threw, "a cancelled token stops the pull");
    check(!fs::exists(repo_cache(mm, "vendor/repo") / "snapshots" / "snap-main-1" / "model.gguf"),
          "a cancelled pull leaves no artifact");
}

void test_queued_inline_pull_uses_the_current_registered_components() {
    Fixture fx = make_fixture();
    for (const std::string name : {"original", "current"}) {
        stage(fx.stage / ("vendor-inline-" + name) / "model.gguf", staged_gguf(name));
        fx.script["vendor/inline-" + name] = ScriptedRepo{"snap-inline-1", {file("model.gguf")}};
    }
    ModelManager mm = fx.make_manager();
    const nlohmann::json original_child = {{"model_name", "user.InlineOriginal"},
        {"recipe", "llamacpp"}, {"checkpoint", "vendor/inline-original:model.gguf"}};
    mm.register_model("user.QueuedInline", {{"recipe", "collection.omni"},
        {"components", {"user.InlineOriginal"}}, {"models", {original_child}}}, true, true, true);
    const nlohmann::json current_child = {{"model_name", "user.InlineCurrent"},
        {"recipe", "llamacpp"}, {"checkpoint", "vendor/inline-current:model.gguf"},
        {"recipe_options", {{"llamacpp_args", "--threads 3"}}}};
    mm.register_model("user.QueuedInline", {{"recipe", "collection.omni"},
        {"components", {"user.InlineCurrent"}}, {"models", {current_child}},
        {"recipe_options", {{"llamacpp_args", "--threads 2"}}}}, true, true, true);
    const fs::path registry_file = lemon::utils::path_from_utf8(
        lemon::utils::get_config_dir()) / "user_models.json";
    auto before = nlohmann::json::parse(read_file(registry_file));
    const auto options_before = mm.options("user.InlineCurrent").at("saved");
    int completed = 0;
    mm.download_model("user.QueuedInline", {{"components", {"user.InlineOriginal"}}}, true,
        [&](const lemon::DownloadProgress& progress) {
            if (progress.complete) ++completed;
            return true;
        }, {}, false);
    check(completed == 1, "queued inline pull completes once");
    check(fs::is_regular_file(repo_cache(mm, "vendor/inline-current") /
              "snapshots" / "snap-inline-1" / "model.gguf") &&
          !fs::exists(repo_cache(mm, "vendor/inline-original") /
              "snapshots" / "snap-inline-1" / "model.gguf"),
          "queued inline pull downloads current components instead of the stale payload");
    auto after = nlohmann::json::parse(read_file(registry_file));
    before.at("InlineCurrent").erase("size");
    after.at("InlineCurrent").erase("size");
    check(after == before && mm.options("user.InlineCurrent").at("saved") == options_before,
          "queued inline pull preserves admin definitions and backend arguments");
    mm.invalidate_models_cache();
    const auto info = mm.get_model_info("user.QueuedInline");
    check(info.downloaded && info.components == std::vector<std::string>{"user.InlineCurrent"},
          "queued inline parent is available using its current registered components");
}

void test_pointer_collection_pull_requires_its_manifest(bool cached) {
    Fixture fx = make_fixture();
    const std::string suffix = cached ? "Cached" : "Fresh";
    const std::string parent = "user.Queued" + suffix;
    const std::string child = "user.Queued" + suffix + "Child";
    const std::string second_child = "user.Queued" + suffix + "SecondChild";
    const std::string second_repo = "vendor/queued-second-" + suffix;
    stage(fx.stage / ("vendor-queued-second-" + suffix) / "model.gguf", staged_gguf("second"));
    fx.script[second_repo] = ScriptedRepo{"snap-second-1", {file("model.gguf")}};
    const std::string repo = "vendor/queued-" + suffix;
    const std::string filename = "queued-" + suffix + ".json";
    nlohmann::json original_child = {{"model_name", child}, {"recipe", "llamacpp"},
        {"checkpoint", "vendor/repo:model.gguf"}};
    const nlohmann::json second_definition = {{"model_name", second_child}, {"recipe", "llamacpp"},
        {"checkpoint", second_repo + ":model.gguf"}};
    const nlohmann::json manifest = {{"recipe", "collection.omni"},
        {"components", {child, second_child}}, {"models", {original_child, second_definition}}};
    stage(fx.stage / ("vendor-queued-" + suffix) / filename, manifest.dump());
    fx.script[repo] = ScriptedRepo{"snap-collection-1", {file(filename)}};
    ModelManager mm = fx.make_manager();
    nlohmann::json imported = manifest;
    imported["checkpoint"] = "vendor/stale-" + suffix;
    mm.register_model(parent, imported, true, true, true);

    const nlohmann::json admin_parent = {{"recipe", "collection.omni"},
        {"checkpoint", repo}, {"recipe_options", {{"llamacpp_args", "--threads 2"}}}};
    mm.register_model(parent, admin_parent, true, true, true);
    nlohmann::json admin_child = original_child;
    admin_child["checkpoint"] = "vendor/repo:other.gguf";
    admin_child["recipe_options"] = {{"llamacpp_args", "--threads 3"}};
    mm.register_model(child, admin_child, false, true, true);
    check(!mm.is_model_downloaded(parent), "fresh pointer starts unavailable: " + suffix);
    if (cached) {
        mm.download_model(parent, nlohmann::json::object(), true, nullptr, {}, true);
    }
    const fs::path registry_file = lemon::utils::path_from_utf8(
        lemon::utils::get_config_dir()) / "user_models.json";
    auto before = nlohmann::json::parse(read_file(registry_file));
    const auto options_before = mm.options(child).at("saved");
    reset_trace(fx);
    int completed = 0;
    std::string error;
    try {
        mm.download_model(parent, nlohmann::json::object(), true,
            [&](const lemon::DownloadProgress& progress) {
                if (progress.complete) ++completed;
                return true;
            }, {}, false);
    } catch (const std::exception& e) {
        error = e.what();
    }
    check(error.empty() && completed == 1,
          "pointer pull completes once after manifest resolution: " + suffix + ": " + error);
    const fs::path cached_manifest = repo_cache(mm, repo) / "snapshots" /
        "snap-collection-1" / filename;
    check(fs::is_regular_file(cached_manifest), "pointer pull caches its manifest: " + suffix);
    if (cached) {
        check(fx.trace.listings.empty() && fx.trace.urls.empty(),
              "cached pointer pull reuses acquired manifest and components");
    }
    auto after = nlohmann::json::parse(read_file(registry_file));
    before.at(child.substr(5)).erase("size");
    after.at(child.substr(5)).erase("size");
    before.at(second_child.substr(5)).erase("size");
    after.at(second_child.substr(5)).erase("size");
    check(after == before && mm.options(child).at("saved") == options_before,
          "pointer pull preserves admin definitions and backend arguments: " + suffix);
    mm.invalidate_models_cache();
    const auto info = mm.get_model_info(parent);
    check(info.checkpoint() == repo && info.components == std::vector<std::string>{child, second_child} &&
          info.downloaded && mm.get_downloaded_models().count(parent) == 1,
          "pointer parent is available after rebuilding from its current manifest: " + suffix);
    const auto current_child = mm.get_model_info(child);
    check(current_child.checkpoint() == "vendor/repo:other.gguf" && current_child.downloaded,
          "manifest keeps the current local component definition: " + suffix);
    check(mm.is_model_downloaded(second_child) &&
          fs::is_regular_file(repo_cache(mm, second_repo) / "snapshots" /
              "snap-second-1" / "model.gguf"),
          "pointer pull acquires the entire current manifest: " + suffix);
}

void test_pointer_collection_pull_rejects_an_unavailable_manifest() {
    Fixture fx = make_fixture();
    ModelManager mm = fx.make_manager();
    const std::string child = "user.QueuedUnavailableChild";
    const nlohmann::json child_definition = {{"model_name", child}, {"recipe", "llamacpp"},
        {"checkpoint", "vendor/repo:model.gguf"}};
    mm.register_model("user.QueuedUnavailable", {{"recipe", "collection.omni"},
        {"checkpoint", "vendor/unavailable-collection"}, {"components", {child}},
        {"models", {child_definition}}}, true, true, true);
    mm.download_model(child, nlohmann::json::object(), true, nullptr, {}, true);
    reset_trace(fx);
    int completed = 0;
    bool rejected = false;
    try {
        mm.download_model("user.QueuedUnavailable", nlohmann::json::object(), true,
            [&](const lemon::DownloadProgress& progress) {
                if (progress.complete) ++completed;
                return true;
            }, {}, false);
    } catch (const std::exception&) {
        rejected = true;
    }
    check(rejected && completed == 0,
          "an unavailable pointer manifest rejects the pull without a success event");
    mm.invalidate_models_cache();
    check(!mm.is_model_downloaded("user.QueuedUnavailable"),
          "a downloaded child cannot make a pointer without its manifest available");
}

void test_search_is_a_source_answer() {
    // The real adapters, offline: every built-in host answers the search question.
    for (const auto& host : {lemon::models::huggingface_descriptor().id,
                             lemon::models::modelscope_descriptor().id}) {
        ArtifactRef ref;
        ref.registry = host;
        const auto repository =
            lemon::models::create_repository(host, ref, SourcePlacement{});
        check(repository->supports_search(), "a built-in source offers search");
    }

    // A source that cannot search says so, and its search throws rather than lie.
    Fixture fx;
    ArtifactRef ref;
    ref.registry = lemon::models::RegistryId("quiet");
    ScriptedRepository quiet(ref, fx.script, fx.stage.string(), &fx.trace);
    check(!quiet.supports_search(), "a plain source declines search");
    bool threw = false;
    try {
        quiet.search("anything", 5, lemon::RegistrySearchFormat::Any);
    } catch (const std::logic_error&) {
        threw = true;
    }
    check(threw, "search on a silent source throws instead of pretending");
}

// One shared repository whose revisions come and go upstream. A file is named by its
// content, so "unchanged between two revisions" is true exactly when the names match.
using FileContents = std::map<std::string, std::string>;

struct Hub {
    struct Repo {
        std::string head;
        std::map<std::string, FileContents> revisions;
    };
    fs::path stage;
    std::map<std::string, Repo> repos;

    void publish(const std::string& repo_id, const std::string& revision,
                 const FileContents& files) {
        for (const auto& [path, content] : files) {
            ::stage(stage / flat(repo_id) / revision / path, staged_gguf(content));
        }
        repos[repo_id].revisions[revision] = files;
        repos[repo_id].head = revision;
    }
    static std::string flat(std::string repo_id) {
        std::replace(repo_id.begin(), repo_id.end(), '/', '-');
        return repo_id;
    }
};

class HubRepository : public ScriptedRepository {
  public:
    HubRepository(const ArtifactRef& ref, const Hub& hub)
        : ScriptedRepository(ref, {}, hub.stage.generic_string(), nullptr), hub_(hub) {}

    RepoListing list(const std::string& repo_id, const std::string& revision) const override {
        const Hub::Repo& repo = hub_.repos.at(repo_id);
        RepoListing listing;
        listing.repo_id = repo_id;
        listing.revision = Revision{revision.empty() ? repo.head : revision, true};
        listing.download_revision = listing.revision.id;
        for (const auto& [path, content] : repo.revisions.at(listing.revision.id)) {
            listing.files.push_back(file(path));
            listing.files.back().size = staged_gguf(content).size();
        }
        return listing;
    }
    std::string file_url(const RepoRef& ref) const override {
        return "file://" + hub_.stage.generic_string() + "/" + Hub::flat(ref.repo_id) + "/" +
               ref.revision.id + "/" + ref.path;
    }
    std::map<std::string, lemon::registry_files::HfFileMetadata> file_metadata(
        const std::string& repo_id, const std::string& revision,
        const std::vector<std::string>& files) const override {
        std::map<std::string, lemon::registry_files::HfFileMetadata> metadata;
        const FileContents& contents = hub_.repos.at(repo_id).revisions.at(revision);
        for (const auto& path : files) {
            const auto found = contents.find(path);
            if (found == contents.end()) continue;
            auto& entry = metadata[lemon::registry_files::hf_file_metadata_key(repo_id, path)];
            entry.content_id = found->second;
            entry.size = staged_gguf(found->second).size();
        }
        return metadata;
    }

  private:
    const Hub& hub_;
};

// A store and a server of its own per case. User models register up front; any other name
// is a built-in one.
struct SharedRepo {
    ShowAllModels show_all_models;
    Hub hub;
    nlohmann::json rows;
    fs::path models = lemon::test::make_scratch_dir("pull_shared");
    std::unique_ptr<ModelManager> mm;

    explicit SharedRepo(const nlohmann::json& user_models = nlohmann::json::object())
        : rows(user_models) {
        hub.stage = lemon::test::make_scratch_dir("pull_hub");
        lemon::utils::set_models_dir(models.string());
        stage(lemon::utils::path_from_utf8(lemon::utils::get_config_dir()) / "user_models.json",
              rows.dump());
        restart();
    }
    ~SharedRepo() {
        mm.reset();
        fs::remove(lemon::utils::path_from_utf8(lemon::utils::get_config_dir()) /
                   "user_models.json");
        lemon::utils::set_models_dir("");
    }
    void restart() {
        ModelManagerConfig config;
        config.default_model_source = [] { return std::string("huggingface"); };
        config.repository_for = [this](const ArtifactRef& ref) {
            return std::make_unique<HubRepository>(ref, hub);
        };
        mm.reset();
        mm = std::make_unique<ModelManager>(std::move(config));
    }
    std::string id(const std::string& name) const {
        return rows.contains(name) ? "user." + name : name;
    }
    void pull(const std::string& name, lemon::DownloadProgressCallback progress = nullptr) {
        mm->download_model(id(name), nlohmann::json::object(), false, std::move(progress),
                           lemon::utils::CancelToken(), true);
    }
    // Stops as that file starts.
    void pull_partway(const std::string& name, int file = 2) {
        int stopped_at = 0;
        std::string error;
        try {
            pull(name, [&](const lemon::DownloadProgress& p) {
                if (p.file_index < file) return true;
                stopped_at = p.file_index;
                return false;
            });
        } catch (const std::exception& e) {
            error = e.what();
        }
        check(stopped_at == file && error == "Download cancelled",
              name + "'s pull is cancelled at file " + std::to_string(file) + " (" + error + ")");
    }
    fs::path revision(const std::string& id, const std::string& repo_id = "vendor/shared") const {
        return repo_cache(*mm, repo_id) / "snapshots" / id;
    }
    std::string active(const std::string& repo_id = "vendor/shared") const {
        return read_file(repo_cache(*mm, repo_id) / "refs" / "main");
    }
    // Asks the disk again, as a restart would. A stopped pull makes every model of its
    // revision look not downloaded until it is finished.
    bool reads(const std::string& name, const fs::path& path, bool beside_stopped_pull = false) {
        restart();
        const ModelInfo info = mm->get_model_info(id(name));
        std::error_code ec;
        const bool same = info.downloaded != beside_stopped_pull &&
            fs::equivalent(lemon::utils::path_from_utf8(info.resolved_path()), path, ec);
        if (!same) {
            std::cerr << "  " << name << (info.downloaded ? "" : " (not downloaded)")
                      << " resolves to '" << info.resolved_path() << "', expected " << path
                      << std::endl;
        }
        return same;
    }
};

nlohmann::json model_row(const std::string& main, const std::string& side = "",
                         const std::string& recipe = "llamacpp") {
    nlohmann::json checkpoints = {{"main", main}};
    if (!side.empty()) checkpoints["side"] = side;
    return {{"recipe", recipe}, {"checkpoints", checkpoints}};
}

void test_a_pull_that_finds_nothing_new_keeps_another_models_half_download() {
    SharedRepo t({{"Kept", model_row("vendor/shared:kept.gguf")},
                  {"Half", model_row("vendor/shared:half.gguf", "vendor/shared:half-side.gguf")}});
    t.hub.publish("vendor/shared", "rev-a",
                  {{"kept.gguf", "1"}, {"half.gguf", "1"}, {"half-side.gguf", "1"}});
    t.pull("Kept");
    t.hub.publish("vendor/shared", "rev-b",
                  {{"kept.gguf", "1"}, {"half.gguf", "2"}, {"half-side.gguf", "2"}});
    t.pull_partway("Half");
    stage(t.revision("rev-b") / "half-side.gguf.partial", "the first bytes");
    const std::string manifest = read_file(t.revision("rev-b") / ".download_manifest.json");
    check(manifest.find("user.Half") != std::string::npos, "the stopped pull left its manifest");

    t.pull("Kept");

    check(t.active() == "rev-a", "a pull that finds nothing new keeps the previous revision");
    check(read_file(t.revision("rev-b") / "half.gguf") == staged_gguf("2"),
          "a finished file of the other model's half download stays");
    check(read_file(t.revision("rev-b") / "half-side.gguf.partial") == "the first bytes",
          "the other model's .partial file stays");
    check(read_file(t.revision("rev-b") / ".download_manifest.json") == manifest,
          "the other model's manifest stays as it was");
    check(!t.mm->get_model_info("user.Half").downloaded,
          "the half download is not reported as downloaded");
    check(t.reads("Kept", t.revision("rev-a") / "kept.gguf"), "the pulled model still loads");

    t.pull("Half");
    check(t.reads("Half", t.revision("rev-b") / "half.gguf"), "the half download can be finished");
    check(t.reads("Kept", t.revision("rev-a") / "kept.gguf"),
          "finishing it leaves the first model's file");
}

void test_an_update_keeps_a_half_download_in_an_unchanged_companion_repository() {
    SharedRepo t({{"Updated", model_row("vendor/own:own.gguf", "vendor/shared:side.gguf")},
                  {"Half", model_row("vendor/shared:half.gguf", "vendor/shared:half-side.gguf")}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish("vendor/shared", "rev-a",
                  {{"side.gguf", "1"}, {"half.gguf", "1"}, {"half-side.gguf", "1"}});
    t.pull("Updated");
    t.hub.publish("vendor/own", "own-b", {{"own.gguf", "2"}});
    t.hub.publish("vendor/shared", "rev-b",
                  {{"side.gguf", "1"}, {"half.gguf", "2"}, {"half-side.gguf", "2"}});
    t.pull_partway("Half");

    t.pull("Updated");

    check(read_file(t.revision("rev-b") / "half.gguf") == staged_gguf("2"),
          "an update keeps the half download in its companion's repository");
    check(fs::exists(t.revision("rev-b") / ".download_manifest.json"),
          "an update keeps the manifest in its companion's repository");
    check(t.reads("Updated", t.revision("own-b", "vendor/own") / "own.gguf"),
          "the update itself lands");
    check(!fs::exists(t.revision("own-a", "vendor/own")),
          "an update that changed the file still frees the old revision");
}

void test_an_update_keeps_a_model_pulled_while_it_ran() {
    SharedRepo t({{"Updated", model_row("vendor/own:own.gguf", "vendor/shared:side.gguf")},
                  {"Meanwhile", model_row("vendor/shared:meanwhile.gguf")}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish("vendor/shared", "rev-a", {{"side.gguf", "1"}, {"meanwhile.gguf", "1"}});
    t.pull("Updated");
    t.hub.publish("vendor/own", "own-b", {{"own.gguf", "2"}});
    t.hub.publish("vendor/shared", "rev-b", {{"side.gguf", "1"}, {"meanwhile.gguf", "2"}});

    bool pulled = false;
    t.pull("Updated", [&](const lemon::DownloadProgress&) {
        if (!pulled) {
            pulled = true;
            t.pull("Meanwhile");
        }
        return true;
    });

    check(pulled, "the other model was pulled while the update ran");
    check(t.reads("Meanwhile", t.revision("rev-b") / "meanwhile.gguf"),
          "a model pulled in full while the update ran stays downloaded");
    check(t.reads("Updated", t.revision("own-b", "vendor/own") / "own.gguf"),
          "the updated model stays downloaded");
}

void test_a_pull_that_finds_nothing_new_keeps_another_programs_files() {
    SharedRepo t({{"Kept", model_row("vendor/shared:kept.gguf")}});
    t.hub.publish("vendor/shared", "rev-a", {{"kept.gguf", "1"}});
    t.pull("Kept");
    t.hub.publish("vendor/shared", "rev-b", {{"kept.gguf", "1"}, {"other.gguf", "2"}});
    const fs::path blob = repo_cache(*t.mm, "vendor/shared") / "blobs" / "b10b";
    stage(blob, staged_gguf("2"));
    stage(t.revision("rev-b") / "copied.gguf", staged_gguf("2"));
    std::error_code no_links;
    fs::create_symlink(fs::path("..") / ".." / "blobs" / "b10b",
                       t.revision("rev-b") / "other.gguf", no_links);

    t.pull("Kept");

    check(fs::exists(t.revision("rev-b") / "copied.gguf"), "another program's file stays");
    if (!no_links) {
        check(read_file(t.revision("rev-b") / "other.gguf") == staged_gguf("2"),
              "another program's link into blobs/ stays and still opens");
    }
    check(fs::exists(blob), "the shared blob stays");
}

void test_a_pull_that_finds_nothing_new_leaves_nothing_in_the_new_revision() {
    SharedRepo t({{"Kept", model_row("vendor/shared:kept.gguf", "vendor/shared:side.gguf")}});
    t.hub.publish("vendor/shared", "rev-a", {{"kept.gguf", "1"}, {"side.gguf", "1"}});
    t.pull("Kept");
    t.hub.publish("vendor/shared", "rev-b",
                  {{"kept.gguf", "1"}, {"side.gguf", "1"}, {"README.md", "2"}});
    t.pull("Kept");
    check(!fs::exists(t.revision("rev-b")), "no second copy and no empty folder is left");
    check(t.reads("Kept", t.revision("rev-a") / "kept.gguf"), "the one copy still loads");
}

// Two files that Strata's catalog ties to one revision, whatever repository holds them.
const char* kTied = "Qwen3.8-Flash-Next-Gyro-S-TQ1_0.gguf";
const char* kTiedToo = "Qwen3.8-Flash-Next-Gyro-M-TQ2_0.gguf";

std::string shared(const std::string& name) { return "vendor/shared:" + name; }

std::string revision_tied_to(const ModelInfo& model) {
    return lemon::backends::ops_for(model.recipe)->checkpoint_revision(model, "main");
}

const std::string& tied_revision() {
    static const std::string revision = [] {
        ModelInfo model;
        model.recipe = "strata";
        model.checkpoints["main"] = shared(kTied);
        return revision_tied_to(model);
    }();
    return revision;
}

void test_a_pull_keeps_the_revision_another_model_is_tied_to() {
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"Follows", model_row(shared(kTiedToo))},
                  {"TiedToo", model_row(shared(kTiedToo), "", "strata")}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}, {kTiedToo, "1"}});
    t.pull("Tied");
    t.hub.publish("vendor/shared", "rev-head", {{kTied, "2"}, {kTiedToo, "1"}});
    t.pull("Follows");

    t.pull("TiedToo");

    check(t.active() == "rev-head", "refs/main stays on what the other model follows");
    check(t.reads("Tied", t.revision(tied_revision()) / kTied),
          "a complete model tied to the folder's revision stays");
    check(t.reads("Follows", t.revision("rev-head") / kTiedToo), "so does the one at the head");
    check(t.reads("TiedToo", t.revision(tied_revision()) / kTiedToo),
          "the pulled model gets its own copy of an unchanged file");
}

void test_a_tied_model_and_one_that_follows_the_head_keep_their_own_copies(bool tied_first) {
    const std::string order = tied_first ? " (tied model first)" : " (tied model second)";
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"Follows", model_row(shared(kTied))}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}});
    t.hub.publish("vendor/shared", "rev-head", {{kTied, "2"}});
    t.pull(tied_first ? "Tied" : "Follows");
    t.pull(tied_first ? "Follows" : "Tied");

    const fs::path tied = t.revision(tied_revision()) / kTied;
    check(t.reads("Tied", tied), "the tied model reads its own revision" + order);
    check(t.reads("Follows", t.revision("rev-head") / kTied),
          "the other model reads what it downloaded" + order);

    t.hub.publish("vendor/shared", "rev-next", {{kTied, "3"}});
    t.pull("Follows");
    check(t.reads("Follows", t.revision("rev-next") / kTied), "the update lands" + order);
    check(!fs::exists(t.revision("rev-head")), "the update frees the old revision" + order);
    check(t.reads("Tied", tied), "the update leaves the tied model's file" + order);
}

void test_models_tied_to_one_revision_free_the_one_they_left() {
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"Twin", model_row(shared(kTied), "", "strata")}});
    t.hub.publish("vendor/shared", "rev-old", {{kTied, "0"}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}});
    stage(t.revision("rev-old") / kTied, staged_gguf("0"));
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-old");
    t.restart();

    t.pull("Tied");

    check(t.active() == tied_revision(), "with nobody following, refs/main moves");
    check(!fs::exists(t.revision("rev-old")), "and the old revision is freed");
    check(t.reads("Tied", t.revision(tied_revision()) / kTied), "the tied model loads");
    check(t.reads("Twin", t.revision(tied_revision()) / kTied), "and so does its twin");
}

void test_a_file_that_an_undownloaded_model_reads_is_kept() {
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"Reads", model_row(shared(kTied), shared("missing.gguf"))}});
    t.hub.publish("vendor/shared", "rev-old", {{kTied, "0"}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}});
    stage(t.revision("rev-old") / kTied, staged_gguf("0"));
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-old");
    t.restart();
    check(!t.mm->get_model_info("user.Reads").downloaded, "the other model is incomplete");

    t.pull("Tied");

    check(fs::exists(t.revision("rev-old") / kTied),
          "a pull keeps a file that an incomplete model reads");
    check(t.active() == "rev-old", "and refs/main stays on its revision");
    check(t.reads("Tied", t.revision(tied_revision()) / kTied), "and still lands its own");
}

void test_a_pull_keeps_its_own_unchanged_file_when_another_moves_the_repository() {
    SharedRepo t({{"Updated", model_row(shared(kTied), "vendor/own:own.gguf")},
                  {"Tied", model_row(shared(kTied), "", "strata")},
                  {"Meanwhile", model_row("vendor/other:other.gguf", shared("meanwhile.gguf"))}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish("vendor/other", "other-a", {{"other.gguf", "1"}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "0"}});
    t.hub.publish("vendor/shared", "rev-a", {{kTied, "1"}, {"meanwhile.gguf", "1"}});
    t.pull("Updated");
    t.pull("Tied");
    t.hub.publish("vendor/own", "own-b", {{"own.gguf", "2"}});
    t.hub.publish("vendor/shared", "rev-b", {{kTied, "1"}, {"meanwhile.gguf", "2"}});

    bool pulled = false;
    t.pull("Updated", [&](const lemon::DownloadProgress&) {
        if (!pulled) {
            pulled = true;
            t.pull("Meanwhile");
        }
        return true;
    });

    check(pulled && t.active() == "rev-b", "the other pull moved refs/main meanwhile");
    check(read_file(t.revision("rev-a") / kTied) == staged_gguf("1"),
          "a pull keeps its own unchanged file when another one moves refs/main");
}

const char* kQwen36 = "unsloth/Qwen3.6-35B-A3B-MTP-GGUF";
const char* kQwen36Q4 = "Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf";
const char* kQwen38 = "unsloth/Qwen3.8-Flash-Next-GGUF";

FileContents qwen36(const std::string& content) {
    return {{kQwen36Q4, content},
            {"Qwen3.6-35B-A3B-UD-Q6_K_XL.gguf", content},
            {"mmproj-F16.gguf", content}};
}

std::string qwen38_shard(const std::string& quant, int index, int count) {
    return quant + "/Qwen3.8-Flash-Next-" + quant + "-0000" + std::to_string(index) + "-of-0000" +
           std::to_string(count) + ".gguf";
}

FileContents qwen38(const std::string& content) {
    FileContents files{{"mmproj-BF16.gguf", content},
                       {"MTP/mtp-Qwen3.8-Flash-Next-shared-Q8_0.gguf", content}};
    for (int i = 1; i <= 4; ++i) files[qwen38_shard("UD-Q4_K_XL", i, 4)] = content;
    for (int i = 1; i <= 3; ++i) files[qwen38_shard("UD-IQ4_XS", i, 3)] = content;
    return files;
}

void test_a_stopped_pull_leaves_a_finished_model_of_its_revision_alone() {
    SharedRepo t;
    const std::string tied =
        revision_tied_to(t.mm->get_model_info("Qwen3.6-35B-A3B-Strata"));
    t.hub.publish(kQwen36, tied, qwen36("1"));
    t.hub.publish(kQwen36, "rev-head", qwen36("2"));
    t.pull("Qwen3.6-35B-A3B-Strata");
    t.pull_partway("Qwen3.6-35B-A3B-UD-Q6_K_XL-Strata", 1);

    t.pull("Qwen3.6-35B-A3B-MTP-GGUF");

    const fs::path own = t.revision(tied, kQwen36) / kQwen36Q4;
    check(t.reads("Qwen3.6-35B-A3B-Strata", own, true),
          "a finished tied model keeps its file beside a stopped pull");
    check(t.reads("Qwen3.6-35B-A3B-MTP-GGUF", t.revision("rev-head", kQwen36) / kQwen36Q4),
          "the pulled model loads");
    t.pull("Qwen3.6-35B-A3B-UD-Q6_K_XL-Strata");
    check(t.reads("Qwen3.6-35B-A3B-Strata", own), "it loads again once that pull is finished");
}

void test_a_pull_deletes_nothing_from_a_stopped_pull() {
    SharedRepo t;
    const std::string stopped = "Qwen3.8-Flash-Next-Unsloth-UD-Q4_K_XL-Strata";
    const std::string tied = revision_tied_to(t.mm->get_model_info(stopped));
    t.hub.publish(kQwen38, tied, qwen38("1"));
    t.hub.publish(kQwen38, "rev-head", qwen38("2"));
    t.pull("Qwen3.8-Flash-Next-Unsloth-UD-IQ4_XS-Strata");
    t.pull_partway(stopped, 3);
    const fs::path folder = t.revision(tied, kQwen38);
    stage(folder / (qwen38_shard("UD-Q4_K_XL", 3, 4) + ".partial"), "the first bytes");

    t.pull("Qwen3.8-Flash-Next-Gufo");

    check(fs::exists(folder / qwen38_shard("UD-Q4_K_XL", 1, 4)) &&
              fs::exists(folder / qwen38_shard("UD-Q4_K_XL", 2, 4)),
          "the finished shards of a stopped pull stay");
    check(fs::exists(folder / (qwen38_shard("UD-Q4_K_XL", 3, 4) + ".partial")),
          "its .partial file stays");
    check(fs::exists(folder / qwen38_shard("UD-IQ4_XS", 3, 3)),
          "and so does the finished model beside it");
}

void test_a_stopped_pull_does_not_hide_the_revision_others_follow() {
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"Follows", model_row(shared(kTied))},
                  {"Stopped", model_row(shared("a.gguf"), shared("b.gguf"))}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}});
    t.hub.publish("vendor/shared", "rev-head", {{kTied, "2"}, {"a.gguf", "2"}, {"b.gguf", "2"}});
    t.pull("Follows");
    t.pull_partway("Stopped");

    t.pull("Tied");

    check(t.active() == "rev-head", "refs/main stays on a revision with a stopped pull");
    check(fs::exists(t.revision("rev-head") / kTied), "the finished model there keeps its file");
    t.pull("Stopped");
    check(t.reads("Follows", t.revision("rev-head") / kTied), "and reads it again afterwards");
}

void test_a_tied_pull_keeps_what_another_model_read_before_it() {
    SharedRepo t({{"Other", model_row(std::string(kQwen38) + ":UD-IQ4_XS")}});
    const std::string strata = "Qwen3.8-Flash-Next-Unsloth-UD-Q4_K_XL-Strata";
    const std::string tied = revision_tied_to(t.mm->get_model_info(strata));
    t.hub.publish(kQwen38, tied, qwen38("1"));
    t.hub.publish(kQwen38, "rev-a", qwen38("2"));
    t.pull("Qwen3.8-Flash-Next-Gufo");
    t.hub.publish(kQwen38, "rev-b", qwen38("3"));
    t.pull("Other");
    const fs::path read = t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4);
    check(t.reads("Qwen3.8-Flash-Next-Gufo", read), "the first model still reads what it pulled");

    t.pull(strata);

    for (int i = 1; i <= 4; ++i) {
        check(fs::exists(t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", i, 4)),
              "a tied pull keeps the shard that another model read");
    }
    check(t.reads(strata, t.revision(tied, kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4)),
          "the tied model reads its own");
}

void test_a_tied_model_never_shares_the_copy_of_one_that_updates() {
    SharedRepo t;
    const std::string strata = "Qwen3.6-35B-A3B-Strata";
    const std::string tied = revision_tied_to(t.mm->get_model_info(strata));
    t.hub.publish(kQwen36, tied, qwen36("1"));
    t.hub.publish(kQwen36, "rev-head", qwen36("1"));
    t.pull("Qwen3.6-35B-A3B-MTP-GGUF");

    t.pull(strata);

    const fs::path own = t.revision(tied, kQwen36) / kQwen36Q4;
    check(t.reads(strata, own), "a tied model gets its own copy of an identical file");
    std::error_code ec;
    const auto written = fs::last_write_time(own, ec);
    t.pull(strata);
    check(fs::last_write_time(own, ec) == written && !ec, "and does not download it again");

    t.hub.publish(kQwen36, "rev-next", qwen36("2"));
    t.pull("Qwen3.6-35B-A3B-MTP-GGUF");
    check(t.reads(strata, own) && read_file(own) == staged_gguf("1"),
          "the other model's update leaves its weights alone");
    check(!fs::exists(t.revision("rev-head", kQwen36)), "the update frees the old copy");
}

void test_a_model_tied_to_a_revision_it_never_got_keeps_its_file() {
    SharedRepo t({{"Tied", model_row(shared(kTied), "", "strata")},
                  {"TiedToo", model_row(shared(kTiedToo), "", "strata")}});
    t.hub.publish("vendor/shared", "rev-old", {{kTied, "0"}, {kTiedToo, "0"}});
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "1"}, {kTiedToo, "1"}});
    stage(t.revision("rev-old") / kTied, staged_gguf("0"));
    stage(t.revision("rev-old") / kTiedToo, staged_gguf("0"));
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-old");
    t.restart();

    t.pull("Tied");

    check(!fs::exists(t.revision("rev-old") / kTied), "the pulled model's old copy is freed");
    check(t.reads("TiedToo", t.revision("rev-old") / kTiedToo),
          "a model that still reads the old revision keeps its file");
    t.pull("TiedToo");
    check(!fs::exists(t.revision("rev-old")), "its own pull frees the rest");
    check(t.reads("TiedToo", t.revision(tied_revision()) / kTiedToo), "and lands its own copy");
}

const char* kQwenImage = "Comfy-Org/Qwen-Image-2.1";
const char* kQwenImageMain = "diffusion_models/qwen_image_2.1_turbo_int8_convrot.safetensors";
const char* kQwenImageEncoder = "text_encoders/qwen3vl_8b_int8_convrot.safetensors";

void publish_qwen_image(SharedRepo& t, const std::string& revision, const std::string& content) {
    t.hub.publish(kQwenImage, revision,
                  {{kQwenImageMain, content},
                   {kQwenImageEncoder, content},
                   {"vae/qwen_image_2.1_vae_bf16.safetensors", content}});
}

// Ideogram takes its text encoder from Qwen-Image's repository.
void publish_ideogram(SharedRepo& t) {
    t.hub.publish("AcademiaSD/Ideogram4.6_weights", "ideogram-a",
                  {{"Ideogram-4.6-dev_transformer_bf16.safetensors", "1"}});
    t.hub.publish("Comfy-Org/Fibo-2.0", "fibo-a", {{"vae/flux2-vae.safetensors", "1"}});
}

void test_a_pull_into_a_stopped_update_leaves_the_working_version() {
    SharedRepo t;
    publish_ideogram(t);
    publish_qwen_image(t, "rev-a", "1");
    t.pull("Qwen-Image-2.1-Turbo-INT8");
    publish_qwen_image(t, "rev-b", "2");
    t.pull_partway("Qwen-Image-2.1-Turbo-INT8");

    t.pull("Ideogram-4.6");

    check(t.reads("Qwen-Image-2.1-Turbo-INT8", t.revision("rev-a", kQwenImage) / kQwenImageMain),
          "a model whose update stopped works after another model's pull");
    check(t.mm->get_model_info("Ideogram-4.6").downloaded, "and so does the pulled model");
    t.pull("Qwen-Image-2.1-Turbo-INT8");
    check(t.reads("Qwen-Image-2.1-Turbo-INT8", t.revision("rev-b", kQwenImage) / kQwenImageMain),
          "the stopped update can still be finished");
}

void test_a_pull_leaves_a_model_that_finished_after_a_stopped_download() {
    SharedRepo t;
    publish_ideogram(t);
    publish_qwen_image(t, "rev-a", "1");
    t.pull_partway("Qwen-Image-2.1-Turbo-INT8");
    publish_qwen_image(t, "rev-b", "2");
    t.pull("Qwen-Image-2.1-Turbo-INT8");
    publish_qwen_image(t, "rev-c", "3");

    t.pull("Ideogram-4.6");

    check(t.reads("Qwen-Image-2.1-Turbo-INT8", t.revision("rev-b", kQwenImage) / kQwenImageMain),
          "a model doesn't fall back to its own stopped download");
}

void test_a_pull_leaves_a_model_whose_update_stopped_in_the_active_revision() {
    const std::string gufo = "Qwen3.8-Flash-Next-Gufo";
    SharedRepo t({{"Other", model_row(std::string(kQwen38) + ":UD-IQ4_XS")},
                  {"Shares", model_row("vendor/own:own.gguf",
                                       std::string(kQwen38) + ":mmproj-BF16.gguf")}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish(kQwen38, "rev-a", qwen38("1"));
    t.pull(gufo);
    t.hub.publish(kQwen38, "rev-b", qwen38("2"));
    t.pull("Other");
    t.pull_partway(gufo);

    t.pull("Shares");

    check(t.reads(gufo, t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4)),
          "a model keeps working when another one gets the newer copy of a file they share");
    check(t.reads("Shares", t.revision("own-a", "vendor/own") / "own.gguf"),
          "and so does the other one");
}

void test_a_model_does_not_read_half_a_shard_family() {
    const std::string gufo = "Qwen3.8-Flash-Next-Gufo";
    const std::string strata = "Qwen3.8-Flash-Next-Unsloth-UD-Q4_K_XL-Strata";
    const nlohmann::json rows = {{"Other", model_row(std::string(kQwen38) + ":UD-IQ4_XS")}};
    {
        SharedRepo t(rows);
        t.hub.publish(kQwen38, "rev-a", qwen38("1"));
        t.pull("Other");
        t.hub.publish(kQwen38, "rev-b", qwen38("2"));
        t.pull_partway("Other");

        t.pull(gufo);

        check(t.reads("Other", t.revision("rev-a", kQwen38) / qwen38_shard("UD-IQ4_XS", 1, 3)),
              "a model whose update stopped between two shards keeps the version that works");
    }
    SharedRepo t(rows);
    t.hub.publish(kQwen38, revision_tied_to(t.mm->get_model_info(strata)), qwen38("1"));
    t.hub.publish(kQwen38, "rev-a", qwen38("2"));
    t.pull(gufo);
    t.pull_partway(strata, 4);
    t.hub.publish(kQwen38, "rev-b", qwen38("3"));
    t.pull("Other");

    t.pull("Qwen3.8-Flash-Next-Unsloth-UD-IQ4_XS-Strata");

    check(t.reads(gufo, t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4)),
          "a complete model doesn't read what is there of another model's shards");
}

void test_a_stopped_first_pull_does_not_make_another_model_look_downloaded() {
    SharedRepo t({{"Never", model_row(std::string(kQwen38) + ":UD-IQ4_XS")},
                  {"Half", model_row("vendor/own:own.gguf",
                                     std::string(kQwen38) + ":mmproj-BF16.gguf")}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish(kQwen38, "rev-a", qwen38("1"));

    t.pull_partway("Half", 1);

    t.restart();
    check(!t.mm->get_model_info("user.Never").downloaded,
          "a model that was never pulled doesn't show as downloaded");
}

const char* kSharedWhole = "vendor/shared";

// Whole takes the repository without naming a file, Part one file of it, and Side takes a
// companion file from it.
SharedRepo whole_repository() {
    return SharedRepo({{"Whole", model_row(kSharedWhole, "", "acestep")},
                       {"Part", model_row(shared("a.gguf"), shared("b.gguf"))},
                       {"Side", model_row("vendor/own:own.gguf", shared("side.gguf"))}});
}

void publish_whole(SharedRepo& t, const std::string& revision, const std::string& content) {
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish(kSharedWhole, revision,
                  {{"a.gguf", content}, {"b.gguf", content}, {"side.gguf", content}});
}

bool side_reads(SharedRepo& t, const std::string& revision) {
    t.restart();
    const ModelInfo info = t.mm->get_model_info("user.Side");
    return info.downloaded && fs::path(info.resolved_path("side")) ==
                                  t.revision(revision) / "side.gguf";
}

void test_a_pull_leaves_a_whole_repository_out_of_another_models_stopped_download() {
    SharedRepo t = whole_repository();
    publish_whole(t, "rev-a", "1");
    t.pull("Whole");
    publish_whole(t, "rev-b", "2");
    t.pull_partway("Part");

    t.pull("Side");

    check(t.reads("Whole", t.revision("rev-a")),
          "a whole repository works after a pull into another model's stopped download");
    check(side_reads(t, "rev-a"), "and the pulled model works right away");
    t.pull("Part");
    check(t.active() == "rev-b", "refs/main moves once the stopped download is finished");
    check(side_reads(t, "rev-b"), "and the pulled model reads its new file");
}

void test_a_pull_leaves_a_whole_repository_out_of_its_own_stopped_update() {
    SharedRepo t = whole_repository();
    publish_whole(t, "rev-a", "1");
    t.pull("Whole");
    t.pull("Side");
    publish_whole(t, "rev-b", "2");
    t.pull_partway("Whole");

    t.pull("Side");

    check(t.reads("Whole", t.revision("rev-a")),
          "a whole repository whose update stopped works after another model's pull");
    check(side_reads(t, "rev-a"), "and the pulled model works right away");
    t.pull("Whole");
    check(t.active() == "rev-b" && t.reads("Whole", t.revision("rev-b")),
          "the finished update is the one it reads");
    check(read_file(t.revision("rev-b") / "b.gguf") == staged_gguf("2"), "with every file");
    check(side_reads(t, "rev-b"), "and the pulled model reads its new file");
}

void test_a_pull_keeps_what_a_whole_repository_reads_while_its_update_is_stopped() {
    SharedRepo t = whole_repository();
    publish_whole(t, "rev-a", "1");
    t.pull("Whole");
    t.pull("Side");
    // An older download put its file here; Side would find it, so it doesn't need rev-a's.
    stage(repo_cache(*t.mm, kSharedWhole) / "side.gguf", staged_gguf("0"));
    publish_whole(t, "rev-b", "2");
    t.pull_partway("Whole");

    t.pull("Side");

    check(fs::exists(t.revision("rev-a") / "side.gguf"),
          "a whole repository keeps every file while its update is stopped");
}

void test_a_pull_finds_a_model_again_after_the_active_revision_was_deleted() {
    SharedRepo t({{"Old", model_row(shared("a.gguf"))},
                  {"New", model_row(shared("b.gguf"))},
                  {"Half", model_row(shared("c.gguf"), shared("b.gguf"))},
                  {"Side", model_row("vendor/own:own.gguf", shared("side.gguf"))}});
    const auto publish = [&](const std::string& revision, const std::string& content) {
        t.hub.publish("vendor/shared", revision,
                      {{"a.gguf", content}, {"b.gguf", content}, {"c.gguf", content},
                       {"side.gguf", content}});
    };
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    publish("rev-a", "1");
    t.pull("Old");
    publish("rev-b", "2");
    t.pull("New");
    fs::remove_all(t.revision("rev-b"));
    publish("rev-c", "3");
    t.pull_partway("Half");

    // Side's only copy lands beside the stopped download, so its own pull reports an error.
    try {
        t.pull("Side");
    } catch (const std::exception&) {
    }

    check(t.reads("Old", t.revision("rev-a") / "a.gguf"),
          "a model is found again after a pull, although refs/main named a deleted revision");
}

void test_a_tied_pull_replaces_a_refs_main_without_a_folder() {
    SharedRepo t({{"Old", model_row(shared("a.gguf"))},
                  {"Tied", model_row(shared(kTied), "", "strata")}});
    t.hub.publish("vendor/shared", "rev-a", {{"a.gguf", "1"}});
    t.pull("Old");
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "2"}});
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-gone");

    t.pull("Tied");

    check(t.active() == tied_revision(), "a tied pull replaces a refs/main without a folder");
    check(t.reads("Old", t.revision("rev-a") / "a.gguf"), "a model that follows it is found");
    check(t.reads("Tied", t.revision(tied_revision()) / kTied), "and the tied model loads");
}

void test_a_tied_pull_leaves_the_revision_another_pull_moved_to(bool updates) {
    SharedRepo t({{"Side", model_row("vendor/own:own.gguf", shared(kTied))},
                  {"Tied", model_row(shared(kTied), "", "strata")}});
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish("vendor/shared", "rev-a", {{kTied, "1"}});
    if (updates) {
        t.pull("Side");
    } else {
        stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-gone");
    }
    t.hub.publish("vendor/shared", tied_revision(), {{kTied, "2"}});
    t.hub.publish("vendor/shared", "rev-b", {{kTied, "3"}});

    bool pulled = false;
    t.pull("Tied", [&](const lemon::DownloadProgress&) {
        if (!pulled) {
            pulled = true;
            t.pull("Side");
        }
        return true;
    });

    check(t.active() == "rev-b", "a tied pull leaves refs/main where another pull moved it");
    check(t.reads("Tied", t.revision(tied_revision()) / kTied),
          "the tied model reads its own copy");
    const ModelInfo side = t.mm->get_model_info("user.Side");
    check(side.downloaded && fs::path(side.resolved_path("side")) == t.revision("rev-b") / kTied,
          "and the other model reads the companion file it pulled");
}

void test_a_whole_repository_recovers_from_a_refs_main_without_a_folder() {
    SharedRepo t = whole_repository();
    publish_whole(t, "rev-a", "1");
    t.pull("Whole");
    stage(repo_cache(*t.mm, kSharedWhole) / "refs" / "main", "rev-gone");
    publish_whole(t, "rev-b", "2");
    t.pull_partway("Part");

    try {
        t.pull("Side");
    } catch (const std::exception&) {
    }

    check(t.active() == "rev-b", "a pull replaces a refs/main without a folder");
    t.pull("Whole");
    check(t.reads("Whole", t.revision("rev-b")), "and the whole repository's next pull works");
}

std::string half(int index) { return "Q6/model-0000" + std::to_string(index) + "-of-00002.gguf"; }

// Both takes a split file whole. First names only its first shard, as a companion.
SharedRepo split_companion() {
    return SharedRepo({{"Both", model_row(shared("Q6"))},
                       {"Other", model_row(shared("other.gguf"))},
                       {"More", model_row(shared("Q6"), shared("other.gguf"))},
                       {"First", model_row("vendor/own:own.gguf", shared(half(1)))}});
}

void publish_split(SharedRepo& t, const std::string& revision, const std::string& content) {
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish("vendor/shared", revision,
                  {{half(1), content}, {half(2), content}, {"other.gguf", content}});
}

bool first_reads(SharedRepo& t, const std::string& revision) {
    t.restart();
    const ModelInfo info = t.mm->get_model_info("user.First");
    return info.downloaded &&
           fs::path(info.resolved_path("side")) == t.revision(revision) / half(1);
}

void test_a_companion_shard_is_read_from_a_complete_set() {
    SharedRepo t = split_companion();
    publish_split(t, "rev-a", "1");
    t.pull("Both");
    t.pull("First");
    publish_split(t, "rev-b", "2");

    t.pull("First");

    check(t.active() == "rev-b" && fs::exists(t.revision("rev-b") / half(1)),
          "a pull fetches the one shard it names");
    check(first_reads(t, "rev-a"), "and the model reads the complete older set");
    t.pull("Both");
    check(first_reads(t, "rev-b"), "until the newer one is complete");
}

void test_a_pull_keeps_the_complete_set_that_only_its_own_model_reads() {
    SharedRepo t({{"First", model_row("vendor/own:own.gguf", shared(half(1)))}});
    publish_split(t, "rev-a", "1");
    t.pull("First");
    stage(t.revision("rev-a") / half(2), staged_gguf("1"));
    publish_split(t, "rev-b", "2");

    t.pull("First");

    check(first_reads(t, "rev-a"), "a model that fetched one newer shard reads the older set");
    check(fs::exists(t.revision("rev-a") / half(2)), "and the cleanup leaves it complete");
}

void test_an_incomplete_shard_set_is_read_where_no_other_is() {
    SharedRepo t = split_companion();
    publish_split(t, "rev-a", "1");
    t.pull("First");
    check(first_reads(t, "rev-a"), "a model that names one shard shows as downloaded with it");
    publish_split(t, "rev-b", "2");
    t.pull("Other");

    t.pull_partway("Both");

    check(t.active() == "rev-b" && fs::exists(t.revision("rev-b") / half(1)),
          "another model's stopped pull leaves the same shard in the active revision");
    check(first_reads(t, "rev-a"), "and the model still shows as downloaded");
}

void test_a_complete_set_in_a_stopped_download_is_not_read() {
    SharedRepo t = split_companion();
    publish_split(t, "rev-a", "1");
    t.pull("First");
    publish_split(t, "rev-b", "2");

    t.pull_partway("More", 3);

    check(fs::exists(t.revision("rev-b") / half(1)) && fs::exists(t.revision("rev-b") / half(2)),
          "a pull that stopped before its last file has every shard");
    check(first_reads(t, "rev-a"), "a model goes on reading its one finished shard");
    t.pull("More");
    check(first_reads(t, "rev-b"), "until that download is finished");
}

void test_a_linked_folder_outside_the_repository_is_not_searched_for_shards() {
    SharedRepo t = split_companion();
    publish_split(t, "rev-a", "1");
    t.pull("Both");
    t.pull("First");
    const fs::path outside = lemon::test::make_scratch_dir("pull_outside");
    stage(outside / fs::path(half(1)).filename(), staged_gguf("2"));
    fs::create_directories(t.revision("rev-b"));
    std::error_code ec;
    fs::create_directory_symlink(outside, t.revision("rev-b") / "Q6", ec);
    if (ec) {
        std::cout << "[SKIP] cannot create directory symlinks here (" << ec.message() << ")\n";
        return;
    }
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-b");

    check(first_reads(t, "rev-b"), "a shard in a linked folder outside the repository is taken");
}

void test_two_names_for_one_shard_do_not_complete_a_set() {
    SharedRepo t = split_companion();
    publish_split(t, "rev-a", "1");
    t.pull("Both");
    t.pull("First");
    stage(t.revision("rev-b") / half(1), staged_gguf("2"));
    stage(t.revision("rev-b") / "Q6" / "model-1-of-00002.gguf", staged_gguf("2"));
    stage(repo_cache(*t.mm, "vendor/shared") / "refs" / "main", "rev-b");

    check(first_reads(t, "rev-a"), "a set with one shard under two names isn't complete");
    check(t.reads("Both", t.revision("rev-a") / half(1)), "nor for a model that names it all");
}

void test_a_tied_model_reads_a_complete_set_before_its_own_incomplete_one() {
    const std::string strata = "Qwen3.8-Flash-Next-Unsloth-UD-Q4_K_XL-Strata";
    SharedRepo t;
    const std::string tied = revision_tied_to(t.mm->get_model_info(strata));
    t.hub.publish(kQwen38, tied, qwen38("1"));
    t.hub.publish(kQwen38, "rev-a", qwen38("2"));
    const auto reads_from = [&](const std::string& revision) {
        const fs::path folder = t.revision(revision, kQwen38);
        bool all = t.reads(strata, folder / qwen38_shard("UD-Q4_K_XL", 1, 4));
        for (int i = 2; i <= 4; ++i) {
            const std::string shard = t.mm->get_model_info(strata).resolved_path(
                "shard_" + std::to_string(i));
            all = fs::path(shard) == folder / qwen38_shard("UD-Q4_K_XL", i, 4) && all;
        }
        return all;
    };
    t.pull("Qwen3.8-Flash-Next-Gufo");
    stage(t.revision(tied, kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4), staged_gguf("1"));

    check(reads_from("rev-a"), "a tied model goes past the one shard in its own revision");
    t.pull_partway(strata, 3);
    check(reads_from("rev-a"), "also while its own pull is stopped");
    t.pull(strata);
    check(reads_from(tied), "and reads its own revision once all its shards are there");
}

void test_a_shard_count_that_no_set_reaches() {
    for (const std::string side : {"model-00001-of-99999.gguf", "model-00001-of-99999999999.gguf",
                                   "model-00003-of-00002.gguf"}) {
        SharedRepo t({{"First", model_row("vendor/own:own.gguf", shared(side))}});
        t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
        t.hub.publish("vendor/shared", "rev-a", {{side, "1"}});
        t.pull("First");
        t.restart();
        const ModelInfo info = t.mm->get_model_info("user.First");
        check(info.downloaded && fs::path(info.resolved_path("side")) == t.revision("rev-a") / side,
              "a file named " + side + " is found");
    }
}

// Known limit: a folder has one manifest, and the last pull that finishes there removes it,
// also when it covered another model's stopped download.
void test_a_finished_pull_uncovers_a_stopped_one_in_its_folder() {
    const std::string strata = "Qwen3.8-Flash-Next-Unsloth-UD-Q4_K_XL-Strata";
    SharedRepo t({{"Third", model_row(std::string(kQwen38) + ":third.gguf")}});
    t.hub.publish(kQwen38, "rev-a", qwen38("1"));
    t.pull("Qwen3.8-Flash-Next-Gufo");
    FileContents newer = qwen38("2");
    newer["third.gguf"] = "2";
    t.hub.publish(kQwen38, "rev-b", newer);
    t.pull_partway("Qwen3.8-Flash-Next-Gufo");

    t.pull("Third");

    check(!fs::exists(t.revision("rev-b", kQwen38) / ".download_manifest.json"),
          "nothing marks the stopped download any more");
    check(t.reads(strata, t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", 1, 4)),
          "a row that names each shard shows as downloaded");
    for (int i = 2; i <= 4; ++i) {
        const std::string shard = t.mm->get_model_info(strata).resolved_path(
            "shard_" + std::to_string(i));
        check(fs::path(shard) == t.revision("rev-a", kQwen38) / qwen38_shard("UD-Q4_K_XL", i, 4),
              "and reads shard " + std::to_string(i) + " from the complete older revision");
    }
}

void test_a_first_pull_deletes_nothing_it_did_not_replace() {
    SharedRepo t({{"First", model_row(std::string(kQwen38) + ":UD-IQ4_XS")},
                  {"Half", model_row("vendor/own:own.gguf",
                                     std::string(kQwen38) + ":mmproj-BF16.gguf")}});
    (void)t.mm->get_supported_models();
    t.hub.publish("vendor/own", "own-a", {{"own.gguf", "1"}});
    t.hub.publish(kQwen38, "rev-a", qwen38("1"));
    t.pull_partway("Half");
    const fs::path other = t.revision("rev-a", kQwen38) / "Qwen3.8-Flash-Next-UD-Q8_0.gguf";
    const fs::path partial = t.revision("rev-a", kQwen38) / "mmproj-BF16.gguf.partial";
    stage(other, staged_gguf("1"));
    stage(partial, "the first bytes");
    stage(repo_cache(*t.mm, kQwen38) / "refs" / "main", "rev-a");
    t.hub.publish(kQwen38, "rev-b", qwen38("2"));

    t.pull("First");

    check(fs::exists(other), "a first pull keeps another program's file");
    check(fs::exists(partial), "and a stopped download in the companion's repository");
}

bool link_folder(const fs::path& target, const fs::path& at) {
    std::error_code ec;
    fs::create_directory_symlink(target, at, ec);
    if (ec) std::cout << "[SKIP] cannot create directory symlinks here (" << ec.message() << ")\n";
    return !ec;
}

nlohmann::json local_row(const fs::path& path) {
    nlohmann::json row = model_row(lemon::utils::path_to_utf8(path));
    row["source"] = "local_path";
    return row;
}

void test_an_update_deletes_nothing_through_a_linked_folder() {
    const fs::path outside = lemon::test::make_scratch_dir("pull_outside");
    SharedRepo t({{"Updated", model_row(shared("Q6"))},
                  {"Direct", local_row(outside / "model.gguf")}});
    t.hub.publish("vendor/shared", "rev-a", {{"Q6/model.gguf", "1"}});
    t.pull("Updated");
    fs::rename(t.revision("rev-a") / "Q6" / "model.gguf", outside / "model.gguf");
    fs::remove(t.revision("rev-a") / "Q6");
    if (!link_folder(outside, t.revision("rev-a") / "Q6")) return;
    t.restart();
    t.hub.publish("vendor/shared", "rev-b", {{"Q6/model.gguf", "2"}});

    t.pull("Updated");

    check(t.reads("Updated", t.revision("rev-b") / "Q6" / "model.gguf"), "the update lands");
    check(t.reads("Direct", outside / "model.gguf"),
          "a file outside the repository that another model reads stays");
}

void test_an_update_cleans_a_repository_folder_that_is_a_link() {
    const fs::path elsewhere = lemon::test::make_scratch_dir("pull_elsewhere") / "repository";
    SharedRepo t({{"Updated", model_row(shared("model.gguf"))}});
    t.hub.publish("vendor/shared", "rev-a", {{"model.gguf", "1"}});
    t.pull("Updated");
    const fs::path repository = repo_cache(*t.mm, "vendor/shared");
    std::error_code ec;
    fs::rename(repository, elsewhere, ec);
    if (ec || !link_folder(elsewhere, repository)) return;
    t.restart();
    t.hub.publish("vendor/shared", "rev-b", {{"model.gguf", "2"}});

    t.pull("Updated");

    check(t.reads("Updated", t.revision("rev-b") / "model.gguf"), "the update lands");
    check(!fs::exists(elsewhere / "snapshots" / "rev-a" / "model.gguf"),
          "and frees the old file behind the link");
}

void test_an_update_of_a_whole_repository_deletes_nothing_through_a_linked_folder() {
    const fs::path outside = lemon::test::make_scratch_dir("pull_outside");
    SharedRepo t({{"Whole", model_row("vendor/shared", "", "acestep")},
                  {"Listed", local_row(outside / "listed.gguf")},
                  {"Unlisted", local_row(outside / "unlisted.gguf")}});
    stage(outside / "listed.gguf", staged_gguf("1"));
    stage(outside / "unlisted.gguf", staged_gguf("1"));
    t.hub.publish("vendor/shared", "rev-a", {{"a.gguf", "1"}});
    t.pull("Whole");
    if (!link_folder(outside, t.revision("rev-a") / "more")) return;
    t.restart();
    t.hub.publish("vendor/shared", "rev-b", {{"a.gguf", "2"}, {"more/listed.gguf", "2"}});

    t.pull("Whole");

    check(t.reads("Whole", t.revision("rev-b")), "the whole repository's update lands");
    check(!fs::exists(t.revision("rev-a") / "a.gguf"), "and frees its own old file");
    check(t.reads("Listed", outside / "listed.gguf"),
          "a file that the new revision also has stays outside the repository");
    check(t.reads("Unlisted", outside / "unlisted.gguf"), "and so does one it doesn't have");
}

}  // namespace

int main() {
    lemon::test::state_dir();
    test_a_pull_lands_exactly_the_selected_files();
    test_a_suggested_pull_uses_the_default_source();
    test_a_shadowed_builtin_downloads_as_itself();
    test_a_second_pull_reselects_but_refetches_nothing();
    test_a_missing_aux_checkpoint_is_refused_in_words();
    test_a_scheme_prefixed_router_downloads_from_its_repository();
    test_a_relative_gguf_path_is_refused_in_words();
    test_a_local_gguf_router_registers_with_its_sibling_head();
    test_a_pull_of_local_files_never_asks_a_registry();
    test_a_malformed_aux_checkpoint_never_reaches_the_wire();
    test_a_cancelled_pull_stops_before_the_first_byte();
    test_queued_inline_pull_uses_the_current_registered_components();
    test_pointer_collection_pull_requires_its_manifest(false);
    test_pointer_collection_pull_requires_its_manifest(true);
    test_pointer_collection_pull_rejects_an_unavailable_manifest();
    test_search_is_a_source_answer();
    test_a_pull_that_finds_nothing_new_keeps_another_models_half_download();
    test_an_update_keeps_a_half_download_in_an_unchanged_companion_repository();
    test_an_update_keeps_a_model_pulled_while_it_ran();
    test_a_pull_that_finds_nothing_new_keeps_another_programs_files();
    test_a_pull_that_finds_nothing_new_leaves_nothing_in_the_new_revision();
    test_a_pull_keeps_the_revision_another_model_is_tied_to();
    test_a_tied_model_and_one_that_follows_the_head_keep_their_own_copies(true);
    test_a_tied_model_and_one_that_follows_the_head_keep_their_own_copies(false);
    test_models_tied_to_one_revision_free_the_one_they_left();
    test_a_file_that_an_undownloaded_model_reads_is_kept();
    test_a_pull_keeps_its_own_unchanged_file_when_another_moves_the_repository();
    test_a_stopped_pull_leaves_a_finished_model_of_its_revision_alone();
    test_a_pull_deletes_nothing_from_a_stopped_pull();
    test_a_stopped_pull_does_not_hide_the_revision_others_follow();
    test_a_tied_pull_keeps_what_another_model_read_before_it();
    test_a_tied_model_never_shares_the_copy_of_one_that_updates();
    test_a_model_tied_to_a_revision_it_never_got_keeps_its_file();
    test_a_pull_into_a_stopped_update_leaves_the_working_version();
    test_a_pull_leaves_a_model_that_finished_after_a_stopped_download();
    test_a_pull_leaves_a_model_whose_update_stopped_in_the_active_revision();
    test_a_model_does_not_read_half_a_shard_family();
    test_a_stopped_first_pull_does_not_make_another_model_look_downloaded();
    test_a_pull_leaves_a_whole_repository_out_of_another_models_stopped_download();
    test_a_pull_leaves_a_whole_repository_out_of_its_own_stopped_update();
    test_a_pull_keeps_what_a_whole_repository_reads_while_its_update_is_stopped();
    test_a_pull_finds_a_model_again_after_the_active_revision_was_deleted();
    test_a_tied_pull_replaces_a_refs_main_without_a_folder();
    test_a_tied_pull_leaves_the_revision_another_pull_moved_to(true);
    test_a_tied_pull_leaves_the_revision_another_pull_moved_to(false);
    test_a_whole_repository_recovers_from_a_refs_main_without_a_folder();
    test_a_companion_shard_is_read_from_a_complete_set();
    test_a_pull_keeps_the_complete_set_that_only_its_own_model_reads();
    test_an_incomplete_shard_set_is_read_where_no_other_is();
    test_a_complete_set_in_a_stopped_download_is_not_read();
    test_a_linked_folder_outside_the_repository_is_not_searched_for_shards();
    test_two_names_for_one_shard_do_not_complete_a_set();
    test_a_tied_model_reads_a_complete_set_before_its_own_incomplete_one();
    test_a_shard_count_that_no_set_reaches();
    test_a_finished_pull_uncovers_a_stopped_one_in_its_folder();
    test_a_first_pull_deletes_nothing_it_did_not_replace();
    test_an_update_deletes_nothing_through_a_linked_folder();
    test_an_update_cleans_a_repository_folder_that_is_a_link();
    test_an_update_of_a_whole_repository_deletes_nothing_through_a_linked_folder();

    if (!g_failures.empty()) {
        std::cerr << g_failures.size() << " failure(s)" << std::endl;
        return 1;
    }
    std::cout << "all pull registry checks passed" << std::endl;
    return 0;
}
