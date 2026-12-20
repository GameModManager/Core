#include "engine/modpack/collection/sync.h"

#include <algorithm>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace engine::Collection {

RevisionRelation compare_revision(int64_t installed, int64_t incoming) {
  if (incoming < installed)
    return RevisionRelation::Older;
  if (incoming > installed)
    return RevisionRelation::Newer;
  return RevisionRelation::Same;
}

void tag(::engine::Mod &mod, const std::string &collection_id, int64_t revision) {
  mod.collection_id       = collection_id;
  mod.collection_revision = revision;
  mod.in_collection       = true;
}

void untag(::engine::Mod &mod) {
  mod.collection_id.clear();
  mod.collection_revision = 0;
  mod.in_collection       = false;
}

bool belongs_to(const ::engine::Mod &mod, const std::string &collection_id) {
  return mod.in_collection && mod.collection_id == collection_id;
}

std::string entry_version(const ModEntry &entry) {
  return std::visit(
      [](const auto &s) {
        return s.version;
      },
      entry.source);
}

bool same_source_file(const ::engine::Mod &installed, const ModEntry &entry) {
  return std::visit([&](const auto &source) {
    using Source = std::decay_t<decltype(source)>;
    if (installed.download_source_type != Source::kProvider)
      return false;
    if constexpr (std::is_same_v<Source, SourceNexus>) {
      const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
      return source.mod_id > 0 && source.file_id > 0 &&
             installed.download_source_id == std::to_string(source.mod_id) &&
             installed.download_nxm.file_id == source.file_id &&
             std::ranges::equal(installed.download_nxm.nexus_domain, source.game_domain,
                                {}, lower, lower);
    } else if constexpr (std::is_same_v<Source, SourceSteamWorkshop>) {
      return source.workshop_item_id > 0 &&
             installed.download_source_id == std::to_string(source.workshop_item_id);
    } else if constexpr (std::is_same_v<Source, SourceDirect>) {
      return !source.url.empty() && installed.download_url == source.url;
    } else {
      return !source.mod_id.empty() && installed.download_source_id == source.mod_id &&
             !source.file_name.empty() && installed.archive_filename == source.file_name;
    }
  }, entry.source);
}

CollectionDiff diff_revision(const std::vector<::engine::Mod> &installed,
                             const Manifest &incoming) {
  CollectionDiff diff;

  // Installed mods tracked to THIS collection, by mod id.
  std::unordered_map<std::string, const ::engine::Mod *> installed_by_id;
  for (const auto &mod : installed) {
    if (belongs_to(mod, incoming.id)) {
      installed_by_id.emplace(mod.id, &mod);
    }
  }

  std::unordered_set<std::string> incoming_ids;
  for (const auto &entry : incoming.mods) {
    incoming_ids.insert(entry.id);
    auto it = installed_by_id.find(entry.id);
    if (it == installed_by_id.end()) {
      diff.added.push_back(entry.id);
    } else {
      const auto &mod = *it->second;
      const auto version = entry_version(entry);
      const bool same = version.empty() || mod.version.empty()
                            ? same_source_file(mod, entry)
                            : mod.version == version;
      (same ? diff.unchanged : diff.updated).push_back(entry.id);
    }
  }

  for (const auto &[id, mod] : installed_by_id) {
    (void)mod;
    if (incoming_ids.count(id) == 0) {
      diff.removed.push_back(id);
    }
  }

  return diff;
}

}  // namespace engine::Collection
