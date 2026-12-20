// Engine regression test for separator + mod metadata scanning.
//
// Pins the MO2-parity contract:
//   - separators are detected by the folder's "<name>_separator" suffix and
//     their display name is the folder minus the suffix
//     (ModList::getDisplayName),
//   - a separator's color comes from its meta.ini [General] color key (the same
//     file MO2's ModInfoRegular::setColor writes) and stays EMPTY when no color
//     is stored - it is never defaulted to "#888888" anymore (that fallback
//     lives in the UI model rendering),
//   - regular mods are scanned from meta.ini and carry no color.
#include "engine/instance/mod_state.h"
#include "engine/game/detect/mod_scanner.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/mod/meta/mod_meta.h"
#include "test_trash.h"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {
void require(bool cond, const std::string &msg) {
  INFO(msg);
  REQUIRE(cond);
}
}  // namespace

static void write_file(const fs::path &p, const std::string &contents) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p);
  out << contents;
  require(out.good(), "write_file failed for " + p.string());
}

static const engine::ScannedMod *by_folder(const std::vector<engine::ScannedMod> &mods,
                                           const std::string &folder) {
  for (const auto &m : mods)
    if (m.folder_name == folder)
      return &m;
  return nullptr;
}

TEST_CASE("scanner", "[engine]") {
  const fs::path root = "/tmp/gmm_scanner_test";
  fs::remove_all(root);
  fs::create_directories(root);

  // Separator with a color in its meta.ini.
  fs::create_directories(root / "My Mods_separator");
  write_file(root / "My Mods_separator" / "meta.ini", "[General]\ncolor = #ff888888\n");

  // Separator with no meta.ini at all - no color.
  fs::create_directories(root / "Plain_separator");

  // Regular mod with a meta.ini - has a [General] section but no color.
  fs::create_directories(root / "SomeMod");
  write_file(root / "SomeMod" / "meta.ini", "[General]\nversion = 1.0\nmodid = 0\n");

  engine::GameKnowledge knowledge;
  const auto mods = engine::ModScanner::scan_dir(knowledge, "testgame", root);

  const auto *colored = by_folder(mods, "My Mods_separator");
  require(colored != nullptr, "colored separator found");
  require(colored->is_separator, "My Mods_separator is a separator");
  require(colored->display_name == "My Mods",
          "display name is folder minus the separator suffix");
  require(colored->separator_color == "#ff888888",
          "color read from meta.ini [General] color");

  const auto *plain = by_folder(mods, "Plain_separator");
  require(plain != nullptr, "plain separator found");
  require(plain->is_separator, "Plain_separator is a separator");
  require(plain->display_name == "Plain", "plain separator display name");
  require(plain->separator_color.empty(),
          "no color default - separator_color stays empty");

  const auto *mod = by_folder(mods, "SomeMod");
  require(mod != nullptr, "regular mod found");
  require(!mod->is_separator, "SomeMod is not a separator");
  require(mod->display_name == "SomeMod", "mod display name is the folder");
  require(mod->separator_color.empty(), "regular mod carries no color");
  require(!mod->is_fomod, "plain meta.ini is not flagged FOMOD");

  // A FOMOD-installed mod: meta.ini carries [fomod] choices= (written by
  // install_stage). It must be flagged so the mod list can show the wizard.
  fs::create_directories(root / "FomodMod");
  write_file(root / "FomodMod" / "meta.ini",
             "[General]\nversion = 2.0\n[fomod]\nchoices = {\"step\":\"x\"}\n");
  const auto mods3 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *fm   = by_folder(mods3, "FomodMod");
  require(fm != nullptr, "fomod mod found");
  require(fm->is_fomod, "mod with [fomod] choices is flagged FOMOD");
  require(fm->version == "2.0", "fomod mod keeps its version");

  // A mod whose meta.ini has a [fomod] section but no choices key is not
  // flagged - only the persisted-choice marker counts.
  fs::create_directories(root / "EmptyFomod");
  write_file(root / "EmptyFomod" / "meta.ini",
             "[General]\n[fomod]\nalwaysRestore = 1\n");
  const auto mods4 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *ef   = by_folder(mods4, "EmptyFomod");
  require(ef != nullptr, "empty-fomod mod found");
  require(!ef->is_fomod, "[fomod] without choices is not flagged FOMOD");

  // A separator whose meta.ini exists but has no color key.
  fs::create_directories(root / "NoColor_separator");
  write_file(root / "NoColor_separator" / "meta.ini", "[General]\n");
  const auto mods2 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *nc   = by_folder(mods2, "NoColor_separator");
  require(nc != nullptr, "no-color separator found");
  require(nc->separator_color.empty(),
          "meta.ini without a color key yields an empty color");

  // A mod disabled via the default GMM sentinel. No game plugin declared a
  // disable_mechanism here, so the engine default (.gmmdisabled) must apply:
  // the mod comes back disabled on rescan (was a silent no-op before).
  fs::create_directories(root / "DisabledMod");
  write_file(root / "DisabledMod" / "meta.ini", "[General]\n");
  write_file(root / "DisabledMod" / ".gmmdisabled", "");
  const auto mods5 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *dm   = by_folder(mods5, "DisabledMod");
  require(dm != nullptr, "disabled mod found");
  require(!dm->enabled, "mod carrying .gmmdisabled is disabled by default");

  // GMM-internal scratch dirs (.gmm_overlay_work and friends) are manager
  // machinery, never mods - wherever they land in the mods dir (an overlay
  // launch can leave .gmm_overlay_work here as an artifact).
  fs::create_directories(root / ".gmm_overlay_work");
  fs::create_directories(root / ".gmm_staging");
  const auto modsG = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  require(by_folder(modsG, ".gmm_overlay_work") == nullptr,
          ".gmm_overlay_work is not listed as a mod");
  require(by_folder(modsG, ".gmm_staging") == nullptr,
          ".gmm_staging is not listed as a mod");

  // A mod flagged rootOverride in its meta.ini [General].
  fs::create_directories(root / "RootMod");
  write_file(root / "RootMod" / "meta.ini", "[General]\nrootOverride = 1\n");
  const auto mods6 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *rm   = by_folder(mods6, "RootMod");
  require(rm != nullptr, "root-flagged mod found");
  require(rm->root_override, "mod with [General] rootOverride=1 is flagged");

  // A mod without the key stays unflagged.
  fs::create_directories(root / "FlatMod");
  write_file(root / "FlatMod" / "meta.ini", "[General]\n");
  const auto mods7 = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *flat = by_folder(mods7, "FlatMod");
  require(flat != nullptr, "flat mod found");
  require(!flat->root_override, "mod without rootOverride stays unflagged");

  // A folder dropped into Mods/ with NO metadata file must still be listed
  // (MO2 lists every folder) - it is flagged so the UI can warn it wasn't
  // installed by the manager. Was silently invisible before.
  fs::create_directories(root / "DroppedFolder");
  const auto modsA = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *df   = by_folder(modsA, "DroppedFolder");
  require(df != nullptr, "meta-less folder is still listed");
  require(df->no_metadata, "meta-less folder flagged no_metadata");
  require(df->display_name == "DroppedFolder",
          "meta-less folder display name is the folder");
  require(!df->invalid_data, "no checker registered -> nothing can look invalid");

  // A malformed meta.ini must not hide the folder either (MO2's QSettings
  // reads it as empty): it keeps its defaults instead of vanishing.
  fs::create_directories(root / "BrokenMeta");
  write_file(root / "BrokenMeta" / "meta.ini", "this is {{{ not valid ini ]]]");
  const auto modsB = engine::ModScanner::scan_dir(knowledge, "testgame", root);
  const auto *bm   = by_folder(modsB, "BrokenMeta");
  require(bm != nullptr, "malformed meta.ini folder still listed");
  require(!bm->no_metadata, "malformed meta.ini still counts as metadata present");
  require(!bm->invalid_data, "no checker registered -> malformed folder not invalid");

  // Content-validity markers come from per-game hooks (the engine never
  // hardcodes them): mod_valid_dirs + mod_valid_exts model the Bethesda
  // allow-set. No markers -> no checker -> no folder can be invalid.
  engine::GameKnowledge checker;
  checker.set("skyrim", "mod_valid_dirs", "textures,meshes");
  checker.set("skyrim", "mod_valid_exts", "esp,esm");

  // Whitelist approach: empty folder with no metadata and no valid game data
  // is listed but flagged invalid (MO2 parity — every folder appears in the
  // mod list, but recognized content is required to clear FLAG_INVALID).
  fs::create_directories(root / "BadContent");
  const auto modsC = engine::ModScanner::scan_dir(checker, "skyrim", root);
  const auto *bc   = by_folder(modsC, "BadContent");
  require(bc != nullptr, "empty content folder is still listed");
  require(bc->invalid_data, "empty content folder flagged invalid");

  // A folder with a game plugin file is valid content but still has no
  // manager metadata (the two flags are independent). Subdirectories alone
  // (meshes/, scripts/, etc.) are NOT enough — vanilla game dirs have those.
  fs::create_directories(root / "GoodContent");
  fs::create_directories(root / "GoodContent" / "textures");
  write_file(root / "GoodContent" / "modfile.esp", "");
  const auto modsC2 = engine::ModScanner::scan_dir(checker, "skyrim", root);
  const auto *gc    = by_folder(modsC2, "GoodContent");
  require(gc != nullptr && !gc->invalid_data,
          "folder with .esp and textures/ is valid content");
  require(gc->no_metadata, "folder with .esp still flagged no_metadata");

  // A meta.ini-only folder is valid content (metadata presence counts,
  // mirroring MO2's Bethesda checker accepting meta.ini via "ini").
  fs::create_directories(root / "MetaOnly");
  write_file(root / "MetaOnly" / "meta.ini", "[General]\n");
  const auto modsC3 = engine::ModScanner::scan_dir(checker, "skyrim", root);
  const auto *mo    = by_folder(modsC3, "MetaOnly");
  require(mo != nullptr && !mo->invalid_data, "meta.ini-only folder is valid content");
  require(!mo->no_metadata, "meta.ini-only folder has metadata");

  // XML metadata games (Isaac): metadata_file hook + Isaac's content markers.
  engine::GameKnowledge xml_know;
  xml_know.set("isaac", "metadata_file", "metadata.xml");
  xml_know.set("isaac", "metadata_name_tag", "name");
  xml_know.set("isaac", "metadata_version_tag", "version");
  xml_know.set("isaac", "mod_valid_dirs", "resources,resources-dlc3");

  // Whitelist approach: folder without metadata.xml and no valid content
  // is listed but flagged invalid (MO2 parity).
  fs::create_directories(root / "XmlNoMeta");
  const auto modsX = engine::ModScanner::scan_dir(xml_know, "isaac", root);
  const auto *xn   = by_folder(modsX, "XmlNoMeta");
  require(xn != nullptr,
          "xml folder without metadata.xml and no valid content is still listed");
  require(xn->invalid_data, "xml folder without metadata.xml and no valid "
                            "content is flagged invalid");

  // Folder with metadata.xml: parsed normally, not no_metadata, content valid.
  fs::create_directories(root / "XmlMod");
  write_file(root / "XmlMod" / "metadata.xml",
             "<mod><name>My Xml Mod</name><version>1.0</version></mod>");
  const auto modsX2 = engine::ModScanner::scan_dir(xml_know, "isaac", root);
  const auto *xm    = by_folder(modsX2, "XmlMod");
  require(xm != nullptr && !xm->no_metadata,
          "xml mod with metadata listed, has metadata");
  require(xm->display_name == "My Xml Mod", "xml name parsed");
  require(!xm->invalid_data, "metadata presence makes content valid");

  // resources-dlc3/ with a plugin file (no metadata.xml) is valid content,
  // still no_metadata.
  fs::create_directories(root / "XmlResOnly");
  fs::create_directories(root / "XmlResOnly" / "resources-dlc3");
  write_file(root / "XmlResOnly" / "modfile.esm", "");
  const auto modsX3 = engine::ModScanner::scan_dir(xml_know, "isaac", root);
  const auto *xr    = by_folder(modsX3, "XmlResOnly");
  require(xr != nullptr && !xr->invalid_data,
          "resources-dlc3/ folder with .esm is valid content");
  require(xr->no_metadata, "resources-dlc3/ folder still flagged no_metadata");

  // MO2 "Ignore missing data" persists [General] validated=true in the
  // folder's meta.ini (the scanner reads the key back). For XML games the
  // meta.ini is GMM-owned, so it suppresses both flags on a folder that has
  // neither metadata.xml nor resources.
  fs::create_directories(root / "XmlValidated");
  write_file(root / "XmlValidated" / "meta.ini", "[General]\nvalidated = true\n");
  const auto modsV = engine::ModScanner::scan_dir(xml_know, "isaac", root);
  const auto *xv   = by_folder(modsV, "XmlValidated");
  require(xv != nullptr && !xv->invalid_data,
          "validated=true suppresses the invalid flag");
  require(!xv->no_metadata, "validated=true suppresses the no_metadata flag");

  // mark_validated() round-trip: writes the key MO2-style into meta.ini
  // (creating it), clearing the flags on rescan.
  fs::create_directories(root / "MarkedValid");
  require(engine::ModScanner::mark_validated(root / "MarkedValid"),
          "mark_validated writes meta.ini");
  {
    std::ifstream f(root / "MarkedValid" / "meta.ini");
    std::string content((std::istreambuf_iterator<char>(f)),
                        std::istreambuf_iterator<char>());
    require(content.find("validated") != std::string::npos,
            "mark_validated persisted 'validated' in meta.ini");
  }
  const auto modsV2 = engine::ModScanner::scan_dir(checker, "skyrim", root);
  const auto *mv    = by_folder(modsV2, "MarkedValid");
  require(mv != nullptr && !mv->no_metadata,
          "mark_validated clears the no_metadata flag");
  require(!mv->invalid_data, "mark_validated clears the invalid flag");

  // Timestamps (P8.4): every real folder reports its birth (installation) and
  // mtime (changed) so the mod list can show both columns.
  const auto *timed = by_folder(modsV2, "SomeMod");
  require(timed != nullptr, "SomeMod found for timestamp check");
  require(timed->install_time > 0, "install_time populated for a real folder");
  require(timed->changed_time > 0, "changed_time populated for a real folder");
  require(timed->changed_time >= timed->install_time,
          "changed_time (mtime) is not older than install_time (btime)");
  const auto *sep = by_folder(modsV2, "My Mods_separator");
  require(sep != nullptr && sep->install_time > 0, "separators carry a birth time too");
  {
    // Rewriting a file bumps mtime; the re-scanned mod must reflect it.
    // Sleep past the current second first so the bump is observable at
    // whole-second granularity (the whole test runs in well under a second).
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const fs::path touched = root / "SomeMod" / "content.txt";
    write_file(touched, "hello\n");
    const auto modsR = engine::ModScanner::scan_dir(checker, "skyrim", root);
    const auto *re   = by_folder(modsR, "SomeMod");
    require(re != nullptr && re->changed_time > timed->changed_time,
            "changed_time reflects a file write after install");
  }
}

