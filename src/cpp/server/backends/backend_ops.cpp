#include "lemon/backends/backend_ops.h"

#include <algorithm>
#include <filesystem>
#include "lemon/backends/backend_descriptor.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/gguf_shard_utils.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/models/artifact_store.h"
#include "lemon/models/download_markers.h"
#include "lemon/models/fetchable_repository.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

using lemon::utils::path_from_utf8;
using lemon::utils::path_to_utf8;

std::string validate_companion_directory(const ModelInfo& info,
                                         const std::string& directory,
                                         const std::vector<std::string>& roles) {
    // Also called during collection registration, before artifacts are fetched.
    // Missing files are handled by the artifact store and download/load path.
    if (directory.empty()) return "";
    const auto model_dir = path_from_utf8(directory);
    if (!hf_cache::exists(model_dir)) return "";

    for (const auto& role : roles) {
        if (info.checkpoint(role).empty()) continue;
        const std::string path = info.resolved_path(role);
        if (path.empty()) continue;
        const auto companion = path_from_utf8(path);
        if (!hf_cache::exists(companion)) continue;
        std::error_code ec;
        if (!fs::equivalent(model_dir, companion.parent_path(), ec) || ec) {
            return "model '" + info.model_name + "' checkpoint '" + role +
                   "' must be in the model directory scanned by " + info.recipe +
                   " (" + directory + "). Select a colocated companion.";
        }
    }
    return "";
}

// The first copy of `variant` below `root`. The search goes past one in a stopped download, and
// past a shard whose others aren't all beside it, and leaves it in `fallback`.
static std::string find_variant(const fs::path& root, const std::string& variant,
                                std::string& fallback) {
    const auto copy_in = [&](const fs::path& folder) -> std::string {
        const fs::path copy = folder / path_from_utf8(variant);
        if (!hf_cache::exists(copy)) return "";
        const std::string path = path_to_utf8(copy);
        // A folder that a link leads to outside `root` isn't listed.
        const bool incomplete = utils::path_inside(copy.parent_path(), root) &&
                                misses_a_shard(copy);
        const bool stopped = !models::interrupted_download(path).empty();
        if (!incomplete && !stopped) return path;
        // An incomplete copy still shows as downloaded; one in a stopped download doesn't.
        if (fallback.empty() ||
            (!stopped && !models::interrupted_download(fallback).empty())) {
            fallback = path;
        }
        return "";
    };

    std::string found = copy_in(root);
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, hf_cache::dir_options(), ec);
         found.empty() && !ec && it != fs::end(it); it.increment(ec)) {
        std::error_code unreadable;
        if (it->is_directory(unreadable)) found = copy_in(it->path());
    }
    return found;
}

// Default checkpoint resolution: the shared remote-registry cache behavior. Locate the
// requested variant (or auxiliary file like mmproj) within the active snapshot,
// falling back to the main repo and finally the model cache directory.
std::string BackendOps::resolve_checkpoint_path(const ModelInfo& info,
                                                const CheckpointResolveContext& ctx) const {
    // A checkpoint that lives in no snapshot of its own — a side cache placed beside
    // the file it was built for — has nothing to find here. The source that fetches
    // it knows where it lands.
    if (checkpoint_layout(models::CheckpointRef{info.model_name, ctx.type}) != nullptr) {
        return "";
    }

    fs::path model_cache_path_fs = path_from_utf8(ctx.model_cache_path);

    if (!ctx.variant.empty()) {
        std::string fallback;
        // Prefer refs/main for auxiliary checkpoints too (e.g. mmproj) so
        // companion files stay on the active snapshot as the main model.
        fs::path active_snapshot = hf_cache::active_snapshot_path(model_cache_path_fs);
        if (!active_snapshot.empty()) {
            const std::string found = find_variant(active_snapshot, ctx.variant, fallback);
            if (!found.empty()) return found;
        }

        // Try to find the exact variant in the cache directory's subtree.
        const std::string found = find_variant(model_cache_path_fs, ctx.variant, fallback);
        if (!found.empty()) return found;
        if (!fallback.empty()) return fallback;

        // Backward-compat: older downloads placed all files in the main repo dir.
        if (ctx.repo_id != ctx.main_repo_id) {
            std::string main_cache_path =
                ctx.hf_cache + "/" + hf_cache::repo_id_to_cache_dir_name(ctx.main_repo_id, ctx.registry_source);
            const std::string older =
                find_variant(path_from_utf8(main_cache_path), ctx.variant, fallback);
            return older.empty() ? fallback : older;
        }

        // Variant not found — signal not downloaded.
        return "";
    }

    fs::path active_snapshot = hf_cache::active_snapshot_path(model_cache_path_fs);
    if (!active_snapshot.empty()) {
        return path_to_utf8(active_snapshot);
    }

    // A snapshots directory without a usable refs/main is an interrupted or
    // otherwise uncommitted pull. Do not expose the cache root as a downloaded
    // model; a later pull can resume the preserved .partial files.
    if (hf_cache::exists(model_cache_path_fs / "snapshots")) {
        return "";
    }
    return ctx.model_cache_path;
}

bool BackendOps::is_downloaded(const ModelInfo& info, const BackendOpsContext& ctx) const {
    return ctx.artifacts != nullptr && ctx.artifacts->complete(info);
}

DownloadPolicy BackendOps::plan_download(const ModelInfo& info,
                                         const BackendOpsContext&) const {
    const lemon::BackendDescriptor* descriptor = descriptor_for(info.recipe);
    if (descriptor != nullptr && descriptor->self_manages_downloads) {
        return DownloadPolicy::SelfManaged;
    }
    return DownloadPolicy::Repository;
}

models::RepoListing BackendOps::latest_listing(const models::FetchableRepository& repository,
                                              const std::string& repo_id) const {
    return repository.list(repo_id, "");
}

void BackendOps::download_model(const ModelInfo& info, bool do_not_upgrade,
                                DownloadProgressCallback progress, const BackendOpsContext& ctx) const {
    (void)do_not_upgrade;
    if (ctx.fetch == nullptr) {
        throw std::runtime_error("No fetch service for " + info.checkpoint());
    }
    ctx.fetch->fetch_registry_artifacts(info, progress, ctx.cancel);
}

const BackendOps* default_backend_ops() {
    static const BackendOps kDefault;
    return &kDefault;
}

std::optional<utils::SetupReport> container_setup_failure() {
    const auto& manager = utils::ContainerManager::global();
    // check_podman() first, so check_host() sees Podman's actual rootless mode.
    const std::optional<utils::SetupFailure> podman = manager.check_podman();
    utils::SetupReport report;
    report.failures = manager.check_host();
    if (report.empty() && podman) report.failures.push_back(*podman);
    if (report.empty()) return std::nullopt;
    return report;
}

std::optional<utils::SetupReport> container_setup_failure(
    const std::string& recipe, const std::string& backend,
    const std::optional<utils::SetupReport>& host) {
    utils::SetupReport report = host.value_or(utils::SetupReport{});
    if (auto failure = ops_for(recipe)->check_container_host(backend)) {
        report.failures.push_back(*failure);
    }
    const ContainerPolicy* policy = BackendUtils::get_container_policy(recipe, backend);
    if (report.empty() && policy &&
        std::find(policy->devices.begin(), policy->devices.end(), "/dev/kfd") !=
            policy->devices.end()) {
        if (auto failure = utils::ContainerManager::global().check_selinux()) {
            report.failures.push_back(*failure);
        }
    }
    if (report.empty()) return std::nullopt;
    return report;
}

} // namespace backends
} // namespace lemon
