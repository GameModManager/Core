#include "engine/pipeline/install_stage.h"
#include "engine/backup/backup_service.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/instance/instance.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/mod/meta/priority_store.h"
#include "engine/mod/model/mod.h"
#include "engine/pipeline/pipeline.h"
#include "engine/source/modpub/provider.h"
#include "engine/source/nexus/update_check.h"
#include "engine/source/update_policy.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <openssl/evp.h>
#include <set>
#include <tuple>
#include <utility>

namespace engine {

namespace Source {

  // Fail closed on inspection errors. A borrowed tree or the downloaded
  // archive itself must never disappear when we retire an existing mod.
  static bool contains_path(const std::filesystem::path &root,
                            const std::filesystem::path &input) {
    std::error_code ec;
    for (auto parent = std::filesystem::canonical(input, ec); !ec && !parent.empty();
         parent = parent.parent_path()) {
      if (std::filesystem::equivalent(parent, root, ec) || ec)
        return true;
      if (parent == parent.root_path())
        break;
    }
    return bool(ec);
  }

  // Include empty directories and native relative names. Size and mtime alone
  // cannot distinguish an in-place edit with a restored timestamp.
  using TreeEvidence = std::map<std::filesystem::path,
      std::tuple<std::filesystem::perms, std::filesystem::file_time_type, std::string>>;

