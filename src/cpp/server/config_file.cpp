#include "lemon/config_file.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;

namespace lemon {

std::shared_mutex ConfigFile::file_mutex_;
std::mutex ConfigFile::overrides_mutex_;

static json load_json_file(const fs::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        throw std::runtime_error("Failed to open " + utils::path_to_utf8(path));
    }

    try {
        return json::parse(file);
    } catch (const json::parse_error& e) {
        throw std::runtime_error("Failed to parse " + utils::path_to_utf8(path) + ": " + e.what());
    }
}

static json normalize_legacy_keys(json obj) {
    if (!obj.is_object()) return obj;
    if (obj.contains("no_broadcast")) {
        if (!obj["no_broadcast"].is_boolean()) {
            throw std::invalid_argument("'no_broadcast' must be a boolean");
        }
        if (!obj.contains("broadcast")) {
            obj["broadcast"] = !obj["no_broadcast"].get<bool>();
        }
        obj.erase("no_broadcast");
    }
    if (obj.contains("broadcast") && !obj["broadcast"].is_boolean()) {
        throw std::invalid_argument("'broadcast' must be a boolean");
    }
    return obj;
}

json ConfigFile::base_defaults() {
    json defaults = load_json_file(utils::path_from_utf8(
        utils::get_resource_path("resources/defaults.json")));

    // Seed each backend's config.json section from its descriptor.
    // resources/defaults.json is the generated, committed mirror; re-seeding here
    // keeps the descriptor authoritative even if that file lags.
    for (const auto* d : backends::all_descriptors()) {
        json block = d->config_defaults();
        if (!block.empty()) {
            defaults[d->effective_config_section()] = block;
        }
    }

    return defaults;
}

std::vector<ConfigFile::DefaultsLayer> ConfigFile::get_defaults_layers() {
    std::vector<DefaultsLayer> layers;
    layers.push_back({"resources/defaults.json", base_defaults()});

#ifdef __linux__
    // The override belongs to the install this binary came from:
    // <prefix>/bin/lemond reads <prefix>/share/lemonade/defaults.json.
    std::string executable_dir;
    try {
        executable_dir = utils::get_executable_dir();
    } catch (const std::exception& e) {
        LOG(WARNING) << "Could not resolve executable directory for distro defaults: "
                     << e.what() << std::endl;
    }
    if (!executable_dir.empty()) {
        fs::path distro_defaults = utils::path_from_utf8(executable_dir) / ".." /
                                   "share" / "lemonade" / "defaults.json";
        if (fs::exists(distro_defaults)) {
            layers.push_back({utils::path_to_utf8(distro_defaults),
                              normalize_legacy_keys(load_json_file(distro_defaults))});
        }
    }
#endif

    // Packagers on non-FHS distros (Nix, Guix) can't write the /usr/share
    // file above; this seeds the same defaults from any path.
    if (const char* env = std::getenv("LEMONADE_DEFAULTS_PATH"); env && *env && fs::exists(env)) {
        layers.push_back({env, normalize_legacy_keys(load_json_file(env))});
    }

    return layers;
}

json ConfigFile::get_defaults() {
    std::vector<DefaultsLayer> layers = get_defaults_layers();
    json defaults = std::move(layers.front().value);
    for (size_t i = 1; i < layers.size(); ++i) {
        defaults = utils::JsonUtils::merge(defaults, layers[i].value);
    }
    return defaults;
}

static bool migrate_deprecated_rocm_preview_channel(json& config) {
    bool migrated = false;

    if (config.contains("rocm") && config["rocm"].is_string() &&
        config["rocm"].get<std::string>() == "preview") {
        config.erase("rocm");
        if (!config.contains("rocm_channel") || !config["rocm_channel"].is_string()) {
            config["rocm_channel"] = "stable";
            LOG(INFO) << "Migrated deprecated rocm=preview to rocm_channel=stable"
                      << std::endl;
        } else {
            LOG(INFO) << "Removed deprecated rocm=preview and kept explicit rocm_channel="
                      << config["rocm_channel"].get<std::string>() << std::endl;
        }
        migrated = true;
    }

    if (config.contains("rocm_channel") && config["rocm_channel"].is_string() &&
        config["rocm_channel"].get<std::string>() == "preview") {
        config["rocm_channel"] = "stable";
        LOG(INFO) << "Migrated deprecated rocm_channel=preview to rocm_channel=stable"
                  << std::endl;
        migrated = true;
    }

    return migrated;
}

