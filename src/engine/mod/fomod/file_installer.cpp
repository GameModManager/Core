#include "engine/mod/fomod/file_installer.h"

#include "engine/mod/fomod/fomod_utils.h"
#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"
#include "engine/vfs/path_resolver.h"
#include "platform/platform.h"

#include <algorithm>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace engine {

FomodFileInstaller::FomodFileInstaller(const std::filesystem::path &modRoot,
                                       const std::shared_ptr<FomodViewModel> &viewModel)
    : mModRoot(modRoot), mViewModel(viewModel) {}

using CreatedDirs = std::unordered_set<std::string>;

static bool ensure_parent_dir(const std::filesystem::path &parent,
                              CreatedDirs &created, std::error_code &ec) {
  if (parent.empty())
    return true;
  const std::string key = parent.string();
  if (created.find(key) != created.end())
    return true;
  std::filesystem::create_directories(parent, ec);
  if (ec)
    return false;
  created.insert(key);
  return true;
}

static bool place_file_to(const std::filesystem::path &src,
                          const std::filesystem::path &dst, CreatedDirs &created,
                          bool allow_move, std::error_code &ec) {
  if (!ensure_parent_dir(dst.parent_path(), created, ec))
    return false;
  if (allow_move) {
    // Move instead of byte-copying when the source is consumed once on the
    // same filesystem. Falls back to copy on EXDEV or unexpected failure.
    std::error_code mv_ec;
    if (std::filesystem::exists(dst, mv_ec))
      std::filesystem::remove(dst, mv_ec);
    mv_ec.clear();
    std::filesystem::rename(src, dst, mv_ec);
    if (!mv_ec)
      return true;
    ec.clear();
  }
  return std::filesystem::copy_file(
      src, dst, std::filesystem::copy_options::overwrite_existing, ec);
}

// Lowercased destination -> the destination actually written the first time.
// A FOMOD may spell one logical file several ways (Interface/Tweenmenu.swf,
// interface/tweenmenu.swf, INTERFACE/TWEENMENU.SWF). Windows writes those to a
// single file; a case-sensitive filesystem writes three, and they then collide
// at deploy time with the later one silently overwriting the earlier. Keying on
// the lowercased path makes every later spelling reuse the first destination,
// so it overwrites that one file. Scoped to a single mod's install: two mods
// shipping the same path is an ordinary cross-mod conflict and stays one.
using DestPaths = std::unordered_map<std::string, std::string>;

static std::filesystem::path first_dest_path(DestPaths &paths,
                                             const std::filesystem::path &rel) {
  std::filesystem::path resolved;
  for (const auto &part : rel) {
    if (part.empty() || part == ".")
      continue;
    resolved /= part;
    const auto spelling = resolved.string();
    resolved = paths.try_emplace(toLower(spelling), spelling).first->second;
  }
  return resolved;
}

static bool copy_dir_children(const std::filesystem::path &srcDir,
                              const std::filesystem::path &dstRel,
                              const std::filesystem::path &installTmp,
                              DestPaths &paths, CreatedDirs &created,
                              bool allow_move) {
  std::error_code traversal;
  for (std::filesystem::directory_iterator it(srcDir, traversal), end;
       !traversal && it != end; it.increment(traversal)) {
    const auto &src = it->path();
    const auto status = it->status(traversal);
    if (traversal)
      break;
    const auto childRel = first_dest_path(paths, dstRel / src.filename());
    if (std::filesystem::is_directory(status)) {
      if (!copy_dir_children(src, childRel, installTmp, paths, created, allow_move))
        return false;
    } else if (std::filesystem::is_regular_file(status)) {
      std::error_code copyError;
      if (!place_file_to(src, installTmp / childRel, created, allow_move, copyError)) {
        Logger::instance().error("FomodFileInstaller: failed to copy " +
                                 src.string() + ": " + copyError.message());
        return false;
      }
    } else {
      return false;
    }
  }
  if (traversal) {
    Logger::instance().error("FomodFileInstaller: incomplete enumeration of " +
                             srcDir.string() + ": " + traversal.message());
    return false;
  }
  return true;
}