  static std::optional<TreeEvidence> inspect_tree(const std::filesystem::path &root,
                                                  const DirectoryMatch &matches) {
    namespace fs = std::filesystem;
    if (!matches || !matches(root))
      return std::nullopt;
    TreeEvidence entries;
    std::error_code ec;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(),
                                                                 EVP_MD_CTX_free);
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const auto status = it->symlink_status(ec);
      if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status)))
        return std::nullopt;
      const auto time = it->last_write_time(ec);
      if (ec)
        return std::nullopt;
      std::string hash;
      if (fs::is_regular_file(status)) {
        std::ifstream input(it->path(), std::ios::binary);
        if (!input || !digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1)
          return std::nullopt;
        char buffer[65536];
        while (input) {
          input.read(buffer, sizeof(buffer));
          if (input.gcount() && EVP_DigestUpdate(digest.get(), buffer,
                                                 static_cast<size_t>(input.gcount())) != 1)
            return std::nullopt;
        }
        unsigned char bytes[EVP_MAX_MD_SIZE];
        unsigned int length = 0;
        if (input.bad() || !input.eof() ||
            EVP_DigestFinal_ex(digest.get(), bytes, &length) != 1)
          return std::nullopt;
        hash.assign(reinterpret_cast<const char *>(bytes), length);
      }
      entries.emplace(it->path().lexically_relative(root),
                      std::make_tuple(status.permissions(), time, std::move(hash)));
    }
    if (ec || !matches(root))
      return std::nullopt;
    return entries;
  }

  // Index the existing spelling once. Recursive traversal visits parents
  // before children, so new entries can reuse their resolved parent. An
  // ambiguous existing tree or two incoming files with the same folded name
  // must never silently pick a winner based on directory iteration order.
  using MergePaths = std::map<std::string, std::filesystem::path>;

  static bool check_tree(const std::filesystem::path &root, MergePaths *paths = nullptr) {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const auto status = it->symlink_status(ec);
      if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status)))
        return false;
      if (paths) {
        const auto relative = it->path().lexically_relative(root);
        if (!paths->emplace(toLower(path_to_utf8(relative)), it->path()).second)
          return false;
      }
    }
    return !ec;
  }

  static bool copy_recursive(const std::filesystem::path &src,
                             const std::filesystem::path &dst,
                             const std::function<bool(int percent)> &on_progress = {},
                             bool fold_merge = false) {
    std::error_code ec;
    // Every caller has already reserved its output exclusively.
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(dst, ec)) || ec)
      return false;

    // A borrowed source can be an ancestor of the proposed destination.
    // Reject it before enumeration could descend into our own copy.
    if (contains_path(src, dst))
      return false;

    namespace fs = std::filesystem;
    MergePaths paths;
    if (fold_merge && !check_tree(dst, &paths))
      return false;
    std::set<std::string> incoming;
    std::vector<std::pair<fs::path, fs::path>> files;
    for (auto it = fs::recursive_directory_iterator(src, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      const auto status = it->symlink_status(ec);
      if (ec)
        return false;
      const auto relative = it->path().lexically_relative(src);
      auto target = dst / relative;
      if (fold_merge) {
        const auto key = toLower(path_to_utf8(relative));
        if (!incoming.insert(key).second)
          return false;
        if (relative.has_parent_path()) {
          const auto parent = paths.find(toLower(path_to_utf8(relative.parent_path())));
          if (parent == paths.end())
            return false;
          target = parent->second / relative.filename();
        }
        target = paths.emplace(key, target).first->second;
      }
      if (fs::is_directory(status)) {
        fs::create_directory(target, ec);
        if (ec)
          return false;
      } else if (fs::is_regular_file(status)) {
        files.emplace_back(it->path(), target);
      } else {
        return false;
      }
    }
    if (ec)
      return false;
    // A progress callback can replace a nested directory while the root
    // remains pinned. Do not follow a new link on the next copy.
    auto safe_file = [&](const fs::path &root, const fs::path &file, bool allow_missing) {
      auto parent = root;
      const auto relative = file.lexically_relative(root);
      for (const auto &part : relative.parent_path()) {
        parent /= part;
        if (!fs::is_directory(fs::symlink_status(parent, ec)) || ec)
          return false;
      }
      const auto status = fs::symlink_status(file, ec);
      return (!ec && fs::is_regular_file(status)) ||
             (allow_missing && status.type() == fs::file_type::not_found &&
              (!ec || ec == std::errc::no_such_file_or_directory));
    };
    size_t done = 0;
    for (const auto &[source, target] : files) {
      if (done && (!safe_file(src, source, false) || !safe_file(dst, target, true)))
        return false;
      if (!fs::copy_file(source, target, fs::copy_options::overwrite_existing, ec))
        return false;
      const auto time = fs::last_write_time(source, ec);
      if (!ec)
        fs::last_write_time(target, time, ec);
      if (ec)
        return false;
      if (on_progress && !on_progress(static_cast<int>(++done * 100 / files.size())))
        return false;
    }
    return true;
  }

  // The keys in a mod folder's meta.ini that describe the ARCHIVE that was
  // installed, not the MOD ROW. Everything else in [General] and
  // [GameModManager] describes the row and has to survive an overwrite,
  // because nothing below re-derives it - the archive is new, the mod is the
  // same mod.
  //
  // This list is the whole fix for the whack-a-mole. The carry used to be a
  // hand-written pair of `replaced_*` variables per key, which is how
  // rootOverride (deploy_utils.cpp:413 reads it and deploys the mod to the GAME
  // ROOT), validated, color and category each shipped a release dropping on
  // every overwrite before anyone noticed. A key nobody has thought about yet
  // now survives by default; opting a NEW key out is the deliberate act.
  //
  // Every entry below is either re-stamped from the install manifest further
  // down, or is exactly the identity of the archive that is being installed -
  // carrying it would name the file that is no longer on disk. "modid" is the
  // sharp one: it is the Nexus id namespace (mod_meta.cpp write_game_metadata),
  // so carrying an old Nexus id onto a Steam or LoversLab install mis-attributes
  // the mod's provenance to MO2 and to every reader that trusts it.
  //
  // Deliberately NOT carried, and why:
  //   [Git]        - a commit id for content that is no longer that commit. A
  //                  Replace of a git-tracked folder with an archive makes the
  //                  folder no longer a checkout, so the badge would lie.
  //   [Nexusmods], [LoversLab], [ModPub], [SteamWorkshop], [fomod] - per-install
  //                  provenance. The sections for the NEW source are written
  //                  below; carrying the old ones would attach a stale file id
  //                  to a mod from a different provider, and a stale FOMOD
  //                  choice set would flag a non-FOMOD archive as FOMOD-installed.
  static const std::set<std::pair<std::string, std::string>> per_install_meta_keys = {
      {"General", "modid"},
      {"General", "version"},
      {"General", "installationFile"},
      {"General", "installationfile"},
      {"General", "installed"},
      // The update verdict, both spellings of each. Carried explicitly below,
      // with the rules that go with them (reconcile_update_symbol reads the
      // lowercase spelling first, so a blanket copy could leave the two
      // casings disagreeing). nexus_update is Nexus's key, update_available
      // the page-scrape sources'; each source only ever writes its own, so
      // carrying both is a no-op for the other source.
      {"General", "nexus_update"},
      {"General", "update_available"},
      {"General", "newestversion"},
      {"General", "newestVersion"},
      {"General", "ignoredVersion"},
      {"General", "ignoredversion"},
      // Re-derived from the install manifest below (from_default, and the
      // download size/hash block).
      {"GameModManager", "folder"},
      {"GameModManager", "source_type"},
      {"GameModManager", "source_id"},
      {"GameModManager", "imported_from_mo2"},
      {"GameModManager", "original_meta_path"},
      {"GameModManager", "meta_version"},
      {"GameModManager", "download_size"},
      {"GameModManager", "download_sha256"},
      // The mod's place in the list, carried explicitly below.
      {"GameModManager", "priority"},
      {"GameModManager", "separator_id"},
  };

  // A sanitized folder name is not an identity. Only compare IDs in a
  // provider namespace whose game we can verify on both sides.
  static bool same_source(const Mod &mod, const ModMeta &meta) {
    const auto &id = mod.download_source_id;
    if (id.empty() || id.front() == '0' ||
        id.find_first_not_of("0123456789") != std::string::npos ||
        meta.source_type() != mod.download_source_type || meta.source_id() != id)
      return false;

    if (mod.download_source_type == "nexus") {
      const auto &game = mod.download_nxm.nexus_domain;
      const auto domain = meta.get("Nexusmods", "gameDomain");
      const auto legacy = meta.get("Nexusmods", "game_domain");
      const auto nexus_id = meta.get("Nexusmods", "modid");
      const auto general_id = meta.get("General", "modid");
      return !game.empty() && (!domain.empty() || !legacy.empty()) &&
             (domain.empty() || domain == game) && (legacy.empty() || legacy == game) &&
             (nexus_id.empty() || nexus_id == id) &&
             (general_id.empty() || general_id == id);
    }
    if (mod.download_source_type == "modpub") {
      const auto game = ModPub::Provider::extract_game_slug(mod.download_page_url);
      return !game.empty() && game == meta.get("ModPub", "game_slug") &&
             ModPub::Provider::extract_mod_id(mod.download_page_url) == id &&
             meta.get("ModPub", "mod_id") == id;
    }
    return false;
  }

  // Reserve only a staging name. Even a crash or a failed cleanup leaves
  // nothing the restore picker can mistake for a published backup.
  static std::filesystem::path reserve_backup(const std::filesystem::path &dir,
                                               std::filesystem::path &published,
                                               DirectoryMatch &matches_root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto root = backup::install_backup_root(dir.parent_path());
    if (root.empty())
      return {};
    fs::create_directory(root, ec);
    if (ec || !(matches_root = pin_directory(root)))
      return {};
    for (size_t i = 0;; ++i) {
      published = root / dir.filename();
      published += "_backup" + (i ? std::to_string(i) : "");
      const auto status = fs::symlink_status(published, ec);
      if (ec && ec != std::errc::no_such_file_or_directory)
        return {};
      if (status.type() != fs::file_type::not_found)
        continue;
      const auto staging = root / (".gmm_install_" +
                                   std::to_string(fs::hash_value(published.filename())));
      if (!matches_root(root))
        return {};
      if (fs::create_directory(staging, ec))
        return staging;
      if (ec && ec != std::errc::file_exists)
        return {};
    }
  }

  // Directory timestamps and access modes can differ on the copy. Compare
  // every relative path and file digest (directories have an empty digest).
  static bool backup_complete(const std::filesystem::path &dir,
                              const DirectoryMatch &matches,
                              const TreeEvidence &approved) {
    const auto copy = inspect_tree(dir, matches);
    return copy && std::equal(copy->begin(), copy->end(), approved.begin(), approved.end(),
                              [](const auto &a, const auto &b) {
                                return a.first == b.first &&
                                       std::get<2>(a.second) == std::get<2>(b.second);
                              });
  }

  bool InstallationManager::execute(Mod &mod, PipelineContext &ctx) {
    // A standalone stage may register one disposable tree without an enclosing
    // reservation. Bind cleanup to that tree before any callback can replace it.
    if (!ctx.extraction_scratch.empty() && !ctx.scratch_matches && !ctx.payload_matches) {
      ctx.payload_matches = pin_directory(ctx.extraction_scratch);
      if (!ctx.payload_matches) {
        ctx.error_message = "cannot verify the staging directory";
        ctx.extraction_scratch.clear();
        return false;
      }
    }
    // Honor cancellation before preparing the installation.
    if (ctx.should_abort && ctx.should_abort()) {
      ctx.canceled = true;
      return false;
    }
    // Standalone callers can supply a borrowed tree. Only freshly extracted
    // scratch may be moved or removed.
    auto staging_dir = ctx.extraction_scratch;
    if (ctx.scratch_matches) {
      if (!ctx.owns_payload()) {
        ctx.error_message = "the staging directory changed during installation";
        return false;
      }
      staging_dir /= "payload";
    }
    if (staging_dir.empty()) {
      for (const auto &f : mod.files) {
        auto p = std::filesystem::path(f.relative_path);
        if (std::filesystem::is_directory(p)) {
          staging_dir = p;
          break;
        }
      }
    }

    if (staging_dir.empty()) {
      // Metadata-only mod (e.g. Steam Workshop already on disk) - nothing to
      // install
      if (mod.state == ModState::Extracted) {
        mod.state = ModState::Installed;
        return true;
      }
      Logger::instance().error("InstallStage: no staging directory found");
      ctx.error_message = "nothing was extracted from " +
                          (mod.archive_filename.empty() ? std::string("the archive")
                                                        : mod.archive_filename) +
                          ", so there are no files to install";
      return false;
    }

    const auto matches_input = ctx.payload_matches ? ctx.payload_matches
                                                   : pin_directory(staging_dir);
    auto input_intact = [&] {
      if (ctx.scratch_matches)
        return staging_dir == ctx.extraction_scratch / "payload" && ctx.owns_payload();
      return matches_input && matches_input(staging_dir);
    };

    // Non-FOMOD installs get a name-confirmation step (MO2's
    // SimpleInstallDialog): the UI pre-fills its best guess (typically the Nexus
    // display name) and offers the archive filename in a dropdown. FOMOD archives
    // are skipped - their wizard already owns the name. Canceling aborts the
    // whole install (not a failure - the download keeps its state).
    if (ctx.name_query_cb && !ctx.fomod_detected) {
      auto chosen = ctx.name_query_cb(mod.name, mod.archive_filename);
      if (!chosen) {
        Logger::instance().debug("InstallStage: install canceled in name dialog");
        ctx.canceled = true;
        return false;
      }
      mod.name = *chosen;
    }

    // Determine mod folder name - the display name (e.g. "SkyUI") is the
    // MO2-style folder name. The download id (mod_id-file_id) is only a
    // fallback for sources that never resolved a display name.
    std::string folder_name = mod.name;
    if (folder_name.empty()) {
      folder_name = mod.id;
    }
    if (folder_name.empty()) {
      folder_name = mod.download_source_id;
    }
    if (folder_name.empty()) {
      Logger::instance().error("InstallStage: cannot determine mod folder name");
      ctx.error_message = "the mod has no name, id or download id, so GameModManager "
                          "cannot tell which folder to install it into";
      return false;
    }

    folder_name = sanitize_mod_folder(folder_name);
    if (folder_name.empty() || is_install_scratch(folder_name)) {
      Logger::instance().error("InstallStage: mod folder name is unsafe");
      ctx.error_message =
          "the mod name is empty or unsafe, so it cannot be used as a folder name";
      return false;
    }

    // Destination in mods/
    auto mods_dir = ctx.mods_dir;
    if (mods_dir.empty() && ctx.instance) {
      mods_dir = ctx.instance->path_for(InstanceKind::Mods);
    }
    if (mods_dir.empty()) {
      Logger::instance().error("InstallStage: no mods directory in context");
      ctx.error_message = "this instance has no mods directory configured, so "
                          "there is nowhere to install the mod";
      return false;
    }

    // Finish the worker's read before any overwrite. Keep the identity of
    // the extracted input even if Downloads changes while a dialog is open.
    std::uintmax_t archive_size = 0;
    std::string archive_hash;
    if (!mod.files.empty()) {
      const auto &archive = mod.files.front().relative_path;
      std::error_code size_ec;
      const auto size = std::filesystem::file_size(archive, size_ec);
      if (!size_ec && size > 0) {
        if (ctx.on_stage_progress)
          ctx.on_stage_progress(-1, "Checking " + mod.archive_filename + "…");
        archive_hash = ctx.archive_digest ? ctx.archive_digest(archive, size)
                                          : Source::compute_file_sha256(archive);
        archive_size = size;
      }
    }
    if (ctx.archive_digest && archive_hash.empty()) {
      ctx.error_message = "the archive changed or could not be verified during extraction";
      return false;
    }

    // Ask the user how to proceed when the mod folder already exists (MO2's
    // testOverwrite in installationmanager.cpp): Merge adds files into the
    // existing folder, Replace deletes it and installs fresh, Rename installs
    // under a new folder name (re-checked in a loop, since the new name may
    // also exist), Cancel aborts. Headless replacement requires matching provenance.

    // Load-order state a Replace would otherwise destroy, carried out of the
    // folder before it is deleted and read back in when the new meta.ini is
    // stamped below. MO2 saves the whole of meta.ini around the delete and
    // restores it (installationmanager.cpp:417-447); we only need the keys
    // the install path below does not write itself.
    int replaced_priority = -1;
    std::string replaced_separator;
    // The Nexus update verdict the sweep wrote, for the same reason and in the
    // same set. write_game_metadata early-returns when meta.ini exists and
    // otherwise CREATES one holding five keys (mod_meta.cpp:804-838), so on a
    // Replace nexus_update / newestversion / ignoredversion die with the folder
    // - and the update symbol then has nothing to be cleared FROM:
    // reconcile_update_symbol's first gate is nexus_update != "true"
    // (downloads_controller.cpp:1334), the row keeps wearing the badge it was
    // built with at startup, and no later install can ever take it off. That
    // is the user's "still flagged after updating to the newest" report.
    std::string replaced_nexus_update;
    std::string replaced_newest;
    std::string replaced_ignored;
    // Whether the folder carried the game's disable sentinel when the delete
    // took it. The sentinel is what the DEPLOY filter consults and the only
    // record of the mod being OFF that lives inside the folder
    // (deploy_utils.cpp:389), and nothing re-creates it: the profile's
    // modlist.txt holds the same verdict per profile, but deploy never reads
    // it. Without this a mod the user deliberately disabled is re-enabled -
    // in the row, in the deploy set, and therefore in the load order - by
    // nothing more than updating it.
    bool replaced_disabled = false;
    // Which categories the user put this mod in. Held as its own variable, not
    // left to the wholesale carry below, because write_game_metadata writes
    // category=0 into every meta it creates and the carry's "only if the new
    // meta does not hold the key" rule would read that default as an answer.
    std::string replaced_categories;
    bool merge = false;
    // The mod's own meta.ini as the folder held it, whole, held in memory until
    // the new one is stamped. This is the general form of every per-key carry
    // below: MO2 saves the whole file around the delete and restores it
    // (installationmanager.cpp:417-447), and the only reason we cannot do
    // exactly that is per_install_meta_keys above. The named carries stay
    // because each has a rule the wholesale copy does not have - priority
    // survives only as a number, the archive is read for one field, the
    // sentinel is a FILE and not a key at all.
    ModMeta replaced_meta;

    auto dest_dir = mods_dir / path_from_utf8(folder_name);
    DirectoryMatch matches_destination;
    std::optional<TreeEvidence> approved;
    auto unchanged = [&](const std::filesystem::path &path) {
      return approved && inspect_tree(path, matches_destination) == approved;
    };
    std::error_code ec_probe;
    bool fresh_install = false;
    auto capture_replaced_state = [&](const std::filesystem::path &folder) {
      const auto &old_meta          = replaced_meta;
      replaced_categories           = old_meta.get("General", "category");
      // The same read carries the mod's place in the list. meta.ini dies
      // with the folder, and nothing below re-derives either key, so without
      // this the reinstalled mod loses its load-order position and drops out
      // of its separator (from_default never writes either key, and
      // priority() reads -1 for an absent one).
      replaced_priority  = PriorityStore::load(mods_dir).get(
          path_to_utf8(folder.filename()), old_meta.priority());
      replaced_separator = old_meta.get("GameModManager", "separator_id");
      // Both spellings of the version the sweep named newest, for the same
      // reason reconcile_update_symbol reads both: kKeyNewest is the sweep's
      // lowercase spelling and "newestVersion" the install-stage one.
      replaced_nexus_update = old_meta.get("General", "nexus_update");
      replaced_newest       = old_meta.get("General", "newestversion");
      if (replaced_newest.empty())
        replaced_newest = old_meta.get("General", "newestVersion");
      replaced_ignored =
          engine::Source::Nexus::UpdateCheck::read_ignored_version(old_meta);
      if (!ctx.disable_mechanism.empty())
        replaced_disabled =
            std::filesystem::exists(folder / ctx.disable_mechanism, ec_probe);
    };

    for (;;) {
      const auto status = std::filesystem::symlink_status(dest_dir, ec_probe);
      if (status.type() == std::filesystem::file_type::not_found &&
          (!ec_probe || ec_probe == std::errc::no_such_file_or_directory)) {
        fresh_install = true;
        break;
      }
      if (ec_probe || !std::filesystem::is_directory(status)) {
        ctx.error_message = "cannot safely access the mod folder " + path_to_utf8(dest_dir);
        return false;
      }

      // Bind the decision to the folder as it stood before opening the dialog.
      matches_destination = pin_directory(dest_dir);
      approved = inspect_tree(dest_dir, matches_destination);
      OverwriteDecision decision;
      const bool headless = !ctx.overwrite_query_cb;
      if (!headless)
        decision = ctx.overwrite_query_cb(folder_name);
      else
        decision.action = OverwriteAction::Replace;
      if (decision.action == OverwriteAction::Cancel) {
        Logger::instance().debug("InstallStage: install canceled by user");
        ctx.canceled = true;
        return false;
      }

      if (decision.action == OverwriteAction::Rename) {
        decision.new_name = sanitize_mod_folder(decision.new_name);
        if (decision.new_name.empty() || is_install_scratch(decision.new_name)) {
          Logger::instance().error(
              "InstallStage: rename produced an unsafe folder name");
          ctx.error_message = "the new mod name is empty or unsafe, "
                              "so there is no folder to install into";
          return false;
        }
      } else if (decision.action != OverwriteAction::Merge &&
                 decision.action != OverwriteAction::Replace) {
        ctx.error_message = "invalid overwrite decision for " + folder_name;
        return false;
      }

      // A plain rename can proceed even when the original is unreadable.
      if ((decision.backup || decision.action != OverwriteAction::Rename) &&
          (!approved || !(headless ? matches_destination(dest_dir) : unchanged(dest_dir)))) {
        ctx.error_message = "cannot safely inspect the existing mod folder " + folder_name;
        return false;
      }

      if (decision.action == OverwriteAction::Replace) {
        const auto path = dest_dir / "meta.ini";
        if (std::filesystem::exists(path, ec_probe)) {
          std::ifstream input(path);
          std::string content;
          if (!std::getline(input, content, '\0').eof() || input.bad() ||
              !replaced_meta.parse(content)) {
            ctx.error_message = "cannot read existing mod metadata for " + folder_name;
            return false;
          }
        }
        if (ec_probe || (headless && !same_source(mod, replaced_meta))) {
          ctx.error_message = "cannot verify the source of the existing mod folder " +
                              folder_name + " - choose another name or confirm overwrite";
          return false;
        }
      }

      if (decision.action != OverwriteAction::Rename) {
        const bool has_archive = !ctx.extraction_scratch.empty() && !mod.files.empty();
        if (contains_path(dest_dir, staging_dir) ||
            (has_archive && contains_path(dest_dir, mod.files.front().relative_path))) {
          ctx.error_message = "the existing mod folder contains the install input";
          return false;
        }
      }

      if (decision.backup) {
        std::filesystem::path published;
        DirectoryMatch matches_root;
        const auto backup_dir = reserve_backup(dest_dir, published, matches_root);
        if (backup_dir.empty()) {
          ctx.error_message = "could not reserve a backup folder for " + folder_name;
          return false;
        }
        const auto matches_backup = pin_directory(backup_dir);
        Logger::instance().debug("InstallStage: backing up " + path_to_utf8(dest_dir) +
                                 " to " + path_to_utf8(published));
        const auto owns_backup = [&] {
          return matches_root(backup_dir.parent_path()) && matches_backup &&
                 matches_backup(backup_dir);
        };
        if (!owns_backup() || !matches_destination(dest_dir) ||
            !copy_recursive(dest_dir, backup_dir) || !owns_backup() ||
            !backup_complete(backup_dir, matches_backup, *approved) ||
            !unchanged(dest_dir) || !owns_backup() ||
            rename_no_replace(backup_dir, published)) {
          Logger::instance().error("InstallStage: failed to create backup " +
                                   path_to_utf8(backup_dir));
          ctx.error_message = "could not back up the existing mod folder " +
                              path_to_utf8(dest_dir) + " to " + path_to_utf8(backup_dir) +
                              " - the existing install was left untouched";
          std::error_code cleanup_ec;
          if (owns_backup())
            std::filesystem::remove_all(backup_dir, cleanup_ec);
          else
            cleanup_ec = std::make_error_code(std::errc::state_not_recoverable);
          if (cleanup_ec)
            ctx.error_message += " (backup cleanup failed: " + cleanup_ec.message() + ")";
          return false;
        }
      }

      if (decision.action == OverwriteAction::Rename) {
        folder_name = decision.new_name;
        dest_dir = mods_dir / path_from_utf8(folder_name);
        continue;  // Recheck the new destination.
      }

      if (decision.action == OverwriteAction::Replace) {
        Logger::instance().debug("InstallStage: replacing existing mod folder " +
                                 path_to_utf8(dest_dir));
        capture_replaced_state(dest_dir);
        if (ec_probe) {
          ctx.error_message = "cannot read the disabled state of " + folder_name;
          return false;
        }
      } else {
        merge = true;
      }
      break;
    }

    // Assemble the whole tree, including metadata, before touching the live mod.
    // A merge overlays a private copy so a failed copy cannot partially update it.
    auto candidate = dest_dir;
    candidate += ".gmm_new";
    auto old_dir = dest_dir;
    old_dir += ".gmm_old";
    std::error_code ec;
    std::filesystem::create_directories(mods_dir, ec);
    if (ec) {
      ctx.error_message = "cannot create the mods directory: " + ec.message();
      return false;
    }
    if (!fresh_install && !matches_destination(dest_dir)) {
      ctx.error_message = "the existing mod folder changed during installation";
      return false;
    }
    if (!input_intact()) {
      ctx.error_message = "the staging directory changed during installation";
      return false;
    }
    const bool moved = !merge && ctx.scratch_matches &&
                       !rename_no_replace(staging_dir, candidate);
    if (!moved && !std::filesystem::create_directory(candidate, ec)) {
      ctx.error_message = "cannot reserve staging for " + folder_name;
      return false;
    }
    struct CandidateCleanup {
      std::filesystem::path path;
      PipelineContext &ctx;
      DirectoryMatch matches;
      ~CandidateCleanup() {
        if (path.empty())
          return;
        if (!matches || !matches(path)) {
          ctx.error_message += " (cannot verify staging at " + path_to_utf8(path) + ")";
          return;
        }
        std::error_code error;
        std::filesystem::remove_all(path, error);
        if (error)
          ctx.error_message += " (staging retained at " + path_to_utf8(path) +
                               ": " + error.message() + ")";
      }
    } cleanup{candidate, ctx, moved ? std::move(ctx.payload_matches)
                                    : pin_directory(candidate)};
    if (moved)
      ctx.payload_matches = {};
    if (!cleanup.matches || !cleanup.matches(candidate)) {
      ctx.error_message = "cannot verify staging for " + folder_name;
      return false;
    }
    const std::string install_status = "Installing to " + folder_name + "…";
    std::function<bool(int)> progress;
    if (ctx.on_stage_progress) {
      progress = [&](int percent) {
        ctx.on_stage_progress(percent, install_status);
        return cleanup.matches(candidate) && input_intact();
      };
    }
    if ((merge && !copy_recursive(dest_dir, candidate)) ||
        (!moved && !copy_recursive(staging_dir, candidate, progress,
                                   merge && !ctx.case_sensitive))) {
      ctx.error_message = "could not stage the files for " + folder_name;
      return false;
    }

    // A rename uses the final folder's verdict. Without a profile entry,
    // preserve the existing marker (including a disabled Replace).
    const auto enabled = !ctx.disable_mechanism.empty() && ctx.profile_enabled
                             ? ctx.profile_enabled(folder_name)
                             : std::nullopt;
    if (ctx.should_abort && ctx.should_abort()) {
      ctx.canceled = true;
      return false;
    }
    // A moved payload bypassed copy traversal. Callbacks may also have
    // introduced links inside a still-owned directory.
    if (!cleanup.matches(candidate) || !check_tree(candidate)) {
      ctx.error_message = "staging changed during installation";
      return false;
    }
    if (!ctx.disable_mechanism.empty()) {
      if (enabled || replaced_disabled) {
        namespace fs = std::filesystem;
        const fs::path name(ctx.disable_mechanism);
        if (name.has_parent_path() || name == "." || name == "..") {
          ctx.error_message = "invalid disable marker name";
          return false;
        }
        const auto marker = candidate / name;
        std::error_code marker_ec;
        const auto status = fs::symlink_status(marker, marker_ec);
        const bool absent = status.type() == fs::file_type::not_found &&
                            (!marker_ec || marker_ec == std::errc::no_such_file_or_directory);
        if (absent)
          marker_ec.clear();
        const bool enable = enabled.value_or(false);
        if ((!absent && (marker_ec || !fs::is_regular_file(status))) ||
            (enable && !absent && !fs::remove(marker, marker_ec)) ||
            (!enable && absent && !create_empty_file(marker, marker_ec))) {
          ctx.error_message = "could not apply the disabled state of " + folder_name;
          return false;
        }
      }
    }

    // Ensure the game's metadata file exists in the mod folder so ModScanner
    // can find it. MO2-style games get a meta.ini (MO2's installers write the
    // same file with the same keys); metadata.xml is an Isaac-only trick - the
    // Isaac engine reads it from mod folders directly - and is written only
    // for games that registered the metadata_file hook.
    //
    // The MO2 meta.ini [General] modid= field is the Nexus id namespace ONLY.
    // write_game_metadata takes the Nexus mod id (download_source_id when the
    // source is Nexus, empty otherwise) so a Steam workshop id or LoversLab
    // file id does NOT get written into meta.ini as a fake Nexus mod id and
    // mis-attribute the mod's provenance to MO2 / downstream readers.
    std::string display_name = mod.name.empty() ? folder_name : mod.name;
    const std::string nexus_mod_id =
        (mod.download_source_type == "nexus") ? mod.download_source_id : "";
    if (!ModMeta::write_game_metadata(candidate, ctx.metadata_file, display_name,
                                      mod.version, nexus_mod_id, mod.archive_filename)) {
      ctx.error_message = "could not write game metadata for " + folder_name;
      Logger::instance().warn(ctx.error_message);
      return false;
    }

    // Write manager metadata into the mod folder's own meta.ini
    // (MO2-compatible in-folder location). The file already exists here:
    // write_game_metadata created it above (or the merged folder kept its
    // old one on Merge). Load it, stamp the manager keys on top, and save
    // back - a single-file merge, never a second sidecar file.
    if (!mods_dir.empty()) {
      auto meta_path = candidate / "meta.ini";
      auto meta      = ModMeta::load_file(meta_path);

      // Reinstall (Merge): keep the persisted priority so the mod holds its
      // load-order position instead of resetting to the top. A Replace has no
      // meta.ini left to read, so the values carried out of the deleted folder
      // stand in - without them the branch below can never fire on Replace and
      // the mod reappears at the bottom of the user band.
      const int existing_priority =
          meta.priority() >= 0 ? meta.priority() : replaced_priority;

      auto fresh = ModMeta::from_default(
          folder_name,
          mod.download_source_type.empty() ? "manual" : mod.download_source_type,
          mod.download_source_id, mod.archive_filename, mod.version);
      // Which archive does the meta we are holding DESCRIBE? Read before the
      // refresh loop below overwrites the key, and from both spellings:
      // write_game_metadata writes installationFile (mod_meta.cpp) and
      // from_default writes installationfile.
      std::string meta_names = meta.get("General", "installationfile");
      if (meta_names.empty())
        meta_names = meta.get("General", "installationFile");
      for (const auto &key : fresh.keys("GameModManager"))
        meta.set("GameModManager", key, fresh.get("GameModManager", key));
      // Reinstall/merge must refresh the version stamp from the install
      // manifest: write_game_metadata early-returns when meta.ini exists
      // (always true on Merge), so without this the version column goes stale
      // after an update (Workspace-pmrh M3). Both casings ride along:
      // from_default writes installationfile, write_game_metadata writes
      // installationFile.
      for (const auto &key : fresh.keys("General"))
        if (key == "installed" || key == "version" || key == "installationfile")
          meta.set("General", key, fresh.get("General", key));
      // When the install supplied NO version, the loop above never visits
      // "version" (from_default writes the key only for a non-empty version,
      // mod_meta.cpp) and the meta.ini still on disk can be the PREVIOUS
      // install's. That is not a stale cache, it is a confident wrong answer:
      // the Version column shows the version of content that is no longer the
      // whole of what is installed. It is also self-sealing, because
      // record_installed_version skips the Nexus lookup whenever that value is
      // non-empty - so the wrong value could never be corrected by anything.
      //
      // Cleared only when the meta on disk names a DIFFERENT archive, which is
      // the one case that proves the value is a survivor rather than this
      // install's own. That exclusion cuts both ways, and both are the same bug
      // in a different coat: a Replace reads the meta the copy just put there,
      // and a Merge of an archive that ships its own meta.ini reads that one -
      // both name mod.archive_filename, and wiping their version would invent a
      // new wrong answer. A reinstall of the SAME archive keeps its version,
      // which is true (it is the same content) and spends no Nexus request.
      if (mod.version.empty() && !meta_names.empty() &&
          meta_names != mod.archive_filename)
        meta.set("General", "version", "");
      // newestVersion + installationFile are NOT in fresh (from_default never
      // writes them - they come from write_game_metadata on fresh installs),
      // so stamp them explicitly from the manifest or they go stale on Merge.
      if (!mod.version.empty())
        meta.set("General", "newestVersion", mod.version);
      if (!mod.archive_filename.empty())
        meta.set("General", "installationFile", mod.archive_filename);
      // The download's own identity, recorded once at install time. An exported
      // modpack pinning this mod with updatePolicy "exact" has to declare the
      // archive's size and sha256, and neither is recoverable from the
      // installed folder afterwards (that is exactly the state this used to
      // be in, which is why every exported pack came out "latest").
      meta.unset("GameModManager", "download_size");
      meta.unset("GameModManager", "download_sha256");
      if (!archive_hash.empty()) {
        meta.set("GameModManager", "download_size", std::to_string(archive_size));
        meta.set("GameModManager", "download_sha256", archive_hash);
      }

      // Everything else the row's own meta.ini held, copied across key by key.
      // A carried key is written only where the new meta does not already HAVE
      // that key, so a meta.ini that arrived inside the archive keeps what it
      // shipped - including a key it shipped deliberately empty, which is why
      // the test is key PRESENCE and not "value is empty".
      //
      // This is where rootOverride, validated and color live, and where the keys
      // nobody has named yet will live. Nothing above re-derives any of them:
      // the install knows the archive, not what the user did to the mod row.
      // Hybrid games (Isaac-style): only managed (non-Workshop) mods must
      // never carry rootOverride. Determine workshop status from the install
      // source and provider metadata. A numeric folder suffix is also
      // common on ordinary managed mods and is never proof of provenance.
      const auto workshop_source = [](const std::string &type) {
        return type == "steam" || type == "steam_workshop";
      };
      const auto workshop_meta = [&](const ModMeta &record) {
        const auto id = record.get("SteamWorkshop", "workshop_id");
        return workshop_source(record.source_type()) ||
               (!id.empty() && id.front() != '0' &&
                id.find_first_not_of("0123456789") == std::string::npos);
      };
      const bool is_workshop = workshop_source(mod.download_source_type) ||
                               workshop_meta(meta) || workshop_meta(replaced_meta);

      // Dropping rootOverride is the expensive one - deploy_utils reads
      // [General] rootOverride to send the mod to the GAME ROOT instead of the
      // data dir, so a mod flagged root-override quietly stopped reaching the
      // game after every single update.
      for (const auto &section : {std::string("General"), std::string("GameModManager"),
                                  std::string("Mirror")}) {
        const auto held = meta.keys(section);
        for (const auto &key : replaced_meta.keys(section)) {
          if (per_install_meta_keys.count({section, key}) != 0)
            continue;
          // Hybrid games (Isaac-style, deploy_include_mod_id): managed
          // (non-Workshop) mods deploy to their own folder, so rootOverride
          // must never survive an update - otherwise a managed mod scatters
          // into the mods root. Workshop mods keep a legitimate rootOverride.
          if (ctx.deploy_include_mod_id && section == "General" &&
              key == "rootOverride" && !is_workshop)
            continue;
          const bool already_there =
              std::find(held.begin(), held.end(), key) != held.end();
          const std::string value = replaced_meta.get(section, key);
          if (!already_there && !value.empty())
            meta.set(section, key, value);
        }
      }

      // Hybrid games (Isaac-style): a managed (non-Workshop) mod must never
      // carry a rootOverride flag, even one shipped inside the archive's own
      // meta.ini - managed mods deploy to their own folder, not the mods root.
      // Workshop mods keep a legitimate rootOverride.
      if (ctx.deploy_include_mod_id && !is_workshop)
        meta.unset("General", "rootOverride");

      // Filter membership, with the one carry that deliberately overrides the
      // new meta. write_game_metadata writes category=0 into every meta it
      // creates (mod_meta.cpp) and 0 means "no categories", which is a DEFAULT
      // the installer picked, not anything it learned about this mod - so the
      // presence rule above reads it as the archive having an opinion and
      // leaves the user's own categories wiped on every update. Carried
      // unconditionally, like the update verdict below, because the install has
      // no opinion about which categories a mod belongs to.
      if (!replaced_categories.empty())
        meta.set("General", "category", replaced_categories);

      if (existing_priority >= 0)
        meta.set_priority(existing_priority);

      // Separator membership is not derived from anything the install knows, so
      // it is carried the same way. Empty means the mod was not in a separator.
      if (meta.separator_id().empty() && !replaced_separator.empty())
        meta.set_separator_id(replaced_separator);

      // The update verdict, carried for the same reason and with the same
      // "only when the new meta does not already hold one" rule. The verdict
      // belongs to the MOD, not to the file that was installed: the sweep
      // compared the newest file at the source against what was installed,
      // and only the caller that knows the new version can now say whether
      // that still holds. Carrying it forward is what gives
      // record_installed_version something to reconcile - without these keys
      // its first gate reads an ABSENT flag and the row keeps wearing the
      // update symbol for a mod that is now current. Re-stamped by the sweep
      // and by "Ignore this update" like any other version-shaped key, so
      // they follow the newest answer rather than freezing here.
      // nexus_update is Nexus's key, update_available the page-scrape
      // sources'; each source only ever writes its own, so carrying both is
      // a no-op for the other source.
      if (!replaced_nexus_update.empty())
        meta.set("General", "nexus_update", replaced_nexus_update);
      const std::string replaced_available =
          replaced_meta.get("General", "update_available");
      if (!replaced_available.empty())
        meta.set("General", "update_available", replaced_available);
      if (meta.get("General", "newestversion").empty() && !replaced_newest.empty())
        meta.set("General", "newestversion", replaced_newest);
      if (!replaced_ignored.empty() &&
          engine::Source::Nexus::UpdateCheck::read_ignored_version(meta).empty())
        meta.set("General", "ignoredVersion", replaced_ignored);

      // Keep the game scope available for subsequent headless updates.
      if (mod.download_source_type == "nexus" && !mod.download_nxm.nexus_domain.empty())
        meta.set("Nexusmods", "gameDomain", mod.download_nxm.nexus_domain);

      // For Nexus downloads, add [Nexusmods] section
      if (mod.download_source_type == "nexus" && mod.download_nxm.file_id > 0) {
        meta.set("Nexusmods", "modid", mod.download_source_id);
        meta.set("Nexusmods", "fileid", std::to_string(mod.download_nxm.file_id));
      }

      // LoversLab has no API, so its provenance lives in the [LoversLab]
      // section: the file id, the page URL (the download link minus the
      // ?do=download query - the slug cannot be reconstructed from the id),
      // and what the download itself resolved to.
      if (mod.download_source_type == "loverslab") {
        if (!mod.download_source_id.empty())
          meta.set("LoversLab", "fileid", mod.download_source_id);
        if (!mod.download_page_url.empty())
          meta.set("LoversLab", "page_url", mod.download_page_url);
        if (!mod.name.empty())
          meta.set("LoversLab", "display_name", mod.name);
        if (!mod.archive_filename.empty())
          meta.set("LoversLab", "archive_filename", mod.archive_filename);
      }

      // modl:// is a URI handler, not a source - the [Modl] section
      // is no longer written. Source attribution for modl-derived downloads
      // comes from the direct URL's host (see Router::derive_source_from_direct_url):
      // a mod.pub direct URL -> [ModPub] below; any other host names no source,
      // so the mod is recorded as [GameModManager] source_type="manual" with no
      // provider section. Legacy mods with a [Modl] section still read it via
      // source_page_url() for backward compatibility; the section is never
      // overwritten.

      // ModPub is metadata-only - downloads route through modl://. Persist
      // the mod id, the canonical mod.pub page URL (carries game-slug + the
      // slug-suffix, both unrecoverable from the bare id), the game-slug
      // itself (so the panel's Visit fallback can build a correct URL
      // before the first Refresh), and the display name. source_type stays
      // "modpub" (single-source rule fqf5: modpub is its own source, never
      // folded into nexus).
      if (mod.download_source_type == "modpub") {
        if (!mod.download_source_id.empty())
          meta.set("ModPub", "mod_id", mod.download_source_id);
        if (!mod.download_page_url.empty())
          meta.set("ModPub", "page_url", mod.download_page_url);
        const std::string slug =
            engine::Source::ModPub::Provider::extract_game_slug(mod.download_page_url);
        if (!slug.empty())
          meta.set("ModPub", "game_slug", slug);
        if (!mod.name.empty())
          meta.set("ModPub", "display_name", mod.name);
      }

      if ((ctx.metadata_file.empty() || ctx.metadata_file == "meta.ini") &&
          !ctx.fomod_choices_json.empty())
        meta.set("fomod", "choices", ctx.fomod_choices_json);
      if (!meta.save_file(meta_path)) {
        ctx.error_message = "could not write meta.ini for " + folder_name;
        return false;
      }
    }

    if (!ctx.cleanup_extraction_scratch())
      return false;
    if (!fresh_install && !matches_destination(dest_dir)) {
      ctx.error_message = "the existing mod folder changed during installation";
      return false;
    }
    if (!fresh_install && (ec = rename_no_replace(dest_dir, old_dir))) {
      ctx.error_message = "could not retain the existing mod folder: " + ec.message();
      return false;
    }
    auto restore = [&] {
      if (!matches_destination(old_dir))
        ctx.error_message += ". Cannot verify original at " + path_to_utf8(old_dir);
      else if (rename_no_replace(old_dir, dest_dir))
        ctx.error_message += ". Original retained at " + path_to_utf8(old_dir);
    };
    // Check what we actually parked, including changes made during preparation.
    if (!fresh_install && !unchanged(old_dir)) {
      ctx.error_message = "the existing mod folder changed during installation";
      restore();
      return false;
    }
    if (!cleanup.matches(candidate)) {
      ctx.error_message = "staging changed during installation";
      if (!fresh_install)
        restore();
      return false;
    }
    if ((ec = rename_no_replace(candidate, dest_dir))) {
      ctx.error_message = "could not activate " + folder_name + ": " + ec.message();
      if (!fresh_install)
        restore();
      return false;
    }
    cleanup.path.clear();
    // Rechecking a large parked tree can take time. Confirm the installed
    // directory still belongs to us before retiring the original.
    const bool retire_original = !fresh_install && unchanged(old_dir);
    if (!cleanup.matches(dest_dir)) {
      ctx.error_message = "the activated mod folder changed during installation";
      if (!fresh_install)
        restore();
      return false;
    }
    if (!fresh_install && !retire_original) {
      Logger::instance().warn("InstallStage: changed or unreadable original retained at " +
                              path_to_utf8(old_dir));
    } else if (!fresh_install) {
      std::filesystem::remove_all(old_dir, ec);
      if (ec)
        Logger::instance().warn("InstallStage: could not remove " +
                                path_to_utf8(old_dir) + ": " + ec.message());
    }
    ctx.replaced_archive = replaced_meta.get("General", "installationfile");
    ctx.installed_mod_folder = folder_name;
    mod.id    = folder_name;
    mod.state = ModState::Installed;
    Logger::instance().debug("InstallStage: installed " + folder_name);
    return true;
  }

}  // namespace Source

}  // namespace engine