TEST_CASE("delayed_disable_for", "[engine]") {
  // Default: no plugin declares delayed_disable -> false (Skyrim and all
  // other games keep the immediate disk-write behavior).
  engine::GameKnowledge knowledge;
  REQUIRE(!engine::delayed_disable_for(knowledge, "skyrimse"));
  REQUIRE(!engine::delayed_disable_for(knowledge, "isaac"));

  // A plugin declaring the hook with "true" opts in (Isaac's Direct mode).
  knowledge.set("isaac", "delayed_disable", "true");
  REQUIRE(engine::delayed_disable_for(knowledge, "isaac"));
  // Other games are unaffected by Isaac's declaration.
  REQUIRE(!engine::delayed_disable_for(knowledge, "skyrimse"));

  // Any value other than the exact "true" string is not opted in.
  knowledge.set("skyrimse", "delayed_disable", "1");
  REQUIRE(!engine::delayed_disable_for(knowledge, "skyrimse"));
  knowledge.set("skyrimse", "delayed_disable", "TRUE");
  REQUIRE(!engine::delayed_disable_for(knowledge, "skyrimse"));
}

// Workspace-93m: a set game_mods_dir (plugin hook or instance override) IS
// the mods folder. ModScanner::scan must use it literally - appending
// mods_subpath produced "{game_mods_dir}/mods", which does not exist.
TEST_CASE("scan uses game_mods_dir literally", "[engine]") {
  const fs::path root = "/tmp/gmm_scanner_test_gmd";
  fs::remove_all(root);
  fs::create_directories(root);

  // The literal mods dir holds a mod; "{literal}/mods" does NOT exist, so
  // any append would warn "mods directory not found" and return empty.
  const fs::path native = root / "Isaac Mods";
  fs::create_directories(native / "SomeMod");
  write_file(native / "SomeMod" / "meta.ini", "[General]\nversion = 1.0\n");

  engine::GameKnowledge isaac;
  isaac.set("isaacmac", "mods_subpath", "mods");
  isaac.set("isaacmac", "game_mods_dir", native.string());

  // Plugin hook: scanned literally, nothing appended.
  auto mods = engine::ModScanner::scan(isaac, "isaacmac", root / "install");
  require(by_folder(mods, "SomeMod") != nullptr,
          "hook dir scanned as-is (no /mods appended)");

  // Instance override beats the hook, also literal.
  const fs::path overridden = root / "Custom Mods";
  fs::create_directories(overridden / "OtherMod");
  write_file(overridden / "OtherMod" / "meta.ini", "[General]\nversion = 2.0\n");
  mods = engine::ModScanner::scan(isaac, "isaacmac", root / "install", {}, overridden);
  require(by_folder(mods, "OtherMod") != nullptr, "instance override scanned as-is");

  // Workspace-s3hn: the mods_subpath fallback is intentionally REMOVED from
  // resolve_game_mods_dir. mods_subpath is a deploy target, not a scan source
  // - falling back to it would walk vanilla game content (Data/, SKSE,
  // Scripts, Meshes, Source, ...) and synthesize it as ScannedMod rows,
  // contrary to MO2 (which only reads mods from <profile>/mods/). A game
  // declaring only mods_subpath has no game-dir scan source: ModScanner::scan
  // returns empty and the scanner falls back to the instance mods dir.
  engine::GameKnowledge skyrim;
  skyrim.set("skyrim", "mods_subpath", "Data");
  fs::create_directories(root / "install" / "Data" / "DataMod");
  write_file(root / "install" / "Data" / "DataMod" / "meta.ini",
             "[General]\nversion = 1.0\n");
  mods = engine::ModScanner::scan(skyrim, "skyrim", root / "install");
  require(by_folder(mods, "DataMod") == nullptr,
          "no mods_subpath fallback: vanilla Data/ folders are not mods");
  require(mods.empty(), "empty result when no game_mods_dir / mod_scan_subpath hook");

  fs::remove_all(root);
}

