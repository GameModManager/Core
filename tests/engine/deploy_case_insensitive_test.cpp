// Engine regression test for case-insensitive deploy (Windows games).
//
// XP32's FOMOD ships a `Meshes/` dir AND a `meshes/` dir (different files
// split between them). The deploy walk preserves each mod's on-disk casing, so
// the case-sensitive overlay staging tree would expose both dirs and the game
// (case-insensitive by nature) reads a half-populated mod. When the per-game
// `case_sensitive` knowledge flag is false, every deploy target is routed
// through resolve_deploy_target_ci and CI-equal directory paths collapse into
// one canonical casing, AND the staged tree is made reachable under the
// lowercase spellings the game actually queries (add_case_insensitive_aliases
// creates `meshes` -> `Meshes` style symlinks plus the root `data` -> `Data`
// alias). Pinned here:
//
//   1. same-mod merge: `Meshes/a.nif` + `meshes/b.nif` land in ONE real dir.
//   2. cross-mod merge: mod A `Meshes/x`, mod B `meshes/y` share one dir.
//   3. lowercase alias: the non-canonical spelling resolves to the same files
//      (`data/meshes/...` and `data` root alias both work).
//   4. recursion: a deep uppercase dir (Meshes/UppercaseSub) gets its own
//      lowercase alias at every level.
//   5. control: case_sensitive=true keeps both casings and creates no aliases.
//   6. hidden files are still skipped under the merge.
#include "engine/deploy/deploy_utils.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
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

// True only for a REAL directory - symlinks (aliases, staged file links) do
// not count.
static bool is_real_dir(const fs::path &p) {
  std::error_code ec;
  return fs::is_directory(fs::symlink_status(p, ec));
}