json ConfigFile::load_raw(const std::string& config_dir) {
    fs::path config_path = utils::path_from_utf8(config_dir) / "config.json";

    if (!fs::exists(config_path)) {
        return json::object();
    }

    // Clean up stale temp file from a previous interrupted save
    {
        std::unique_lock lock(file_mutex_);
        std::error_code ec;
        fs::remove(fs::path(config_path).concat(".tmp"), ec);
    }

    // Read and parse config under shared lock
    bool corrupt = false;
    std::string parse_error_msg;
    json loaded;
    {
        std::shared_lock lock(file_mutex_);

        std::ifstream file(config_path);
        if (!file.is_open()) {
            LOG(WARNING) << "Could not open " << config_path.string() << std::endl;
            return json::object();
        }

        try {
            loaded = json::parse(file);
        } catch (const json::parse_error& e) {
            corrupt = true;
            parse_error_msg = e.what();
        }
    } // shared lock released

    if (corrupt) {
        LOG(WARNING) << "Failed to parse " << config_path.string()
                     << ": " << parse_error_msg << std::endl;

        // Back up the corrupt file so the user can inspect it
        fs::path backup = config_path;
        backup += ".corrupted";
        std::error_code ec;
        fs::rename(config_path, backup, ec);
        if (!ec) {
            LOG(WARNING) << "  Renamed to " << backup.string() << std::endl;
        }

        return json::object();
    }

    if (!loaded.is_object()) {
        LOG(WARNING) << "Config in " << config_path.string()
                     << " is not a JSON object, treating as empty" << std::endl;
        return json::object();
    }

    return loaded;
}

json ConfigFile::load(const std::string& cache_dir, const std::string& config_dir) {
    json defaults = get_defaults();
    std::string effective_config_dir = config_dir.empty() ? utils::get_config_dir() : config_dir;
    fs::path config_path = utils::path_from_utf8(effective_config_dir) / "config.json";

    const char* env_origins = std::getenv("LEMONADE_ALLOWED_ORIGINS");

    const bool first_create = !fs::exists(config_path);
    json loaded = load_raw(effective_config_dir);
    if (loaded.empty()) {
        json new_cfg = first_create ? migrate_from_env(defaults) : json::object();
        if (env_origins && *env_origins != '\0') {
            new_cfg["allowed_origins"] = std::string(env_origins);
            LOG(WARNING) << "Migrating deprecated LEMONADE_ALLOWED_ORIGINS environment variable to config.json (allowed_origins="
                         << env_origins << "). The LEMONADE_ALLOWED_ORIGINS environment variable is deprecated and will be removed in a future release."
                         << std::endl;
        }
        if (!new_cfg.empty()) {
            save(effective_config_dir, new_cfg);
        }
        json merged = utils::JsonUtils::merge(defaults, new_cfg);
        migrate_deprecated_rocm_preview_channel(merged);
        return merged;
    }

    // Capture the original config version BEFORE merge, so that migration
    // can see past the defaults-injected version number.
    int original_version = config_get_version(loaded);

    bool had_legacy_no_broadcast = loaded.contains("no_broadcast");
    json normalized_loaded = normalize_legacy_keys(loaded);

    // Apply migrations if the config is older than the current version.
    // The inline config_migrate() handles version bumping and field removal.
    bool migrated = config_migrate(normalized_loaded, defaults, original_version);

    if (had_legacy_no_broadcast) {
        LOG(INFO) << "Migrating config: no_broadcast=" << loaded["no_broadcast"]
                  << " -> broadcast=" << normalized_loaded["broadcast"] << std::endl;
        migrated = true;
    }

    if (env_origins && *env_origins != '\0') {
        if (config_migrate_allowed_origins_env(normalized_loaded, env_origins)) {
            LOG(WARNING) << "Migrating deprecated LEMONADE_ALLOWED_ORIGINS environment variable to config.json (allowed_origins="
                         << env_origins << "). The LEMONADE_ALLOWED_ORIGINS environment variable is deprecated and will be removed in a future release."
                         << std::endl;
            migrated = true;
        } else {
            std::string config_origins = normalized_loaded.contains("allowed_origins") && normalized_loaded["allowed_origins"].is_string()
                                             ? normalized_loaded["allowed_origins"].get<std::string>()
                                             : "";
            if (config_origins != env_origins) {
                LOG(WARNING) << "The LEMONADE_ALLOWED_ORIGINS environment variable ('" << env_origins << "') conflicts with "
                             << "the 'allowed_origins' setting in config.json ('" << config_origins << "') and takes precedence at runtime. "
                             << "LEMONADE_ALLOWED_ORIGINS is deprecated; please unset or remove the environment variable to use your config.json setting."
                             << std::endl;
            } else {
                LOG(WARNING) << "The LEMONADE_ALLOWED_ORIGINS environment variable is deprecated and will be removed in a future release. "
                             << "Please unset or remove LEMONADE_ALLOWED_ORIGINS as 'allowed_origins' is already configured in config.json."
                             << std::endl;
            }
        }
    }

    if (migrated) {
        // Log migration details for user visibility.
        if (original_version < config_get_version(defaults)) {
            if (loaded.contains("ctx_size") && loaded["ctx_size"].is_number_integer()
                && loaded["ctx_size"].get<int>() == 4096) {
                LOG(INFO) << "Migrating config: ctx_size 4096 -> -1 (auto-tune enabled)"
                          << std::endl;
            }
        }
    }

    migrated = migrate_deprecated_rocm_preview_channel(normalized_loaded) || migrated;
    if (migrated) {
        save(effective_config_dir, normalized_loaded);
    }

    // Deep-merge: user values override defaults, missing fields filled from defaults.
    json merged = utils::JsonUtils::merge(defaults, normalized_loaded);
    migrate_deprecated_rocm_preview_channel(merged);
    return merged;
}