TEST_CASE("prune_orphaned_empty_mods", "[engine]") {
  // Workspace-5jk3: Steam unsubscribes leave GMM-written meta.ini behind, so
  // the folder rescans forever as is_empty. Pruning moves ONLY folders
  // with proof of prior existence (a ModStateTracker entry) to the trash
  // (Workspace-f4f7: recoverable, never permanently deleted).
  const fs::path root = "/tmp/gmm_prune_test";
  fs::remove_all(root);
  const fs::path mods          = root / "mods";
  const fs::path instance_root = root / "instance";
  fs::create_directories(instance_root);
  gmm_test::TrashRedirect trash(root / "fakehome");

  // Tracked ghost: meta.ini only (Steam removed the real files).
  fs::create_directories(mods / "GhostMod");
  write_file(mods / "GhostMod" / "meta.ini", "[General]\nversion = 1.0\n");

  // Untracked shell: meta.ini only but never installed - must survive.
  fs::create_directories(mods / "FreshEmpty");
  write_file(mods / "FreshEmpty" / "meta.ini", "[General]\nversion = 1.0\n");

  // Tracked live mod: has a real file - must survive.
  fs::create_directories(mods / "RealMod");
  write_file(mods / "RealMod" / "meta.ini", "[General]\nversion = 2.0\n");
  write_file(mods / "RealMod" / "content" / "data.txt", "hello");

  // Tracked separator shell: separators are never pruned.
  fs::create_directories(mods / "Group_separator");
  write_file(mods / "Group_separator" / "meta.ini", "[General]\ncolor = #ff888888\n");

  engine::GameKnowledge knowledge;
  auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  require(by_folder(scanned, "GhostMod") != nullptr, "ghost scanned");
  require(by_folder(scanned, "GhostMod")->is_empty, "ghost is empty");
  require(by_folder(scanned, "RealMod") != nullptr, "real mod scanned");
  require(!by_folder(scanned, "RealMod")->is_empty, "real mod not empty");
  require(by_folder(scanned, "Group_separator")->is_separator, "separator detected");

  // Track everything except the fresh shell. The external-only Steam mod
  // has no instance folder - its scanned row is synthesized by hand.
  engine::ModStateTracker tracker(instance_root);
  tracker.record_install("GhostMod");
  tracker.record_install("RealMod");
  tracker.record_install("Group_separator");
  tracker.record_install("SteamMod123");
  require(tracker.save(), "tracker saved");

  engine::ScannedMod external;
  external.folder_name  = "SteamMod123";
  external.display_name = "SteamMod123";
  external.raw_name     = "SteamMod123";
  external.is_empty     = true;
  scanned.push_back(external);
  // The Steam-owned external folder still exists with only meta.ini - the
  // prune must never touch it.
  fs::create_directories(root / "external" / "SteamMod123");
  write_file(root / "external" / "SteamMod123" / "meta.ini",
             "[General]\nversion = 3.0\n");

  const auto pruned =
      engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root);
  require(pruned.size() == 1, "exactly one folder pruned");
  require(pruned.front() == "GhostMod", "the tracked ghost is pruned");
  require(!fs::exists(mods / "GhostMod"), "ghost folder removed");
