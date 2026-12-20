#include "engine/mod/overwrite/overwrite_utils.h"

#include "engine/util/fs_utils.h"
#include "engine/index/conflict_engine.h"
#include "engine/vfs/path_resolver_registry.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"

#include <algorithm>
#include <map>
#include <set>
#include <system_error>

namespace engine {

namespace {

  namespace fs = std::filesystem;

  // Check each destination component before descending. Ancestors above the
  // caller's root are part of the configured location.
  bool ensure_destination_dir(const fs::path &root, const fs::path &dir,
                              std::error_code &ec) {
    const auto rel = dir.lexically_relative(root);
    if (rel.empty() || std::find(rel.begin(), rel.end(), "..") != rel.end()) {
      ec = std::make_error_code(std::errc::invalid_argument);
      return false;
    }

    auto current = root;
    auto ensure = [&]() {
      const auto status = fs::symlink_status(current, ec);
      if (status.type() == fs::file_type::not_found) {
        fs::create_directories(current, ec);
        return !ec;
      }
      if (!ec && !fs::is_directory(status))
        ec = std::make_error_code(std::errc::not_a_directory);
      return !ec;
    };
    if (!ensure())
      return false;
    for (const auto &part : rel) {
      if (part == ".")
        continue;
      current /= part;
      if (!ensure())
        return false;
    }
    return true;
  }

  bool move_file_robust(const fs::path &src, const fs::path &dst,
                        const fs::path &root, std::error_code &ec) {
    if (!ensure_destination_dir(root, dst.parent_path(), ec))
      return false;

    const auto status = fs::symlink_status(dst, ec);
    if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status)) {
      if (!ec)
        ec = std::make_error_code(fs::is_directory(status) ? std::errc::is_a_directory
                                                           : std::errc::invalid_argument);
      return false;
    }

    if (fs::is_regular_file(status)) {
      // POSIX rename is a successful no-op for two links to the same file.
      // Remove only a redundant name, never the sole entry through an alias.
      const bool same = fs::equivalent(src, dst, ec);
      if (ec)
        return false;
      if (same) {
        const auto src_dir = src.has_parent_path() ? src.parent_path() : fs::path(".");
        const auto dst_dir = dst.has_parent_path() ? dst.parent_path() : fs::path(".");
        const bool same_dir = fs::equivalent(src_dir, dst_dir, ec);
        if (ec)
          return false;
        if (same_dir) {
          bool saw_src = false, saw_dst = false;
          for (fs::directory_iterator it(src_dir, ec), end; !ec && it != end;
               it.increment(ec)) {
            const auto leaf = it->path().filename();
            saw_src |= leaf == src.filename();
            saw_dst |= leaf == dst.filename();
          }
          if (ec)
            return false;
          if (src.filename() == dst.filename() || !saw_src || !saw_dst) {
            ec = std::make_error_code(std::errc::invalid_argument);
            return false;
          }
        }
        if (!fs::remove(src, ec) && !ec)
          ec = std::make_error_code(std::errc::no_such_file_or_directory);
        return !ec;
      }
    }

    fs::rename(src, dst, ec);
    if (ec != std::errc::cross_device_link)
      return !ec;

    // Never dereference a source link or try to copy a directory as a file.
    if (!fs::is_regular_file(fs::symlink_status(src, ec))) {
      if (!ec)
        ec = std::make_error_code(std::errc::cross_device_link);
      return false;
    }

    // Only a successful mkdir gives us ownership of partial copy output.
    fs::path stage;
    for (int i = 0; i < 128; ++i) {
      stage = dst.parent_path() / (".gmm-overwrite-" + std::to_string(i));
      if (stage == dst) {
        stage.clear();
        continue;
      }
      if (fs::create_directory(stage, ec))
        break;
      if (ec && ec != std::errc::file_exists)
        return false;
      stage.clear();
    }
    if (stage.empty()) {
      ec = std::make_error_code(std::errc::file_exists);
      return false;
    }

