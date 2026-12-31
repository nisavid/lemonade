#include <lemon/models/fetchable_repository.h>

#include <map>
#include <stdexcept>
#include <utility>

namespace lemon {
namespace models {

namespace {

// Written during static initialization, read afterwards.
std::map<RegistryId, RepositoryFactory>& factories() {
    static std::map<RegistryId, RepositoryFactory> registered;
    return registered;
}

std::vector<RegistryId>& conflicts() {
    static std::vector<RegistryId> claimed_twice;
    return claimed_twice;
}

}  // namespace

RegistrySearchResponse FetchableRepository::search(const std::string&, std::size_t,
                                                   RegistrySearchFormat) const {
    throw std::logic_error("This artifact source does not search; ask supports_search() first");
}

std::map<std::string, registry_files::HfFileMetadata> FetchableRepository::file_metadata(
    const std::string& repo_id, const std::string& revision,
    const std::vector<std::string>& files) const {
    return registry_files::fetch_file_metadata_for_ref(repo_id, revision, files, auth_headers(),
                                                       nullptr);
}

std::unique_ptr<FetchableRepository> create_repository(const RegistryId& id, const ArtifactRef& ref,
                                                       const SourcePlacement& placement) {
    const auto it = factories().find(id);
    if (it == factories().end()) {
        return nullptr;
    }
    ArtifactRef stamped = ref;
    stamped.registry = id;
    return it->second(stamped, placement);
}

std::vector<RegistryId> registered_repository_ids() {
    std::vector<RegistryId> ids;
    ids.reserve(factories().size());
    for (const auto& entry : factories()) {
        ids.push_back(entry.first);
    }
    return ids;
}

std::vector<RegistryId> repository_registration_conflicts() { return conflicts(); }

namespace detail {

void add_repository_factory(const RegistryId& id, RepositoryFactory factory) {
    // The first registration keeps serving; the loser is reported.
    if (!factories().emplace(id, std::move(factory)).second) {
        conflicts().push_back(id);
    }
}

}  // namespace detail

}  // namespace models
}  // namespace lemon