#ifndef _WIN32
  require(fs::exists(trash.files / "GhostMod" / "meta.ini"),
          "pruned ghost is recoverable from trash");
#endif
  require(fs::is_directory(mods / "FreshEmpty"), "untracked shell kept");
  require(fs::is_directory(mods / "RealMod"), "tracked live mod kept");
  require(fs::is_directory(mods / "Group_separator"), "separator kept");
  require(fs::is_directory(root / "external" / "SteamMod123"),
          "external dir untouched");

  // The ghost's tracker entry is gone, the rest survive the save.
  engine::ModStateTracker reloaded(instance_root);
  require(reloaded.load(), "tracker reloads");
  const engine::ModStateTracker &viewed = reloaded;
  require(viewed.entry("GhostMod") == nullptr, "ghost entry removed");
  require(viewed.entry("RealMod") != nullptr, "live entry kept");
  require(viewed.entry("SteamMod123") != nullptr, "external entry kept");

  fs::remove_all(root);
}

TEST_CASE("prune_orphaned_empty_mods safety gates", "[engine]") {
  const fs::path root = "/tmp/gmm_prune_gates_test";
  fs::remove_all(root);
  const fs::path mods          = root / "mods";
  const fs::path instance_root = root / "instance";
  fs::create_directories(mods);
  fs::create_directories(instance_root);
  gmm_test::TrashRedirect trash(root / "fakehome");

  fs::create_directories(mods / "ShellMod");
  write_file(mods / "ShellMod" / "meta.ini", "[General]\nversion = 1.0\n");

  engine::GameKnowledge knowledge;
  const auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  require(by_folder(scanned, "ShellMod")->is_empty, "shell is empty");

  // Empty instance root (portable mode): no tracker location, no pruning.
  require(engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, {}).empty(),
          "empty instance root prunes nothing");
  require(fs::is_directory(mods / "ShellMod"), "shell survives no-root call");

  // Corrupt tracker: state unreadable, never delete.
  write_file(instance_root / "mod_state.json", "{not valid json!!!");
  require(engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root)
              .empty(),
          "unreadable tracker prunes nothing");
  require(fs::is_directory(mods / "ShellMod"), "shell survives corrupt tracker");

  fs::remove_all(root);
}

TEST_CASE("mirror marker round-trip", "[engine]") {
  // Workspace-0pi5: the [Mirror] section (sourcePath + sourceTimestamp)
  // survives serialize/parse and clears as a whole section.
  engine::ModMeta meta;
  REQUIRE(!meta.is_mirrored());
  meta.set_mirror("/tmp/opencode/fake_source", 1726843200);
  REQUIRE(meta.is_mirrored());
  REQUIRE(meta.mirror_source_path() == "/tmp/opencode/fake_source");
  REQUIRE(meta.mirror_source_timestamp() == 1726843200);

  engine::ModMeta reparsed;
  REQUIRE(reparsed.parse(meta.serialize()));
  REQUIRE(reparsed.is_mirrored());
  REQUIRE(reparsed.mirror_source_path() == "/tmp/opencode/fake_source");
  REQUIRE(reparsed.mirror_source_timestamp() == 1726843200);

  reparsed.clear_mirror();
  REQUIRE(!reparsed.is_mirrored());
  REQUIRE(!reparsed.has_section("Mirror"));
}

