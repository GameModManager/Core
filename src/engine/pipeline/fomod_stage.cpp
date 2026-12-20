#include "engine/pipeline/fomod_stage.h"
#include "engine/pipeline/pipeline.h"
#include "engine/mod/model/mod.h"
#include "engine/mod/fomod/condition_tester.h"
#include "engine/mod/fomod/file_installer.h"
#include "engine/mod/fomod/fomod_utils.h"
#include "engine/mod/fomod/fomod_view_model.h"
#include "engine/mod/fomod/module_config.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/log/logger.h"
#include "engine/vfs/path_resolver.h"
#include "platform/platform.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace engine {

namespace {

  // File-state resolution for FileDependencyType conditions at install time
  // (FOMOD Plus resolves against the in-progress mod tree + game data): a file
  // is Active when present in the archive content being installed or in the
  // game's data directory; Inactive is not distinguishable here, so everything
  // present resolves to Active.
  class StagingFileStateResolver final : public FomodFileStateResolver {
  public:
    StagingFileStateResolver(std::filesystem::path contentRoot,
                             std::filesystem::path gameDataDir)
        : contentRoot_(std::move(contentRoot)), gameDataDir_(std::move(gameDataDir)) {}

    FileDependencyTypeEnum file_state(const std::string &fileName) override {
      // FOMOD paths are Windows-native; resolve case-insensitively so a
      // condition referencing "meshes\Skeleton.nif" matches Meshes/...
      if (vfs::PathResolver(contentRoot_).exists(fileName)) {
        return FileDependencyTypeEnum::Active;
      }
      if (!gameDataDir_.empty() && vfs::PathResolver(gameDataDir_).exists(fileName)) {
        return FileDependencyTypeEnum::Active;
      }
      return FileDependencyTypeEnum::Missing;
    }

  private:
    std::filesystem::path contentRoot_;
    std::filesystem::path gameDataDir_;
  };

  // FOMOD Plus findFomodDirectory lives in engine/mod/fomod/fomod_utils.h (shared
  // with ExtractStage, which must not reshape FOMOD archives).

  // Previously persisted FOMOD choices from a reinstall: read [fomod] choices
  // from the mod folder's meta.ini (written by InstallStage).
  std::string read_previous_choices(const std::filesystem::path &modsDir,
                                    const std::string &folderName) {
    if (modsDir.empty() || folderName.empty()) {
      return {};
    }
    const auto metaPath = modsDir / folderName / "meta.ini";
    std::ifstream f(metaPath);
    if (!f) {
      return {};
    }
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    ModMeta meta;
    if (!meta.parse(content)) {
      return {};
    }
    return meta.get("fomod", "choices");
  }

  // A FOMOD can reference hundreds of files that are not in its archive, and
  // the list is only useful to a user who can recognise it: name the first few,
  // count the rest.
  std::string describe_missing(const std::vector<std::string> &missing) {
    constexpr std::size_t kMaxNamed = 5;
    std::string out = std::to_string(missing.size()) + " file(s) referenced by the installer";
    for (std::size_t i = 0; i < missing.size() && i < kMaxNamed; ++i)
      out += (i ? ", " : " - ") + missing[i];
    if (missing.size() > kMaxNamed)
      out += ", ...";
    return out;
  }

  // Flatten content_root/* into staging_root (used when find_fomod_dir descended
  // into a single wrapper directory), so InstallStage copies a flat tree.
  bool flatten_into(const std::filesystem::path &stagingRoot,
                    const std::filesystem::path &contentRoot) {
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(contentRoot, ec)) {
      if (ec) {
        return false;
      }
      const auto dest = stagingRoot / entry.path().filename();
      ec = rename_no_replace(entry.path(), dest);
      if (ec) {
        return false;
      }
    }
    return std::filesystem::remove(contentRoot, ec);
  }

}  // namespace

