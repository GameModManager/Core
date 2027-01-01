// Engine test for DirectDeployStrategy (Workspace-uoy.3).
//
// Pins the direct-deploy lifecycle contract:
//   1. Per-file deploy/remove via the inherited DeploymentStrategy interface
//      delegate to SymlinkStrategy (executables copied, data symlinked).
//   2. deploy_all() walks enabled mods and symlinks them into game_dir with a
//      persistent ledger; disabled mods and special dirs are skipped.
//   3. sync() is the O(Δ) path: an unchanged re-run touches zero files, adding
//      a mod deploys only its files, disabling a mod unlinks its stale files.
//   4. undeploy() removes every deployed artifact, restores backed-up
//      originals, and drops the ledger.
//   5. Backup/restore: a game-native file a mod overrides is parked in
//      Original_Files on first collision and restored on undeploy.
//   6. Queries: is_deployed / list_deployed / current_ledger reflect the
//      ledger state.
#include "engine/deploy/deploy_ledger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/external_mappings.h"
#include "engine/deploy/strategy_direct.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

namespace fs = std::filesystem;

namespace {
void check(bool cond, const char *what) {
  INFO(what);
  REQUIRE(cond);
}
}  // namespace

static void write_file(const fs::path &p, const std::string &contents) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p);
  out << contents;
  if (!out.good()) {
    std::printf("FAIL: could not write %s\n", p.string().c_str());
    std::exit(1);
  }
}

static std::string read_file(const fs::path &p) {
  std::ifstream in(p);
  std::string s;
  std::getline(in, s);
  return s;
}

// Build a DirectDeployStrategy over a fresh temp instance. The caller owns the
// base dir and removes it at the end.
static engine::DirectDeployStrategy make_strategy(const fs::path &base,
                                                  bool include_mod_id = false) {
  engine::DirectDeployStrategy::Config cfg;
  cfg.mods_dir              = base / "mods";
  cfg.game_dir              = base / "game";
  cfg.deploy_prefix         = "Data";
  cfg.deploy_include_mod_id = include_mod_id;
  cfg.disable_mechanism     = ".gmmdisabled";
  cfg.case_sensitive        = true;
  cfg.ledger_file           = base / ".gmm_deploy_ledger";
  cfg.backup_root           = cfg.game_dir / engine::kOriginalFilesDirName;
  fs::create_directories(cfg.game_dir);
  return engine::DirectDeployStrategy(std::move(cfg));
}

TEST_CASE("direct strategy per-file interface", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_perfile_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base);

  const fs::path mod = base / "mods" / "ToolMod" / "bin";
  write_file(mod / "Tool.exe", "MZ");
  write_file(mod / "data.txt", "x");

  // Inherited DeploymentStrategy::deploy delegates to SymlinkStrategy:
  // executables become real copies, data files stay symlinks.
  const fs::path exe_target  = base / "game" / "bin" / "Tool.exe";
  const fs::path data_target = base / "game" / "bin" / "data.txt";
  check(strategy.deploy(mod / "Tool.exe", exe_target),
        "per-file deploy of an executable");
  check(strategy.deploy(mod / "data.txt", data_target),
        "per-file deploy of a data file");
  check(fs::is_regular_file(exe_target) && !fs::is_symlink(exe_target),
        "executable is a real copy, not a symlink");
  check(fs::is_symlink(data_target), "data file stays a symlink");

  // Inherited DeploymentStrategy::remove removes deployed symlinks. Copied
  // executables are regular files, and SymlinkStrategy::remove only removes
  // symlinks (the full cleanup path for copies is undeploy(), which uses
  // remove_deployed_files and handles both kinds).
  check(strategy.remove(data_target), "per-file remove of a symlink");
  check(!fs::exists(data_target), "removed symlink is gone");
  check(!strategy.remove(exe_target),
        "per-file remove leaves copied executables alone (SymlinkStrategy contract)");
  check(fs::is_regular_file(exe_target),
        "copied executable untouched by per-file remove");

  fs::remove_all(base);
}