TEST_CASE("mirrored mod detection", "[engine]") {
  // Workspace-0pi5: a folder whose meta.ini carries [Mirror] scans as
  // mirrored; a recorded sourcePath that is gone flags source-missing.
  const fs::path root = "/tmp/opencode/gmm_mirror_test";
  fs::remove_all(root);
  const fs::path source = root / "external_source" / "SomeMod";
  fs::create_directories(source);
  write_file(source / "content.txt", "hello");

  const fs::path mods = root / "mods";
  fs::create_directories(mods / "SomeMod");
  write_file(mods / "SomeMod" / "meta.ini",
             "[General]\nversion = 1.0\n[Mirror]\nsourcePath = " + source.string() +
                 "\nsourceTimestamp = 1726843200\n");
  fs::create_directories(mods / "GoneMod");
  write_file(mods / "GoneMod" / "meta.ini",
             "[General]\nversion = 1.0\n[Mirror]\nsourcePath = " + root.string() +
                 "/nope\nsourceTimestamp = 1726843200\n");
  fs::create_directories(mods / "PlainMod");
  write_file(mods / "PlainMod" / "meta.ini", "[General]\nversion = 1.0\n");

  engine::GameKnowledge knowledge;
  const auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);

  const auto *mirrored = by_folder(scanned, "SomeMod");
  require(mirrored != nullptr, "mirrored mod found");
  require(mirrored->is_mirrored, "mod with [Mirror] flagged mirrored");
  require(!mirrored->mirror_source_missing, "live source not flagged missing");
  require(mirrored->mirror_source_path == source.string(), "source path recorded");

  const auto *gone = by_folder(scanned, "GoneMod");
  require(gone != nullptr, "orphaned mirror found");
  require(gone->is_mirrored, "orphaned mirror still flagged mirrored");
  require(gone->mirror_source_missing, "deleted source flagged missing");

  const auto *plain = by_folder(scanned, "PlainMod");
  require(plain != nullptr, "plain mod found");
  require(!plain->is_mirrored, "mod without [Mirror] not flagged");
  require(!plain->mirror_source_missing, "plain mod never source-missing");

  fs::remove_all(root);
}

TEST_CASE("mirrored mod is not pruned when its source is gone", "[engine]") {
  // Workspace-0pi5: prune_orphaned_empty_mods never deletes a mod that has
  // [Mirror] in meta.ini - even a tracked, empty, source-missing one. The
  // unmirrored control ghost is still pruned.
  const fs::path root = "/tmp/opencode/gmm_mirror_prune_test";
  fs::remove_all(root);
  const fs::path mods          = root / "mods";
  const fs::path instance_root = root / "instance";
  fs::create_directories(instance_root);
  gmm_test::TrashRedirect trash(root / "fakehome");

  fs::create_directories(mods / "MirroredGhost");
  write_file(mods / "MirroredGhost" / "meta.ini",
             "[General]\nversion = 1.0\n[Mirror]\nsourcePath = " + root.string() +
                 "/gone\nsourceTimestamp = 1726843200\n");
  fs::create_directories(mods / "PlainGhost");
  write_file(mods / "PlainGhost" / "meta.ini", "[General]\nversion = 1.0\n");

  engine::GameKnowledge knowledge;
  const auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  const auto *mg     = by_folder(scanned, "MirroredGhost");
  require(mg != nullptr, "mirrored ghost scanned");
  require(mg->is_empty, "mirrored ghost is empty");
  require(mg->is_mirrored && mg->mirror_source_missing,
          "mirrored ghost flagged source-missing");
  const auto *pg = by_folder(scanned, "PlainGhost");
  require(pg != nullptr, "plain ghost scanned");
  require(pg->is_empty, "plain ghost is empty");

  engine::ModStateTracker tracker(instance_root);
  tracker.record_install("MirroredGhost");
  tracker.record_install("PlainGhost");
  require(tracker.save(), "tracker saved");

  const auto pruned =
      engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root);
  require(pruned.size() == 1, "exactly one folder pruned");
  require(pruned.front() == "PlainGhost", "only the unmirrored ghost is pruned");
  require(fs::is_directory(mods / "MirroredGhost"), "mirrored ghost survives");
  require(!fs::exists(mods / "PlainGhost"), "plain ghost removed");
#ifndef _WIN32
  require(fs::exists(trash.files / "PlainGhost" / "meta.ini"),
          "pruned ghost is recoverable from trash");
#endif

  fs::remove_all(root);
}

TEST_CASE("prune preserves uncertain, nested and newly added content", "[engine]") {
  const auto root = fs::temp_directory_path() /
      ("gmm-prune-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  REQUIRE(fs::create_directory(root));
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{root};
  gmm_test::TrashRedirect trash(root / "fakehome");
  const auto mods = root / "mods";
  const auto instance = root / "instance";
  fs::create_directories(instance);
  fs::create_directories(mods / "Unknown");
  fs::create_symlink(root / "missing", mods / "Unknown" / "link");
  write_file(mods / "Nested" / "data" / "meta.ini", "payload");
  write_file(mods / "Stale" / "meta.ini", "[General]\n");

  engine::ModStateTracker tracker(instance);
  tracker.record_install("Unknown");
  tracker.record_install("Nested");
  tracker.record_install("Stale");
  REQUIRE(tracker.save());

  engine::GameKnowledge knowledge;
  auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  const auto *unknown = by_folder(scanned, "Unknown");
  const auto *nested = by_folder(scanned, "Nested");
  const auto *stale = by_folder(scanned, "Stale");
  REQUIRE(unknown != nullptr);
  REQUIRE(unknown->content_unknown);
  REQUIRE_FALSE(unknown->is_empty);
  REQUIRE(nested != nullptr);
  REQUIRE_FALSE(nested->is_empty);
  REQUIRE_FALSE(nested->content_unknown);
  REQUIRE(stale != nullptr);
  REQUIRE(stale->is_empty);

  write_file(mods / "Stale" / "new.txt", "payload");
  REQUIRE(engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance).empty());
  REQUIRE(fs::is_symlink(mods / "Unknown" / "link"));
  REQUIRE(fs::is_regular_file(mods / "Nested" / "data" / "meta.ini"));
  REQUIRE(fs::is_regular_file(mods / "Stale" / "new.txt"));
}

