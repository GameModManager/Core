#include "engine/pipeline/fomod_stage.h"
#include "engine/pipeline/pipeline.h"
#include "engine/util/fs_utils.h"
#include "engine/mod/model/mod.h"
#include "engine/mod/model/profile.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/instance/instance.h"
#include "engine/instance/toml_utils.h"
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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace engine {

namespace {

  namespace fs = std::filesystem;

  // Read the fixed file version without loading or running the game (including
  // Windows games installed under Proton). Only follow a single RT_VERSION
  // name/language. Offsets in the resource tree are relative to its root.
  std::string executable_version(const fs::path &exe) {
    std::ifstream input(exe, std::ios::binary);
    auto read = [&](std::uint64_t offset, unsigned count = 4) {
      unsigned char bytes[4]{};
      input.seekg(static_cast<std::streamoff>(offset));
      if (!input.read(reinterpret_cast<char *>(bytes), count))
        return std::uint32_t{};
      std::uint32_t value = 0;
      for (unsigned i = 0; i < count; ++i)
        value |= std::uint32_t{bytes[i]} << (8 * i);
      return value;
    };
    if (read(0, 2) != 0x5a4d)
      return {};
    const std::uint64_t pe = read(0x3c);
    if (read(pe) != 0x4550)
      return {};
    const auto sections = read(pe + 6, 2);
    const auto optionalSize = read(pe + 20, 2);
    const auto header = pe + 24;
    const auto magic = read(header, 2);
    if ((magic != 0x10b && magic != 0x20b) || sections > 96)
      return {};
    const auto directories = magic == 0x10b ? 96u : 112u;
    if (optionalSize < directories + 24 || read(header + directories - 4) < 3)
      return {};
    const auto rva = read(header + directories + 16);
    const auto size = read(header + directories + 20);
    if (!rva || size < 92)
      return {};
    std::uint64_t root = 0;
    for (unsigned i = 0; i < sections; ++i) {
      const auto section = header + optionalSize + i * 40;
      const auto start = read(section + 12);
      const auto length = read(section + 16);
      if (rva >= start && size <= length && rva - start <= length - size) {
        root = std::uint64_t{read(section + 20)} + (rva - start);
        break;
      }
    }
    if (!root)
      return {};
    std::uint32_t offset = 0;
    for (int level = 0; level < 3; ++level) {
      if (offset > size - 16)
        return {};
      const auto dir = root + offset;
      const auto count = read(dir + 12, 2) + read(dir + 14, 2);
      if (count > (size - offset - 16) / 8 || (level && count != 1))
        return {};
      std::optional<std::uint32_t> child;
      for (unsigned i = 0; i < count; ++i) {
        const auto entry = dir + 16 + 8 * i;
        if (level || read(entry) == 16) {  // RT_VERSION
          if (child)
            return {};
          child = read(entry + 4);
        }
      }
      if (!child || ((*child >> 31) != (level < 2)))
        return {};
      offset = *child & 0x7fffffff;
    }
    if (offset > size - 16)
      return {};
    const auto data = read(root + offset);
    const auto length = read(root + offset + 4);
    if (data < rva || length < 92 || length > size || data - rva > size - length)
      return {};
    const auto block = root + (data - rva);
    if (read(block, 2) < 92 || read(block, 2) > length || read(block + 2, 2) != 52 ||
        read(block + 40) != 0xfeef04bd)
      return {};
    constexpr char16_t key[] = u"VS_VERSION_INFO";
    for (std::size_t i = 0; i < std::size(key); ++i)
      if (read(block + 6 + 2 * i, 2) != key[i])
        return {};
    const auto high = read(block + 48);
    const auto low = read(block + 52);
    if (!input || (!high && !low))
      return {};
    return std::to_string(high >> 16) + "." + std::to_string(high & 0xffff) +
           "." + std::to_string(low >> 16) + "." + std::to_string(low & 0xffff);
  }

}  // namespace

std::filesystem::path fomod_game_executable(const std::filesystem::path &game_dir,
                                            const std::filesystem::path &instance_root) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (game_dir.empty() || !fs::is_directory(game_dir, ec))
    return {};

  if (!instance_root.empty()) {
    if (const auto tbl = parse_instance_toml(instance_root / "instance.toml")) {
      if (const auto *arr = (*tbl)["executables"].as_array()) {
        for (const auto &elem : *arr) {
          const auto *entry = elem.as_table();
          const auto path = entry ? (*entry)["path"].value<std::string>()
                                  : elem.value<std::string>();
          if (!path || path->empty())
            continue;
          if (toLower(fs::path(*path).extension().string()) != ".exe")
            continue;
          fs::path exe(*path);
          if (!exe.is_absolute())
            exe = game_dir / exe;
          if (fs::is_regular_file(exe, ec))
            return exe;
        }
      }
    }
  }

  // No configured executable: only a sole .exe in a bare game directory is
  // unambiguous enough to use for version detection.
  fs::path exe;
  for (fs::directory_iterator it(game_dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (toLower(it->path().extension().string()) != ".exe")
      continue;
    if (!it->is_regular_file(ec)) {
      if (ec)
        return {};
      continue;
    }
    if (!exe.empty()) {
      Logger::instance().warn("FOMOD game version ambiguous: multiple executables");
      return {};
    }
    exe = it->path();
  }
  return ec ? fs::path{} : exe;
}

namespace {
  class InstalledVersion final : public FomodGameVersionProvider {
  public:
    InstalledVersion(fs::path game, fs::path instance_root)
        : game_(std::move(game)), instance_root_(std::move(instance_root)) {}

    std::string game_version() override {
      if (!version_)
        version_ = detect();
      return *version_;
    }

  private:
    std::string detect() const {
      const auto exe = fomod_game_executable(game_, instance_root_);
      return exe.empty() ? std::string{} : executable_version(exe);
    }

    fs::path game_;
    fs::path instance_root_;
    std::optional<std::string> version_;
  };

  class StagingFileStateResolver final : public FomodFileStateResolver {
  public:
    StagingFileStateResolver(const fs::path &content, const fs::path &data,
                             const fs::path &modsDir, const PipelineContext &ctx)
        : content_(content), data_(data), modsDir_(modsDir), ctx_(ctx) {}

    FileDependencyTypeEnum file_state(const std::string &fileName) override {
      using State = FileDependencyTypeEnum;
      const fs::path requested(content_.normalize(fileName));
      if (requested.empty() || requested.has_root_path() ||
          std::find(requested.begin(), requested.end(), "..") != requested.end())
        return State::Missing;
      if (content_.exists(fileName))
        return State::Active;
      if (!modsDir_.empty()) {
        std::error_code ec;
        const auto modified = fs::last_write_time(modsDir_, ec);
        if (ec || !modsModified_ || modified != *modsModified_) {
          providers_.clear();
          ledger_.clear();
          mods_.clear();
          modsModified_.reset();
          if (!ec) {
            initialize();
            modsModified_ = modified;
          }
        }
      }
      bool disabled = false;
      const auto rel = fs::path(normalize_rel(fileName)).lexically_normal().generic_string();
      for (auto &provider : providers_) {
        auto source = rel;
        if (provider.rootOverride)
          source = (fs::path(ctx_.deploy_prefix) / rel).generic_string();
        else if (ctx_.deploy_include_mod_id) {
          const auto folder = provider.files.root().filename().string();
          if (!starts_with_segment(rel, folder))
            continue;
          source = strip_segment(rel, folder);
        }
        if (source.empty() || toLower(source) == "meta.ini" ||
            source == ctx_.disable_mechanism || is_hidden_file(source))
          continue;
        const auto match = provider.files.resolve(source);
        std::error_code ec;
        if (!match || !fs::is_regular_file(match->absolute(), ec))
          continue;
        const auto parent = fs::path(source).parent_path();
        if (std::any_of(parent.begin(), parent.end(), [](const fs::path &part) {
              return is_skipped_directory(part.string());
            }))
          continue;
        // Every enabled winner has the same state regardless of priority.
        const auto &dir = provider.files.root();
        if (ctx_.profile) {
          const auto &mods = ctx_.profile->mods();
          const auto row = std::find_if(mods.begin(), mods.end(), [&](const auto &mod) {
            return mod.mod_id == dir.filename().string();
          });
          if (row != mods.end()) {
            if (row->enabled)
              return State::Active;
            disabled = true;
            continue;
          }
        }
        if (ctx_.disable_mechanism.empty() ||
            (!fs::exists(dir / ctx_.disable_mechanism, ec) && !ec))
          return State::Active;
        if (!ec)
          disabled = true;
      }
      if (!data_.root().empty()) {
        if (const auto file = data_.resolve(fileName)) {
          // A stale deployment must not turn a disabled mod into base data.
          const auto &target = file->absolute();
          std::error_code ec;
          const auto real = fs::canonical(target, ec);
          const bool managedLink =
              !ec && !mods_.empty() &&
              starts_with_segment(real.generic_string(), mods_.generic_string());
          if (!managedLink && !ledger_.contains(target))
            return State::Active;
          const auto original = ctx_.game_dir / kOriginalFilesDirName /
                                target.lexically_relative(ctx_.game_dir);
          if (fs::is_regular_file(original, ec))
            return State::Active;
        }
      }
      return disabled ? State::Inactive : State::Missing;
    }

  private:
    struct Provider {
      vfs::PathResolver files;
      bool rootOverride;
    };

    void initialize() {
      std::error_code ec;
      mods_ = fs::canonical(modsDir_, ec);
      if (ec)
        return;
      const auto instance = ctx_.instance ? ctx_.instance->info().root
                                          : modsDir_.parent_path();
      if (!instance.empty())
        ledger_ = load_deploy_ledger(instance / ".gmm_deploy_ledger");
      for (fs::directory_iterator it(mods_, ec), end; !ec && it != end;
           it.increment(ec)) {
        std::error_code err;
        if (!it->is_directory(err))
          continue;
        const auto &dir = it->path();
        const auto folder = dir.filename().string();
        if (folder == "Overwrite" || folder == "MERGED" || folder == ".merged")
          continue;
        bool rootOverride = false;
        if (fs::is_regular_file(dir / "meta.ini", err)) {
          try {
            const auto meta = ModMeta::load_file(dir / "meta.ini");
            const auto source = meta.get("GameModManager", "source_type");
            rootOverride = meta.get("General", "rootOverride") == "1" &&
                (!ctx_.deploy_include_mod_id || source == "steam" ||
                 source == "steam_workshop" ||
                 !meta.get("SteamWorkshop", "workshop_id").empty());
          } catch (const std::exception &ex) {
            Logger::instance().warn("FOMOD cannot read " + folder + ": " + ex.what());
          }
        }
        providers_.push_back({vfs::PathResolver(dir), rootOverride});
      }
    }

    vfs::PathResolver content_;
    vfs::PathResolver data_;
    fs::path modsDir_;
    const PipelineContext &ctx_;
    std::optional<fs::file_time_type> modsModified_;
    fs::path mods_;
    std::map<fs::path, fs::path> ledger_;
    std::vector<Provider> providers_;
  };

  // FOMOD Plus findFomodDirectory lives in engine/mod/fomod/fomod_utils.h (shared
  // with ExtractStage, which must not reshape FOMOD archives).

  // Previously persisted FOMOD choices from a reinstall: read [fomod] choices
  // from the mod folder's meta.ini (written by InstallStage).
  std::optional<ModMeta> installed_meta(const std::filesystem::path &modsDir,
                                        const std::string &folderName) {
    const std::filesystem::path folder(folderName);
    if (modsDir.empty() || folderName.empty() || folder.has_root_path() ||
        folder.has_parent_path() || folder == "." || folder == ".." ||
        folderName.find_first_of("/\\") != std::string::npos ||
        folderName.find('\0') != std::string::npos) {
      return {};
    }
    const auto dir = modsDir / folder;
    const auto metaPath = dir / "meta.ini";
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(dir, ec)) ||
        !std::filesystem::is_regular_file(std::filesystem::symlink_status(metaPath, ec)))
      return {};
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
    return meta;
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

  // find_fomod_dir descends only through single-child wrappers. Recheck
  // that invariant before promoting the entire tree so no sibling is lost.
  bool valid_wrapper(const std::filesystem::path &stagingRoot,
                     const std::filesystem::path &contentRoot) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(stagingRoot, ec)))
      return false;
    for (auto child = contentRoot; child != stagingRoot; child = child.parent_path()) {
      if (child.empty() || child == child.parent_path() ||
          !fs::is_directory(fs::symlink_status(child, ec)))
        return false;
      fs::directory_iterator it(child.parent_path(), ec), end;
      if (ec || it == end || it->path() != child)
        return false;
      it.increment(ec);
      if (ec || it != end)
        return false;
    }

    return true;
  }

  // Promote the entire manual install in one move. Keep the private scratch
  // directory reserved and only park its payload, just like apply_to().
  bool flatten_into(const fs::path &stagingRoot, const fs::path &contentRoot,
                    const std::function<bool()> &parentMatches,
                    DirectoryMatch &matches, const DirectoryMatch &contentMatches) {
    if (!stagingRoot.has_filename() || stagingRoot.filename() == "." ||
        stagingRoot.filename() == ".." || !valid_wrapper(stagingRoot, contentRoot))
      return false;
    auto backup = stagingRoot;
    backup += "_gmm_fomod_wrapper";
    const auto nested = backup / contentRoot.lexically_relative(stagingRoot);
    const auto original = matches;
    if (!parentMatches() || !original(stagingRoot) || !contentMatches(contentRoot) ||
        rename_no_replace(stagingRoot, backup))
      return false;
    if (!parentMatches() || !original(backup) || !contentMatches(nested) ||
        !valid_wrapper(backup, nested) || rename_no_replace(nested, stagingRoot)) {
      if (!parentMatches() || !original(backup) || rename_no_replace(backup, stagingRoot))
        Logger::instance().error("FomodStage: recover staging from " + path_to_utf8(backup));
      return false;
    }
    if (!parentMatches() || !contentMatches(stagingRoot))
      return false;
    matches = contentMatches;

    // Only empty wrappers should remain. Never recursively erase unexpected data.
    std::error_code ec;
    for (auto dir = nested.parent_path(); ; dir = dir.parent_path()) {
      if (!parentMatches() || !original(backup) || !valid_wrapper(backup, dir) ||
          !fs::remove(dir, ec)) {
        Logger::instance().warn("FomodStage: could not clean " + path_to_utf8(backup));
        break;
      }
      if (dir == backup)
        break;
    }
    return true;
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
        stagingRoot = p.has_filename() ? p : p.parent_path();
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
  } catch (const std::exception &e) {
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
    } catch (const std::exception &e) {
      infoFile = std::make_unique<FomodInfoFile>();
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

  // Reinstall passes the installed folder as both id and name. Prefer
  // that identity over info.xml, even if the user renamed the mod.
  auto modsDir = ctx.mods_dir;
  if (modsDir.empty() && ctx.instance)
    modsDir = ctx.instance->path_for(InstanceKind::Mods);
  auto meta = installed_meta(modsDir, mod.name);
  if (meta && (mod.id == mod.name ||
               (!mod.archive_filename.empty() &&
                (meta->get("General", "installationFile") == mod.archive_filename ||
                 meta->get("General", "installationfile") == mod.archive_filename)))) {
    suggestedName = mod.name;
  } else {
    const auto &title = suggestedName.empty() ? mod.download_source_id : suggestedName;
    meta = installed_meta(modsDir, sanitize_directory_name(title));
  }
  const auto previousChoices = meta ? meta->get("fomod", "choices") : std::string{};

  std::filesystem::path gameDataDir = ctx.game_dir;
  if (!ctx.game_dir.empty() && !ctx.deploy_prefix.empty()) {
    const auto data = vfs::PathResolver(ctx.game_dir).resolve(ctx.deploy_prefix);
    std::error_code ec;
    if (data && fs::is_directory(data->absolute(), ec))
      gameDataDir = data->absolute();
    else
      gameDataDir.clear();
  }
  StagingFileStateResolver resolver(contentRoot, gameDataDir, modsDir, ctx);
  InstalledVersion version(ctx.game_dir, ctx.instance ? ctx.instance->info().root
                                                      : fs::path{});
  auto viewModel = FomodViewModel::create(&resolver, &version, std::move(moduleConfig),
                                          std::move(infoFile));

  std::string choicesJson;
  std::string modName;
  FomodFileInstaller::Sources approvedMissing;
  bool ignoreMissing = false;

  if (ctx.fomod_query_cb) {
    // Older callbacks only return a boolean. Bound that consent to sources
    // already absent from the initial selection before the callback runs.
    FomodFileInstaller::Sources initialMissing;
    {
      const vfs::PathResolver archive(contentRoot);
      for (const auto &file : collect_files_to_install(*viewModel)) {
        std::error_code ec;
        if (!archive.resolve(file.source, ec) && !ec)
          initialMissing.insert(file.source);
      }
    }
    const auto decision =
        ctx.fomod_query_cb(viewModel, contentRoot, suggestedName, previousChoices);
    if (!unchanged())
      return changed();
    if (decision.manual) {
      // Manual install: skip the wizard's option selection and install
      // the archive contents as-is. fomod/ is installer metadata and
      // never becomes part of the mod (same rule as the wizard path).
      if (contentRoot != stagingRoot) {
        if (!flatten_into(stagingRoot, contentRoot, parentMatches, matches,
                          contentMatches)) {
          Logger::instance().error("FomodStage: failed to flatten manual install");
          ctx.error_message =
              "the manual FOMOD install could not be unpacked - the archive's "
              "top-level wrapper folder could not be moved into " +
              stagingRoot.string();
          return false;
        }
      }
      const auto metadata = stagingRoot / fomodDir->filename();
      if (!parentMatches() || !matches(stagingRoot) || !metadataMatches(metadata) ||
          !FomodFileInstaller::plain_tree(stagingRoot))
        return changed();
      std::error_code ec;
      std::filesystem::remove_all(metadata, ec);
      if (ec) {
        ctx.error_message = "could not remove FOMOD metadata: " + ec.message();
        return false;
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
    if (ignoreMissing)
      approvedMissing.swap(initialMissing);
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
      auto choices = nlohmann::json::parse(choicesJson);
      // Consent belongs to this wizard response only. Never restore it from
      // meta.ini or include it in the choices saved for the next install.
      if (auto it = choices.find(FomodFileInstaller::approved_field); it != choices.end()) {
        if (ignoreMissing)
          approvedMissing = it->get<FomodFileInstaller::Sources>();
        choices.erase(it);
        choicesJson = choices.dump();
      }
      viewModel->selectFromJson(choices);
    } catch (const std::exception &e) {
      Logger::instance().warn("FomodStage: invalid choices: " + std::string(e.what()));
      ctx.error_message = "the FOMOD choices could not be restored - run the "
                          "installer again from the main window";
      return false;
    }
  }

  const bool verified = !ctx.fomod_query_cb ? unchanged() : true;
  if (!verified || !valid_wrapper(stagingRoot, contentRoot))
    return changed();
  FomodFileInstaller installer(contentRoot, viewModel);
  std::vector<std::string> missing;
  std::function<void(int)> fomod_progress;
  if (ctx.on_stage_progress) {
    const std::string status = "Installing FOMOD files for " + mod.name + "…";
    fomod_progress = [&ctx, status](int percent) {
      ctx.on_stage_progress(percent, status);
    };
  }
  if (!installer.apply_to(&missing, stagingRoot, parentMatches, matches,
                          &approvedMissing, fomod_progress, true)) {
    if (!missing.empty()) {
      ctx.error_message = describe_missing(missing) +
                          " missing from the archive - re-run the installer and "
                          "accept the missing-file warning to install anyway";
    } else {
      ctx.error_message = "the FOMOD installer could not prepare the complete file "
                          "tree - see the log for the cause";
    }
    return false;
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
