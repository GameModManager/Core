// Regression test for Workspace-2sy4: resolve_proton_prefix must find a
// compatdata prefix on a secondary Steam library, not just the default root.

#include "platform/linux/linux_platform.h"
#include "runtime/runtime.h"

#include <cstdlib>
#include <filesystem>
#include <unistd.h>
#include <fstream>
#include <string>
#include <catch2/catch_test_macros.hpp>

namespace fs = std::filesystem;

namespace {
fs::path make_layout(bool secondary_has_compat, bool default_has_compat) {
  const fs::path root =
      fs::temp_directory_path() / ("gmm_proton_prefix_" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root);

  const fs::path default_root = root / "home" / ".local" / "share" / "Steam";
  const fs::path secondary    = root / "secondary";
  fs::create_directories(default_root / "steamapps");
  fs::create_directories(secondary / "steamapps");

  // libraryfolders.vdf under the default root lists both libraries.
  {
    std::ofstream f(default_root / "steamapps" / "libraryfolders.vdf");
    f << "\"libraryfolders\"\n{\n";
    f << "  \"0\"\n  {\n    \"path\"    \"" << default_root.string() << "\"\n  }\n";
    f << "  \"1\"\n  {\n    \"path\"    \"" << secondary.string() << "\"\n  }\n";
    f << "}\n";
  }

  if (default_has_compat) {
    fs::create_directories(default_root / "steamapps" / "compatdata" / "489830");
  }
  if (secondary_has_compat) {
    fs::create_directories(secondary / "steamapps" / "compatdata" / "377160");
  }
  // appmanifest for FO4 on secondary
  {
    std::ofstream f(secondary / "steamapps" / "appmanifest_377160.acf");
    f << "\"AppState\" { \"appid\" \"377160\" }\n";
  }
  // appmanifest for SkyrimSE on default
  {
    std::ofstream f(default_root / "steamapps" / "appmanifest_489830.acf");
    f << "\"AppState\" { \"appid\" \"489830\" }\n";
  }

  ::setenv("HOME", (root / "home").c_str(), 1);
  return root;
}
}  // namespace

TEST_CASE("proton prefix resolves on secondary library", "[engine]") {
  make_layout(true, true);
  auto p = engine::LinuxPlatform().resolve_proton_prefix(377160);
  REQUIRE(p == (fs::temp_directory_path() /
                ("gmm_proton_prefix_" + std::to_string(::getpid()))) /
                   "secondary" / "steamapps" / "compatdata" / "377160");
  // default-only game still resolves to default root
  auto p2 = engine::LinuxPlatform().resolve_proton_prefix(489830);
  REQUIRE(p2 == (fs::temp_directory_path() /
                 ("gmm_proton_prefix_" + std::to_string(::getpid()))) /
                    "home" / ".local" / "share" / "Steam" / "steamapps" / "compatdata" /
                    "489830");
}

TEST_CASE("proton prefix falls back to appmanifest owner", "[engine]") {
  // compatdata not yet created on secondary, but appmanifest is there
  const fs::path root =
      fs::temp_directory_path() / ("gmm_proton_prefix2_" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root);
  const fs::path default_root = root / "home" / ".local" / "share" / "Steam";
  const fs::path secondary    = root / "secondary";
  fs::create_directories(default_root / "steamapps");
  fs::create_directories(secondary / "steamapps");
  {
    std::ofstream f(default_root / "steamapps" / "libraryfolders.vdf");
    f << "\"libraryfolders\"\n{\n";
    f << "  \"0\"\n  {\n    \"path\"    \"" << default_root.string() << "\"\n  }\n";
    f << "  \"1\"\n  {\n    \"path\"    \"" << secondary.string() << "\"\n  }\n";
    f << "}\n";
  }
  {
    std::ofstream f(secondary / "steamapps" / "appmanifest_377160.acf");
    f << "\"AppState\" { \"appid\" \"377160\" }\n";
  }
  ::setenv("HOME", (root / "home").c_str(), 1);
  auto p = engine::LinuxPlatform().resolve_proton_prefix(377160);
  REQUIRE(p == secondary / "steamapps" / "compatdata" / "377160");
}

TEST_CASE("proton prefix default-only root works", "[engine]") {
  const fs::path root =
      fs::temp_directory_path() / ("gmm_proton_prefix3_" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root);
  const fs::path default_root = root / "home" / ".local" / "share" / "Steam";
  fs::create_directories(default_root / "steamapps" / "compatdata" / "489830");
  {
    std::ofstream f(default_root / "steamapps" / "libraryfolders.vdf");
    f << "\"libraryfolders\"\n{\n";
    f << "  \"0\"\n  {\n    \"path\"    \"" << default_root.string() << "\"\n  }\n";
    f << "}\n";
  }
  ::setenv("HOME", (root / "home").c_str(), 1);
  auto p = engine::LinuxPlatform().resolve_proton_prefix(489830);
  REQUIRE(p == default_root / "steamapps" / "compatdata" / "489830");
  // non-existent appid falls back to default root path
  auto p2 = engine::LinuxPlatform().resolve_proton_prefix(999999);
  REQUIRE(p2 == default_root / "steamapps" / "compatdata" / "999999");
}

