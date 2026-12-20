#include "engine/mod/overwrite/overwrite_utils.h"

#include "engine/util/fs_utils.h"
#include "engine/index/conflict_engine.h"
#include "engine/vfs/path_resolver_registry.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"

#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <system_error>

namespace engine {

namespace {

  // Rename src -> dst, falling back to copy+remove across devices. Returns true
  // on success. On failure after a partial copy the destination is removed.
  bool move_file_robust(const std::filesystem::path &src,
                        const std::filesystem::path &dst, std::error_code &ec) {
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec)
      return false;

    std::error_code move_ec;
    std::filesystem::rename(src, dst, move_ec);
    if (!move_ec)
      return true;

    move_ec.clear();
    std::filesystem::copy_file(src, dst,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      std::filesystem::remove(dst, move_ec);
      return false;
    }
    std::filesystem::remove(src, move_ec);
    return true;
  }

  // Prune empty directories walking up from `start` until (and excluding)
  // `root`. Never removes root itself.
  void prune_up(const std::filesystem::path &start, const std::filesystem::path &root) {
    std::error_code ec;
    auto dir = start;
    while (dir != root && std::filesystem::is_directory(dir, ec) && !ec) {
      auto parent = dir.parent_path();
      if (!std::filesystem::is_empty(dir, ec) || ec)
        break;
      ec.clear();
      std::filesystem::remove(dir, ec);
      if (ec)
        break;
      ec.clear();
      dir = parent;
    }
  }

  // Is `dir` (a top-level overwrite entry) a mod-mapping root, i.e. the
  // mods_subpath? Matches MO2's getModMappings-key semantics (case-insensitive).
  bool is_mapping_root(const std::filesystem::path &entry,
                       const std::string &mods_subpath) {
    auto normalized = normalize_rel(mods_subpath);
    if (normalized.empty())
      return false;
    auto first_segment = normalized.substr(0, normalized.find('/'));
    auto name          = entry.filename().string();
    std::transform(name.begin(), name.end(), name.begin(), ::tolower);
    std::transform(first_segment.begin(), first_segment.end(), first_segment.begin(),
                   ::tolower);
    return name == first_segment;
  }

  // Recursive half of move_overwrite_to_mod: move every entry under `src` into
  // mod_root, applying the prefix-strip to the full game-root-relative path each
  // time. mod_root is always the original destination root (never an accumulated
  // nested dir) - that is what makes the strip idempotent. Empty overwrite dirs
  // are pruned afterwards.
  bool move_entry_recursive(const std::filesystem::path &src,
                            const std::filesystem::path &overwrite_root,
                            const std::filesystem::path &mod_root,
                            const std::string &mods_subpath, bool include_mod_id,
                            const std::string &mod_id) {
    std::error_code ec;
    if (!std::filesystem::is_directory(src, ec) || ec)
      return false;

    // Gather children first - moving during iteration invalidates iterators.
    std::vector<std::filesystem::path> children;
    std::filesystem::directory_iterator it(src, ec);
    auto end = std::filesystem::directory_iterator();
    while (it != end && !ec) {
      children.push_back(it->path());
      it.increment(ec);
    }
    if (ec)
      return false;

    bool ok = true;
    for (const auto &child : children) {
      auto rel = std::filesystem::relative(child, overwrite_root, ec);
      if (ec) {
        ec.clear();
        ok = false;
        continue;
      }
      auto mod_rel = overwrite_to_mod_rel(normalize_rel(rel.string()), mods_subpath,
                                          include_mod_id, mod_id);
      if (mod_rel.empty() && std::filesystem::is_directory(child, ec)) {
        // The whole dir maps onto the mod root (Skyrim "Data"): descend
        // without creating anything - the child paths are still mapped
        // from the overwrite root on the way down.
        if (ec) {
          ec.clear();
          ok = false;
          continue;
        }
        if (!move_entry_recursive(child, overwrite_root, mod_root, mods_subpath,
                                  include_mod_id, mod_id))
          ok = false;
        continue;
      }

      auto dest = mod_root / std::filesystem::path(mod_rel);

      if (std::filesystem::is_directory(child, ec)) {
        if (ec) {
          ec.clear();
          ok = false;
          continue;
        }
        std::filesystem::create_directories(dest, ec);
        if (ec) {
          ec.clear();
          ok = false;
          continue;
        }
        if (!move_entry_recursive(child, overwrite_root, mod_root, mods_subpath,
                                  include_mod_id, mod_id))
          ok = false;
      } else if (std::filesystem::is_regular_file(child, ec) && !ec) {
        if (!move_file_robust(child, dest, ec)) {
          Logger::instance().error("overwrite_utils: failed to move " + child.string() +
                                   " -> " + dest.string() + ": " + ec.message());
          ec.clear();
          ok = false;
        }
      } else {
        ec.clear();
      }
    }

    prune_up(src, overwrite_root);
    return ok;
  }