TEST_CASE("direct strategy deploy_all and queries", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_deployall_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base);

  // One enabled mod, one disabled mod, and the special dirs deploy skips.
  write_file(base / "mods" / "EnabledMod" / "RaceMenu.esp", "x");
  write_file(base / "mods" / "EnabledMod" / "Meshes" / "a.nif", "x");
  write_file(base / "mods" / "DisabledMod" / "SkyUI.esp", "x");
  write_file(base / "mods" / "DisabledMod" / ".gmmdisabled", "x");
  write_file(base / "mods" / "Overwrite" / "stray.txt", "x");
  write_file(base / "mods" / "MERGED" / "merged.txt", "x");
  write_file(base / "mods" / "Libs_separator" / "metadata.xml", "x");

  // DeployProgressFn is invoked from the executor's WORKER THREADS
  // (deploy_utils.h), so the collector needs a lock: two work items farmed to
  // two threads used to emplace_back into the same vector concurrently, which
  // corrupts the heap ("double free or corruption") or loses the ordering of
  // the reported values. Delivery order across threads is not part of the
  // contract either, so the calls are checked as a set, not as "the last one".
  std::mutex progress_mutex;
  std::vector<std::pair<int, int>> progress;
  check(strategy.deploy_all([&](int done, int total) {
    std::lock_guard<std::mutex> lock(progress_mutex);
    progress.emplace_back(done, total);
  }),
        "deploy_all succeeds");

  // Enabled mod deployed as symlinks into game_dir.
  const fs::path deployed = base / "game" / "Data" / "RaceMenu.esp";
  check(fs::is_symlink(deployed), "enabled mod deployed as symlink");
  check(fs::exists(deployed), "deployed file resolves");
  check(fs::read_symlink(deployed) == base / "mods" / "EnabledMod" / "RaceMenu.esp",
        "symlink points back into mods");
  check(fs::is_symlink(base / "game" / "Data" / "Meshes" / "a.nif"),
        "nested file deployed");

  // Disabled mod and special dirs skipped.
  check(!fs::exists(base / "game" / "Data" / "SkyUI.esp"), "disabled mod not deployed");
  check(!fs::exists(base / "game" / "Data" / "Overwrite"), "Overwrite dir skipped");
  check(!fs::exists(base / "game" / "Data" / "MERGED"), "MERGED dir skipped");
  check(!fs::exists(base / "game" / "Data" / "metadata.xml"), "separator dir skipped");
  check(!fs::exists(base / "game" / "Data" / "Libs_separator"),
        "separator dir not created");

  // Progress reported: exactly one report per work item, every report carrying
  // the work count, and the deploy reported completion at that count. Checked
  // over the whole set because worker threads may deliver out of order.
  check(!progress.empty(), "progress reported");
  check(progress.size() == 2, "one progress report per work item");
  check(std::all_of(progress.begin(), progress.end(),
                    [](const std::pair<int, int> &p) {
                      return p.second == 2;
                    }),
        "progress total is the work count");
  check(std::any_of(progress.begin(), progress.end(),
                    [](const std::pair<int, int> &p) {
                      return p.first == 2;
                    }),
        "progress completes at the total");

  // Persistent ledger written at the instance root.
  check(fs::is_regular_file(base / ".gmm_deploy_ledger"),
        "ledger persisted at instance root");

  // Queries reflect the ledger.
  check(strategy.is_deployed(deployed), "is_deployed true for a deployed path");
  check(!strategy.is_deployed(base / "game" / "Data" / "SkyUI.esp"),
        "is_deployed false for a non-deployed path");
  const auto ledger = strategy.current_ledger();
  check(ledger.size() == 2, "current_ledger has both deployed files");
  check(ledger.count(deployed) == 1, "current_ledger contains the target");
  const auto listed = strategy.list_deployed();
  check(listed.size() == 2, "list_deployed has both deployed files");
  bool found = false;
  for (const auto &info : listed) {
    if (info.target == deployed) {
      found = true;
      check(info.source == base / "mods" / "EnabledMod" / "RaceMenu.esp",
            "list_deployed source matches");
    }
  }
  check(found, "list_deployed contains the expected entry");

  fs::remove_all(base);
}

