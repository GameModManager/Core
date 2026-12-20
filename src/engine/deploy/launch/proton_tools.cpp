#include "engine/deploy/launch/proton_tools.h"

#include "platform/platform.h"
#include "runtime/runtime.h"

#include <cerrno>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace engine {

namespace {

  using Environment = std::vector<std::pair<std::string, std::string>>;

  ProtonToolResult spawn(const std::vector<std::string> &cmd, const Environment &env,
                         const fs::path &cwd = {}) {
    // Restore pre-renderer values (including user Vulkan driver choices)
    // and sanitize AppImage variables before applying child-only overrides.
    const auto pid = spawn_detached_process_with_env(cmd.front(), cmd, cwd, env,
                                                      true, true);
    if (pid < 0) {
      const std::error_code error(errno, std::generic_category());
      return {-1, "Could not start " + cmd.front() + ": " + error.message()};
    }
    return {pid, {}};
  }

  fs::path game_prefix(const ProtonLaunchRequest &request) {
    if (!request.prefix.empty())
      return request.prefix;
    if (!request.platform || !request.steam_appid)
      return {};
    auto compat = request.platform->resolve_proton_prefix(request.steam_appid);
    return compat.empty() ? fs::path{} : compat / "pfx";
  }

  bool initialized(const fs::path &prefix) {
    std::error_code ec;
    return prefix.is_absolute() && fs::is_directory(prefix / "drive_c", ec) &&
           fs::is_regular_file(prefix / "system.reg", ec) &&
           fs::is_regular_file(prefix / "user.reg", ec);
  }

  bool executable(const fs::path &path) {
    std::error_code ec;
    return path.is_absolute() && fs::is_regular_file(path, ec) && path_is_executable(path);
  }

  // Never combine a runner's Wine with a wineserver from PATH.
  fs::path wine_for_runner(const fs::path &proton) {
    if (proton.empty())
      return find_wine_helper("wine");
    for (const auto *layout : {"files", "dist"}) {
      auto bin = proton.parent_path() / layout / "bin";
      for (const auto *name : {"wine", "wine64"}) {
        if (executable(bin / name) && executable(bin / "wineserver"))
          return bin / name;
      }
    }
    return {};
  }

