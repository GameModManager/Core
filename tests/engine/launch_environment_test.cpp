// GMM changes a few variables for its own UI (see configure_chromium_flags).
// A launched program must get the user's values, not GMM's.
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "engine/deploy/launch/launcher.h"
#include "platform/platform.h"

namespace fs = std::filesystem;

TEST_CASE("a variable GMM set for itself does not reach the launched program",
          "[launch]") {
  const fs::path dir = fs::temp_directory_path() / "gmm_launch_environment_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path script = dir / "game.sh";
  const fs::path out    = dir / "out";
  std::ofstream(script) << "#!/bin/sh\n"
                           "echo \"${VK_DRIVER_FILES-unset}\" > out.tmp\n"
                           "mv out.tmp out\n";
  fs::permissions(script, fs::perms::owner_all);

  engine::LaunchParams params;
  params.executable    = script;
  params.game_dir      = dir;
  params.overwrite_dir = dir / "overwrite";
  params.use_overlay   = false;
  const auto result    = engine::launch_game(params);
  INFO(result.error);
  REQUIRE(result.pid > 0);

  for (int i = 0; i < 500 && !fs::exists(out); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  std::string value;
  std::getline(std::ifstream(out) >> std::ws, value);
  CHECK(value == "unset");
  fs::remove_all(dir);
}

int main(int argc, char *argv[]) {
  // The same order as the app: the override happens during start-up in every
  // process, the launch helper included, and only then is the helper dispatched.
  // The test run itself starts without the variable.
  if (std::string(argv[0]).find("launch_environment_test") != std::string::npos)
    ::unsetenv("VK_DRIVER_FILES");
  engine::remember_process_env_var("VK_DRIVER_FILES");
  ::setenv("VK_DRIVER_FILES", "/dev/null", 1);
  engine::dispatch_game_launch(argv[0]);
  return Catch::Session().run(argc, argv);
}