TEST_CASE("direct strategy sync is O(delta)", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_sync_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base);

  // Run 1: AMod and CMod fight over Data/shared.esp; AMod has the higher
  // priority value and wins. CMod also owns cunique.esp.
  write_file(base / "mods" / "AMod" / "shared.esp", "A");
  write_file(base / "mods" / "CMod" / "shared.esp", "C");
  write_file(base / "mods" / "CMod" / "cunique.esp", "C");
  write_file(base / "mods" / "AMod" / "meta.ini", "[GameModManager]\npriority=11\n");
  write_file(base / "mods" / "CMod" / "meta.ini", "[GameModManager]\npriority=10\n");

  auto result = strategy.sync();
  check(result.files_failed == 0, "first sync succeeds");
  check(result.files_deployed == 2, "first sync deploys both files");
  check(result.files_removed == 0, "first sync removes nothing");
  check(result.files_unchanged == 0, "first sync has no unchanged entries");
  const fs::path shared = base / "game" / "Data" / "shared.esp";
  check(fs::read_symlink(shared) == base / "mods" / "AMod" / "shared.esp",
        "highest mod-list priority wins the contested file");

  // Run 2: unchanged re-run touches zero files (ledger O(Δ)).
  result = strategy.sync();
  check(result.files_failed == 0, "unchanged sync succeeds");
  check(result.files_deployed == 0, "unchanged sync deploys nothing");
  check(result.files_removed == 0, "unchanged sync removes nothing");
  check(result.files_unchanged == 2, "unchanged sync counts both as unchanged");

  // Run 3: DMod appears with the same file plus a unique file and a higher
  // priority value, so it wins the contest and owns dunique.esp.
  write_file(base / "mods" / "DMod" / "shared.esp", "D");
  write_file(base / "mods" / "DMod" / "dunique.esp", "D");
  write_file(base / "mods" / "DMod" / "meta.ini", "[GameModManager]\npriority=20\n");
  result = strategy.sync();
  check(result.files_failed == 0, "winner-change sync succeeds");
  check(result.files_deployed == 2,
        "winner-change sync deploys the re-pointed and the new file");
  check(result.files_removed == 0, "winner-change sync removes nothing");
  check(result.files_unchanged == 1,
        "winner-change sync leaves the untouched file alone");
  check(fs::read_symlink(shared) == base / "mods" / "DMod" / "shared.esp",
        "winner change re-points the symlink to the new owner");

  // Run 4: DMod disabled -> dunique.esp unlinked, contest reverts to AMod.
  write_file(base / "mods" / "DMod" / ".gmmdisabled", "x");
  result = strategy.sync();
  check(result.files_failed == 0, "disable sync succeeds");
  check(result.files_deployed == 1,
        "disable sync re-points the contested file to the new winner");
  check(result.files_removed == 1,
        "disable sync unlinks the disabled mod's unique file");
  check(!fs::exists(base / "game" / "Data" / "dunique.esp"),
        "disabled mod's file unlinked from game_dir");
  check(fs::read_symlink(shared) == base / "mods" / "AMod" / "shared.esp",
        "contest re-points to the next winner after disable");

  fs::remove_all(base);
}

namespace {
struct DirectTestTree {
  fs::path base = fs::current_path() / ("gmm_direct_failure_" + std::to_string(getpid()));

  DirectTestTree() { REQUIRE(fs::create_directory(base)); }
  ~DirectTestTree() {
    std::error_code ec;
    fs::remove_all(base, ec);
  }
};
}  // namespace

