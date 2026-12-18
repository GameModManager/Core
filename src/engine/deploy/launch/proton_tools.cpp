#include "engine/deploy/launch/proton_tools.h"

#include "platform/platform.h"
#include "runtime/runtime.h"

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace engine {

namespace {

  fs::path find_in_path(const std::string &name) {
    auto *path_env = std::getenv("PATH");
    if (!path_env)
      return {};
    std::istringstream ss(path_env);
    std::string token;
    while (std::getline(ss, token, ':')) {
      if (token.empty())
        continue;
      const fs::path dir_path(token);
      if (!dir_path.is_absolute())
        continue;
      auto candidate = dir_path / name;
      std::error_code ec;
      if (fs::is_regular_file(candidate, ec) && path_is_executable(candidate))
        return candidate;
    }
    return {};
  }

  // Detach a child that execs `args[0]` with an explicit child environment
  // built in the parent and double-forked so the intermediate child is reaped
  // immediately (preventing zombies). Returns the grandchild PID or -1.
  int64_t spawn_detached(const std::vector<std::string> &args,
                         const std::vector<std::string> &environment = {}) {
    if (args.empty())
      return -1;

    std::vector<std::pair<std::string, std::string>> env_pairs;
    env_pairs.reserve(environment.size());
    for (const auto &entry : environment) {
      const auto eq = entry.find('=');
      if (eq != std::string::npos && eq != 0)
        env_pairs.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }

    return spawn_detached_process_with_env(args[0], args, {}, env_pairs,
                                           /*sanitize_appimage_env=*/true,
                                           /*double_fork=*/true);
  }

  // WINEPREFIX for a game's prefix: <steam>/steamapps/compatdata/<appid>/pfx.
  fs::path game_prefix(const ProtonToolRequest &request) {
    if (request.steam_appid == 0 || !request.platform)
      return {};
    auto compat = request.platform->resolve_proton_prefix(request.steam_appid);
    if (compat.empty())
      return {};
    // Proton stores drive_c under `pfx`; resolve_proton_prefix returns the
    // compatdata dir itself.
    return compat / "pfx";
  }

  bool is_wine_builtin(const std::vector<std::string> &args) {
    return args.size() == 1 && (args[0] == "winecfg" || args[0] == "regedit");
  }

}  // namespace

fs::path resolve_proton_runner(const ProtonToolRequest &request) {
  if (!request.platform)
    return {};
  if (!request.runner_override.empty()) {
    auto named = request.platform->find_proton_named(request.runner_override);
    if (!named.empty())
      return named;
  }
  return ProtonRuntime::find_proton_binary(request.platform, request.steam_appid,
                                           request.runner_override);
}

bool proton_tooling_available(const ProtonToolRequest &request) {
  if (!find_in_path("protontricks").empty())
    return true;
  if (find_in_path("winetricks").empty())
    return false;
  // winetricks needs a wine build; Proton counts, system wine counts.
  if (!resolve_proton_runner(request).empty())
    return true;
  return !find_in_path("wine").empty();
}

int64_t run_proton_tool(const ProtonToolRequest &request,
                        const std::vector<std::string> &args) {
  // 1. Wine builtins (winecfg/regedit) run via the Proton runner's own
  //    wine (`proton runinprefix`). winetricks cannot run these.
  if (is_wine_builtin(args)) {
    auto proton = resolve_proton_runner(request);
    if (!proton.empty() && request.platform && request.steam_appid != 0) {
      std::vector<std::string> environment;
      for (const auto &[key, value] : ProtonRuntime::proton_environment_defaults(
               request.platform, request.game_dir, request.steam_appid)) {
        environment.push_back(key + "=" + value);
      }
      std::vector<std::string> cmd = {
          proton.string(),
          "runinprefix",
          args[0],
      };
      return spawn_detached(cmd, environment);
    }
  }

  // 2. Plain winetricks against the prefix (preferred). We already resolve
  //    the prefix ourselves, so there is no need for protontricks (which
  //    scans ALL Steam appmanifest files and crashes on any corrupt one).
  //    winetricks just needs WINEPREFIX set.
  auto winetricks = find_in_path("winetricks");
  if (!winetricks.empty() && !is_wine_builtin(args)) {
    auto prefix = game_prefix(request);
    if (!prefix.empty()) {
      std::vector<std::string> cmd = {winetricks.string()};
      cmd.insert(cmd.end(), args.begin(), args.end());
      return spawn_detached(cmd, {"WINEPREFIX=" + prefix.string()});
    }
  }

  // 3. protontricks fallback (e.g. winetricks missing, or no resolvable
  //    prefix). Kept last: it scans ALL Steam appmanifest files and crashes
  //    on any corrupt one.
  auto protontricks = find_in_path("protontricks");
  if (!protontricks.empty() && request.steam_appid != 0 && request.platform) {
    std::vector<std::string> environment;
    auto steam_root = request.platform->find_steam_root();
    if (!steam_root.empty())
      environment.push_back("STEAM_DIR=" + steam_root.string());
    // Only a display name maps to protontricks' PROTON_VERSION; an
    // absolute path doesn't.
    if (!request.runner_override.empty() &&
        request.runner_override.find('/') == std::string::npos) {
      environment.push_back("PROTON_VERSION=" + request.runner_override);
    }

    std::vector<std::string> cmd = {
        protontricks.string(),
        "--no-term",
        std::to_string(request.steam_appid),
    };
    cmd.insert(cmd.end(), args.begin(), args.end());
    return spawn_detached(cmd, environment);
  }

  return -1;
}

int64_t run_proton_exe(const ProtonToolRequest &request,
                       const std::filesystem::path &exe,
                       const std::vector<std::string> &args) {
  std::error_code ec;
  if (exe.empty() || !fs::exists(exe, ec))
    return -1;

  // 1. protontricks can launch any exe in the game's prefix.
  auto protontricks = find_in_path("protontricks");
  if (!protontricks.empty() && request.steam_appid != 0 && request.platform) {
    std::vector<std::string> environment;
    auto steam_root = request.platform->find_steam_root();
    if (!steam_root.empty())
      environment.push_back("STEAM_DIR=" + steam_root.string());
    if (!request.runner_override.empty() &&
        request.runner_override.find('/') == std::string::npos) {
      environment.push_back("PROTON_VERSION=" + request.runner_override);
    }
    std::vector<std::string> cmd = {
        protontricks.string(),
        "--no-term",
        std::to_string(request.steam_appid),
        exe.string(),
    };
    cmd.insert(cmd.end(), args.begin(), args.end());
    return spawn_detached(cmd, environment);
  }

  // 2. Proton runtime fallback (same path the game launch uses).
  auto proton = resolve_proton_runner(request);
  if (!proton.empty()) {
    std::vector<std::string> environment;
    if (request.platform && request.steam_appid != 0) {
      for (const auto &[key, value] : ProtonRuntime::proton_environment_defaults(
               request.platform, request.game_dir, request.steam_appid)) {
        environment.push_back(key + "=" + value);
      }
    }
    std::vector<std::string> cmd = {
        proton.string(),
        "run",
        exe.string(),
    };
    cmd.insert(cmd.end(), args.begin(), args.end());
    return spawn_detached(cmd, environment);
  }

  // 3. System wine with the game's prefix.
  auto wine = find_in_path("wine");
  if (!wine.empty()) {
    auto prefix                  = game_prefix(request);
    std::vector<std::string> cmd = {wine.string(), exe.string()};
    cmd.insert(cmd.end(), args.begin(), args.end());
    if (!prefix.empty())
      return spawn_detached(cmd, {"WINEPREFIX=" + prefix.string()});
    return spawn_detached(cmd);
  }

  return -1;
}

}  // namespace engine
