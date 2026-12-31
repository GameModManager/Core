#include "runtime/runtime.h"

#include "platform/platform.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace engine {

// --- NativeRuntime ---

bool NativeRuntime::launch(const std::filesystem::path &executable,
                           const std::filesystem::path &game_dir,
                           uint32_t /*steam_appid*/,
                           const std::vector<std::string> &args,
                           const std::filesystem::path &cwd) {
  error_.clear();
  if (!std::filesystem::exists(executable))
    return fail("The executable does not exist: " + executable.string());

  // Ensure the file is executable.
  auto st    = std::filesystem::status(executable);
  auto perms = st.permissions();
  if ((perms & std::filesystem::perms::owner_exec) == std::filesystem::perms::none) {
    std::error_code ec;
    std::filesystem::permissions(executable,
                                 perms | std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_exec,
                                 ec);
  }

  // argv[0] is the executable, then the configured args.
  std::vector<std::string> argv;
  argv.reserve(args.size() + 1);
  argv.push_back(executable.string());
  for (const auto &a : args)
    argv.push_back(a);

  // The working directory is cwd when set, else the game dir, so relative
  // paths inside the executable resolve the way the instance expects.
  const auto work_dir = cwd.empty() ? game_dir : cwd;

  // shell_fallback: a game installed as a script with no shebang still starts,
  // which is what the old execvp-then-/bin/sh fallback bought.
  last_pid_ =
      spawn_detached_process(executable, argv, work_dir, /*shell_fallback=*/true);
  if (last_pid_ <= 0)
    return fail("The program could not be started (is it executable?): " +
                executable.string());
  return true;
}

bool NativeRuntime::is_available() const {
  return true;
}

// --- ProtonRuntime ---

ProtonRuntime::ProtonRuntime(const Platform *platform) : platform_(platform) {}

bool ProtonRuntime::launch(const std::filesystem::path &executable,
                           const std::filesystem::path &game_dir, uint32_t steam_appid,
                           const std::vector<std::string> &args,
                           const std::filesystem::path &cwd) {
  error_.clear();
  if (!std::filesystem::exists(executable))
    return fail("The executable does not exist: " + executable.string());
  if (!platform_)
    return fail("No platform adaptor is available to locate Proton.");

  if (steam_appid == 0)
    return fail("Proton requires a valid, nonzero Steam App ID for this game.");

  auto proton = find_proton_binary(platform_, steam_appid, runner_override_);
  if (proton.empty())
    return fail(runner_override_.empty()
                    ? "No Proton installation was found. Install Proton through Steam "
                      "(or pick a runner in the instance settings)."
                    : "The selected Proton runner could not be found: " +
                          runner_override_);

  // The launcher has already applied defaults and explicit overrides. Check
  // the directory Proton will use, since discovery can return a future path.
  auto compat = compat_data_ ? *compat_data_ : platform_->resolve_proton_prefix(steam_appid);
  if (compat.empty() || platform_->find_steam_root().empty())
    return fail("Could not locate Steam or the compatibility path for this game.");
  if (const char *configured = std::getenv("STEAM_COMPAT_DATA_PATH")) {
    if (compat_data_ && compat != configured)
      return fail("The Proton compatibility directory changed during launch.");
    compat = configured;
  }
  std::error_code ec;
  if (compat.empty())
    return fail("STEAM_COMPAT_DATA_PATH is empty. Set it to a compatibility directory.");
  if (!std::filesystem::is_directory(compat, ec))
    return fail("The Proton compatibility directory is missing or inaccessible: " +
                compat.string() + ". Run the game once through Steam or check "
                                  "STEAM_COMPAT_DATA_PATH.");

  // Steam may be sandboxed, but this launch executes the runner on the host.
  if (!std::filesystem::is_regular_file(proton, ec) || !path_is_executable(proton))
    return fail("The Proton runner cannot be executed on this host: " +
                proton.string());

  // proton waitforexitandrun <exe> <args...>
  //
  // The runner is executed by its FULL path but reports itself to the game by
  // its bare filename, which is why argv[0] and the executable are separate
  // arguments here. argv[0] is built from filename() and copied into the string
  // list, because filename() returns a temporary whose c_str() would dangle
  // once the expression ends (Workspace-0y6g); the adaptor then copies every
  // argument into its own argv before forking, so that lifetime rule holds by
  // construction.
  std::vector<std::string> argv;
  argv.reserve(args.size() + 3);
  argv.push_back(proton.filename().string());
  argv.emplace_back("waitforexitandrun");
  argv.push_back(executable.string());
  for (const auto &a : args)
    argv.push_back(a);

  const auto work_dir = cwd.empty() ? game_dir : cwd;

  // No shell fallback: a missing or broken proton runner is a real failure the
  // caller must see as one, not something to paper over by re-running the
  // runner script through /bin/sh.
  // Run inside the container the runner was built for.
  std::filesystem::path program = proton;
  const auto entry              = steam_runtime_entry(platform_, proton);
  if (!entry.empty()) {
    argv[0] = proton.string();
    argv.insert(argv.begin(),
                {entry.filename().string(), "--verb=waitforexitandrun", "--"});
    program = entry;
  }

  last_pid_ = spawn_detached_process(program, argv, work_dir, /*shell_fallback=*/false,
                                     stderr_log_path_);
  if (last_pid_ <= 0)
    return fail("Proton could not be started: " + proton.string());
  return true;
}

