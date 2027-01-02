#include "ui/main_window/mod_scan_worker.h"

#include "engine/log/logger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/mod/meta/mod_meta.h"

#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <exception>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ui {

namespace {

  // Where loose plugin files (vanilla ESMs, stray unmanaged esp/esm/esl) and
  // IUnmanagedMods-declared folders live on disk - i.e. the game's actual
  // data dir, NOT a mods source. Distinct from resolve_game_mods_dir, which
  // resolves the SCAN SOURCE and intentionally returns empty for games that
  // only declare mods_subpath (deploy-only): walking the install root as a
  // scan source would synthesize vanilla content (Data/, SKSE, Scripts,
  // Meshes, Source, ...) as ScannedMod rows, which is exactly the MO2
  // behavior the bug ticket is fixing. Per-file synthesis (unmanaged
  // plugins, vanilla ESMs) does NOT walk the folder - it just stats one
  // file at a time - so it is safe to derive native_dir from
  // game_dir/mods_subpath here.
  //
  // When the caller supplied an override or the plugin declared an explicit
  // "game_mods_dir" hook (Isaac on macOS), that path IS the data dir -
  // loose plugins and the game's vanilla ESMs live there, not in
  // game_dir/mods_subpath. The override / plugin hook always wins so the
  // stray-plugin synthesis keeps matching the plugin's actual on-disk
  // reality.
  std::filesystem::path native_dir_for(const std::string &game_id,
                                       const std::filesystem::path &game_dir,
                                       const engine::GameKnowledge &knowledge,
                                       const std::filesystem::path &override_dir) {
    if (!override_dir.empty())
      return override_dir;
    // Plugin hook (absolute OR relative -> game_dir). Anchors Isaac on
    // Linux/Windows "mods" to game_dir/mods, matching the scan/deploy target.
    const auto plugin_declared =
        engine::resolve_plugin_game_mods_dir(game_id, game_dir, knowledge);
    if (!plugin_declared.empty())
      return plugin_declared;
    const std::string subpath = knowledge.get(game_id, "mods_subpath", "");
    if (subpath.empty())
      return game_dir;
    return game_dir / subpath;
  }

}  // namespace

ModScanWorker::ModScanWorker(QObject *parent) : QObject(parent) {}

