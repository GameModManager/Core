// Profile-specific game INIs: seeded once from the real My Games files, bound
// over them at launch, and the real files are never touched.

#include "engine/profile/profile_ini_mounts.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using engine::profile::is_profile_game_ini;
using engine::profile::profile_ini_mounts;

namespace {
fs::path fresh(const char *name) {
  const auto d = fs::temp_directory_path() / (std::string("gmm_inimount_") + name);
  fs::remove_all(d);
  fs::create_directories(d / "profile");
  fs::create_directories(d / "mygames");
  return d;
}
void write(const fs::path &p, const std::string &text) { std::ofstream(p) << text; }
std::string read(const fs::path &p) {
  std::ifstream in(p);
  return {std::istreambuf_iterator<char>(in), {}};
}
}  // namespace

TEST_CASE("GMM's own profile files are not game INIs") {
  CHECK(is_profile_game_ini("Skyrim.ini"));
  CHECK(is_profile_game_ini("SkyrimPrefs.INI"));
  CHECK_FALSE(is_profile_game_ini("settings.ini"));
  CHECK_FALSE(is_profile_game_ini("initweaks.ini"));
  CHECK_FALSE(is_profile_game_ini("savepath.ini"));
  CHECK_FALSE(is_profile_game_ini("x.gmm-savepath.ini"));
  CHECK_FALSE(is_profile_game_ini("plugins.txt"));
}

TEST_CASE("missing profile INIs are seeded from the real ones and bound over them") {
  const auto d = fresh("seed");
  write(d / "mygames/Skyrim.ini", "real");
  write(d / "profile/settings.ini", "gmm");
  std::vector<engine::BindMount> mounts;
  std::string error;
  REQUIRE(profile_ini_mounts(d / "profile", d / "mygames", mounts, error));
  REQUIRE(mounts.size() == 1);
  CHECK(mounts[0].source == d / "profile/Skyrim.ini");
  CHECK(mounts[0].target == d / "mygames/Skyrim.ini");
  CHECK(read(d / "profile/Skyrim.ini") == "real");
  CHECK(read(d / "mygames/Skyrim.ini") == "real");
}

TEST_CASE("an existing profile INI is kept and matched case-insensitively") {
  const auto d = fresh("keep");
  write(d / "mygames/Skyrim.ini", "real");
  write(d / "profile/skyrim.ini", "mine");
  std::vector<engine::BindMount> mounts;
  std::string error;
  REQUIRE(profile_ini_mounts(d / "profile", d / "mygames", mounts, error));
  REQUIRE(mounts.size() == 1);
  CHECK(read(d / "profile/skyrim.ini") == "mine");
  CHECK(mounts[0].target == d / "mygames/Skyrim.ini");
}

TEST_CASE("a profile INI with no real counterpart still gets a target") {
  const auto d = fresh("new");
  write(d / "profile/SkyrimCustom.ini", "x");
  std::vector<engine::BindMount> mounts;
  std::string error;
  REQUIRE(profile_ini_mounts(d / "profile", d / "mygames", mounts, error));
  REQUIRE(mounts.size() == 1);
  CHECK(mounts[0].target == d / "mygames/SkyrimCustom.ini");
}