  // Move a single overwrite file (game-root-relative) into dest_mod_dir,
  // applying the prefix-strip. Removes an existing destination first.
  bool sync_file(const std::filesystem::path &overwrite_dir,
                 const std::string &overwrite_rel,
                 const std::filesystem::path &dest_mod_dir,
                 const std::string &mods_subpath, bool include_mod_id,
                 const std::string &mod_id) {
    std::error_code ec;
    auto src = overwrite_dir / std::filesystem::path(overwrite_rel);
    if (!std::filesystem::is_regular_file(src, ec) || ec) {
      ec.clear();
      return false;
    }

    auto mod_rel =
        overwrite_to_mod_rel(overwrite_rel, mods_subpath, include_mod_id, mod_id);
    auto dest = dest_mod_dir / std::filesystem::path(mod_rel);
    std::filesystem::create_directories(dest.parent_path(), ec);
    if (ec) {
      ec.clear();
      return false;
    }

    // MO2 SyncOverwriteDialog::applyTo: remove the existing destination, then
    // move the overwrite file over it.
    if (std::filesystem::exists(dest, ec) && !ec) {
      std::filesystem::remove(dest, ec);
      if (ec) {
        Logger::instance().error("overwrite_utils: failed to remove " + dest.string() +
                                 ": " + ec.message());
        ec.clear();
        return false;
      }
    }

    if (!move_file_robust(src, dest, ec)) {
      Logger::instance().error("overwrite_utils: failed to move " + src.string() +
                               " -> " + dest.string() + ": " + ec.message());
      ec.clear();
      return false;
    }

    prune_up(src.parent_path(), overwrite_dir);
    return true;
  }

  using Path = std::filesystem::path;
  using Child = OutputDirectory::Child;

  std::string folded_name(const Path &name) {
    const auto bytes = name.u8string();
    std::string key(bytes.begin(), bytes.end());
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return key;
  }

  // Inspect the entire tree before moving anything. Keep the post-order list
  // so a nested merge finishes before its parent can change names.
  struct Merge {
    Path dst;
    Path src;
  };

  bool plan_merges(const Path &dir, std::vector<Merge> &plan, std::size_t &count) {
    OutputDirectory current;
    bool created = false;
    std::vector<Child> children;
    if (!current.open_tree(dir, false, created) || !current.list_children(children))
      return false;

    struct Directory {
      Path path;
      std::size_t files;
    };
    std::map<std::string, std::vector<Directory>> groups;
    for (const auto &child : children) {
      if (!child.directory) {
        ++count;
        continue;
      }
      const auto path = dir / child.name;
      std::size_t files = 0;
      if (!plan_merges(path, plan, files))
        return false;
      count += files;
      groups[folded_name(child.name)].push_back({path, files});
    }
    for (const auto &child : children)
      if (!child.directory && groups.count(folded_name(child.name)))
        return false;

    for (const auto &bucket : groups) {
      const auto &group = bucket.second;
      if (group.size() < 2)
        continue;
      const auto keep = std::max_element(group.begin(), group.end(),
          [](const Directory &a, const Directory &b) {
            return a.files != b.files ? a.files < b.files : a.path > b.path;
          });
      for (const auto &other : group)
        if (other.path != keep->path)
          plan.push_back({keep->path, other.path});
    }
    return true;
  }