  ProtonToolResult launch(const ProtonLaunchRequest &request, const fs::path &exe,
                          const std::vector<std::string> &args) {
    const auto prefix = game_prefix(request);
    if (!proton_tools_supported() || !initialized(prefix))
      return {-1, "An initialized Wine prefix is required."};

    const bool builtin = exe.empty() && args.size() == 1 &&
                         (args[0] == "winecfg" || args[0] == "regedit");
    const auto proton = resolve_proton_runner(request);
    if (proton.empty() && !request.runner_override.empty())
      return {-1, "Cannot find the selected Proton runner: " + request.runner_override};

    // Installers often load sibling files. Pass the absolute path as one
    // argument and start in its directory, regardless of spaces in either.
    const auto cwd = exe.parent_path();
    const bool steam_prefix = request.prefix.empty() && request.steam_appid;
    if ((!exe.empty() || builtin) && !proton.empty() && steam_prefix) {
      auto env = ProtonRuntime::proton_environment_defaults(
          request.platform, request.game_dir, request.steam_appid);
      if (env.empty())
        return {-1, "Cannot resolve the Steam environment for this prefix."};
      // Pin the validated target even if Steam library discovery changed.
      env.emplace_back("STEAM_COMPAT_DATA_PATH", prefix.parent_path().string());
      env.emplace_back("WINEPREFIX", prefix.string());
      std::vector<std::string> cmd{proton.string(), exe.empty() ? "runinprefix" : "run",
                                   exe.empty() ? args.front() : exe.string()};
      if (!exe.empty())
        cmd.insert(cmd.end(), args.begin(), args.end());
      return spawn(cmd, env, cwd);
    }

    auto wine = wine_for_runner(proton);
    const auto winetricks = find_wine_helper("winetricks");
    if (!wine.empty() && (!exe.empty() || builtin || !winetricks.empty())) {
      Environment env{{"WINEPREFIX", prefix.string()}, {"WINE", wine.string()}};
      auto server = wine.parent_path() / "wineserver";
      if (!executable(server))
        return {-1, "Missing matching wineserver: " + server.string()};
      env.emplace_back("WINESERVER", server.string());
      const auto wine64 = wine.parent_path() / "wine64";
      env.emplace_back("WINE64", executable(wine64) ? wine64.string() : wine.string());
      std::vector<std::string> cmd{(!exe.empty() || builtin) ? wine.string()
                                                              : winetricks.string()};
      if (!exe.empty())
        cmd.push_back(exe.string());
      cmd.insert(cmd.end(), args.begin(), args.end());
      return spawn(cmd, env, cwd);
    }

    // protontricks accepts verbs, not executable paths. It selects a Steam
    // prefix by ID and cannot honor an arbitrary prefix or runner path.
    if (exe.empty() && steam_prefix && request.platform &&
        request.runner_override.find('/') == std::string::npos) {
      auto helper = find_wine_helper("protontricks");
      if (!helper.empty()) {
        Environment env;
        const auto root = request.platform->find_steam_root();
        if (!root.empty())
          env.emplace_back("STEAM_DIR", root.string());
        if (!request.runner_override.empty())
          env.emplace_back("PROTON_VERSION", request.runner_override);
        std::vector<std::string> cmd{helper.string(), "--no-term",
                                     std::to_string(request.steam_appid)};
        cmd.insert(cmd.end(), args.begin(), args.end());
        return spawn(cmd, env);
      }
    }
    return {-1, "No compatible Wine runner or helper is available for this prefix."};
  }

}  // namespace

bool proton_tools_supported() {
  return supports_wine_tools();
}

bool has_initialized_prefix(const ProtonLaunchRequest &request) {
  return proton_tools_supported() && initialized(game_prefix(request));
}

fs::path resolve_proton_runner(const ProtonToolRequest &request) {
  const auto runner = ProtonRuntime::find_proton_binary(
      request.platform, request.steam_appid, request.runner_override);
  if (runner.empty() || runner.is_absolute())
    return runner;
  std::error_code ec;
  return fs::absolute(runner, ec);
}

bool proton_tooling_available(const ProtonToolRequest &request) {
  if (!proton_tools_supported())
    return false;
  const auto runner = resolve_proton_runner(request);
  if (runner.empty() && !request.runner_override.empty())
    return false;
  if (request.platform && request.steam_appid &&
      request.runner_override.find('/') == std::string::npos &&
      !find_wine_helper("protontricks").empty())
    return true;
  if (find_wine_helper("winetricks").empty())
    return false;
  const auto wine = wine_for_runner(runner);
  return !wine.empty() && executable(wine.parent_path() / "wineserver");
}

ProtonToolResult launch_proton_tool(const ProtonLaunchRequest &request,
                                    const std::vector<std::string> &args) {
  return launch(request, {}, args);
}

ProtonToolResult launch_proton_exe(const ProtonLaunchRequest &request,
                                   const fs::path &exe,
                                   const std::vector<std::string> &args) {
  std::error_code ec;
  if (exe.empty() || !fs::is_regular_file(exe, ec))
    return {-1, "Cannot open executable: " + exe.string()};
  auto path = fs::absolute(exe, ec);
  if (ec)
    return {-1, ec.message()};
  return launch(request, path, args);
}

int64_t run_proton_tool(const ProtonToolRequest &request,
                        const std::vector<std::string> &args) {
  return launch_proton_tool({request, {}}, args).pid;
}

int64_t run_proton_exe(const ProtonToolRequest &request, const fs::path &exe,
                       const std::vector<std::string> &args) {
  return launch_proton_exe({request, {}}, exe, args).pid;
}

}  // namespace engine