    const auto staged = stage / "file";
    if (fs::copy_file(src, staged, ec))
      fs::rename(staged, dst, ec);
    else if (!ec)
      ec = std::make_error_code(std::errc::io_error);

    std::error_code cleanup_ec;
    if (ec)
      fs::remove(staged, cleanup_ec);
    fs::remove(stage, cleanup_ec);
    if (ec)
      return false;

    if (!fs::remove(src, ec) && !ec)
      ec = std::make_error_code(std::errc::no_such_file_or_directory);
    return !ec;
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
        if (!ensure_destination_dir(mod_root, dest, ec)) {
          ec.clear();
          ok = false;
          continue;
        }
        if (!move_entry_recursive(child, overwrite_root, mod_root, mods_subpath,
                                  include_mod_id, mod_id))
          ok = false;
      } else if (std::filesystem::is_regular_file(child, ec) && !ec) {
        if (!move_file_robust(child, dest, mod_root, ec)) {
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
  // applying the prefix-strip.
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
    if (!move_file_robust(src, dest, dest_mod_dir, ec)) {
      Logger::instance().error("overwrite_utils: failed to move " + src.string() +
                               " -> " + dest.string() + ": " + ec.message());
      ec.clear();
      return false;
    }

    prune_up(src.parent_path(), overwrite_dir);
    return true;
  }

  // Resolve `parent / name` to the on-disk casing of a CI-equal entry when the
  // exact-cased path does not exist (mirrors resolve_deploy_target_ci: reuse the
  // casing that is already on disk). Returns the exact path when nothing matches.
  std::filesystem::path resolve_child_ci(const std::filesystem::path &parent,
                                         const std::string &name) {
    std::error_code ec;
    const auto exact = parent / name;
    if (fs::symlink_status(exact, ec).type() != fs::file_type::not_found)
      return exact;
    for (const auto &entry : std::filesystem::directory_iterator(parent, ec)) {
      if (ec)
        break;
      if (name_matches_ci(entry.path(), name))
        return entry.path();
    }
    return exact;
  }

  // Move the contents of src into dst (both directories), merging nested
  // directories case-insensitively: dst/<child> resolves to an existing CI-equal
  // directory's casing, and an exact-name destination file is the same logical
  // file (the moved copy wins - "Meshes/x" and "meshes/x" collapse). Case-
  // different file names (README.txt vs readme.txt) stay side by side, matching
  // the registry which never case-folds the final filename. src is removed when
  // emptied. Symlinks are moved as-is, never followed. Returns false on failure.
  bool merge_dir_into(const std::filesystem::path &dst,
                      const std::filesystem::path &src) {
    std::error_code ec;
    std::filesystem::create_directories(dst, ec);
    if (ec)
      return false;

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
      const std::string name = child.filename().string();
      const auto dest        = resolve_child_ci(dst, name);

      std::error_code sec;
      const auto st = std::filesystem::symlink_status(child, sec);
      if (sec) {
        ec.clear();
        ok = false;
        continue;
      }
      if (std::filesystem::is_directory(st)) {
        std::error_code de;
        if (fs::is_directory(fs::symlink_status(dest, de)) && !de) {
          if (!merge_dir_into(dest, child))
            ok = false;
        } else {
          de.clear();
          if (!move_file_robust(child, dest, dst, ec)) {
            Logger::instance().error("overwrite_utils: failed to move " +
                                     child.string() + " -> " + dest.string() + ": " +
                                     ec.message());
            ec.clear();
            ok = false;
          }
        }
      } else {
        // Same exact-name file = the same logical file (the moved copy
        // wins). Case-different file names are left side by side - the
        // registry does not case-fold the final filename, so README.txt
        // and readme.txt are distinct files.
        const auto dest = dst / name;
        if (!move_file_robust(child, dest, dst, ec)) {
          Logger::instance().error("overwrite_utils: failed to move " + child.string() +
                                   " -> " + dest.string() + ": " + ec.message());
          ec.clear();
          ok = false;
        }
      }
    }

    prune_up(src, src.parent_path());
    return ok;
  }

  // Count regular files under dir (symlinks not followed). Used to pick the
  // surviving casing when two CI-equal directories merge.
  std::size_t count_files_recursive(const std::filesystem::path &dir) {
    std::error_code ec;
    std::size_t n = 0;
    std::filesystem::recursive_directory_iterator it(
        dir, std::filesystem::directory_options::skip_permission_denied, ec);
    auto end = std::filesystem::recursive_directory_iterator();
    while (it != end && !ec) {
      if (it->is_regular_file())
        ++n;
      it.increment(ec);
    }
    return n;
  }

  // One level of the CI normalization: recurse into child dirs (post-order),
  // then merge CI-duplicate directories at this level. Returns the number of
  // directories merged away.
  std::size_t normalize_level(const std::filesystem::path &dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
      return 0;
    ec.clear();

    struct Entry {
      std::filesystem::path path;
      std::string name;
      std::string lower;
      bool is_dir = false;
    };
    std::vector<Entry> entries;
    std::filesystem::directory_iterator it(dir, ec);
    auto end = std::filesystem::directory_iterator();
    while (it != end && !ec) {
      std::error_code sec;
      const auto st = std::filesystem::symlink_status(it->path(), sec);
      if (!sec && st.type() != std::filesystem::file_type::symlink) {
        auto name  = it->path().filename().string();
        auto lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
          return static_cast<char>(std::tolower(c));
        });
        entries.push_back({it->path(), std::move(name), std::move(lower),
                           std::filesystem::is_directory(st)});
      }
      it.increment(ec);
      if (ec)
        ec.clear();
    }

    // Children first: nested collisions resolve before their parents merge, so
    // content moved by a parent-level merge is already normalized.
    std::size_t merged = 0;
    for (const auto &e : entries)
      if (e.is_dir)
        merged += normalize_level(e.path);

    // Bucket immediate children by lowercased name and merge dir collisions.
    std::map<std::string, std::vector<Entry>> buckets;
    for (const auto &e : entries)
      buckets[e.lower].push_back(e);

    for (const auto &[lower, group] : buckets) {
      (void)lower;
      std::vector<const Entry *> dirs, files;
      for (const auto &e : group)
        (e.is_dir ? dirs : files).push_back(&e);
      if (dirs.size() <= 1)
        continue;

      const Entry *keep      = dirs.front();
      std::size_t keep_count = count_files_recursive(keep->path);
      for (size_t i = 1; i < dirs.size(); ++i) {
        const std::size_t c = count_files_recursive(dirs[i]->path);
        if (c > keep_count || (c == keep_count && dirs[i]->name < keep->name)) {
          keep       = dirs[i];
          keep_count = c;
        }
      }

      for (const Entry *other : dirs) {
        if (other == keep)
          continue;
        if (merge_dir_into(keep->path, other->path)) {
          ++merged;
        } else {
          Logger::instance().error("overwrite CI-normalize: failed to merge " +
                                   other->path.string() + " into " +
                                   keep->path.string());
        }
      }

      if (!files.empty())
        Logger::instance().warn(
            "overwrite CI-normalize: " + std::to_string(files.size()) +
            " file(s) collide case-insensitively with directory " +
            keep->path.string() + "; left in place");
    }
    return merged;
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
  if (!ensure_destination_dir(mod_dir, mod_dir, ec)) {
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

  if (!ensure_destination_dir(mod_dir, mod_dir, ec)) {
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
  if (!move_file_robust(entry_path, dest, mod_dir, ec)) {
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
    const bool missing =
        fs::symlink_status(mod_dir, ec).type() == fs::file_type::not_found;
    if (!ensure_destination_dir(mods_dir, mod_dir, ec)) {
      Logger::instance().error("overwrite_utils: cannot create " + mod_dir.string() +
                               ": " + ec.message());
      continue;
    }
    if (missing) {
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

std::size_t normalize_overwrite_casing(const std::filesystem::path &overwrite_dir) {
  std::error_code ec;
  if (!std::filesystem::is_directory(overwrite_dir, ec) || ec)
    return 0;
  return normalize_level(overwrite_dir);
}

}  // namespace engine