TEST_CASE("prune seeds tracker for healthy mods, prunes on a later scan", "[engine]") {
  // Workspace-5jk3 follow-up: nothing in production ever called
  // record_install, so mod_state.json stayed empty and the tracked-entry
  // gate made pruning a permanent no-op. The prune call itself now seeds
  // entries for mods that currently have content, so a Steam wipe on a
  // LATER scan is prunable. Two-scan steady state, no manual seeding.
  const fs::path root = "/tmp/opencode/gmm_prune_seed_test";
  fs::remove_all(root);
  const fs::path mods          = root / "mods";
  const fs::path instance_root = root / "instance";
  fs::create_directories(instance_root);
  gmm_test::TrashRedirect trash(root / "fakehome");

  fs::create_directories(mods / "LiveMod");
  write_file(mods / "LiveMod" / "meta.ini", "[General]\nversion = 1.0\n");
  write_file(mods / "LiveMod" / "content" / "data.txt", "hello");

  engine::GameKnowledge knowledge;
  auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  require(!by_folder(scanned, "LiveMod")->is_empty, "live mod not empty");

  // First scan: nothing to prune, but the healthy mod is seeded.
  auto pruned =
      engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root);
  require(pruned.empty(), "nothing pruned while content is present");
  require(fs::is_directory(mods / "LiveMod"), "live mod kept");
  {
    engine::ModStateTracker reloaded(instance_root);
    require(reloaded.load(), "tracker reloads after seeding");
    const engine::ModStateTracker &viewed = reloaded;
    require(viewed.entry("LiveMod") != nullptr, "healthy mod seeded into tracker");
  }

  // Steam wipes the content, leaving only meta.ini behind.
  fs::remove_all(mods / "LiveMod" / "content");
  auto rescanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  require(by_folder(rescanned, "LiveMod")->is_empty, "wiped mod scans empty");

  // Second scan: the seeded entry proves prior existence - pruned.
  pruned =
      engine::ModScanner::prune_orphaned_empty_mods(rescanned, mods, instance_root);
  require(pruned.size() == 1, "seeded ghost pruned on the later scan");
  require(pruned.front() == "LiveMod", "the wiped mod is pruned");
  require(!fs::exists(mods / "LiveMod"), "wiped folder removed");
#ifndef _WIN32
  require(fs::exists(trash.files / "LiveMod" / "meta.ini"),
          "pruned mod is recoverable from trash");
#endif

  fs::remove_all(root);
}

TEST_CASE("prune removes GMM-managed ghosts, keeps user shells", "[engine]") {
  // Legacy ghosts from before tracker seeding have no tracker entry. A
  // meta.ini with a [GameModManager] section proves GMM installed the
  // folder (a user-created shell never has that section), so it is
  // pruned - but ONLY when the caller passes the external source dir
  // and the source folder is gone there. A ghost whose source still
  // exists, an MO2-imported shell (imported_from_mo2=true), a plain
  // user shell, and a bare folder all survive.
  const fs::path root = "/tmp/opencode/gmm_prune_gmm_test";
  fs::remove_all(root);
  const fs::path mods          = root / "mods";
  const fs::path instance_root = root / "instance";
  const fs::path external      = root / "external";
  fs::create_directories(instance_root);
  gmm_test::TrashRedirect trash(root / "fakehome");

  fs::create_directories(mods / "GmmGhost");
  write_file(mods / "GmmGhost" / "meta.ini",
             "[General]\nversion = 1.0\n\n[GameModManager]\nsteam_appid = 250900\n");
  fs::create_directories(mods / "SourceAlive");
  write_file(mods / "SourceAlive" / "meta.ini",
             "[General]\nversion = 1.0\n\n[GameModManager]\nsteam_appid = 250900\n");
  fs::create_directories(external / "SourceAlive");
  write_file(external / "SourceAlive" / "meta.ini", "[General]\nversion = 1.0\n");
  fs::create_directories(mods / "Mo2Shell");
  write_file(
      mods / "Mo2Shell" / "meta.ini",
      "[General]\nversion = 1.0\n\n[GameModManager]\nimported_from_mo2 = true\n");
  fs::create_directories(mods / "UserShell");
  write_file(mods / "UserShell" / "meta.ini", "[General]\nversion = 1.0\n");
  fs::create_directories(mods / "BareShell");

  engine::GameKnowledge knowledge;
  const auto scanned = engine::ModScanner::scan_dir(knowledge, "testgame", mods);
  require(by_folder(scanned, "GmmGhost")->is_empty, "GMM ghost is empty");
  require(by_folder(scanned, "UserShell")->is_empty, "user shell is empty");
  require(by_folder(scanned, "BareShell")->is_empty, "bare shell is empty");

  // No tracker entries at all - nothing was ever seeded or installed.
  // Without the external dir, even the GMM ghost survives (tracker-only).
  auto pruned =
      engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root);
  require(pruned.empty(), "no external dir prunes nothing untracked");
  require(fs::is_directory(mods / "GmmGhost"), "ghost kept without external dir");

  // With the external dir: only the source-gone GMM ghost is pruned.
  pruned = engine::ModScanner::prune_orphaned_empty_mods(scanned, mods, instance_root,
                                                         external);
  require(pruned.size() == 1, "exactly one folder pruned");
  require(pruned.front() == "GmmGhost", "only the source-gone GMM ghost is pruned");
  require(!fs::exists(mods / "GmmGhost"), "GMM ghost removed");
#ifndef _WIN32
  require(fs::exists(trash.files / "GmmGhost" / "meta.ini"),
          "pruned ghost is recoverable from trash");
#endif
  require(fs::is_directory(mods / "SourceAlive"), "source-alive ghost kept");
  require(fs::is_directory(external / "SourceAlive"), "external dir untouched");
  require(fs::is_directory(mods / "Mo2Shell"), "MO2-imported shell kept");
  require(fs::is_directory(mods / "UserShell"), "user shell kept");
  require(fs::is_directory(mods / "BareShell"), "bare shell kept");

  fs::remove_all(root);
}

