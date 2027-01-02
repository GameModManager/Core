#include "engine/plugin_host/builtin_diagnostics.h"

#include <catch2/catch_test_macros.hpp>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

fs::path make_temp_dir(const std::string &tag) {
  const fs::path p =
      fs::temp_directory_path() /
      ("gmm_builtin_diag_" + tag + "_" + std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(p, ec);
  fs::create_directories(p);
  return p;
}

bool contains(const std::string &haystack, const std::string &needle) {
  return haystack.find(needle) != std::string::npos;
}

}  // namespace

TEST_CASE("builtin diagnostics: form version detection", "[engine][diagnostics]") {
  CHECK(engine::game_checks_form_43("SkyrimSpecialEdition"));
  CHECK(engine::game_checks_form_43("skyrimse"));
  CHECK(engine::game_checks_form_43("SkyrimVR"));
  CHECK_FALSE(engine::game_checks_form_43("Fallout4"));
  CHECK_FALSE(engine::game_checks_form_43("Skyrim"));

  engine::DiagnosticSnapshot snap;
  snap.game_id       = "skyrimse";
  snap.check_form_43 = true;
  snap.plugins       = {
      {"OldMod.esp", true, false, false, 43, {}},
      {"DisabledOld.esp", false, false, false, 40, {}},
      {"Modern.esp", true, false, false, 44, {}},
      {"NoHeader.esp", true, false, false, 0, {}},
  };

  auto problems = engine::collect_builtin_diagnostics(snap);
  REQUIRE(problems.size() == 1);
  REQUIRE(problems[0].short_description.has_value());
  CHECK(contains(*problems[0].short_description, "2"));
  REQUIRE(problems[0].full_description.has_value());
  CHECK(contains(*problems[0].full_description, "OldMod.esp"));
  CHECK(contains(*problems[0].full_description, "DisabledOld.esp"));
  CHECK_FALSE(contains(*problems[0].full_description, "Modern.esp"));
  CHECK_FALSE(contains(*problems[0].full_description, "NoHeader.esp"));

  snap.check_form_43 = false;
  CHECK(engine::collect_builtin_diagnostics(snap).empty());
}

TEST_CASE("builtin diagnostics: missing masters, dual flags, overwrite, failed plugins",
          "[engine][diagnostics]") {
  const fs::path root      = make_temp_dir("all");
  const fs::path overwrite = root / "overwrite";
  fs::create_directories(overwrite / "Data");
  {
    std::ofstream f(overwrite / "Data" / "generated.ini");
    f << "x=1\n";
  }

  bool fix_called = false;
  engine::DiagnosticActions actions;
  actions.open_overwrite = [&] { fix_called = true; };

  engine::DiagnosticSnapshot snap;
  snap.game_id        = "skyrimse";
  snap.check_form_43  = false;
  snap.overwrite_dir  = overwrite;
  snap.mods_subpath   = "Data";
  snap.plugins        = {
      {"Patch<1>.esp", true, false, false, 44, {"Missing&Master.esm"}},
      {"DisabledBroken.esp", false, false, false, 44, {"Ignored.esm"}},
      {"DualFlag.esp", true, true, true, 44, {}},
  };
  snap.failed_plugins = {
      {"/plugins/BadPlugin.so", "ABI <mismatch>"},
  };

  auto problems = engine::collect_builtin_diagnostics(snap, actions);
  REQUIRE(problems.size() == 4);

  // Missing masters (HTML-escaped, enabled only).
  REQUIRE(problems[0].full_description.has_value());
  CHECK(contains(*problems[0].full_description, "Patch&lt;1&gt;.esp"));
  CHECK(contains(*problems[0].full_description, "Missing&amp;Master.esm"));
  CHECK_FALSE(contains(*problems[0].full_description, "DisabledBroken.esp"));

  // Dual light + medium flags.
  REQUIRE(problems[1].full_description.has_value());
  CHECK(contains(*problems[1].full_description, "DualFlag.esp"));

  // Overwrite with guided fix callback.
  CHECK(problems[2].has_guided_fix == 1);
  REQUIRE(problems[2].start_guided_fix);
  problems[2].start_guided_fix();
  CHECK(fix_called);

  // Failed plugins (HTML-escaped).
  REQUIRE(problems[3].full_description.has_value());
  CHECK(contains(*problems[3].full_description, "BadPlugin.so"));
  CHECK(contains(*problems[3].full_description, "ABI &lt;mismatch&gt;"));

  // Empty overwrite removes the Overwrite notification.
  std::error_code ec;
  fs::remove_all(overwrite, ec);
  fs::create_directories(overwrite / "Data");
  snap.failed_plugins.clear();
  snap.plugins.clear();
  CHECK(engine::collect_builtin_diagnostics(snap, actions).empty());

  fs::remove_all(root, ec);
}