  bool merge_dir_into(const Path &dst, const Path &src) {
    {
      OutputDirectory to, from;
      bool created = false;
      std::vector<Child> incoming, existing;
      if (!to.open_tree(dst, false, created) || !from.open_tree(src, false, created) ||
          !to.list_children(existing) || !from.list_children(incoming))
        return false;

      std::map<std::string, Path> dirs;
      std::set<std::string> files;
      for (const auto &child : existing) {
        const auto key = folded_name(child.name);
        if (!child.directory)
          files.insert(key);
        else if (!dirs.emplace(key, child.name).second)
          return false;
      }

      for (const auto &child : incoming) {
        const auto key = folded_name(child.name);
        if (child.directory ? files.count(key) : dirs.count(key))
          return false;
        if (child.directory) {
          const auto it = dirs.find(key);
          if (it != dirs.end()) {
            if (!merge_dir_into(dst / it->second, src / child.name))
              return false;
            continue;
          }
        }
        // Never pick a winner for two files with the same exact name.
        if (!to.move_child_exclusive(from, child))
          return false;
      }
      if (!from.matches(src))
        return false;
    }
    return OutputDirectory::remove_empty(src);
  }

}  // namespace

bool move_overwrite_to_mod(const std::filesystem::path &overwrite_dir,
                           const std::filesystem::path &mod_dir,
                           const std::string &mods_subpath, bool include_mod_id,
                           const std::string &mod_id) {
  std::error_code ec;
  if (!std::filesystem::is_directory(overwrite_dir, ec) || ec) {
    ec.clear();
    return true;  // nothing to move
  }
  std::filesystem::create_directories(mod_dir, ec);
  if (ec) {
    Logger::instance().error("overwrite_utils: cannot create " + mod_dir.string() +
                             ": " + ec.message());
    return false;
  }
  return move_entry_recursive(overwrite_dir, overwrite_dir, mod_dir, mods_subpath,
                              include_mod_id, mod_id);
}

bool move_overwrite_entry_to_mod(const std::filesystem::path &overwrite_dir,
                                 const std::filesystem::path &entry_path,
                                 const std::filesystem::path &mod_dir,
                                 const std::string &mods_subpath, bool include_mod_id,
                                 const std::string &mod_id) {
  std::error_code ec;

  // The entry must live under the overwrite dir.
  auto rel = std::filesystem::relative(entry_path, overwrite_dir, ec);
  if (ec || rel.empty() || rel == "..") {
    ec.clear();
    return false;
  }
  std::string rel_str = rel.string();
  if (rel_str == ".." || rel_str.rfind("../", 0) == 0)
    return false;

  std::filesystem::create_directories(mod_dir, ec);
  if (ec) {
    ec.clear();
    return false;
  }

  if (std::filesystem::is_directory(entry_path, ec)) {
    if (ec) {
      ec.clear();
      return false;
    }
    return move_entry_recursive(entry_path, overwrite_dir, mod_dir, mods_subpath,
                                include_mod_id, mod_id);
  }
  if (ec)
    return false;

  auto mod_rel = overwrite_to_mod_rel(normalize_rel(rel_str), mods_subpath,
                                      include_mod_id, mod_id);
  if (mod_rel.empty())
    return false;
  auto dest = mod_dir / std::filesystem::path(mod_rel);
  if (!move_file_robust(entry_path, dest, ec)) {
    Logger::instance().error("overwrite_utils: failed to move " + entry_path.string() +
                             " -> " + dest.string() + ": " + ec.message());
    ec.clear();
    return false;
  }
  prune_up(entry_path.parent_path(), overwrite_dir);
  return true;
}

bool sync_overwrite_file(const std::filesystem::path &overwrite_dir,
                         const std::string &overwrite_rel,
                         const std::filesystem::path &dest_mod_dir,
                         const std::string &mods_subpath, bool include_mod_id,
                         const std::string &mod_id) {
  return sync_file(overwrite_dir, overwrite_rel, dest_mod_dir, mods_subpath,
                   include_mod_id, mod_id);
}

bool overwrite_is_empty(const std::filesystem::path &overwrite_dir,
                        const std::string &mods_subpath) {
  std::error_code ec;
  if (!std::filesystem::is_directory(overwrite_dir, ec) || ec) {
    ec.clear();
    return true;
  }

  std::filesystem::directory_iterator it(overwrite_dir, ec);
  auto end = std::filesystem::directory_iterator();
  while (it != end && !ec) {
    const auto &entry = *it;
    auto name         = entry.path().filename().string();

    if (entry.is_directory()) {
      if (is_mapping_root(entry.path(), mods_subpath)) {
        // An empty mapping root does not count as content.
        std::error_code sub_ec;
        bool has_content = false;
        std::filesystem::directory_iterator sub(entry.path(), sub_ec);
        auto sub_end = std::filesystem::directory_iterator();
        while (sub != sub_end && !sub_ec) {
          has_content = true;
          break;
        }
        if (has_content)
          return false;
      } else {
        return false;  // a real directory = content
      }
    } else if (entry.is_regular_file() && name != "meta.ini") {
      return false;
    }
    it.increment(ec);
    if (ec)
      ec.clear();
  }
  return true;
}

