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

namespace engine {

FomodFileInstaller::FomodFileInstaller(const std::filesystem::path &modRoot,
                                       const std::shared_ptr<FomodViewModel> &viewModel)
    : mModRoot(modRoot), mViewModel(viewModel) {}

static bool copy_file_to(const std::filesystem::path &src,
                         const std::filesystem::path &dst, std::error_code &ec) {
  std::filesystem::create_directories(dst.parent_path(), ec);
  if (ec)
    return false;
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
                              DestPaths &paths) {
  std::error_code traversal;
  for (std::filesystem::directory_iterator it(srcDir, traversal), end;
       !traversal && it != end; it.increment(traversal)) {
    const auto &src = it->path();
    const auto status = it->status(traversal);
    if (traversal)
      break;
    const auto childRel = first_dest_path(paths, dstRel / src.filename());
    if (std::filesystem::is_directory(status)) {
      if (!copy_dir_children(src, childRel, installTmp, paths))
        return false;
    } else if (std::filesystem::is_regular_file(status)) {
      std::error_code copyError;
      if (!copy_file_to(src, installTmp / childRel, copyError)) {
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
                                  Match &stagingMatches, const Sources *approved) {
  const auto original = stagingMatches;
  const auto valid = [&] { return parentMatches() && original && original(staging); };
  if (!valid() || !plain_tree(staging))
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
  DestPaths destPaths;
  for (const auto &file : filesToInstall) {
    if (!valid() || !output(installTmp))
      return false;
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

    if (file.isFolder) {
      // Copy the contents of the folder, not the folder itself. An empty
      // destination puts the children at the install root; a non-empty
      // one prefixes them (FOMOD Plus FileInstaller.cpp:58-64).
      std::filesystem::path dstRel;
      if (file.destination.has_value() && !file.destination->empty()) {
        const auto safeDest =
            safe_join(mModRoot, normalize_separators(*file.destination));
        if (!safeDest) {
          continue;
        }
        dstRel = safeDest->lexically_relative(mModRoot);
      }
      if (!copy_dir_children(sourcePath, dstRel, installTmp, destPaths))
        return false;
    } else {
      // The destination relative path (from the mod root) is what ends up
      // inside the install tree, at the spelling first written for it.
      const auto dstRel =
          first_dest_path(destPaths, targetPath->lexically_relative(mModRoot));
      const auto dst = installTmp / dstRel;
      if (!copy_file_to(sourcePath, dst, ec)) {
        Logger::instance().error("FomodFileInstaller: failed to copy " + file.source +
                                 ": " + ec.message());
        return false;
      }
    }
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
