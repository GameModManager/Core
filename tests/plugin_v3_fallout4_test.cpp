// The Fallout 4 v3 plugin, loaded by the real loader, must register what the
// v2 plugin did, and follow MO2's plugin on the edge cases.
#include <catch2/catch_test_macros.hpp>

#include <uibase/game_features/igamefeatures.h>
#include <uibase/game_features/localsavegames.h>
#include <uibase/game_features/unmanagedmods.h>

#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/saves/save_game.h"
#include "engine/plugin_host/diagnose_registry.h"
#include "engine/plugin_host/order_encoding_registry.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/save_parser_registry.h"
#include "plugin_v3/host.h"
#include "plugin_v3_fake_backend.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

void put_u16(std::string &s, std::uint16_t v) {
  s.append(reinterpret_cast<const char *>(&v), 2);
}
void put_u32(std::string &s, std::uint32_t v) {
  s.append(reinterpret_cast<const char *>(&v), 4);
}
void put_str(std::string &s, const std::string &v) {
  put_u16(s, static_cast<std::uint16_t>(v.size()));
  s += v;
}

std::string fo4_save() {
  std::string s = "FO4_SAVEGAME";
  put_u32(s, 0);  // header size
  put_u32(s, 1);  // header version
  put_u32(s, 42);
  put_str(s, "Sole Survivor");
  put_u32(s, 27);
  put_str(s, "Sanctuary");
  put_str(s, "01.02.03");
  put_str(s, "HumanRace");
  put_u16(s, 0);
  for (int i = 0; i < 4; ++i)
    put_u32(s, 0);  // exp, required, FILETIME
  put_u32(s, 2);
  put_u32(s, 2);  // RGBA 2x2
  for (int i = 0; i < 4; ++i)
    s.append("\x10\x20\x30\xFF", 4);
  s.push_back(68);
  put_str(s, "1.10.163");
  put_u32(s, 0);
  s.push_back(2);
  put_str(s, "Fallout4.esm");
  put_str(s, "MyMod.esp");
  put_u16(s, 1);
  put_str(s, "ccTest.esl");
  return s;
}

void write(const fs::path &path, const std::string &data) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << data;
}

std::string read(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string fake_pe_x64() {
  std::string pe(0x60, '\0');
  pe[0]    = 'M';
  pe[1]    = 'Z';
  pe[0x3C] = 0x40;  // e_lfanew
  pe[0x40] = 'P';
  pe[0x41] = 'E';
  pe[0x44] = 0x64;  // IMAGE_FILE_MACHINE_AMD64 (0x8664)
  pe[0x45] = static_cast<char>(0x86);
  return pe;
}

}  // namespace