void ConfigFile::save(const std::string& config_dir, const json& config) {
    std::unique_lock lock(file_mutex_);

    fs::path config_dir_path = utils::path_from_utf8(config_dir);
    if (!fs::exists(config_dir_path)) {
        fs::create_directories(config_dir_path);
    }

    fs::path config_path = config_dir_path / "config.json";
    fs::path temp_path = config_dir_path / "config.json.tmp";

    {
        std::ofstream file(temp_path);
        if (!file.is_open()) {
            throw std::runtime_error("Failed to write " + temp_path.string());
        }
        file << config.dump(2) << std::endl;
    }

    std::error_code ec;
    fs::rename(temp_path, config_path, ec);
    if (ec) {
        // On some systems (cross-device), rename fails. Fall back to copy + remove.
        std::error_code copy_ec;
        fs::copy_file(temp_path, config_path, fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            fs::remove(temp_path);
            throw std::runtime_error("Failed to save " + config_path.string()
                                     + ": " + copy_ec.message());
        }
        fs::remove(temp_path);
    }
}

void ConfigFile::save_overrides(const std::string& config_dir, const json& overrides) {
    std::lock_guard<std::mutex> lock(overrides_mutex_);
    json user_cfg = utils::JsonUtils::merge(load_raw(config_dir), overrides);

    // A defaults file that wrongly carries llamacpp.model_executables must not
    // prune the matching fields out of a config.json binding entry.
    json defaults = get_defaults();
    auto llamacpp_section = defaults.find("llamacpp");
    if (llamacpp_section != defaults.end() && llamacpp_section->is_object()) {
        llamacpp_section->erase("model_executables");
    }

    utils::JsonUtils::prune_matching(user_cfg, defaults);
    save(config_dir, user_cfg);
}

// ---------------------------------------------------------------------------
// Environment-variable migration
// ---------------------------------------------------------------------------

struct EnvMapping {
    const char* env_name;
    const char* top_key;
    const char* nested_key; // nullptr for top-level keys
    bool invert_boolean = false;
};

