#include "runtime/wine_runtime.h"

#include "platform/platform.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace engine {

std::filesystem::path WineRuntime::find_wine_binary() const {
  // $WINE is a Wine convention rather than an OS path, so the override stays
  // here. Discovery below it - the PATH scan and the per-OS candidate
  // locations - belongs to the platform layer.
  if (const auto *wine_env = std::getenv("WINE"); wine_env && wine_env[0] != '\0') {
    const auto override_path = std::filesystem::path(wine_env);
    std::error_code ec;
    if (std::filesystem::exists(override_path, ec))
      return override_path;
  }
  return engine::find_wine();
}

bool WineRuntime::launch(const std::filesystem::path &executable,
                         const std::filesystem::path &game_dir,
                         uint32_t /*steam_appid*/, const std::vector<std::string> &args,
                         const std::filesystem::path &cwd) {
  error_.clear();
  auto wine = find_wine_binary();
  if (wine.empty())
    return fail("Wine was not found. Install Wine or choose a Wine binary in the "
                "settings.");
  std::error_code ec;
  if (!std::filesystem::exists(executable, ec))
    return fail("The executable does not exist: " + executable.string());

  std::vector<std::string> argv;
  argv.reserve(args.size() + 2);
  argv.push_back(wine.filename().string());
  argv.push_back(executable.string());
  for (const auto &a : args)
    argv.push_back(a);

  const auto work_dir = cwd.empty() ? game_dir : cwd;
  last_pid_ = spawn_detached_process(wine, argv, work_dir, /*shell_fallback=*/false);
  if (last_pid_ <= 0)
    return fail("Wine could not be started: " + wine.string());
  return true;
}

bool WineRuntime::is_available() const {
  return !find_wine_binary().empty();
}

}  // namespace engine