static ModScanResult scan_mods(const ModScanRequest &request) {
  ModScanResult result;
  auto &scanned = result.scanned;

  const auto &knowledge = request.knowledge;
  const auto &game_id   = request.game_id;

  // Mod sources, MO2-style:
  //   - In instance mode: the instance's own mods dir (<instance>/mods) is
  //     the ONLY legitimate scan source for mod folders.
  //   - When a plugin declares a real external "game_mods_dir" hook (Isaac
  //     on macOS) or the user set the instance.toml "game_mods_dir"
  //     override to a genuinely external folder, that folder is also a
  //     scan source - it is, by construction, a mods-only staging folder.
  //   - The game's install root / Data/ is NEVER a scan source. Its
  //     vanilla content is read-only. Loose plugin files (esp/esm/esl)
  //     there are picked up below the per-file synthesis blocks, never as
  //     a folder-level scan.
  // The previous code walked game_dir unconditionally and then either
  // merged or replaced the result via the mod_scan_subpath/mods_subpath
  // fallback chain. That whole branch is gone: a folder-level scan
  // against the game install is exactly the regression the ticket is
  // fixing.
  const bool explicit_game_mods_dir =
      !request.game_mods_dir.empty() ||
      !engine::plugin_game_mods_dir(knowledge, game_id).empty();

  // 1. Primary scan: instance mods dir when one exists (always - this is
  //    the only legitimate mod source in instance mode). Portable mode
  //    (no instance_root) skips the scan; the caller can fall back to
  //    its own scan via game_mods_dir below if it wishes.
  if (!request.instance_root.empty() && !request.mods_dir.empty()) {
    auto inst_scanned = engine::ModScanner::scan_dir(
        knowledge, game_id, request.mods_dir, std::vector<std::filesystem::path>{});
    engine::Logger::instance().debug("ModScanWorker: instance mods dir scan found " +
                                     std::to_string(inst_scanned.size()) +
                                     " mod(s) at " + request.mods_dir.string());
    scanned = std::move(inst_scanned);
  }

  // 2. External game-mods dir (genuinely external, set via the plugin
  //    "game_mods_dir" hook or the instance.toml override). Folder-level
  //    scan ONLY when this is the legitimately-external case - never
  //    when the resolved dir would be game_dir or game_dir/mods_subpath
  //    (those are vanilla game content, not a mods source). Merging in
  //    is safe because the folder is by construction a mods-only
  //    staging dir (no vanilla content), and dedup-by-folder-name keeps
  //    a mod already in the instance mods dir from appearing twice.
  if (explicit_game_mods_dir) {
    // Resolve the full chain (override -> plugin hook [absolute or
    // relative-to-game_dir]) so a relative plugin declaration
    // (Isaac on Linux/Windows "mods") lands at game_dir/mods. The
    // override path is passed as-is so callers that already suppress
    // resolution (current_game_mods_dir in main_window) keep working.
    const std::filesystem::path external = engine::resolve_game_mods_dir(
        game_id, request.game_dir, knowledge, request.game_mods_dir.string());
    if (!external.empty() && external != request.mods_dir) {
      auto ext_scanned = engine::ModScanner::scan_dir(
          knowledge, game_id, external, std::vector<std::filesystem::path>{});
      const auto kept = scanned.size();
      // Store indices so adding external rows cannot invalidate earlier matches.
      std::unordered_map<std::string, std::size_t> existing;
      existing.reserve(scanned.size());
      for (std::size_t i = 0; i < scanned.size(); ++i)
        existing.emplace(scanned[i].folder_name, i);
      int upgraded = 0;
      for (auto &m : ext_scanned) {
        const auto [it, added] = existing.try_emplace(m.folder_name, scanned.size());
        if (added) {
          // New mod from external dir - set its content_dir to the external
          // path (the actual game files live there).
          m.content_dir = external / m.folder_name;
          // A legacy marker on the external source can survive unmirroring.
          // Only an instance backup can establish that a mirror exists.
          m.is_mirrored = false;
          m.mirror_source_path.clear();
          m.mirror_source_missing = false;
          scanned.push_back(std::move(m));
        } else {
          // Duplicate: instance version exists. When the instance version
          // is metadata-poor (no_metadata=true) and the external version
          // has real metadata, upgrade the instance entry with the
          // external metadata. This handles Isaac: instance/mods/ has a
          // stub folder with only meta.ini, while game_dir/mods/ has the
          // real metadata.xml, content files, version, etc.
          auto &inst = scanned[it->second];
          if (inst.no_metadata && !m.no_metadata) {
            // Upgrade metadata from external scan. Emptiness and
            // hidden-file state are NOT upgraded here - they union
            // across both locations below.
            inst.display_name = m.display_name;
            inst.raw_name     = m.raw_name;
            inst.version      = m.version;
            inst.no_metadata  = false;
            inst.invalid_data = m.invalid_data;
            inst.category_ids = m.category_ids;
            inst.workshop_id  = m.workshop_id;
            ++upgraded;
          }
          // Content lives in the external dir regardless of metadata.
          // Path resolution (file open, mod info) needs this.
          inst.content_dir = external / inst.folder_name;
          // Emptiness is a union across both locations: the merged row
          // is empty only when NEITHER side has real files. A
          // meta.ini-only instance stub must not mark a healthy
          // external mod empty (Workspace-5jk3 prune + Flags badge),
          // and real files staged in the instance folder must not be
          // masked by an emptied external source either. Hidden-file
          // state unions the same way.
          inst.content_unknown |= m.content_unknown;
          inst.has_native_name |= m.has_native_name;
          if (inst.xml_tags_csv.empty())
            inst.xml_tags_csv = m.xml_tags_csv;
          inst.is_empty         = inst.is_empty && m.is_empty;
          inst.has_hidden_files = inst.has_hidden_files || m.has_hidden_files;
          if (!m.content_ids.empty()) {
            inst.content_ids.insert(inst.content_ids.end(), m.content_ids.begin(),
                                    m.content_ids.end());
            std::sort(inst.content_ids.begin(), inst.content_ids.end());
            inst.content_ids.erase(
                std::unique(inst.content_ids.begin(), inst.content_ids.end()),
                inst.content_ids.end());
          }
          // Preserve the backup's own verified source and missing flag.
        }
      }
      engine::Logger::instance().debug(
          "ModScanWorker: merged external game-mods-dir scan, " +
          std::to_string(scanned.size() - kept) + " added, " +
          std::to_string(upgraded) + " upgraded, " + std::to_string(scanned.size()) +
          " total");
    }
  }

  // Detect game-native plugins (e.g. vanilla ESMs) and synthesize
  // unmanaged rows for stray plugins dropped straight into the game's
  // Data dir (MO2's UnmanagedMods behavior) so the mod<->plugin
  // selection highlight round-trips for files with no owning mod. A
  // file a mod folder already covers is skipped here - the ownership
  // join (GamePlugin::owner_mod) decides which row highlights for
  // shadowed strays instead. Game-less instances skip the whole block:
  // there is no game_dir to look at (Workspace-wk8).
  if (!request.game_dir.empty()) {
    auto native_plugins = engine::native_plugins_csv(knowledge, game_id);
    if (!native_plugins.empty()) {
      const std::filesystem::path native_dir =
          native_dir_for(game_id, request.game_dir, knowledge, request.game_mods_dir);

      std::unordered_set<std::string> existing;
      for (const auto &m : scanned)
        existing.insert(m.folder_name);

      std::unordered_set<std::string> declared_native;
      std::istringstream ss(native_plugins);
      std::string plugin;
      while (std::getline(ss, plugin, ',')) {
        auto start = plugin.find_first_not_of(" \t");
        auto end   = plugin.find_last_not_of(" \t");
        if (start == std::string::npos)
          continue;
        plugin = plugin.substr(start, end - start + 1);
        declared_native.insert(plugin);
        if (existing.count(plugin))
          continue;

        auto plugin_path = native_dir / plugin;
        if (!std::filesystem::exists(plugin_path))
          continue;

        engine::ScannedMod native_mod;
        native_mod.folder_name    = plugin;
        native_mod.display_name   = plugin;
        native_mod.raw_name       = plugin;
        native_mod.is_game_native = true;
        native_mod.enabled        = true;
        scanned.push_back(std::move(native_mod));
      }

      std::error_code scan_ec;
      if (std::filesystem::is_directory(native_dir, scan_ec)) {
        // Deployed plugins (direct-symlink mode) live in the game's
        // Data dir as symlinks back into the instance mods folder. The
        // deploy ledger is the source of truth for what we deployed: a
        // plugin whose path is a ledger target must NOT be synthesized
        // as an unmanaged row. Compare via weakly_canonical on both
        // sides so a symlinked/differently-spelled game dir still
        // matches, and only canonicalize plugin targets (the stray
        // scan only cares about plugins).
        std::unordered_set<std::filesystem::path> deployed_plugins;
        if (!request.ledger_file.empty()) {
          for (const auto &[target, source] :
               engine::load_deploy_ledger(request.ledger_file)) {
            (void)source;
            if (!engine::is_plugin_file(target))
              continue;
            std::error_code cec;
            auto canon = std::filesystem::weakly_canonical(target, cec);
            if (!cec)
              deployed_plugins.insert(std::move(canon));
          }
        }

        for (const auto &entry :
             std::filesystem::directory_iterator(native_dir, scan_ec)) {
          // Deployed .esp files are always symlinks (only executables
          // are copied as real files, and .esp is never executable):
          // skip symlinks outright. A real file the user dropped in
          // still flows through to the unmanaged synthesis below.
          std::error_code sec;
          if (entry.is_symlink(sec))
            continue;
          if (!entry.is_regular_file(scan_ec))
            continue;
          if (!engine::is_plugin_file(entry.path()))
            continue;
          const std::string file = entry.path().filename().string();
          if (declared_native.count(file) || existing.count(file))
            continue;
          if (!deployed_plugins.empty()) {
            std::error_code cec;
            auto canon = std::filesystem::weakly_canonical(entry.path(), cec);
            if (!cec && deployed_plugins.count(canon))
              continue;
          }
          engine::ScannedMod stray_mod;
          stray_mod.folder_name    = file;
          stray_mod.display_name   = file;
          stray_mod.raw_name       = file;
          stray_mod.is_game_native = true;
          stray_mod.enabled        = true;
          scanned.push_back(std::move(stray_mod));
        }
      }
    }
  }

  // Registered unmanaged_mods feature (MO2 IUnmanagedMods): mods the game
  // manages itself (DLC/CC folders, plugin-less game dirs) that a plugin
  // declares and that must appear in the list as unmanaged rows. A file or
  // folder with the declared internal name inside the game's mods dir
  // becomes a row; anything a scan row already covers is skipped. Also
  // game-dir-dependent - skipped for game-less instances (Workspace-wk8).
  if (!request.game_dir.empty()) {
    auto unmanaged = engine::unmanaged_mods_for(game_id);
    if (!unmanaged.empty()) {
      const std::filesystem::path native_dir =
          native_dir_for(game_id, request.game_dir, knowledge, request.game_mods_dir);

      std::unordered_set<std::string> existing;
      for (const auto &m : scanned)
        existing.insert(m.folder_name);

      for (const auto &name : unmanaged) {
        if (name.empty() || existing.count(name))
          continue;
        std::error_code ec;
        if (!std::filesystem::exists(native_dir / name, ec))
          continue;
        engine::ScannedMod unmanaged_mod;
        unmanaged_mod.folder_name    = name;
        unmanaged_mod.display_name   = name;
        unmanaged_mod.raw_name       = name;
        unmanaged_mod.is_game_native = true;
        unmanaged_mod.enabled        = true;
        scanned.push_back(std::move(unmanaged_mod));
      }
    }
  }

  // One-time migration of manager sidecars ({instance_root}/meta/*.ini)
  // to local mods/{folder}/meta.ini or instance-owned external-meta,
  // plus in-place enrichment of local MO2 meta.ini files. Runs here so the
  // load path does no directory walking on the main thread. Idempotent:
  // folders without a sidecar and already-enriched folders are skipped,
  // so re-runs are cheap.
  namespace fs = std::filesystem;
  const auto external_mods_dir = explicit_game_mods_dir
      ? engine::resolve_game_mods_dir(game_id, request.game_dir, knowledge,
                                      request.game_mods_dir.string())
      : fs::path{};
  // Portable mode can point mods_dir directly at game content.
  if (!request.instance_root.empty() && fs::is_directory(request.mods_dir) &&
      (external_mods_dir.empty() || !fs::exists(external_mods_dir) ||
       !fs::equivalent(request.mods_dir, external_mods_dir))) {
    // Steam appid for this game (needed for Workshop mods)
    auto steam_appid_str  = knowledge.get(game_id, "steam_appid", "0");
    const bool have_appid = !steam_appid_str.empty() && steam_appid_str != "0";

    const auto legacy_dir = request.instance_root / "meta";

    // NOTE: meta.bak/ is a rescue copy and is never wiped here - it must
    // survive at least one release (Workspace-pmrh M1). The orphan sweep
    // below never overwrites an existing rescue copy either.

    // Merge a legacy sidecar into the in-folder base: the sidecar was the
    // source of truth for manager state, the folder may hold newer
    // game-written data (MO2-touched installs).
    auto merge_sidecar = [](engine::ModMeta &base, const engine::ModMeta &side) {
      for (const auto &key : side.keys("GameModManager"))
        base.set("GameModManager", key, side.get("GameModManager", key));
      for (const char *sec :
           {"Nexusmods", "LoversLab", "ModPub", "SteamWorkshop", "Modl"}) {
        for (const auto &key : side.keys(sec))
          base.set(sec, key, side.get(sec, key));
      }
      // The category CSV is manager state (Categories tab writes it);
      // install stamps ride along too, as does the separator color (the
      // separator picker writes [General] color in-folder, so a sidecar
      // that still carries one must not drop it on merge). The rest of
      // [General] is game-owned and stays as the folder has it.
      for (const char *key : {"category", "installed", "installationfile", "color"}) {
        const auto v = side.get("General", key);
        if (!v.empty())
          base.set("General", key, v);
      }
    };

    // External-only mods keep their manager state under external-meta.
    // Consume a sidecar only after a checked read and atomic save.
    auto migrate = [&](const fs::path &sidecar, const std::string &folder,
                       bool recovery) {
      if (!fs::is_regular_file(fs::symlink_status(sidecar)))
        return false;
      const auto content = external_mods_dir.empty() ? fs::path{}
                                                     : external_mods_dir / folder;
      const auto files = engine::ManagerMetadata::resolve(
          request.mods_dir, request.instance_root, folder, content);
      if (files.target.empty() || (recovery && (fs::exists(files.target) ||
                                               fs::exists(files.source))))
        return false;
      engine::ModMeta base, side;
      const engine::ManagerMetadata legacy{sidecar, {}};
      if (!legacy.read(side) || side.sections().empty() || !files.read(base))
        return false;
      if (base.sections().empty())
        base = std::move(side);
      else
        merge_sidecar(base, side);
      if (have_appid)
        base.set("GameModManager", "steam_appid", steam_appid_str);
      if (!files.save(base)) {
        engine::Logger::instance().warn("Failed to migrate sidecar: " + folder);
        return false;
      }
      std::error_code remove_ec;
      fs::remove(sidecar, remove_ec);
      if (remove_ec)
        engine::Logger::instance().warn("Failed to remove migrated sidecar: " +
                                        sidecar.string());
      return true;
    };

    const auto bak_dir = request.instance_root / "meta.bak";
    const bool local_legacy = fs::is_directory(fs::symlink_status(legacy_dir));
    const bool local_backup = !fs::is_symlink(fs::symlink_status(bak_dir));
    for (const auto &entry : std::filesystem::directory_iterator(request.mods_dir)) {
      if (!fs::is_directory(entry.symlink_status()))
        continue;
      auto folder_name     = entry.path().filename().string();
      const auto in_folder = entry.path() / "meta.ini";

      const bool has_sidecar =
          local_legacy &&
          fs::exists(fs::symlink_status(legacy_dir / (folder_name + ".ini")));

      if (has_sidecar) {
        const auto sidecar = legacy_dir / (folder_name + ".ini");
        (void)migrate(sidecar, folder_name, false);
        continue;
      }

      // No sidecar: enrich a raw MO2 meta.ini in place (first scan of an
      // MO2-imported instance). Already-enriched folders (a
      // [GameModManager] section exists) are skipped.
      if (!engine::ModMeta::has_mo2_meta(entry.path()))
        continue;
      if (engine::ModMeta::load_file(in_folder).has_section("GameModManager"))
        continue;

      // Import
      auto meta = engine::ModMeta::import_mo2(entry.path(), folder_name);
      if (!meta.has_section("General") && !meta.has_section("GameModManager"))
        continue;

      // Fill in the steam_appid from game knowledge
      if (have_appid) {
        meta.set("GameModManager", "steam_appid", steam_appid_str);
      }

      if (meta.save_file(in_folder)) {
        engine::Logger::instance().debug("Imported MO2 meta: " + folder_name +
                                         "/meta.ini");
      } else {
        engine::Logger::instance().warn("Failed to save imported meta: " + folder_name);
      }
    }

    // Instance folders were handled above. Keep failed migrations in place.
    if (local_legacy) {
      int orphans = 0;
      int rescued = 0;
      for (const auto &sentry : fs::directory_iterator(legacy_dir)) {
        if (!fs::is_regular_file(sentry.symlink_status()) ||
            sentry.path().extension() != ".ini")
          continue;
        const auto folder = sentry.path().stem().string();
        if (folder == "." || folder == ".." ||
            fs::exists(fs::symlink_status(request.mods_dir / folder)))
          continue;
        if (!external_mods_dir.empty() && fs::is_directory(external_mods_dir / folder)) {
          if (migrate(sentry.path(), folder, false))
            ++rescued;
          continue;
        }
        if (!local_backup)
          continue;
        // Never overwrite a previous rescue copy of the same sidecar - the
        // older copy stays until the user restores or deletes it by hand.
        // The leftover sidecar is retried (and skipped again) next scan.
        if (fs::exists(fs::symlink_status(bak_dir / sentry.path().filename())))
          continue;
        std::error_code mec;
        std::filesystem::create_directories(bak_dir, mec);
        std::filesystem::rename(sentry.path(), bak_dir / sentry.path().filename(), mec);
        if (mec) {
          std::filesystem::copy_file(sentry.path(), bak_dir / sentry.path().filename(),
                                     mec);
          if (!mec)
            std::filesystem::remove(sentry.path(), mec);
        }
        if (!mec)
          ++orphans;
      }
      if (orphans > 0)
        engine::Logger::instance().debug("Moved " + std::to_string(orphans) +
                                         " orphan sidecars to meta.bak/");
      if (rescued > 0)
        engine::Logger::instance().debug(
            "Migrated " + std::to_string(rescued) +
            " external sidecars to instance storage");
    }

    // Recovery (Workspace-7tjz): a previous release's orphan sweep may
    // already have buried live mods' sidecars in meta.bak/ (Isaac
    // game-dir mods swept before the external-dir check existed). On
    // every scan, restore any rescue copy whose folder exists again -
    // instance folder first, then the external game-mods dir. An
    // existing in-folder meta.ini is newer truth and never overwritten;
    // that rescue copy stays in meta.bak/ for a manual restore instead.
    if (local_backup && fs::is_directory(bak_dir)) {
      int restored = 0;
      for (const auto &bentry : fs::directory_iterator(bak_dir)) {
        if (bentry.path().extension() == ".ini" &&
            migrate(bentry.path(), bentry.path().stem().string(), true))
          ++restored;
      }
      if (restored > 0)
        engine::Logger::instance().debug("Restored " + std::to_string(restored) +
                                         " sidecars from meta.bak/ (Workspace-7tjz)");
    }

    // Prune ghost stubs (Workspace-5jk3): when Steam unsubscribes from a
    // mod it deletes the files it installed but leaves the GMM-written
    // meta.ini behind, so the folder rescans forever as is_empty. The
    // helper deletes ONLY tracked-but-now-empty instance folders (never
    // separators, Overwrite/MERGED, game-native rows, or anything in the
    // Steam-owned external dir). Runs on the worker thread with the merged
    // scan flags: a stub whose external content is still healthy merged
    // is_empty=false and survives. The external dir is passed so
    // pre-seeding legacy ghosts (untracked, GMM-managed meta, source
    // folder gone) are pruned too - but ONLY for genuinely-external
    // setups (plugin hook or instance override); otherwise tracker-only
    // behavior keeps raw user shells safe.
    const std::filesystem::path prune_external =
        (explicit_game_mods_dir && !external_mods_dir.empty() &&
         external_mods_dir != request.mods_dir)
            ? external_mods_dir
            : std::filesystem::path{};
    const auto pruned = engine::ModScanner::prune_orphaned_empty_mods(
        scanned, request.mods_dir, request.instance_root, prune_external);
    if (!pruned.empty()) {
      const std::unordered_set<std::string> gone(pruned.begin(), pruned.end());
      scanned.erase(std::remove_if(scanned.begin(), scanned.end(),
                                   [&gone](const engine::ScannedMod &m) {
                                     return gone.count(m.folder_name) > 0;
                                   }),
                    scanned.end());
      engine::Logger::instance().debug("Pruned " + std::to_string(pruned.size()) +
                                       " orphaned empty mod(s) (Workspace-5jk3)");
    }
  }

  return result;
}

void ModScanWorker::run(ModScanRequest request, quint64 generation) {
  ModScanResult result;
  try {
    result = scan_mods(request);
  } catch (const std::exception &e) {
    result.error = std::string("Mod scan failed: ") + e.what();
  } catch (...) {
    result.error = "Unknown mod scan failure";
  }
  emit finished(std::move(result), generation);
}

ModScanThread::ModScanThread(QObject *parent) : QObject(parent) {
  qRegisterMetaType<ui::ModScanResult>();
  thread_ = new QThread(this);
  thread_->setObjectName(QStringLiteral("gmm-mod-scan"));
  worker_ = new ModScanWorker(nullptr);
  worker_->moveToThread(thread_);
  connect(thread_, &QThread::finished, worker_, &QObject::deleteLater);
  thread_->start();
}

ModScanThread::~ModScanThread() {
  thread_->quit();
  thread_->wait();
}

void ModScanThread::start(ModScanRequest request, quint64 generation) {
  ModScanWorker *worker = worker_;
  QMetaObject::invokeMethod(
      worker,
      [worker, req = std::move(request), gen = generation]() mutable {
        worker->run(std::move(req), gen);
      },
      Qt::QueuedConnection);
}

}  // namespace ui