bool clear_overwrite(const std::filesystem::path &overwrite_dir,
                     const std::string &mods_subpath) {
  std::error_code ec;
  if (!std::filesystem::is_directory(overwrite_dir, ec) || ec) {
    ec.clear();
    return true;
  }

  bool ok = true;
  std::filesystem::directory_iterator it(overwrite_dir, ec);
  auto end = std::filesystem::directory_iterator();
  while (it != end && !ec) {
    const auto &entry = *it;
    if (entry.is_directory() && is_mapping_root(entry.path(), mods_subpath)) {
      // Empty the mapping root, then drop the root itself if no real
      // content remained. std::filesystem::remove only succeeds when
      // the dir is empty, so a stray file keeps the dir alive.
      std::error_code sub_ec;
      std::filesystem::directory_iterator sub(entry.path(), sub_ec);
      auto sub_end = std::filesystem::directory_iterator();
      while (sub != sub_end && !sub_ec) {
        if (!remove_path(sub->path()))
          ok = false;
        sub.increment(sub_ec);
        if (sub_ec)
          sub_ec.clear();
      }
      std::filesystem::remove(entry.path(), sub_ec);
      if (sub_ec)
        sub_ec.clear();
    } else {
      if (!remove_path(entry.path()))
        ok = false;
    }
    it.increment(ec);
    if (ec)
      ec.clear();
  }
  return ok;
}

bool game_has_file(const std::filesystem::path &game_dir,
                   const std::string &overwrite_rel) {
  if (game_dir.empty() || overwrite_rel.empty())
    return false;
  // Route through PathResolver so a re-cased on-disk layout (e.g. "data/"
  // instead of "Data/") still resolves the vanilla game file.
  return engine::vfs::PathResolver(game_dir).exists(overwrite_rel);
}