TEST_CASE("Fallout 4 v3 plugin matches v2 and MO2", "[plugin_v3]") {
  engine::PluginLoader loader;
  FakeBackend backend;
  plugin_v3::Host host(backend);
  loader.set_foreign_loader(
      [&](engine::PluginLoader &l, const std::string &p) { return host.load(l, p); });
  REQUIRE(loader.load_plugin(GMM_FALLOUT4_V3));

  const auto games = loader.game_plugins();
  REQUIRE(games.size() == 1);
  CHECK(games[0].game_id == "Fallout4");
  CHECK(games[0].game_display_name == "Fallout 4");
  CHECK(games[0].steam_appid == 377160);
  CHECK(games[0].nexus_domain == "fallout4");
  REQUIRE(games[0].builds.size() == 1);
  CHECK(games[0].builds[0].platform == "windows");

  const auto know = [&](const char *key) {
    return loader.knowledge().get("Fallout4", key, "<unset>");
  };
  CHECK(know("game_native_plugins") ==
        "Fallout4.esm,DLCRobot.esm,DLCworkshop01.esm,DLCCoast.esm,"
        "DLCworkshop02.esm,DLCworkshop03.esm,DLCNukaWorld.esm,"
        "DLCUltraHighResolution.esm");
  CHECK(know("mods_subpath") == "Data");
  CHECK(know("mygames_folder") == "Fallout4");
  CHECK(know("localappdata_folder") == "Fallout4");
  CHECK(know("steam_appid") == "377160");
  CHECK(know("save_extensions") == "fos");
  CHECK(know("creation_club_file") == "Fallout4.ccc");
  CHECK(know("case_sensitive") == "false");
  CHECK(know("download_sources") == "Nexus Mods");
  CHECK(know("loot_game_id") == "fallout4");
  CHECK(know("loot_masterlist_repo") == "fallout4");
  CHECK(know("executables").find("f4se_loader.exe") != std::string::npos);
  CHECK(know("executables").find("Fallout4Launcher.exe") != std::string::npos);
  // one MO2 variant ("Regular") is not a choice to offer
  CHECK(loader.game_variants("Fallout4").empty());

  CHECK(loader.capabilities().capabilities_for("Fallout4").size() == 5);

  const fs::path dir = fs::temp_directory_path() / "gmm_v3_fo4";
  fs::remove_all(dir);
  fs::create_directories(dir);

  REQUIRE(engine::OrderEncodingRegistry::instance().encode(
      "Fallout4", {"a.esp", "b.esl"}, dir / "plugins.txt"));
  CHECK(read(dir / "plugins.txt") == "a.esp\nb.esl\n");

  write(dir / "Save42.fos", fo4_save());
  write(dir / "Save42.f4se", "x");
  auto &saves = engine::SaveParserRegistry::instance();
  const auto save = saves.parse_save(dir / "Save42.fos", "Fallout4");
  REQUIRE(save);
  CHECK(save->pc_name == "Sole Survivor");
  CHECK(save->pc_level == 27);
  CHECK(save->pc_location == "Sanctuary");
  CHECK(save->save_number == 42);
  CHECK(save->plugins == std::vector<std::string>{"Fallout4.esm", "MyMod.esp"});
  CHECK(save->light_plugins == std::vector<std::string>{"ccTest.esl"});
  CHECK(save->screenshot_width == 2);
  REQUIRE(save->screenshot.size() == 16);
  CHECK(save->screenshot[0] == 0x10);
  CHECK(save->all_files.size() == 2);
  write(dir / "bad.fos", "not a save");
  const auto bad = saves.parse_save(dir / "bad.fos", "Fallout4");
  CHECK((!bad || bad->pc_name.empty()));

  // Under Proton the plugin must look for My Games inside the prefix.
  const fs::path prefix = dir / "compatdata";
  const fs::path my_games =
      prefix / "pfx/drive_c/users/steamuser/Documents/My Games/Fallout4";
  write(my_games / "Fallout4Custom.ini",
        "[General]\nsTestFile1=Debug.esp\n[Archive]\nsTestFile2=no.esp\n");
  write(dir / "game/f4se_loader.exe", fake_pe_x64());
  loader.activate_game("Fallout4", dir / "game", prefix);

  auto &features = engine::Game::Features::Registry::instance();
  const auto local =
      features.resolve_feature<engine::LocalSavegamesFeature>("Fallout4");
  REQUIRE(local);
  CHECK(local->ini_file() == "fallout4custom.ini");
  const auto archives =
      features.resolve_feature<engine::DataArchivesFeature>("Fallout4");
  REQUIRE(archives);
  CHECK(archives->list_key() == "sResourceArchiveList2");
  CHECK(archives->ini_file() == "Fallout4.ini");
  const auto extender =
      features.resolve_feature<engine::ScriptExtenderFeature>("Fallout4");
  REQUIRE(extender);
  CHECK(extender->binary_name() == "f4se_loader.exe");
  CHECK(extender->loader_name() == "f4se_loader.exe");
  CHECK(extender->plugin_path() == "f4se/plugins");
  CHECK(extender->savegame_extension() == "f4se");
  const auto se_status = extender->status();
  CHECK(se_status.installed);
  CHECK(se_status.loader_path == (dir / "game/f4se_loader.exe").string());
  CHECK(se_status.arch == 0x8664);
  CHECK(engine::script_extender_launch_log(*extender) ==
        "Launch: script extender f4se_loader.exe | version: unknown | arch: x64");
  const auto problems =
      engine::DiagnoseRegistry::instance().collect_diagnostics("Fallout4");
  REQUIRE(problems.size() == 1);
  CHECK(problems[0].short_description == "sTestFile entries are present");

  write(my_games / "Fallout4Custom.ini", "[General]\nsTestFile1=\n");
  CHECK(engine::DiagnoseRegistry::instance().collect_diagnostics("Fallout4").empty());
  fs::remove_all(dir);
}

TEST_CASE("Game features of a v3 game plugin reach the engine", "[plugin_v3]") {
  class Dlc : public MOBase::UnmanagedMods {
  public:
    QStringList mods(bool) const override { return {"DLCOne"}; }
    QString displayName(const QString &name) const override { return name; }
    QFileInfo referenceFile(const QString &) const override { return {}; }
    QStringList secondaryFiles(const QString &) const override { return {}; }
  };
  class Saves : public MOBase::LocalSavegames {
  public:
    MappingType mappings(const QDir &) const override { return {}; }
    bool prepareProfile(MOBase::IProfile *) override { return false; }
  };
  engine::PluginLoader loader;
  FakeBackend backend;
  plugin_v3::Host host(backend);
  loader.set_foreign_loader(
      [&](engine::PluginLoader &l, const std::string &p) { return host.load(l, p); });
  REQUIRE(loader.load_plugin(GMM_FALLOUT4_V3));
  auto *features = host.organizer.gameFeatures();
  REQUIRE(features->registerFeature(std::make_shared<Dlc>(), 0, false));
  REQUIRE(features->registerFeature(std::make_shared<Saves>(), 0, false));
  const auto games = host.games();
  REQUIRE(games.size() == 1);
  const std::string id = games[0].first;

  host.activateGame(id, "/tmp/fo4", "/tmp/fo4-prefix");

  auto &registry = engine::Game::Features::Registry::instance();
  const auto saves = registry.resolve_feature<engine::LocalSavegamesFeature>(id);
  REQUIRE(saves);
  CHECK(saves->ini_file() == "fallout4custom.ini");
  const auto unmanaged = registry.resolve_feature<engine::UnmanagedModsFeature>(id);
  REQUIRE(unmanaged);
  CHECK(unmanaged->mods() == std::vector<std::string>{"DLCOne"});
}