TEST_CASE("failed backup leaves the original unowned through disable and retry", "[engine]") {
  DirectTestTree tree;
  auto strategy = make_strategy(tree.base);
  const auto mod = tree.base / "mods" / "AMod";
  const auto target = tree.base / "game" / "Data" / "original.esp";
  const auto backups = tree.base / "game" / engine::kOriginalFilesDirName;
  write_file(target, "original");
  write_file(mod / "original.esp", "modded");
  write_file(backups, "obstruction");

  REQUIRE_FALSE(strategy.deploy_all());
  REQUIRE_FALSE(fs::is_symlink(target));
  REQUIRE(read_file(target) == "original");
  REQUIRE(strategy.current_ledger().count(target) == 0);

  write_file(mod / ".gmmdisabled", "x");
  REQUIRE(strategy.deploy_all());
  REQUIRE(read_file(target) == "original");
  REQUIRE(read_file(backups) == "obstruction");

  REQUIRE(fs::remove(backups));
  REQUIRE(fs::remove(mod / ".gmmdisabled"));
  REQUIRE(strategy.deploy_all());
  REQUIRE(strategy.current_ledger().at(target) == mod / "original.esp");
  REQUIRE(read_file(target) == "modded");
  REQUIRE(read_file(backups / "Data" / "original.esp") == "original");
}

TEST_CASE("failed replacement retains the previous copy ledger entry", "[engine]") {
  DirectTestTree tree;
  auto strategy = make_strategy(tree.base);
  const auto mod = tree.base / "mods" / "AMod";
  const auto target = tree.base / "game" / "Data" / "Tool.exe";
  const auto ledger = tree.base / ".gmm_deploy_ledger";
  write_file(mod / "Tool.exe", "MZ");
  REQUIRE(strategy.deploy_all());
  const auto before = engine::DeployLedger::load(ledger).entries.at(target);
  REQUIRE(before.kind == engine::LedgerEntry::Kind::Copy);

  // A directory blocks placement even when the previous winner is known.
  REQUIRE(fs::remove(target));
  write_file(target / "keep.txt", "keep");
  write_file(mod / ".gmmdisabled", "x");
  write_file(tree.base / "mods" / "BMod" / "Tool.exe", "replacement");
  REQUIRE_FALSE(strategy.deploy_all());
  REQUIRE(read_file(target / "keep.txt") == "keep");
  const auto after = engine::DeployLedger::load(ledger).entries.at(target);
  REQUIRE(after.source == before.source);
  REQUIRE(after.kind == before.kind);
  REQUIRE(after.size == before.size);
  REQUIRE(after.mtime == before.mtime);
  REQUIRE_FALSE(before.digest.empty());
  REQUIRE(after.digest == before.digest);
  REQUIRE(after.owner == before.owner);
  REQUIRE(after.staged.empty());
}

TEST_CASE("rename_no_replace moves only to a vacant destination", "[engine]") {
  DirectTestTree tree;
  const auto source = tree.base / "source";
  const auto destination = tree.base / "destination";
  write_file(source, "original");

  SECTION("occupied") {
    write_file(destination, "other");
    REQUIRE(engine::rename_no_replace(source, destination));
    REQUIRE(read_file(source) == "original");
    REQUIRE(read_file(destination) == "other");
  }
  SECTION("dangling symlink") {
    const auto missing = tree.base / "missing";
    fs::create_symlink(missing, destination);
    REQUIRE(engine::rename_no_replace(source, destination));
    REQUIRE(read_file(source) == "original");
    REQUIRE(fs::read_symlink(destination) == missing);
    REQUIRE_FALSE(fs::exists(missing));
  }
  SECTION("vacant") {
    REQUIRE_FALSE(engine::rename_no_replace(source, destination));
    REQUIRE_FALSE(fs::exists(source));
    REQUIRE(read_file(destination) == "original");
  }
}