// Normalize and reject paths that escape the mod root (path traversal).
static std::optional<std::filesystem::path> safe_join(const std::filesystem::path &root,
                                                      const std::string &relative) {
  const auto root_normal = root.lexically_normal();
  const auto rel         = std::filesystem::path(normalize_separators(relative));
  if (rel.has_root_path() || std::any_of(rel.begin(), rel.end(), [](const auto &part) {
        return part.has_root_path();
      }))
    return std::nullopt;
  const auto joined           = (root_normal / rel).lexically_normal();
  const auto relative_to_root = joined.lexically_relative(root_normal);
  if (relative_to_root.empty() || relative_to_root == ".." ||
      (relative_to_root.begin() != relative_to_root.end() &&
       *relative_to_root.begin() == "..")) {
    Logger::instance().error("FomodFileInstaller: path escapes mod root, skipping: " +
                             relative);
    return std::nullopt;
  }
  return joined;
}

bool FomodFileInstaller::plain_tree(const std::filesystem::path &root) {
  if (!pin_directory(root))
    return false;
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(root, ec), end;
       !ec && it != end; it.increment(ec)) {
    const auto status = it->symlink_status(ec);
    if (ec)
      return false;
    if (std::filesystem::is_directory(status)) {
      if (!pin_directory(it->path())) // also rejects Windows junctions
        return false;
    } else if (!std::filesystem::is_regular_file(status) ||
               std::filesystem::hard_link_count(it->path(), ec) != 1 || ec) {
      return false;
    }
  }
  return !ec;
}

bool FomodFileInstaller::apply(std::vector<std::string> *missing) {
  auto matches = pin_directory(mModRoot);
  return apply_to(missing, mModRoot, [] { return true; }, matches);
}