TEST_CASE("scanner flags native-named folders unmanaged", "[engine]") {
  // A folder in the mods dir named exactly like a declared base-game plugin
  // (vanilla content copied into mods/, a botched install, an import quirk)
  // must never list as a managed mod - it is flagged unmanaged, the same
  // semantics as ModScanWorker's Data-backed synthesized rows.
  const fs::path root = "/tmp/gmm_scanner_native_test";
  fs::remove_all(root);
  const fs::path mods = root / "mods";
  fs::create_directories(mods);

  // Vanilla-named folder with real content inside.
  fs::create_directories(mods / "Skyrim.esm");
  write_file(mods / "Skyrim.esm" / "Skyrim.esm", "TES4");
  // Lowercase spelling - the match is case-insensitive (on-disk case varies).
  fs::create_directories(mods / "dawnguard.esm");
  write_file(mods / "dawnguard.esm" / "Dawnguard.esm", "TES4");
  // Regular mod and a folder merely sharing the stem (no extension).
  fs::create_directories(mods / "SomeMod");
  write_file(mods / "SomeMod" / "meta.ini", "[General]\nversion = 1.0\n");
  fs::create_directories(mods / "Skyrim");
  write_file(mods / "Skyrim" / "meta.ini", "[General]\nversion = 1.0\n");

  engine::GameKnowledge knowledge;
  knowledge.set("nativeguard", "game_native_plugins",
                "Skyrim.esm,Update.esm,Dawnguard.esm,HearthFires.esm,"
                "Dragonborn.esm,ccBGSSSE001-Fish.esm");

  const auto scanned = engine::ModScanner::scan_dir(knowledge, "nativeguard", mods);

  const auto *skyrim = by_folder(scanned, "Skyrim.esm");
  require(skyrim != nullptr, "vanilla-named folder still listed");
  require(skyrim->is_game_native, "Skyrim.esm folder flagged unmanaged");
  require(skyrim->display_name == "Skyrim.esm", "unmanaged row keeps file name");
  require(!skyrim->no_metadata, "unmanaged row carries no metadata warning");
  require(!skyrim->invalid_data, "unmanaged row carries no invalid-data flag");

  const auto *dawn = by_folder(scanned, "dawnguard.esm");
  require(dawn != nullptr && dawn->is_game_native,
          "lowercase vanilla name matches case-insensitively");

  const auto *regular = by_folder(scanned, "SomeMod");
  require(regular != nullptr && !regular->is_game_native,
          "regular mod unaffected by the guard");

  const auto *stem = by_folder(scanned, "Skyrim");
  require(stem != nullptr && !stem->is_game_native,
          "folder sharing only the stem stays a regular mod");

  // The single-folder install path goes through the same guard.
  const auto single =
      engine::ModScanner::scan_folder(knowledge, "nativeguard", mods, "Skyrim.esm");
  require(single.size() == 1 && single.front().is_game_native,
          "scan_folder flags the vanilla-named folder unmanaged");

  // A game that declares no native plugins is unaffected: the same folder
  // shape scans as a regular mod.
  engine::GameKnowledge bare;
  const auto bare_scanned = engine::ModScanner::scan_dir(bare, "nativeguard", mods);
  const auto *bare_row    = by_folder(bare_scanned, "Skyrim.esm");
  require(bare_row != nullptr && !bare_row->is_game_native,
          "guard inactive without declared native plugins");

  fs::remove_all(root);
}

TEST_CASE("scanner flags Creation Club content unmanaged", "[engine]") {
  // CC content (ccBGSSSE*.esm, ccQDRSSE*.esl, ...) ships in the game Data
  // dir but is never enumerated in a game's declared native list. A folder
  // in the mods dir carrying a CC plugin filename (a manual Data copy, a
  // botched install, an import quirk) must scan unmanaged - the same
  // semantics as declared natives - via the cc-prefix pattern the plugin
  // database already uses (Database::refresh).
  const fs::path root = "/tmp/gmm_scanner_cc_test";
  fs::remove_all(root);
  const fs::path mods = root / "mods";
  fs::create_directories(mods);

  fs::create_directories(mods / "ccBGSSSE001-Fish.esm");
  write_file(mods / "ccBGSSSE001-Fish.esm" / "ccBGSSSE001-Fish.esm", "TES4");
  fs::create_directories(mods / "ccQDRSSE001-SurvivalMode.esl");
  write_file(mods / "ccQDRSSE001-SurvivalMode.esl" / "ccQDRSSE001-SurvivalMode.esl",
             "TES4");
  // Case-insensitive prefix and extension (on-disk case varies).
  fs::create_directories(mods / "CCBGSSSE037-Curios.ESL");
  write_file(mods / "CCBGSSSE037-Curios.ESL" / "CCBGSSSE037-Curios.ESL", "TES4");
  // Decoys that must stay regular mods: a cc-prefixed folder without a
  // plugin extension, and cc appearing mid-name.
  fs::create_directories(mods / "ccCoolMod");
  write_file(mods / "ccCoolMod" / "meta.ini", "[General]\nversion = 1.0\n");
  fs::create_directories(mods / "myccMod.esp");
  write_file(mods / "myccMod.esp" / "myccMod.esp", "TES4");

  engine::GameKnowledge knowledge;
  knowledge.set("skyrimse", "game_native_plugins",
                "Skyrim.esm,Update.esm,Dawnguard.esm,HearthFires.esm,"
                "Dragonborn.esm,_ResourcePack.esl");

  const auto scanned = engine::ModScanner::scan_dir(knowledge, "skyrimse", mods);

  for (const char *cc : {"ccBGSSSE001-Fish.esm", "ccQDRSSE001-SurvivalMode.esl",
                         "CCBGSSSE037-Curios.ESL"}) {
    const auto *row = by_folder(scanned, cc);
    require(row != nullptr, std::string("CC folder still listed: ") + cc);
    require(row->is_game_native, std::string("CC folder flagged unmanaged: ") + cc);
    require(row->display_name == cc, "unmanaged CC row keeps file name");
    require(!row->no_metadata, "unmanaged CC row carries no metadata warning");
    require(!row->invalid_data, "unmanaged CC row carries no invalid-data flag");
  }

  const auto *noext = by_folder(scanned, "ccCoolMod");
  require(noext != nullptr && !noext->is_game_native,
          "cc-prefixed folder without plugin extension stays a regular mod");

  const auto *mid = by_folder(scanned, "myccMod.esp");
  require(mid != nullptr && !mid->is_game_native,
          "folder with cc mid-name stays a regular mod");

  // The single-folder install path goes through the same guard.
  const auto single = engine::ModScanner::scan_folder(knowledge, "skyrimse", mods,
                                                      "ccBGSSSE001-Fish.esm");
  require(single.size() == 1 && single.front().is_game_native,
          "scan_folder flags the CC-named folder unmanaged");

  // Games declaring no native plugins have no unmanaged concept: the CC
  // pattern stays inactive there, like the exact-name guard.
  engine::GameKnowledge bare;
  const auto bare_scanned = engine::ModScanner::scan_dir(bare, "skyrimse", mods);
  const auto *bare_row    = by_folder(bare_scanned, "ccBGSSSE001-Fish.esm");
  require(bare_row != nullptr && !bare_row->is_game_native,
          "CC pattern inactive without declared native plugins");

  fs::remove_all(root);
}