TEST_CASE("direct strategy undeploy restores originals", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_undeploy_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base);

  // A game-native file that a mod overrides, plus a native file no mod
  // touches.
  write_file(base / "game" / "Data" / "original.esp", "original");
  write_file(base / "game" / "Data" / "native.esp", "native");
  write_file(base / "mods" / "AMod" / "original.esp", "modded");
  write_file(base / "mods" / "AMod" / "newfile.esp", "new");

  check(strategy.deploy_all(), "first deploy succeeds");
  const fs::path original_target = base / "game" / "Data" / "original.esp";
  check(fs::is_symlink(original_target), "mod wins the collided path");
  const fs::path backup = base / "game" / "Original_Files" / "Data" / "original.esp";
  check(fs::is_regular_file(backup), "original backed up into Original_Files");
  check(read_file(backup) == "original", "backup preserves original content");
  check(strategy.is_deployed(original_target), "collided path is deployed");

  const auto ledger_file = base / ".gmm_deploy_ledger";
  const auto journal = base / ".gmm_deploy_ledger.pending";
  SECTION("committed deployment") {
    REQUIRE(fs::is_regular_file(ledger_file));
    REQUIRE(fs::symlink_status(journal).type() == fs::file_type::not_found);
  }
  SECTION("published deployment awaiting ledger commit") {
    auto pending = engine::DeployLedger::load(ledger_file);
    REQUIRE(pending.valid());
    REQUIRE(pending.entries.size() == 2);
    REQUIRE(pending.entries.at(original_target).parked == fs::path("Data/original.esp"));
    pending.entries.at(original_target).staged = ".gmm-pending-0/0";
    pending.entries.at(base / "game" / "Data" / "newfile.esp").staged = ".gmm-pending-0/1";
    REQUIRE(pending.save(journal));
    REQUIRE(fs::remove(ledger_file));
  }

  // undeploy: recover both published artifacts, restore the original and retire the journal.
  check(strategy.undeploy(), "undeploy succeeds");
  REQUIRE(fs::symlink_status(journal).type() == fs::file_type::not_found);
  check(fs::is_regular_file(original_target) && !fs::is_symlink(original_target),
        "collided path restored as the original file");
  check(read_file(original_target) == "original", "undeploy leaves original content");
  check(!fs::exists(base / "game" / "Data" / "newfile.esp"),
        "mod file removed by undeploy");
  check(fs::is_regular_file(base / "game" / "Data" / "native.esp"),
        "untouched game file stays");
  check(!fs::exists(backup), "backup store empty after undeploy");
  check(!fs::exists(base / ".gmm_deploy_ledger"), "ledger dropped after full removal");
  check(strategy.current_ledger().empty(), "current_ledger empty after undeploy");
  check(strategy.list_deployed().empty(), "list_deployed empty after undeploy");

  // A fresh deploy re-backs-up the restored original.
  check(strategy.deploy_all(), "deploy after undeploy succeeds");
  check(fs::is_symlink(original_target), "post-undeploy deploy wins again");
  check(fs::is_regular_file(backup), "post-undeploy deploy re-backs-up the original");

  fs::remove_all(base);
}

TEST_CASE("direct strategy parks a re-created original instead of failing", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_drift_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base);

  // An original is already parked (e.g. an interrupted restore), and the game
  // (Steam verify) put a different real file back at the target.
  write_file(base / "game" / "Original_Files" / "Data" / "original.esp", "parked");
  write_file(base / "game" / "Data" / "original.esp", "recreated");
  write_file(base / "mods" / "AMod" / "original.esp", "modded");

  check(strategy.deploy_all(), "deploy succeeds despite an existing parked original");
  check(fs::is_symlink(base / "game" / "Data" / "original.esp"), "mod wins the path");
  check(read_file(base / "game" / "Original_Files" / "Data" / "original.esp") == "parked",
        "the parked original is untouched");
  bool found_drift = false;
  const fs::path drift = base / "game" / "Original_Files" / "_drift";
  if (fs::exists(drift)) {
    for (const auto &e : fs::recursive_directory_iterator(drift))
      if (e.is_regular_file() && read_file(e.path()) == "recreated")
        found_drift = true;
  }
  check(found_drift, "the re-created file is kept under _drift");

  fs::remove_all(base);
}

TEST_CASE("direct strategy include-mod-id layout", "[engine]") {
  const fs::path base =
      fs::current_path() / ("gmm_test_direct_bymod_" + std::to_string(getpid()));
  fs::create_directories(base);
  auto strategy = make_strategy(base, /*include_mod_id=*/true);

  write_file(base / "mods" / "AMod" / "shared.esp", "A");
  write_file(base / "mods" / "CMod" / "shared.esp", "C");

  check(strategy.deploy_all(), "include-mod-id deploy succeeds");
  // Each mod gets its own Data/<folder>/ subtree, so contested paths coexist.
  check(fs::is_symlink(base / "game" / "Data" / "AMod" / "shared.esp"),
        "include-mod-id keeps both contesting files");
  check(fs::is_symlink(base / "game" / "Data" / "CMod" / "shared.esp"),
        "include-mod-id keeps both contesting files (2)");

  // list_deployed derives mod_id from the deploy_prefix path structure.
  const auto listed = strategy.list_deployed();
  check(listed.size() == 2, "list_deployed has both files");
  bool saw_a = false;
  bool saw_c = false;
  for (const auto &info : listed) {
    if (info.mod_id == "AMod")
      saw_a = true;
    if (info.mod_id == "CMod")
      saw_c = true;
  }
  check(saw_a && saw_c, "mod_id derived from the deployed path");

  fs::remove_all(base);
}