bool FomodFileInstaller::apply_to(std::vector<std::string> *missing,
                                  const std::filesystem::path &staging,
                                  const std::function<bool()> &parentMatches,
                                  Match &stagingMatches, const Sources *approved,
                                  const std::function<void(int percent)> &on_progress,
                                  bool staging_verified) {
  const auto original = stagingMatches;
  const auto valid = [&] { return parentMatches() && original && original(staging); };
  if (!valid() || (!staging_verified && !plain_tree(staging)))
    return false;

  auto leaf = staging.lexically_normal();
  if (!leaf.has_filename())
    leaf = leaf.parent_path();
  if (!leaf.has_filename() || leaf.filename() == "." || leaf.filename() == ".." ||
      !original(leaf))
    return false;
  auto installTmp = leaf;
  installTmp += "_gmm_fomod_install";
  auto backup = leaf;
  backup += "_gmm_fomod_original";
  std::error_code ec;
  if (!valid() || !std::filesystem::create_directory(installTmp, ec))
    return false;
  const auto output = pin_directory(installTmp);
  if (!output)
    return false;
  struct OutputCleanup {
    const std::filesystem::path &path;
    const std::function<bool()> &parent;
    const Match &matches;
    ~OutputCleanup() {
      std::error_code error;
      if (parent() && matches(path))
        std::filesystem::remove_all(path, error);
    }
  } cleanup{installTmp, parentMatches, output};

  const auto filesToInstall = collect_files_to_install(*mViewModel);
  Logger::instance().info("FomodFileInstaller: installing " +
                          std::to_string(filesToInstall.size()) + " files");

  const vfs::PathResolver resolver(mModRoot);
  struct ResolvedEntry {
    engine::File file;
    std::filesystem::path source_path;
    std::filesystem::path target_path;
  };
  std::vector<ResolvedEntry> resolved;
  resolved.reserve(filesToInstall.size());
  std::unordered_map<std::string, size_t> source_counts;
  for (const auto &file : filesToInstall) {
    // FOMOD sources are Windows-native (backslash separators, arbitrary
    // case). PathResolver normalizes separators and matches each component
    // case-insensitively against the on-disk tree.
    const auto gf = resolver.resolve(file.source, ec);
    if (ec) {
      Logger::instance().error("FomodFileInstaller: cannot resolve " + file.source +
                               ": " + ec.message());
      return false;
    }
    if (!gf) {
      // Distinguish an escape (absolute / "..") from a plain miss so the
      // log message matches the old resolve_path contract.
      const std::filesystem::path rel(normalize_separators(file.source));
      bool escaped = file.source.empty() || rel.has_root_path();
      for (const auto &part : rel) {
        if (part == "..") {
          escaped = true;
          break;
        }
      }
      if (escaped) {
        Logger::instance().error(
            "FomodFileInstaller: path escapes mod root, skipping: " + file.source);
        continue;
      }
      Logger::instance().error("FomodFileInstaller: could not find source: " +
                               file.source);
      if (approved && !approved->count(file.source)) {
        if (missing)
          missing->push_back(file.source);
        return false;
      }
      if (!approved && missing)
        missing->push_back(file.source);
      continue;
    }
    const auto sourcePath = gf->absolute();

    // Destination defaults to the source path; a non-empty <destination>
    // remaps the file (FOMOD Plus uses it verbatim - no auto Data prefix).
    auto targetRel = file.source;
    if (file.destination.has_value() && !file.destination->empty()) {
      targetRel = *file.destination;
    }
    const auto targetPath = safe_join(mModRoot, normalize_separators(targetRel));
    if (!targetPath) {
      continue;
    }
    ++source_counts[toLower(sourcePath.lexically_normal().string())];
    resolved.push_back(ResolvedEntry{file, sourcePath, *targetPath});
  }

  // Collect only folder keys so overlap detection stays fast even on FOMODs
  // with thousands of individual <file> entries (no O(N^2) scan).
  std::vector<std::string> folder_keys;
  for (const auto &entry : resolved) {
    if (entry.file.isFolder)
      folder_keys.push_back(toLower(entry.source_path.lexically_normal().string()));
  }
  auto is_unique_source = [&](const ResolvedEntry &entry) {
    const std::string key = toLower(entry.source_path.lexically_normal().string());
    if (source_counts[key] != 1)
      return false;
    auto overlaps = [](const std::string &a, const std::string &b) {
      if (a == b)
        return false;
      return (a.size() > b.size() && a.compare(0, b.size(), b) == 0 &&
              a[b.size()] == '/') ||
             (b.size() > a.size() && b.compare(0, a.size(), a) == 0 &&
              b[a.size()] == '/');
    };
    for (const auto &fkey : folder_keys) {
      if (overlaps(key, fkey))
        return false;
    }
    if (entry.file.isFolder) {
      for (const auto &[other_key, _] : source_counts) {
        if (overlaps(key, other_key))
          return false;
      }
    }
    return true;
  };

  DestPaths destPaths;
  CreatedDirs createdDirs;
  if (!valid() || !output(installTmp))
    return false;
  for (size_t i = 0; i < resolved.size(); ++i) {
    const auto &entry = resolved[i];
    const bool allow_move = is_unique_source(entry);
    if (entry.file.isFolder) {
      // Move/copy the contents of the folder, not the folder itself. An empty
      // destination puts the children at the install root; a non-empty
      // one prefixes them (FOMOD Plus FileInstaller.cpp:58-64).
      std::filesystem::path dstRel;
      if (entry.file.destination.has_value() && !entry.file.destination->empty()) {
        const auto safeDest =
            safe_join(mModRoot, normalize_separators(*entry.file.destination));
        if (!safeDest) {
          continue;
        }
        dstRel = safeDest->lexically_relative(mModRoot);
      }
      if (!copy_dir_children(entry.source_path, dstRel, installTmp, destPaths,
                             createdDirs, allow_move))
        return false;
    } else {
      // The destination relative path (from the mod root) is what ends up
      // inside the install tree, at the spelling first written for it.
      const auto dstRel =
          first_dest_path(destPaths, entry.target_path.lexically_relative(mModRoot));
      const auto dst = installTmp / dstRel;
      if (!place_file_to(entry.source_path, dst, createdDirs, allow_move, ec)) {
        Logger::instance().error("FomodFileInstaller: failed to copy " +
                                 entry.file.source + ": " + ec.message());
        return false;
      }
    }
    if (on_progress)
      on_progress(static_cast<int>((i + 1) * 100 / resolved.size()));
  }

  // Keep the reservation in place and never replace a competing entry.
  if (!valid() || !output(installTmp) || rename_no_replace(leaf, backup))
    return false;
  if (!parentMatches() || !original(backup) || !output(installTmp) ||
      rename_no_replace(installTmp, leaf)) {
    if (parentMatches() && original(backup) && rename_no_replace(backup, leaf))
      Logger::instance().error("FomodFileInstaller: original retained at " +
                               path_to_utf8(backup));
    return false;
  }
  if (!parentMatches() || !output(staging))
    return false;
  stagingMatches = output;
  if (!original(backup))
    return false;
  std::filesystem::remove_all(backup, ec);
  if (ec)
    return false;

  Logger::instance().debug("FomodFileInstaller: install complete");
  return true;
}