// Workspace-8tqw: set_priority is the ONLY writer of the game-native NNN
// <name> prefix (Isaac's metadata.xml, read by the game itself). It had zero
// coverage, which is how a call-site regression could ship silently. The
// hooks below mirror TheBindingOfIsaacRebirth.cpp:68-74 / :300-306 exactly.
TEST_CASE("set_priority writes the game-native name prefix", "[engine]") {
  const fs::path root = "/tmp/gmm_scanner_set_priority_test";
  fs::remove_all(root);
  const fs::path mods = root / "mods";
  fs::create_directories(mods);

  engine::GameKnowledge isaac;
  isaac.set("isaac", "metadata_file", "metadata.xml");
  isaac.set("isaac", "metadata_name_tag", "name");
  isaac.set("isaac", "priority_prefix_re", "^[^a-zA-Z]+");
  isaac.set("isaac", "priority_format", "%03d ");

  const auto name_of = [](const fs::path &mod_folder) {
    std::ifstream f(mod_folder / "metadata.xml");
    return std::string((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
  };

  // A plain mod: the number goes in front of the <name> tag's content and
  // everything else in the file survives untouched.
  fs::create_directories(mods / "Foo_mod");
  write_file(mods / "Foo_mod" / "metadata.xml",
             "<mod><name>Foo</name><version>1.0</version></mod>");
  require(engine::ModScanner::set_priority(isaac, "isaac", mods / "Foo_mod", 3),
          "set_priority reports success for a metadata.xml mod");
  const auto rewritten = name_of(mods / "Foo_mod");
  require(rewritten.find("<name>003 Foo</name>") != std::string::npos,
          "name tag carries the %03d prefix, got: " + rewritten);
  require(rewritten.find("<version>1.0</version>") != std::string::npos,
          "sibling tags are preserved, got: " + rewritten);

  // Idempotent: re-running with the same priority must not stack prefixes
  // ("^[^a-zA-Z]+" strips the existing one first).
  require(engine::ModScanner::set_priority(isaac, "isaac", mods / "Foo_mod", 3),
          "re-running set_priority on an already-prefixed name succeeds");
  const auto again = name_of(mods / "Foo_mod");
  require(again == rewritten, "set_priority is idempotent, got: " + again);

  // And a different priority renumbers cleanly rather than appending.
  require(engine::ModScanner::set_priority(isaac, "isaac", mods / "Foo_mod", 11),
          "renumbering succeeds");
  const auto renumbered = name_of(mods / "Foo_mod");
  require(renumbered.find("<name>011 Foo</name>") != std::string::npos,
          "renumber replaces the old prefix, got: " + renumbered);

  // A folder with no metadata.xml is a hard failure and must NOT be created
  // as a side effect - this is the silent no-op that swallowed the
  // regression (Workspace-8tqw): the caller used to discard the bool.
  fs::create_directories(mods / "Stub_mod");
  require(!engine::ModScanner::set_priority(isaac, "isaac", mods / "Stub_mod", 0),
          "no metadata.xml means failure, not a silent success");
  require(!fs::exists(mods / "Stub_mod" / "metadata.xml"),
          "set_priority never creates a metadata.xml it did not find");

  fs::remove_all(root);
}

TEST_CASE("mod state distinguishes empty state from failed loads", "[engine]") {
  const auto root = fs::temp_directory_path() /
                    ("gmm_mod_state_" + std::to_string(std::random_device{}()));
  REQUIRE(fs::create_directory(root));
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } cleanup{root};

  const auto path = root / "mod_state.json";
  engine::ModStateTracker tracker(root);
  tracker.set_hidden("Existing", true);

  bool expect_empty = false;
  std::string bad;
  SECTION("missing file starts empty and can be created") {
    expect_empty = true;
  }
  SECTION("legacy null entries represent an empty map") {
    write_file(path, R"({"entries":null})");
    expect_empty = true;
  }
  SECTION("wrong field type") {
    bad = R"({"entries":{"A":{},"B":{"hidden":"false"}}})";
  }
  SECTION("install order exceeds uint32") {
    bad = R"({"entries":{"B":{"install_order":4294967296}}})";
  }
  SECTION("unsupported version") {
    bad = R"({"version":2,"entries":{}})";
  }
  SECTION("state path is a directory") {
    REQUIRE(fs::create_directory(path));
  }

  if (expect_empty) {
    REQUIRE(tracker.load());
    REQUIRE(tracker.all_entries().empty());
    REQUIRE(tracker.save());
    REQUIRE(fs::is_regular_file(path));
    return;
  }
  if (!bad.empty())
    write_file(path, bad);
  REQUIRE_FALSE(tracker.load());
  REQUIRE_FALSE(tracker.save());
  REQUIRE(tracker.all_entries().size() == 1);
  REQUIRE(tracker.all_entries().at("Existing").hidden);
  if (bad.empty()) {
    REQUIRE(fs::is_directory(path));
    REQUIRE(fs::remove(path));
  } else {
    REQUIRE_FALSE(engine::ModStateTracker(root).save());
    std::ifstream in(path, std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>{in}, {});
    REQUIRE(bytes == bad);
  }

  write_file(path, R"({"version":1,"entries":{"Restored":{"depth":2}}})");
  REQUIRE(tracker.load());
  REQUIRE(tracker.all_entries().size() == 1);
  REQUIRE(tracker.all_entries().at("Restored").depth == 2);
  tracker.set_disabled("Restored", true);
  REQUIRE(tracker.save());
  engine::ModStateTracker back(root);
  REQUIRE(back.load());
  REQUIRE(back.all_entries().at("Restored").disabled);
}