static void deploy_and_merge(const fs::path &base, bool case_sensitive,
                             const char *label) {
  const fs::path root = base / "instance";
  const fs::path mods = root / "mods";

  // Same-mod split: one file under `Meshes`, one under `meshes`.
  write_file(mods / "ModA" / "Meshes" / "a.nif", "x");
  write_file(mods / "ModA" / "meshes" / "b.nif", "x");

  // Deep uppercase dir to exercise recursive aliasing.
  write_file(mods / "ModA" / "Meshes" / "UppercaseSub" / "deep.nif", "x");
  // Already-lowercase dir: no alias may be created for it.
  write_file(mods / "ModA" / "Meshes" / "lowercase" / "plain.nif", "x");

  // Cross-mod split: a second mod that only carries the lowercase spelling.
  write_file(mods / "ModB" / "meshes" / "c.nif", "x");

  // Hidden file must stay skipped even under the merge.
  write_file(mods / "ModA" / "Meshes" / "Hidden.nif.gmmhidden", "x");

  // CI-equal FILENAME collision across two mods: one ships 0_Master.hxk,
  // the other ships 0_master.hxk. Under case-insensitive deploy exactly ONE
  // staged file must survive (highest priority value wins) - never side-by-side.
  write_file(mods / "ModA" / "Actors" / "0_master.hxk", "A");
  write_file(mods / "ModB" / "Actors" / "0_Master.hxk", "B");
  write_file(mods / "ModA" / "meta.ini", "[GameModManager]\npriority=20\n");
  write_file(mods / "ModB" / "meta.ini", "[GameModManager]\npriority=10\n");

  const fs::path staging = root / ".gmm_staging";
  const bool ok          = engine::deploy_all_enabled_mods(
      mods, staging, "Data", /*deploy_include_mod_id=*/false, "", case_sensitive);
  check(ok, std::string(label).append(": deploy succeeds").c_str());

  const std::string l = label;
  if (case_sensitive) {
    check(is_real_dir(staging / "Data" / "Meshes") &&
              is_real_dir(staging / "Data" / "meshes"),
          (l + ": control keeps both casings (Meshes + meshes)").c_str());
    check(fs::exists(staging / "Data" / "Meshes" / "a.nif") &&
              fs::exists(staging / "Data" / "meshes" / "b.nif"),
          (l + ": control keeps each file under its own casing").c_str());
    check(!fs::is_symlink(staging / "data") && !fs::exists(staging / "data"),
          (l + ": control creates no root data alias").c_str());
    check(!fs::is_symlink(staging / "DATA") && !fs::exists(staging / "DATA"),
          (l + ": control creates no root DATA alias").c_str());
    check(!fs::is_symlink(staging / "Data" / "Data"),
          (l + ": control creates no self-referential alias").c_str());
  } else {
    // Exactly ONE real directory among the CI-equal spellings; the other
    // may only exist as a lowercase symlink alias.
    const bool real_upper = is_real_dir(staging / "Data" / "Meshes");
    const bool real_lower = is_real_dir(staging / "Data" / "meshes");
    check(real_upper != real_lower,
          (l + ": CI-equal dirs merge into exactly one real casing").c_str());
    const fs::path dir =
        real_upper ? staging / "Data" / "Meshes" : staging / "Data" / "meshes";

    check(fs::exists(dir / "a.nif") && fs::exists(dir / "b.nif") &&
              fs::exists(dir / "c.nif"),
          (l + ": merged dir carries every file (same-mod + cross-mod)").c_str());
    check(fs::exists(dir / "UppercaseSub" / "deep.nif"),
          (l + ": deep subdir survives the merge").c_str());

    // A lowercase canonical directory needs no alternate spelling.
    const fs::path alias = staging / "Data" / "meshes";
    if (real_upper)
      check(fs::is_symlink(alias) && fs::equivalent(alias, dir),
            (l + ": lowercase alias points to Meshes").c_str());
    else
      check(fs::symlink_status(staging / "Data" / "Meshes").type() == fs::file_type::not_found,
            (l + ": no mixed-case alias for canonical meshes").c_str());
    check(fs::exists(alias / "a.nif") && fs::exists(alias / "b.nif") &&
              fs::exists(alias / "c.nif"),
          (l + ": files are reachable through the lowercase alias").c_str());
    check(fs::exists(alias / "UppercaseSub" / "deep.nif") &&
              fs::is_symlink(alias / "uppercasesub") &&
              fs::exists(alias / "uppercasesub" / "deep.nif"),
          (l + ": deep dir has its own lowercase alias at every level").c_str());

    check(fs::is_symlink(staging / "data") &&
              fs::equivalent(staging / "data", staging / "Data"),
          (l + ": root data -> Data alias exists").c_str());
    check(fs::exists(staging / "data" / "meshes" / "a.nif") &&
              fs::exists(staging / "data" / dir.filename() / "b.nif"),
          (l + ": files resolve through the root data alias").c_str());

    // symlink_status also catches dangling aliases.
    for (const auto &path : {staging / "DATA", staging / "Data" / "Data",
                             staging / "Data" / "MESHES", dir / "UPPERCASESUB",
                             dir / "LOWERCASE"}) {
      check(fs::symlink_status(path).type() == fs::file_type::not_found,
            (l + ": unexpected uppercase or self alias " + path.string()).c_str());
    }
    check(is_real_dir(dir / "lowercase"),
          (l + ": already-lowercase directory stays real").c_str());
    check(fs::exists(dir / "lowercase" / "plain.nif"),
          (l + ": lowercase dir content survives").c_str());

    check(!fs::exists(dir / "Hidden.nif.gmmhidden"),
          (l + ": hidden file still skipped under the merge").c_str());
    check(!fs::exists(staging / "Data" / "Meshes" / "Hidden.nif.gmmhidden") &&
              !fs::exists(staging / "Data" / "meshes" / "Hidden.nif.gmmhidden"),
          (l + ": no hidden file anywhere in the staging tree").c_str());

    // CI-equal FILENAMES collapse to exactly one staged file, won by the
    // mod with the highest priority value (ModA), at its casing, with its content.
    // Never side-by-side.
    check(fs::exists(staging / "Data" / "Actors" / "0_master.hxk"),
          (l + ": CI filename collision resolves to one survivor").c_str());
    check(!fs::exists(staging / "Data" / "Actors" / "0_Master.hxk"),
          (l + ": losing CI-equal filename does not land side-by-side").c_str());
    {
      std::ifstream in(staging / "Data" / "Actors" / "0_master.hxk");
      std::string contents((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
      check(contents == "A",
            (l + ": surviving file carries the winning mod's content").c_str());
    }
  }
}

// Probe for a case-sensitive filesystem. macOS APFS is case-insensitive by
// default, so tests that assert case-variant dirs/files coexist cannot pass.
static bool is_case_sensitive_fs() {
  const fs::path base = fs::temp_directory_path() / "gmm_case_probe";
  std::error_code ec;
  fs::create_directories(base / "A", ec);
  const bool result = !fs::exists(base / "a", ec);  // CI fs -> "a" exists
  fs::remove_all(base, ec);
  return result;
}

TEST_CASE("deploy case insensitive", "[engine]") {
  if (!is_case_sensitive_fs()) {
    WARN("Skipping: filesystem is case-insensitive (macOS APFS default)");
    return;
  }

  const fs::path base =
      fs::current_path() / ("gmm_deploy_ci_" + std::to_string(getpid()));
  fs::remove_all(base);
  fs::create_directories(base);

  deploy_and_merge(base / "Merge", /*case_sensitive=*/false, "merge");
  deploy_and_merge(base / "Control", /*case_sensitive=*/true, "control");

  fs::remove_all(base);
}

// Distinct case spellings of the SAME directory across mods (e.g. ToolBox,
// toolbox, TOOLBOX) must all resolve to the single merged directory, so a
// configured shortcut using any of those spellings reaches the deployed files.
TEST_CASE("deploy case insensitive aliases every mod spelling", "[engine]") {
  if (!is_case_sensitive_fs()) {
    WARN("Skipping: filesystem is case-insensitive (macOS APFS default)");
    return;
  }
  const fs::path base =
      fs::current_path() / ("gmm_deploy_spell_" + std::to_string(getpid()));
  fs::remove_all(base);
  const fs::path root  = base / "instance";
  const fs::path mods  = root / "mods";
  const fs::path staging = root / ".gmm_staging";

  write_file(mods / "ModA" / "Data" / "Tools" / "ToolBox" / "a.txt", "A");
  write_file(mods / "ModB" / "Data" / "tools" / "toolbox" / "b.txt", "B");
  write_file(mods / "ModC" / "Data" / "Tools" / "TOOLBOX" / "c.txt", "C");

  REQUIRE(engine::deploy_all_enabled_mods(
      mods, staging, "", /*deploy_include_mod_id=*/false, "",
      /*case_sensitive=*/false));

  // One canonical real directory, with aliases for every distinct spelling.
  const fs::path tools = staging / "Data" / "Tools";
  REQUIRE(fs::is_directory(fs::symlink_status(tools)));
  for (const char *spelling : {"ToolBox", "toolbox", "TOOLBOX"}) {
    const fs::path variant = tools / spelling;
    INFO(spelling);
    CHECK(fs::exists(variant));
    CHECK(fs::exists(variant / "a.txt"));
    CHECK(fs::exists(variant / "b.txt"));
    CHECK(fs::exists(variant / "c.txt"));
  }
  int real_dirs = 0;
  for (fs::directory_iterator it(fs::canonical(tools)), end; it != end; ++it)
    if (is_real_dir(it->path()))
      ++real_dirs;
  CHECK(real_dirs == 1);

  fs::remove_all(base);
}