static const EnvMapping env_mappings[] = {
    // Top-level settings
    {"LEMONADE_PORT",                    "port",                     nullptr},
    {"LEMONADE_HOST",                    "host",                     nullptr},
    {"LEMONADE_LOG_LEVEL",               "log_level",                nullptr},
    {"LEMONADE_GLOBAL_TIMEOUT",          "global_timeout",           nullptr},
    {"LEMONADE_MAX_LOADED_MODELS",       "max_loaded_models",        nullptr},
    {"LEMONADE_MAX_GPU_MEMORY_OCCUPANCY_GB", "max_gpu_memory_occupancy_gb", nullptr},
    {"LEMONADE_NO_BROADCAST",            "broadcast",                nullptr, true},
    {"LEMONADE_EXTRA_MODELS_DIR",        "extra_models_dir",         nullptr},
    {"LEMONADE_CTX_SIZE",                "ctx_size",                 nullptr},
    {"LEMONADE_OFFLINE",                 "offline",                  nullptr},
    {"LEMONADE_NO_FETCH_EXECUTABLES",     "no_fetch_executables",     nullptr},
    {"LEMONADE_DISABLE_MODEL_FILTERING", "disable_model_filtering",  nullptr},
    {"LEMONADE_ENABLE_DGPU_GTT",         "enable_dgpu_gtt",          nullptr},
    // llamacpp
    {"LEMONADE_LLAMACPP",                "llamacpp",  "backend"},
    {"LEMONADE_LLAMACPP_ARGS",           "llamacpp",  "args"},
    {"LEMONADE_LLAMACPP_ROCM_ARGS",      "llamacpp",  "rocm_args"},
    {"LEMONADE_LLAMACPP_VULKAN_ARGS",    "llamacpp",  "vulkan_args"},
    {"LEMONADE_LLAMACPP_CPU_ARGS",       "llamacpp",  "cpu_args"},
    {"LEMONADE_LLAMACPP_DEVICE",         "llamacpp",  "device"},
    {"LEMONADE_LLAMACPP_PREFER_SYSTEM",  "llamacpp",  "prefer_system"},
    {"LEMONADE_LLAMACPP_ROCM_BIN",       "llamacpp",  "rocm_bin"},
    {"LEMONADE_LLAMACPP_VULKAN_BIN",     "llamacpp",  "vulkan_bin"},
    {"LEMONADE_LLAMACPP_CPU_BIN",        "llamacpp",  "cpu_bin"},
    // whispercpp
    {"LEMONADE_WHISPERCPP",              "whispercpp", "backend"},
    {"LEMONADE_WHISPERCPP_ARGS",         "whispercpp", "args"},
    {"LEMONADE_WHISPERCPP_CPU_ARGS",     "whispercpp", "cpu_args"},
    {"LEMONADE_WHISPERCPP_NPU_ARGS",     "whispercpp", "npu_args"},
    {"LEMONADE_WHISPERCPP_CPU_BIN",      "whispercpp", "cpu_bin"},
    {"LEMONADE_WHISPERCPP_NPU_BIN",      "whispercpp", "npu_bin"},
    // sdcpp
    {"LEMONADE_SDCPP",                   "sdcpp", "backend"},
    {"LEMONADE_SDCPP_ARGS",              "sdcpp", "args"},
    {"LEMONADE_SDCPP_CPU_ARGS",          "sdcpp", "cpu_args"},
    {"LEMONADE_SDCPP_ROCM_ARGS",         "sdcpp", "rocm_args"},
    {"LEMONADE_SDCPP_VULKAN_ARGS",       "sdcpp", "vulkan_args"},
    {"LEMONADE_STEPS",                   "sdcpp", "steps"},
    {"LEMONADE_CFG_SCALE",               "sdcpp", "cfg_scale"},
    {"LEMONADE_WIDTH",                   "sdcpp", "width"},
    {"LEMONADE_HEIGHT",                  "sdcpp", "height"},
    {"LEMONADE_SDCPP_CPU_BIN",           "sdcpp", "cpu_bin"},
    {"LEMONADE_SDCPP_ROCM_BIN",          "sdcpp", "rocm_bin"},
    {"LEMONADE_SDCPP_VULKAN_BIN",        "sdcpp", "vulkan_bin"},
    // flm
    {"LEMONADE_FLM_ARGS",               "flm", "args"},
    // ryzenai
    {"LEMONADE_RYZENAI_SERVER_BIN",      "ryzenai", "server_bin"},
    // kokoro
    {"LEMONADE_KOKORO_CPU_BIN",          "kokoro", "cpu_bin"},
};

/// Parse a string value to match the JSON type of the corresponding default.
static json parse_env_value(const std::string& value, const json& default_val) {
    if (default_val.is_boolean()) {
        std::string lower = value;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return (lower == "1" || lower == "true" || lower == "yes");
    }
    if (default_val.is_number_integer()) {
        try { return std::stoi(value); } catch (...) { return default_val; }
    }
    if (default_val.is_number_float()) {
        try { return std::stod(value); } catch (...) { return default_val; }
    }
    return value;
}

json ConfigFile::migrate_from_env(const json& defaults) {
    json overlay = json::object();
    std::vector<std::string> migrated;

    for (const auto& m : env_mappings) {
        std::string val = utils::get_environment_variable_utf8(m.env_name);
        if (val.empty()) continue;

        // Look up the default to determine the expected type
        json default_val;
        if (m.nested_key == nullptr) {
            if (defaults.contains(m.top_key)) default_val = defaults[m.top_key];
        } else {
            if (defaults.contains(m.top_key) && defaults[m.top_key].contains(m.nested_key))
                default_val = defaults[m.top_key][m.nested_key];
        }

        json parsed = parse_env_value(val, default_val);
        if (m.invert_boolean) {
            parsed = !parsed.get<bool>();
        }

        if (m.nested_key == nullptr) {
            overlay[m.top_key] = parsed;
        } else {
            if (!overlay.contains(m.top_key)) overlay[m.top_key] = json::object();
            overlay[m.top_key][m.nested_key] = parsed;
        }

        migrated.push_back(m.env_name);
    }

    if (!migrated.empty()) {
        std::ostringstream oss;
        for (size_t i = 0; i < migrated.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << migrated[i];
        }
        LOG(INFO) << "Migrated config.json from environment variables: "
                  << oss.str() << std::endl;
    }

    return overlay;
}

} // namespace lemon