// --- Static helpers ---

std::filesystem::path
ProtonRuntime::find_proton_binary(const Platform *platform, uint32_t steam_appid,
                                  const std::string &runner_override) {
  if (!platform)
    return {};

  if (!runner_override.empty())
    return platform->find_proton_named(runner_override);

  // App ID zero selects Steam's global compatibility mapping.
  auto proton = platform->find_proton_for_game(steam_appid);
  return proton.empty() ? platform->find_proton() : proton;
}

namespace {

// The value of a `"key" "value"` line in a Valve KeyValues file.
std::string vdf_value(const std::filesystem::path &file, const std::string &key) {
  std::ifstream in(file);
  std::string line;
  while (std::getline(in, line)) {
    const auto at = line.find('"' + key + '"');
    if (at == std::string::npos)
      continue;
    const auto open  = line.find('"', at + key.size() + 2);
    const auto close = line.find('"', open + 1);
    if (open != std::string::npos && close != std::string::npos)
      return line.substr(open + 1, close - open - 1);
  }
  return {};
}

}  // namespace

std::filesystem::path
ProtonRuntime::steam_runtime_entry(const Platform *platform,
                                   const std::filesystem::path &proton) {
  if (!platform || std::getenv("GMM_NO_STEAM_RUNTIME"))
    return {};
  const std::string app =
      vdf_value(proton.parent_path() / "toolmanifest.vdf", "require_tool_appid");
  if (app.empty())
    return {};
  for (const auto &library : platform->steam_library_paths()) {
    const auto steamapps = library / "steamapps";
    const std::string dir =
        vdf_value(steamapps / ("appmanifest_" + app + ".acf"), "installdir");
    if (dir.empty())
      continue;
    const auto entry = steamapps / "common" / dir / "_v2-entry-point";
    std::error_code ec;
    if (std::filesystem::is_regular_file(entry, ec))
      return entry;
  }
  return {};
}

std::vector<std::pair<std::string, std::string>>
ProtonRuntime::proton_environment_defaults(
    const Platform *platform, const std::filesystem::path &game_dir,
    uint32_t steam_appid, const std::optional<std::filesystem::path> &prefix) {
  if (!platform || steam_appid == 0)
    return {};

  auto steam_root = platform->find_steam_root();
  if (steam_root.empty())
    return {};

  auto compat_data = prefix ? *prefix : platform->resolve_proton_prefix(steam_appid);
  if (compat_data.empty())
    return {};

  // STEAM_COMPAT_CLIENT_INSTALL_PATH must name the Steam client installation,
  // not the Steam library that happens to contain this game's prefix.
  auto owning_root = steam_root;

  // Build library paths - all Steam library folders
  auto libs = platform->steam_library_paths();
  std::string library_paths;
  for (auto lib : libs) {
    // Steam lists each library's steamapps folder; Proton checks for that name.
    std::error_code ec;
    if (std::filesystem::is_directory(lib / "steamapps", ec))
      lib /= "steamapps";
    // Proton splits this variable on colons with no escaping mechanism.
    if (lib.string().find(':') != std::string::npos)
      continue;
    if (!library_paths.empty())
      library_paths += ":";
    library_paths += lib.string();
  }
  if (library_paths.empty() && owning_root.string().find(':') == std::string::npos) {
    library_paths = owning_root.string();
  }

  std::vector<std::pair<std::string, std::string>> defaults = {
      {"STEAM_COMPAT_DATA_PATH", compat_data.string()},
      {"STEAM_COMPAT_CLIENT_INSTALL_PATH", owning_root.string()},
      {"STEAM_COMPAT_INSTALL_PATH", game_dir.string()},
      {"STEAM_COMPAT_APP_ID", std::to_string(steam_appid)},
      {"STEAM_COMPAT_LIBRARY_PATHS", library_paths},
      {"SteamAppId", std::to_string(steam_appid)},
      {"SteamGameId", std::to_string(steam_appid)},
      {"SteamOverlayGameId", std::to_string(steam_appid)},
  };
  // Xalia is Proton's gamepad helper for launcher windows. Outside Steam it
  // crashes with "No displays available", so it is off unless asked for.
  if (!std::getenv("PROTON_USE_XALIA"))
    defaults.emplace_back("PROTON_USE_XALIA", "0");
  return defaults;
}

bool ProtonRuntime::is_available() const {
  return platform_ && !find_proton_binary(platform_, 0, runner_override_).empty();
}

}  // namespace engine
