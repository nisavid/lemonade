#include "lemon/config_file.h"
#include "lemon/model_manager.h"
#include "lemon/recipe_options.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"
#include "lemon/server/model_options.h"
#include "lemon/server/server_context.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/path_utils.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include "show_all_models.h"

namespace fs = std::filesystem;
using lemon::ModelManager;
using lemon::json;
using lemon::utils::get_resource_path;
using lemon::utils::path_from_utf8;
using lemon::utils::path_to_utf8;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static fs::path make_temp_dir() {
    fs::path dir = fs::temp_directory_path();
    dir /= "recipe_options_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    fs::create_directories(dir);
    return dir;
}

static void write_file(const fs::path& path, const std::string& contents = "data") {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << contents;
}

static json read_json(const fs::path& path) {
    if (!fs::exists(path)) return json();
    std::ifstream in(path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return json::parse(buffer.str(), nullptr, false);
}

static std::string hf_slug(const std::string& repo) {
    std::string slug = "models--";
    for (char c : repo) {
        if (c == '/') slug += "--";
        else slug += c;
    }
    return slug;
}

static void make_hf_repo(const fs::path& models_dir, const std::string& repo,
                         const std::string& snapshot, const std::string& file) {
    write_file(models_dir / hf_slug(repo) / "refs" / "main", snapshot);
    write_file(models_dir / hf_slug(repo) / "snapshots" / snapshot / file, "GGUF0123456789");
}

// A built-in name to key options against, taken from the shipped registry so the
// migration case does not depend on any particular model staying in it. Recipe
// matters: RecipeOptions keeps only the keys its recipe declares, so folding a
// saved ctx_size needs an llamacpp entry.
static std::string first_builtin_with_recipe(const std::string& want) {
    std::ifstream in(path_from_utf8(get_resource_path("resources/server_models.json")));
    std::stringstream buffer;
    buffer << in.rdbuf();
    json parsed = json::parse(buffer.str(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return {};
    for (const auto& [name, entry] : parsed.items()) {
        if (entry.is_object() && entry.value("recipe", "") == want) return name;
    }
    return {};
}

struct Fixture {
    fs::path root;
    fs::path models_dir;
    fs::path options_file;
    std::string builtin_name;
};

static Fixture create_fixture(const std::string& seeded_options = "") {
    Fixture fx;
    fx.root = make_temp_dir();
    fx.models_dir = fx.root / "hf";
    fx.options_file = fx.root / "recipe_options.json";
    fs::create_directories(fx.models_dir);

    make_hf_repo(fx.models_dir, "zzopts/zzrepo", "snap-o", "main.gguf");
    write_file(fx.root / "user_models.json",
               json{{"zz-opts",
                     json{{"checkpoint", "zzopts/zzrepo:main.gguf"}, {"recipe", "llamacpp"}}}}
                   .dump(2));

    fx.builtin_name = first_builtin_with_recipe("llamacpp");
    if (!seeded_options.empty()) write_file(fx.options_file, seeded_options);
    return fx;
}

static void use_fixture_dirs(const Fixture& fx) {
    lemon::utils::set_cache_dir(path_to_utf8(fx.root));
    lemon::utils::set_config_dir(path_to_utf8(fx.root));
    lemon::utils::set_models_dir(path_to_utf8(fx.models_dir));
}

static void test_replace_and_read_back(const Fixture& fx) {
    ModelManager manager;
    json saved = manager.replace_options(
        "user.zz-opts", json{{"ctx_size", 4096}, {"batch_size", 128}}, /*allow_backend_args=*/true);
    check("replace returns the new entry",
          saved.value("ctx_size", 0) == 4096 && saved.value("batch_size", 0) == 128);

    json on_disk = read_json(fx.options_file);
    check("replace persists under the canonical id",
          on_disk.contains("user.zz-opts") &&
              on_disk["user.zz-opts"].value("ctx_size", 0) == 4096);

    json read_back = manager.options("user.zz-opts")["saved"];
    check("read back returns only the user's own entry",
          read_back.size() == 2 && read_back.value("ctx_size", 0) == 4096);

    check("a bare name reaches the same entry",
          manager.options("zz-opts")["saved"].value("ctx_size", 0) == 4096);
    check("an unknown model has no saved entry",
          manager.options("user.zz-nothing")["saved"].empty());
}

static void test_replace_overwrites_and_empty_erases(const Fixture& fx) {
    ModelManager manager;
    manager.replace_options("user.zz-opts", json{{"ctx_size", 4096}, {"keep", 1}}, /*allow_backend_args=*/true);

    json replaced =
        manager.replace_options("user.zz-opts", json{{"ctx_size", 2048}}, /*allow_backend_args=*/true);
    check("replace discards keys the previous entry had",
          replaced.size() == 1 && replaced.value("ctx_size", 0) == 2048);

    json emptied = manager.replace_options("user.zz-opts", json::object(), /*allow_backend_args=*/true);
    check("replacing with an empty object returns an empty entry", emptied.empty());
    check("replacing with an empty object removes the row from disk",
          !read_json(fx.options_file).contains("user.zz-opts"));
}

static void test_merge_semantics(const Fixture& fx) {
    ModelManager manager;
    manager.replace_options("user.zz-opts",
                                    json{{"ctx_size", 4096}, {"batch_size", 64}}, /*allow_backend_args=*/true);

    json merged = manager.set_options("user.zz-opts", json{{"ctx_size", 8192}});
    check("merge keeps untouched keys",
          merged.value("ctx_size", 0) == 8192 && merged.value("batch_size", 0) == 64);

    json nulled = manager.set_options("user.zz-opts", json{{"batch_size", nullptr}});
    check("a null change removes just that option",
          nulled.size() == 1 && nulled.value("ctx_size", 0) == 8192 && !nulled.contains("batch_size"));

    json on_disk = read_json(fx.options_file)["user.zz-opts"];
    check("the null removal is persisted", on_disk.size() == 1 && !on_disk.contains("batch_size"));

    json all_null = manager.set_options("user.zz-opts", json{{"ctx_size", nullptr}});
    check("nulling every option yields an empty entry", all_null.empty());
    check("nulling every option removes the row from disk",
          !read_json(fx.options_file).contains("user.zz-opts"));

    json fresh = manager.set_options("user.zz-other", json{{"ctx_size", 512}});
    check("merging onto no entry creates it", fresh.value("ctx_size", 0) == 512);
}

static void test_options_reach_model_info(const Fixture& fx) {
    ModelManager manager;
    manager.replace_options("user.zz-opts", json{{"ctx_size", 3072}}, /*allow_backend_args=*/true);
    check("a saved option is visible in the model info without a rebuild",
          manager.get_model_info("user.zz-opts").recipe_options.get_option("ctx_size") == 3072);

    manager.set_options("user.zz-opts", json{{"ctx_size", 1024}});
    check("an updated option is visible in the model info",
          manager.get_model_info("user.zz-opts").recipe_options.get_option("ctx_size") == 1024);
}

// A model the cache never heard of has no info to patch, so the write must still
// persist and the cache must be rebuilt to pick the entry up.
static void test_options_for_unknown_model(const Fixture& fx) {
    ModelManager manager;
    json saved = manager.replace_options("user.zz-absent", json{{"ctx_size", 999}}, /*allow_backend_args=*/true);
    check("options for an unknown model are still written", saved.value("ctx_size", 0) == 999);
    check("options for an unknown model persist",
          read_json(fx.options_file)["user.zz-absent"].value("ctx_size", 0) == 999);
}

static void test_persistence_across_instances(const Fixture& fx) {
    {
        ModelManager manager;
        manager.replace_options("user.zz-opts", json{{"ctx_size", 7777}}, /*allow_backend_args=*/true);
    }
    ModelManager restarted;
    check("a new instance reads the saved entry",
          restarted.options("user.zz-opts")["saved"].value("ctx_size", 0) == 7777);
    check("a new instance folds the saved entry into the model info",
          restarted.get_model_info("user.zz-opts").recipe_options.get_option("ctx_size") == 7777);
}

static void test_key_migration() {
    const std::string legacy_key = first_builtin_with_recipe("llamacpp");
    const std::string written = R"({
        ")" + legacy_key + R"(": {"ctx_size": 2048},
        "user.zz-opts": {"ctx_size": 3000},
        "Stale-Built-In": {"ctx_size": 4000}
    })";
    Fixture seeded = create_fixture(written);
    use_fixture_dirs(seeded);

    ModelManager manager;
    json on_disk = read_json(seeded.options_file);
    check("a bare built-in key is rewritten with the builtin. prefix",
          on_disk.contains("builtin." + legacy_key) && !on_disk.contains(legacy_key));
    check("an already canonical key is left alone",
          on_disk.contains("user.zz-opts") &&
              on_disk["user.zz-opts"].value("ctx_size", 0) == 3000);
    check("an unknown bare key is preserved rather than dropped",
          on_disk.contains("Stale-Built-In") &&
              on_disk["Stale-Built-In"].value("ctx_size", 0) == 4000);
    check("the migrated entry is readable",
          manager.options(legacy_key)["saved"].value("ctx_size", 0) == 2048);
    check("the migrated entry folds into the built-in's model info",
          manager.get_model_info(legacy_key).recipe_options.get_option("ctx_size") == 2048);

    fs::remove_all(seeded.root);
}

// Both spellings of one model can be on disk when an older server and a newer one
// shared the folder. The entry under the canonical id is the newer one, so it wins.
static void test_key_migration_keeps_the_canonical_entry() {
    const std::string name = first_builtin_with_recipe("llamacpp");
    const json seeded_options = {{name, {{"ctx_size", 2048}}},
                                 {"builtin." + name, {{"ctx_size", 4096}}}};
    Fixture seeded = create_fixture(seeded_options.dump());
    use_fixture_dirs(seeded);

    ModelManager manager;
    check("the canonical entry's value survives",
          manager.options(name)["saved"].value("ctx_size", 0) == 4096);
    const json on_disk = read_json(seeded.options_file);
    check("the bare key is dropped from disk",
          !on_disk.contains(name) && on_disk.contains("builtin." + name) &&
              on_disk["builtin." + name].value("ctx_size", 0) == 4096);

    fs::remove_all(seeded.root);
}

// A built-in's cache key is its bare name, which a user model of that name answers to.
static void test_shadowed_builtin_keeps_its_own_options() {
    Fixture fx = create_fixture();
    write_file(fx.root / "user_models.json",
               json{{fx.builtin_name,
                     {{"checkpoint", "zzopts/zzrepo:main.gguf"}, {"recipe", "whispercpp"}}}}
                   .dump());
    use_fixture_dirs(fx);
    const std::string builtin = "builtin." + fx.builtin_name;
    const std::string user = "user." + fx.builtin_name;

    ModelManager manager;
    check("the fixture's user model shadows the built-in",
          manager.resolve_model_name(fx.builtin_name) == user);
    const json preview = manager.options(builtin, json{{"ctx_size", 4096}});
    check("a preview resolves with the built-in's own recipe",
          preview["resolved_with"].value("ctx_size", 0) == 4096);

    manager.set_options(builtin, json{{"ctx_size", 4096}});
    check("the options are saved for the built-in alone",
          read_json(fx.options_file) == json{{builtin, {{"ctx_size", 4096}}}});
    check("the built-in's model info shows them without a rebuild",
          manager.get_model_info(builtin).recipe_options.get_option("ctx_size") == 4096);
    check("the user model keeps its own options",
          manager.get_model_info(user).recipe_options.to_json().empty());

    fs::remove_all(fx.root);
}

// The options routes resolve the requested id once. Another request can register or delete
// the user model that shares its bare name before the save.
static void test_options_save_keeps_its_model_when_the_name_changes_hands() {
    for (const bool delete_user : {true, false}) {
        Fixture fx = create_fixture();
        const json row = {{"checkpoint", "zzopts/zzrepo:main.gguf"}, {"recipe", "whispercpp"}};
        if (delete_user) {
            write_file(fx.root / "user_models.json", json{{fx.builtin_name, row}}.dump());
        }
        use_fixture_dirs(fx);
        const std::string user = "user." + fx.builtin_name;
        const std::string builtin = "builtin." + fx.builtin_name;

        ModelManager manager;
        lemon::ServerContext ctx;
        ctx.model_manager = &manager;
        httplib::Response res;
        lemon::respond_with_model_options(
            ctx, delete_user ? fx.builtin_name : builtin, res,
            [&](const std::string& name, lemon::ModelInfo&, httplib::Response&) {
                if (delete_user) {
                    manager.delete_model(user);
                } else {
                    manager.register_model(user, row, /*allow_missing_checkpoint=*/false,
                                           /*replace_existing=*/false,
                                           /*allow_backend_args=*/true);
                }
                manager.set_options(name, json{{"ctx_size", 777}});
                return false;
            });

        const json stored = read_json(fx.options_file);
        if (delete_user) {
            check("a save for a user model deleted meanwhile leaves the built-in alone",
                  !stored.contains(builtin));
        } else {
            check("a save for the built-in stays its own when a user model takes its name",
                  stored.contains(builtin) && !stored.contains(user));
        }
        fs::remove_all(fx.root);
    }
}

// A null argument option in a load request drops the saved arguments for the ones the model
// was registered with. The router has to read those from the model it launches, not from
// the user model that shares its bare name.
static void test_shadowed_builtin_ignores_the_user_models_arguments() {
    Fixture fx = create_fixture();
    write_file(fx.root / "user_models.json",
               json{{fx.builtin_name,
                     {{"checkpoint", "zzopts/zzrepo:main.gguf"},
                      {"recipe", "llamacpp"},
                      {"recipe_options", {{"llamacpp_args", "--top-k 7"}}}}}}
                   .dump());
    use_fixture_dirs(fx);

    ModelManager manager;
    lemon::RuntimeConfig config(lemon::ConfigFile::base_defaults());
    lemon::Router router(&config, &manager, nullptr);
    const auto arguments_of = [&](const std::string& name) {
        const lemon::RecipeOptions effective = router.resolve_effective_options(
            manager.get_model_info(name),
            lemon::RecipeOptions("llamacpp", json{{"llamacpp_args", nullptr}}),
            manager.resolve_model_name(name));
        return effective.get_option("llamacpp_args").get<std::string>();
    };
    check("a null option gives the user model its registered arguments",
          arguments_of("user." + fx.builtin_name).find("--top-k 7") != std::string::npos);
    check("and does not give them to the built-in it shadows",
          arguments_of("builtin." + fx.builtin_name).find("--top-k 7") == std::string::npos);

    fs::remove_all(fx.root);
}

static lemon::ModelManagerConfig config_with_catalog(const Fixture& fx, const json& rows) {
    const fs::path document = fx.root / "catalog.json";
    write_file(document, rows.dump());
    lemon::ModelManagerConfig config;
    config.default_model_source = [] { return std::string("huggingface"); };
    config.model_catalogs = [path = path_to_utf8(document)] {
        return json::array({json{{"id", "zz-catalog"}, {"path", path}}});
    };
    return config;
}

static json options_in_use(ModelManager& manager, const std::string& name) {
    return manager.get_model_info(name).recipe_options.to_json();
}

static void test_a_catalog_rows_options_outlast_a_save() {
    const json authored = {{"ctx_size", 2222}, {"llamacpp_args", "--threads 3"}};
    const json row = {{"checkpoint", "zzopts/zzrepo:main.gguf"},
                      {"recipe", "llamacpp"},
                      {"recipe_options", authored}};
    const json with_new_ctx = {{"ctx_size", 4096}, {"llamacpp_args", "--threads 3"}};
    Fixture fx = create_fixture();
    use_fixture_dirs(fx);
    {
        ModelManager manager(config_with_catalog(fx, {{"Listed", row}}));
        check("a catalog row's options are the model's defaults",
              manager.options("Listed")["defaults"] == authored);
        check("a preview keeps them under the change",
              manager.options("Listed", json{{"ctx_size", 4096}})["resolved_with"] == with_new_ctx);

        manager.set_options("Listed", json{{"ctx_size", 4096}});
        check("a save keeps them under what was saved",
              options_in_use(manager, "Listed") == with_new_ctx);
        manager.invalidate_models_cache();
        check("a rebuild after the save changes nothing",
              options_in_use(manager, "Listed") == with_new_ctx);

        manager.replace_options("Listed", json::object(), /*allow_backend_args=*/true);
        check("a reset brings them back", options_in_use(manager, "Listed") == authored);

        manager.download_model("Listed", json{{"recipe_options", {{"ctx_size", 4096}}}},
                               /*do_not_upgrade=*/true, nullptr, lemon::utils::CancelToken(),
                               /*allow_backend_args=*/false);
        check("a pull that sets an option keeps the others",
              options_in_use(manager, "Listed") == with_new_ctx);
    }
    fs::remove_all(fx.root);
}

static void test_a_refused_rows_options_never_apply() {
    const json refused = {{"checkpoint", "zzopts/zzrepo:main.gguf"},
                          {"recipe", "llamacpp"},
                          {"source", "huggingface"},
                          {"registry_source", "modelscope"},
                          {"recipe_options", {{"ctx_size", 1111}, {"llamacpp_args", "--threads 1"}}}};
    const json accepted = {{"checkpoint", "zzopts/zzrepo:main.gguf"},
                           {"recipe", "llamacpp"},
                           {"recipe_options", {{"ctx_size", 2222}}}};
    Fixture fx = create_fixture();
    write_file(fx.root / "user_models.json", json{{"Contested", refused}}.dump());
    use_fixture_dirs(fx);
    {
        ModelManager manager(config_with_catalog(fx, {{"user.Contested", accepted}}));
        const std::string name = "user.Contested";
        check("the accepted row's options are in use at first",
              options_in_use(manager, name) == json{{"ctx_size", 2222}});
        check("the defaults are the accepted row's",
              manager.options(name)["defaults"] == json{{"ctx_size", 2222}});

        manager.set_options(name, json{{"ctx_size", 4096}});
        check("a save brings back nothing from the refused row",
              options_in_use(manager, name) == json{{"ctx_size", 4096}});
        manager.replace_options(name, json::object(), /*allow_backend_args=*/true);
        check("neither does a reset", options_in_use(manager, name) == json{{"ctx_size", 2222}});

        manager.download_model(name, json{{"recipe_options", {{"ctx_size", 4096}}}},
                               /*do_not_upgrade=*/true, nullptr, lemon::utils::CancelToken(),
                               /*allow_backend_args=*/false);
        check("neither does a pull", options_in_use(manager, name) == json{{"ctx_size", 4096}});
    }
    fs::remove_all(fx.root);
}

// The server logs a save before it takes the lock, so a log sink can change the list in
// between.
static void test_a_save_uses_the_row_that_a_rebuild_brought_meanwhile() {
    const auto rows = [](const char* arguments) {
        return json{{"Listed",
                     {{"checkpoint", "zzopts/zzrepo:main.gguf"},
                      {"recipe", "llamacpp"},
                      {"recipe_options", {{"llamacpp_args", arguments}}}}}};
    };
    for (const bool pull : {false, true}) {
        Fixture fx = create_fixture();
        use_fixture_dirs(fx);
        {
            ModelManager manager(config_with_catalog(fx, rows("--threads 3")));
            manager.get_model_info("Listed");
            const std::string save_logged = pull ? "Saving options for model: Listed"
                                                 : "Updating saved options for model: Listed";
            bool changed = false;
            const auto sink = AixLog::Log::instance().add_logsink<AixLog::SinkCallback>(
                AixLog::Filter(AixLog::Severity::info),
                [&](const AixLog::Metadata&, const std::string& message) {
                    if (changed || message.find(save_logged) == std::string::npos) return;
                    changed = true;
                    write_file(fx.root / "catalog.json", rows("--threads 5").dump());
                    manager.invalidate_models_cache();
                    manager.get_model_info("Listed");
                });
            if (pull) {
                manager.download_model("Listed", json{{"recipe_options", {{"ctx_size", 4096}}}},
                                       /*do_not_upgrade=*/true, nullptr,
                                       lemon::utils::CancelToken(), /*allow_backend_args=*/false);
            } else {
                manager.set_options("Listed", json{{"ctx_size", 4096}});
            }
            AixLog::Log::instance().remove_logsink(sink);
            check(pull ? "a pull keeps the options of a row that changed meanwhile"
                       : "a save keeps the options of a row that changed meanwhile",
                  options_in_use(manager, "Listed") ==
                      json{{"ctx_size", 4096}, {"llamacpp_args", "--threads 5"}});
        }
        fs::remove_all(fx.root);
    }
}

static void test_corrupt_file_is_not_fatal() {
    Fixture seeded = create_fixture(R"([1, 2, 3])");
    use_fixture_dirs(seeded);

    ModelManager manager;
    check("a non-object options file reads as empty",
          manager.options("user.zz-opts")["saved"].empty());
    json saved = manager.replace_options("user.zz-opts", json{{"ctx_size", 123}}, /*allow_backend_args=*/true);
    check("writing over a corrupt file succeeds", saved.value("ctx_size", 0) == 123);
    check("the corrupt file is replaced by an object",
          read_json(seeded.options_file).is_object() &&
              read_json(seeded.options_file)["user.zz-opts"].value("ctx_size", 0) == 123);

    fs::remove_all(seeded.root);
}

int main() {
    ShowAllModels show_all_models;
    Fixture fx = create_fixture();
    use_fixture_dirs(fx);

    {
        ModelManager manager;
        test_replace_and_read_back(fx);
        test_replace_overwrites_and_empty_erases(fx);
        test_merge_semantics(fx);
        test_options_reach_model_info(fx);
        test_options_for_unknown_model(fx);
    }

    fs::remove(fx.options_file);
    {
        test_persistence_across_instances(fx);
    }

    test_key_migration();
    test_key_migration_keeps_the_canonical_entry();
    test_shadowed_builtin_keeps_its_own_options();
    test_options_save_keeps_its_model_when_the_name_changes_hands();
    test_shadowed_builtin_ignores_the_user_models_arguments();
    test_a_catalog_rows_options_outlast_a_save();
    test_a_refused_rows_options_never_apply();
    test_a_save_uses_the_row_that_a_rebuild_brought_meanwhile();
    test_corrupt_file_is_not_fatal();

    fs::remove_all(fx.root);

    if (g_failures == 0) {
        std::printf("All recipe-options-persistence tests passed.\n");
    } else {
        std::printf("%d recipe-options-persistence test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