TEST_CASE("launch env points STEAM_COMPAT_DATA_PATH at secondary compatdata",
          "[engine]") {
  make_layout(true, true);
  engine::LinuxPlatform platform;
  auto defaults = engine::ProtonRuntime::proton_environment_defaults(
      &platform, fs::path("/mnt/HDD/SteamLibrary/steamapps/common/Fallout 4"), 377160);
  std::string data_path, xalia, libraries;
  for (const auto &kv : defaults) {
    if (kv.first == "STEAM_COMPAT_DATA_PATH")
      data_path = kv.second;
    if (kv.first == "STEAM_COMPAT_LIBRARY_PATHS")
      libraries = kv.second;
    if (kv.first == "PROTON_USE_XALIA")
      xalia = kv.second;
  }
  if (!std::getenv("PROTON_USE_XALIA"))
    CHECK(xalia == "0");
  CHECK(libraries.find("secondary/steamapps") != std::string::npos);
  REQUIRE(data_path == (fs::temp_directory_path() /
                        ("gmm_proton_prefix_" + std::to_string(::getpid()))) /
                           "secondary" / "steamapps" / "compatdata" / "377160");
}

TEST_CASE("compatibilitytools.d resolves a per-game Steam runner", "[engine]") {
  const fs::path root =
      fs::temp_directory_path() / ("gmm_compat_tools_" + std::to_string(::getpid()));
  fs::remove_all(root);
  const fs::path steam_root = root / ".local" / "share" / "Steam";
  fs::create_directories(steam_root / "steamapps");
  {
    std::ofstream f(steam_root / "steamapps" / "libraryfolders.vdf");
    f << "\"libraryfolders\"\n{\n";
    f << "  \"0\"\n  {\n    \"path\"    \"" << steam_root.string() << "\"\n  }\n";
    f << "}\n";
  }
  fs::create_directories(steam_root / "compatibilitytools.d" / "Proton-CachyOS Latest");
  {
    std::ofstream f(steam_root / "compatibilitytools.d" / "Proton-CachyOS Latest" /
                    "compatibilitytool.vdf");
    f << "\"compatibilitytools\"\n{\n"
         "\"compat_tools\"\n{\n"
         "\"Proton-CachyOS Latest\"\n{\n"
         "\"display_name\" \"Proton-CachyOS Latest\"\n"
         "\"install_path\" \".\"\n"
         "}\n}\n}\n";
  }
  std::ofstream(steam_root / "compatibilitytools.d" / "Proton-CachyOS Latest" /
                "proton");
  {
    fs::create_directories(steam_root / "config");
    std::ofstream f(steam_root / "config" / "config.vdf");
    f << "\"InstallConfigStore\"\n{\n"
         "\"Software\"\n{\n"
         "\"Valve\"\n{\n"
         "\"Steam\"\n{\n"
         "\"CompatToolMapping\"\n{\n"
         "\"489830\"\n{\n"
         "\"name\" \"proton-cachyos-slr\"\n"
         "\"config\" \"\"\n"
         "\"priority\" \"250\"\n"
         "}\n}\n}\n}\n}\n}\n";
  }
  ::setenv("HOME", (root).c_str(), 1);
  ::setenv("XDG_DATA_HOME", (root / ".local" / "share").c_str(), 1);

  engine::LinuxPlatform platform;
  REQUIRE(platform.find_steam_root() == steam_root);
  REQUIRE(fs::is_directory(steam_root / "compatibilitytools.d"));
  REQUIRE(fs::exists(steam_root / "compatibilitytools.d" / "Proton-CachyOS Latest" /
                     "proton"));
  const auto runners = platform.enumerate_proton_versions();
  REQUIRE(!runners.empty());
  REQUIRE(platform.find_proton_named("Proton-CachyOS Latest").filename() == "proton");
  REQUIRE(platform.find_proton_for_game(489830) ==
          steam_root / "compatibilitytools.d" / "Proton-CachyOS Latest" / "proton");
  fs::remove_all(root);
}

TEST_CASE("a runner that needs the Steam runtime gets its entry point",
          "[engine]") {
  make_layout(true, true);
  const fs::path root =
      fs::temp_directory_path() / ("gmm_proton_prefix_" + std::to_string(::getpid()));
  const fs::path apps = root / "secondary" / "steamapps";
  fs::create_directories(apps / "common" / "Runtime");
  fs::create_directories(root / "slr");
  fs::create_directories(root / "native");
  std::ofstream(apps / "appmanifest_42.acf") << "\t\"installdir\"\t\t\"Runtime\"\n";
  std::ofstream(apps / "common" / "Runtime" / "_v2-entry-point");
  std::ofstream(root / "slr" / "toolmanifest.vdf")
      << "  \"require_tool_appid\" \"42\"\n";
  engine::LinuxPlatform platform;
  CHECK(engine::ProtonRuntime::steam_runtime_entry(&platform, root / "slr" / "proton") ==
        apps / "common" / "Runtime" / "_v2-entry-point");
  CHECK(engine::ProtonRuntime::steam_runtime_entry(&platform,
                                                   root / "native" / "proton")
            .empty());
}