std::vector<OverwriteSyncFile> collect_overwrite_sync_files(
    const std::filesystem::path &overwrite_dir, const std::filesystem::path &mods_dir,
    const std::vector<std::pair<std::string, int>> &mod_infos,
    const std::string &mods_subpath, bool conflict_reversed, bool include_mod_id,
    const std::filesystem::path &game_dir) {
  std::vector<OverwriteSyncFile> result;

  // One PathResolver for mods_dir: its index is a cache derived from the
  // on-disk tree (the conflict registry is the source of truth). normalize()
  // is the single CI key used here and in the conflict engine, so a file's
  // registry key and its on-disk sync key can never disagree.
  auto &resolver = vfs::PathResolverRegistry::instance().resolver(
      mods_dir, vfs::NameCompare::CaseInsensitive);

  std::error_code ec;
  if (!std::filesystem::is_directory(overwrite_dir, ec) || ec) {
    ec.clear();
    return result;
  }

  // Owners come from a fresh, unrestricted conflict compute - the sync
  // dialog must see every file, unlike the flags column's extension filter.
  engine::ConflictEngine engine;
  const auto computed = engine.compute(mods_dir, mod_infos, /*extensions_csv=*/"",
                                       /*ignored_csv=*/"", conflict_reversed,
                                       /*cache_path=*/{});
  (void)computed;
  const auto &registry = engine.last_registry();

  std::vector<std::string> files;
  {
    std::filesystem::recursive_directory_iterator rit(
        overwrite_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    auto rend = std::filesystem::recursive_directory_iterator();
    while (rit != rend) {
      if (ec) {
        ec.clear();
        rit.increment(ec);
        continue;
      }
      if (rit->is_regular_file()) {
        auto rel = std::filesystem::relative(rit->path(), overwrite_dir, ec);
        if (!ec)
          files.push_back(normalize_rel(rel.string()));
      }
      rit.increment(ec);
    }
  }

  for (const auto &rel : files) {
    auto mod_rel = overwrite_to_mod_rel(rel, mods_subpath);
    if (include_mod_id && !mod_rel.empty()) {
      // Isaac-style: the deployed path is "<mods_subpath>/<mod_folder>/<rel>",
      // so the mod-relative key drops the mod-folder segment too.
      auto slash = mod_rel.find('/');
      if (slash != std::string::npos)
        mod_rel = mod_rel.substr(slash + 1);
      else
        mod_rel.clear();  // a bare "<mods_subpath>/<file>" has no mod owner
    }
    if (mod_rel.empty())
      continue;

    OverwriteSyncFile f;
    f.overwrite_rel = rel;

    // Ownership is FULLY case-insensitive (MO2's shared tree findFile lowers
    // dirs AND the final filename), so a captured Data/Meshes/ReadMe.txt is
    // owned by a mod storing meshes/readme.txt. The registry keys are
    // normalize_ci_key-shaped (dirs lowered, filename case preserved), and the
    // deploy deliberately keeps CI-equal filenames as distinct entries - so the
    // registry may hold meshes/readme.txt AND meshes/README.txt from different
    // mods. Iterate and match every entry whose fully-CI key equals ours; each
    // distinct registry entry contributes its owners, preserving the same
    // per-file "winner first, then alternatives" shape as a single-key lookup.
    const std::string full_key = resolver.normalize(mod_rel);
    for (const auto &[registry_key, owners] : registry) {
      (void)registry_key;
      if (resolver.normalize(registry_key) != full_key)
        continue;
      for (const auto &[mod_id, priority] : owners) {
        f.owners.push_back({mod_id, priority});
      }
    }
    if (conflict_reversed) {
      std::stable_sort(f.owners.begin(), f.owners.end(),
                       [](const OverwriteOwner &a, const OverwriteOwner &b) {
                         return a.priority < b.priority;
                       });
    } else {
      std::stable_sort(f.owners.begin(), f.owners.end(),
                       [](const OverwriteOwner &a, const OverwriteOwner &b) {
                         return a.priority > b.priority;
                       });
    }

    f.game_has_file = game_has_file(game_dir, rel);
    result.push_back(std::move(f));
  }

  return result;
}

size_t apply_sync_plan(const std::vector<OverwriteSyncTarget> &targets,
                       const std::filesystem::path &overwrite_dir,
                       const std::filesystem::path &mods_dir,
                       const std::string &mods_subpath,
                       const std::string &metadata_file, bool include_mod_id) {
  size_t moved = 0;

  std::set<std::string> ensured;
  for (const auto &target : targets) {
    if (target.mod_folder.empty())
      continue;

    auto mod_dir = mods_dir / target.mod_folder;
    std::error_code ec;

    // First destination for a folder: create it + write the game metadata
    // file so the mod scanner picks it up (MO2 createMod semantics).
    if (!std::filesystem::is_directory(mod_dir, ec) || ec) {
      ec.clear();
      std::filesystem::create_directories(mod_dir, ec);
      if (ec) {
        Logger::instance().error("overwrite_utils: cannot create " + mod_dir.string() +
                                 ": " + ec.message());
        continue;
      }
      if (ensured.insert(target.mod_folder).second && !metadata_file.empty()) {
        // Promoted Overwrite folders have no Nexus provenance - the
        // modid slot in MO2's meta.ini is the Nexus id namespace, so
        // leave it empty (-> writes "0" in the file, the MO2 "no
        // Nexus id" sentinel). Anything else would fake a Nexus
        // attribution on a folder that came from the game dir.
        ModMeta::write_game_metadata(mod_dir, metadata_file, target.mod_folder, "1.0",
                                     "");
      }
    }

    if (sync_overwrite_file(overwrite_dir, target.overwrite_rel, mod_dir, mods_subpath,
                            include_mod_id, target.mod_folder)) {
      ++moved;
    }
  }
  return moved;
}

bool try_normalize_overwrite_casing(const Path &overwrite_dir, std::size_t &merged) {
  merged = 0;
  std::size_t files = 0;
  std::vector<Merge> plan;
  if (!plan_merges(overwrite_dir, plan, files))
    return false;
  for (const auto &merge : plan) {
    if (!merge_dir_into(merge.dst, merge.src))
      return false;
    ++merged;
  }
  return true;
}

std::size_t normalize_overwrite_casing(const Path &overwrite_dir) {
  std::size_t merged = 0;
  if (!try_normalize_overwrite_casing(overwrite_dir, merged))
    Logger::instance().warn("Overwrite normalization incomplete; check " +
                            overwrite_dir.string());
  return merged;
}

}  // namespace engine