bool FomodStage::execute(Mod &mod, PipelineContext &ctx) {
  const bool owned = bool(ctx.scratch_matches);
  std::filesystem::path stagingRoot;
  if (owned) {
    stagingRoot = ctx.extraction_scratch / "payload";
  } else {
    for (const auto &f : mod.files) {
      auto p = std::filesystem::path(f.relative_path);
      if (std::filesystem::is_directory(p)) {
        stagingRoot = p;
        break;
      }
    }
  }

  if (stagingRoot.empty()) {
    Logger::instance().debug(
        "FomodStage: no extracted directory found, nothing to check");
    return true;
  }

  auto direct = owned ? DirectoryMatch{} : pin_directory(stagingRoot);
  auto &matches = owned ? ctx.payload_matches : direct;
  const auto parentMatches = [&] {
    return !owned || (ctx.scratch_matches && ctx.scratch_matches(ctx.extraction_scratch));
  };
  const auto changed = [&] {
    // Refuse recursive pipeline cleanup of an untrusted tree, even on cancel.
    if (owned)
      ctx.payload_matches = {};
    ctx.error_message = "the FOMOD staging directory changed or contains links";
    return false;
  };
  if (!parentMatches() || !matches || !matches(stagingRoot) ||
      !FomodFileInstaller::plain_tree(stagingRoot))
    return changed();

  // Not a FOMOD unless a fomod/ dir with ModuleConfig.xml is present
  // (FOMOD Plus isArchiveSupported).
  const auto fomodDir = find_fomod_dir(stagingRoot);
  if (!fomodDir) {
    return true;
  }
  const auto moduleConfigPath = resolve_regular_file_ci(
      *fomodDir, toLower(std::string(fomod_files::MODULE_CONFIG)));
  if (moduleConfigPath.empty()) {
    return true;
  }

  Logger::instance().info("FomodStage: FOMOD installer detected for '" + mod.name +
                          "'");

  // From here on this is a FOMOD install: the wizard (or the manual skip)
  // owns the mod name, so InstallStage must not show its non-FOMOD name
  // dialog.
  ctx.fomod_detected = true;

  // Content root = the directory that contains fomod/ (FOMOD Plus's
  // mFomodPath). FOMOD file sources are relative to it.
  const auto contentRoot = fomodDir->parent_path();

  const auto contentMatches = pin_directory(contentRoot);
  const auto metadataMatches = pin_directory(*fomodDir);
  const auto unchanged = [&] {
    return parentMatches() && matches && matches(stagingRoot) &&
           contentMatches && contentMatches(contentRoot) &&
           metadataMatches && metadataMatches(*fomodDir) &&
           FomodFileInstaller::plain_tree(stagingRoot) &&
           find_fomod_dir(stagingRoot) == fomodDir;
  };

  auto moduleConfig = std::make_unique<ModuleConfiguration>();
  try {
    moduleConfig->deserialize(moduleConfigPath);
  } catch (const XmlParseException &e) {
    Logger::instance().error("FomodStage: error parsing ModuleConfig.xml: " +
                             std::string(e.what()));
    ctx.error_message = "the FOMOD installer's ModuleConfig.xml could not be read (" +
                        std::string(e.what()) +
                        ") - the installer is malformed, so the correct files "
                        "cannot be chosen";
    return false;
  }

  // C#-script installers are not supported (the FOMOD spec lets authors ship
  // arbitrary C#). Abort with a clear message instead of a wrong install.
  if (moduleConfig->hasCSharpScript()) {
    Logger::instance().warn(
        "FomodStage: '<csharpScript>' FOMOD installers are not supported - "
        "install '" +
        mod.name + "' manually");
    ctx.error_message = "this mod's FOMOD installer uses a C# script, which "
                        "GameModManager does not support - install '" +
                        mod.name + "' manually instead";
    return false;
  }

  auto infoFile = std::make_unique<FomodInfoFile>();
  const auto infoPath =
      resolve_regular_file_ci(*fomodDir, std::string(fomod_files::INFO_XML));
  if (!infoPath.empty()) {
    try {
      infoFile->deserialize(infoPath);
    } catch (const XmlParseException &e) {
      // info.xml is optional; a broken one only costs the metadata.
      Logger::instance().error("FomodStage: error parsing info.xml: " +
                               std::string(e.what()));
    }
  }

  // Version from info.xml when the download didn't provide one (FOMOD Plus).
  if (mod.version.empty() && !infoFile->getVersion().empty()) {
    mod.version = infoFile->getVersion();
  }

  // Suggested name: info.xml name wins over the archive-derived one
  // (FOMOD Plus GUESS_FALLBACK). The wizard may override it via the decision.
  std::string suggestedName =
      infoFile->getName().empty() ? mod.name : infoFile->getName();
  if (suggestedName.empty()) {
    suggestedName = mod.id;
  }

  // Previous choices from a reinstall, matched by mod folder name.
  const std::string previousChoices =
      read_previous_choices(ctx.mods_dir, suggestedName);

  // View model with the staging resolver; no game-version source exists yet,
  // so version conditions pass with a logged warning (the documented default
  // keeps author-recommended selections visible).
  std::filesystem::path gameDataDir = ctx.game_dir;
  if (!ctx.game_dir.empty() &&
      std::filesystem::is_directory(ctx.game_dir / ctx.deploy_prefix)) {
    gameDataDir = ctx.game_dir / ctx.deploy_prefix;
  }
  StagingFileStateResolver resolver(contentRoot, gameDataDir);
  auto viewModel = FomodViewModel::create(&resolver, nullptr, std::move(moduleConfig),
                                          std::move(infoFile));

  std::string choicesJson;
  std::string modName;
  bool ignoreMissing = false;

  if (ctx.fomod_query_cb) {
    const auto decision =
        ctx.fomod_query_cb(viewModel, contentRoot, suggestedName, previousChoices);
    if (!unchanged())
      return changed();
    if (decision.manual) {
      // Manual install: skip the wizard's option selection and install
      // the archive contents as-is. fomod/ is installer metadata and
      // never becomes part of the mod (same rule as the wizard path).
      std::error_code ec;
      std::filesystem::remove_all(*fomodDir, ec);
      if (ec) {
        ctx.error_message = "could not remove FOMOD installer metadata";
        return false;
      }
      if (contentRoot != stagingRoot) {
        if (!flatten_into(stagingRoot, contentRoot)) {
          Logger::instance().error("FomodStage: failed to flatten manual install");
          ctx.error_message =
              "the manual FOMOD install could not be unpacked - the archive's "
              "top-level wrapper folder could not be moved into " +
              stagingRoot.string();
          return false;
        }
      }
      mod.name = decision.mod_name.empty() ? suggestedName : decision.mod_name;
      if (mod.name.empty()) {
        mod.name = mod.id;
      }
      Logger::instance().debug("FomodStage: manual install (FOMOD wizard skipped)");
      return true;
    }
    if (!decision.accept) {
      Logger::instance().debug("FomodStage: FOMOD install canceled by user");
      ctx.canceled = true;
      return false;
    }
    choicesJson   = decision.choices_json;
    modName       = decision.mod_name;
    ignoreMissing = decision.ignore_missing;
  } else {
    // Headless: restore previously persisted choices; without them there is
    // no way to know what the user wants - abort rather than guess.
    if (previousChoices.empty()) {
      Logger::instance().error(
          "FomodStage: FOMOD installer requires a wizard - run the install "
          "from the GUI (mod '" +
          mod.name + "')");
      ctx.error_message = "this mod's FOMOD installer has to ask which files to "
                          "install, and there is no GUI to ask on - run the "
                          "install from the main window (mod '" +
                          mod.name + "')";
      return false;
    }
    choicesJson = previousChoices;
  }

  // Apply restored/returned choices (defaults remain when none are given).
  if (!choicesJson.empty()) {
    try {
      viewModel->selectFromJson(nlohmann::json::parse(choicesJson));
    } catch (...) {
      Logger::instance().warn(
          "FomodStage: failed to parse previous choices; using defaults");
    }
  }

  FomodFileInstaller installer(contentRoot, viewModel);
  std::vector<std::string> missing;
  if (!ctx.fomod_query_cb && !unchanged())
    return changed();
  if (!installer.apply_to(&missing, stagingRoot, parentMatches, matches)) {
    ctx.error_message = "the FOMOD installer could not lay down the selected files"
                        + (missing.empty()
                               ? std::string(" - see the log for the cause")
                               : " - " + describe_missing(missing) +
                                     " are missing from the archive");
    return false;
  }

  if (!missing.empty()) {
    for (const auto &m : missing) {
      Logger::instance().warn(
          "FomodStage: FOMOD references a file missing from the archive: " + m);
    }
    if (!ignoreMissing) {
      Logger::instance().error(
          "FomodStage: files referenced by the FOMOD were missing from the "
          "archive - install aborted; re-run and accept the missing-file "
          "warning to force the install");
      ctx.error_message = describe_missing(missing) +
                          " are not in the archive - the install was aborted "
                          "rather than install a broken mod; re-run it and "
                          "accept the missing-file warning to install anyway";
      return false;
    }
  }

  ctx.fomod_choices_json = choicesJson;
  if (!modName.empty()) {
    mod.name = modName;
  } else if (!suggestedName.empty()) {
    mod.name = suggestedName;
  }

  Logger::instance().debug("FomodStage: FOMOD install applied");
  return true;
}

}  // namespace engine