std::string FomodFileInstaller::generateFomodJson() const {
  return generate_fomod_json(*mViewModel);
}

std::vector<engine::File> collect_files_to_install(const FomodViewModel &view_model) {
  const auto &fomodFile       = view_model.fomod_file();
  const auto &conditionTester = view_model.condition_tester();
  const auto &flags           = view_model.flag_map();

  std::vector<engine::File> allFiles;

  // Required files from the FOMOD.
  const FileList &requiredInstallFiles = fomodFile.requiredInstallFiles;
  allFiles.insert(allFiles.end(), requiredInstallFiles.files.begin(),
                  requiredInstallFiles.files.end());

  // Later flags cannot retroactively change the visibility of earlier steps.
  for (const int index : view_model.mVisibleStepIndices) {
    const auto &stepViewModel = view_model.mSteps[index];
    for (const auto &groupViewModel : stepViewModel->getGroups()) {
      for (const auto &pluginViewModel : groupViewModel->getPlugins()) {
        const auto &plugin = pluginViewModel->getPlugin();
        for (const auto &file : plugin->files.files) {
          if (pluginViewModel->isSelected() || file.alwaysInstall ||
              (file.installIfUsable &&
               conditionTester.getPluginTypeDescriptorState(plugin, flags) !=
                   PluginTypeEnum::NotUsable)) {
            allFiles.push_back(file);
          }
        }
      }
    }
  }

  // Conditional install files.
  for (const auto &pattern : fomodFile.conditionalFileInstalls.patterns) {
    if (conditionTester.testCompositeDependency(flags, pattern.dependencies)) {
      const auto &files = pattern.files.files;
      allFiles.insert(allFiles.end(), files.begin(), files.end());
    }
  }

  // Stable sort by ascending priority: equal-priority files keep their XML
  // order, so a later entry overwrites an earlier one at the same priority.
  std::stable_sort(allFiles.begin(), allFiles.end(),
                   [](const engine::File &a, const engine::File &b) {
                     return a.priority < b.priority;
                   });

  return allFiles;
}

std::string generate_fomod_json(const FomodViewModel &view_model) {
  nlohmann::json fomodJson;
  fomodJson["steps"] = nlohmann::json::array();
  // Preserve the XML indices of saved choices even when all steps are hidden.
  for (const auto &stepViewModel : view_model.mSteps) {
    auto stepJson      = nlohmann::json::object();
    stepJson["name"]   = stepViewModel->getName();
    stepJson["groups"] = nlohmann::json::array();

    for (const auto &groupViewModel : stepViewModel->getGroups()) {
      auto groupJson       = nlohmann::json::object();
      groupJson["name"]    = groupViewModel->getName();
      auto pluginArray     = nlohmann::json::array();
      auto deselectedArray = nlohmann::json::array();

      for (const auto &pluginViewModel : groupViewModel->getPlugins()) {
        if (pluginViewModel->isSelected()) {
          pluginArray.emplace_back(pluginViewModel->getName());
        }
        if (!pluginViewModel->isSelected() && pluginViewModel->wasManuallySet()) {
          deselectedArray.emplace_back(pluginViewModel->getName());
        }
      }
      groupJson["plugins"]    = pluginArray;
      groupJson["deselected"] = deselectedArray;
      stepJson["groups"].emplace_back(groupJson);
    }
    fomodJson["steps"].emplace_back(stepJson);
  }
  return fomodJson.dump();
}

}  // namespace engine