TEST_CASE("extra mappings win over mods and leave when dropped", "[engine]") {
  const auto base = fs::temp_directory_path() / "gmm_extra_mappings";
  fs::remove_all(base);
  write_file(base / "mods" / "A" / "same.txt", "mod");
  write_file(base / "mapped" / "same.txt", "mapped");
  write_file(base / "mapped" / "dir" / "deep.txt", "deep");
  auto strategy     = make_strategy(base);
  const auto deploy = [&] {
    return engine::deploy_all_enabled_mods_direct(
        base / "mods", base / "game", "Data", false, ".gmmdisabled", true,
        base / ".gmm_deploy_ledger",
        base / "game" / engine::kOriginalFilesDirName);
  };

  engine::set_extra_mappings(
      {{base / "mapped" / "same.txt", "Data/same.txt", false},
       {base / "mapped" / "dir", "Data/extra", true},
       {base / "mapped" / "same.txt", "../escape.txt", false}});
  check(deploy(), "deploys");
  check(read_file(base / "game" / "Data" / "same.txt") == "mapped", "mapping wins");
  check(read_file(base / "game" / "Data" / "extra" / "deep.txt") == "deep", "directory");
  check(!fs::exists(base / "escape.txt"), "stays inside the game");

  engine::set_extra_mappings({});
  check(deploy(), "redeploys");
  check(read_file(base / "game" / "Data" / "same.txt") == "mod", "mod is back");
  check(!fs::exists(base / "game" / "Data" / "extra" / "deep.txt"), "removed");
  fs::remove_all(base);
}

TEST_CASE("outside mappings last one run and give back what was there", "[engine]") {
  namespace em = engine::external_mappings;
  const auto base = fs::temp_directory_path() / "gmm_external_mappings";
  fs::remove_all(base);
  const auto prefix = base / "prefix";
  const auto docs   = prefix / "Documents" / "My Games";
  const auto ledger = base / "ledger";
  write_file(docs / "Game.ini", "original");
  write_file(docs / "Saves" / "old.sav", "old");
  write_file(base / "profile" / "game.ini", "profile");
  write_file(base / "profile" / "new.ini", "added");

  const std::vector<em::Mapping> mappings = {
      {base / "profile" / "game.ini", docs / "game.ini"},  // other case
      {base / "profile" / "new.ini", docs / "new.ini"},
      {base / "profile" / "saves", docs / "Saves", true, true},
      {base / "profile" / "game.ini", base / "outside.ini"}};
  check(em::apply(mappings, prefix, ledger).size() == 1, "one refused");
  check(!fs::exists(base / "outside.ini"), "nothing outside the prefix");
  check(read_file(docs / "Game.ini") == "profile", "mapped over the original");
  write_file(docs / "Saves" / "run.sav", "run");
  // A game that saves by replacing the file leaves a real one behind.
  fs::remove(docs / "new.ini");
  write_file(docs / "new.ini", "edited");

  check(em::restore(ledger), "restores");
  check(read_file(docs / "Game.ini") == "original", "original back");
  check(read_file(docs / "Saves" / "old.sav") == "old", "saves back");
  check(!fs::exists(docs / "new.ini"), "link gone");
  check(read_file(base / "profile" / "new.ini") == "edited", "edit kept");
  check(read_file(base / "profile" / "saves" / "run.sav") == "run", "save kept");
  check(!fs::exists(ledger), "ledger done");
  fs::remove_all(base);
}
