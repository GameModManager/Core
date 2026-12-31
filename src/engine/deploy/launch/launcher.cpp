#include "engine/deploy/launch/launcher.h"

#include "engine/log/logger.h"
#include "engine/util/debug_env.h"
#include "engine/util/fs_utils.h"
#include "engine/deploy/launch/overlay_launcher.h"
#include "engine/deploy/launch/preload_interceptor.h"
#include "engine/game/saves/local_saves.h"
#include "platform/platform.h"
#include "runtime/runtime.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <dirent.h>
#endif
#include <filesystem>
#include <fstream>
#include <memory>
#ifndef _WIN32
#include <signal.h>
#endif
#include <system_error>
#include <thread>
#ifndef _WIN32
#include <unistd.h>  // getpid/getuid (was pulled in transitively by sys/prctl.h on Linux)
#endif
#include <unordered_set>
#include <nlohmann/json.hpp>

#ifdef _WIN32
using pid_t = int;
#endif

namespace fs = std::filesystem;

namespace engine {

std::string LaunchParams::rollback_local_saves() const {
  const auto error = save_redirect ? save_redirect->rollback() : std::string{};
  return error.empty() ? error : "\n" + error;
}

static LaunchResult start_game(const LaunchParams &params);

LaunchResult launch_game(const LaunchParams &params) {
  LaunchResult result;
  try {
    result = start_game(params);
  } catch (const std::exception &) {
    result.error = "The launch ended without a reliable result.";
    result.ownership_uncertain = true;
  }
  // Decide ownership before returning to a queued GUI callback. It may never
  // run if the application closes while the supervisor is starting.
  if (result.pid > 0 || result.ownership_uncertain) {
    if (params.overlay_staging)
      params.overlay_staging->retain();
    if (params.save_redirect)
      params.save_redirect->retain();
  } else {
    result.error += params.rollback_local_saves();
  }
  if (result.ownership_uncertain) {
    result.error += "\nCannot verify game exit. Close the game and all helpers manually "
                    "before restarting GMM.";
    if (params.overlay_staging)
      result.error += "\nStaging retained at " + params.overlay_staging->root().string();
    const auto &output = params.output_capture_dir.empty() ? params.overwrite_dir
                                                           : params.output_capture_dir;
    if (params.use_overlay && !output.empty())
      result.error += "\nOutput retained at " + output.string();
    if (params.save_redirect)
      result.error += "\n" + params.save_redirect->recovery();
    Logger::instance().error(result.error);
  }
  return result;
}

void capture_overwrite(const fs::path &, const fs::path &, fs::file_time_type, bool) {
  // Redirected writes are already captured. Plain runtimes record no output
  // paths, and an mtime cannot attribute a game update to this session.
  Logger::instance().debug("Overwrite capture: no recorded files to copy");
}

void apply_launch_env(const std::vector<std::string> &vars) {
  for (const auto &var : vars) {
    auto eq = var.find('=');
    if (eq == std::string::npos || eq == 0) {
      // Drop the entry whole: a secret pasted into the Environment field
      // without a NAME= prefix is still a secret, and nothing is skipped.
      Logger::instance().warn(
          "Launch env: ignoring malformed entry (no 'NAME=' part): <redacted>");
      continue;
    }
    const std::string key   = var.substr(0, eq);
    const std::string value = var.substr(eq + 1);
    // One variable at a time, overwriting the inherited value: the platform
    // adaptor owns the libc call, because setenv has no Windows spelling and
    // guessing one is how these silently became a no-op there.
    if (!set_process_env_var(key, value)) {
      Logger::instance().warn("Launch env: could not set " + key + " for the launch");
    }
    Logger::instance().debug("Launch env: " + key + "=<redacted>");
  }
}

namespace {

  // The NAME part of every well-formed launch env entry - the same rule
  // apply_launch_env accepts entries by, so "the user set this key" means one
  // thing in both places.
  std::vector<std::string> launch_env_keys(const std::vector<std::string> &entries) {
    std::vector<std::string> keys;
    keys.reserve(entries.size());
    for (const auto &entry : entries) {
      auto eq = entry.find('=');
      if (eq == std::string::npos || eq == 0)
        continue;
      keys.push_back(entry.substr(0, eq));
    }
    return keys;
  }

}  // namespace

void apply_proton_env_defaults(
    const std::vector<std::pair<std::string, std::string>> &defaults,
    const std::vector<std::string> &user_entries) {
  const std::vector<std::string> user_keys = launch_env_keys(user_entries);
  for (const auto &[key, value] : defaults) {
    if (std::find(user_keys.begin(), user_keys.end(), key) != user_keys.end()) {
      // The user's value is already in this process (apply_launch_env ran
      // first) and it stays: they asked for this prefix, this install path,
      // this app id. Saying so is the point - Proton's value points somewhere
      // else, so a launch that quietly used ours would run a different prefix
      // than the one on screen, and the log is where that gets noticed.
      Logger::instance().warn(
          "Launch env: " + key +
          " is set by the user for this launch; Proton's default is not applied.");
      continue;
    }
    (void)set_process_env_var(key, value);
  }
}

#ifndef _WIN32  // POSIX-only launcher - Windows USVFS launch is ticket
                // Workspace-3br4

// Validates a launch executable against the merged view (physical, deployed
// into staging, or only reachable through the overlay mount the launcher is
// about to create) and logs a specific reason when it cannot be launched.
// Returns true when `exec_path` resolves to a regular file. The directory
// case (e.g. a mod's bin/ folder) is rejected with a clear message instead of
// a cryptic exec failure inside the overlay child.
static bool check_launch_executable(const fs::path &game_dir, const fs::path &staging,
                                    const fs::path &exec_path) {
  const fs::path resolved = merged_view_file_resolve(game_dir, staging, exec_path);
  if (resolved.empty()) {
    Logger::instance().error("Executable not found: " + exec_path.string());
    return false;
  }
  std::error_code rc;
  if (!fs::is_regular_file(resolved, rc)) {
    Logger::instance().error("Executable is not a regular file (resolved to " +
                             resolved.string() + "): " + exec_path.string());
    return false;
  }
  return true;
}

static LaunchResult do_launch(const LaunchParams &params);

// A failed launch result carrying its reason. Logs at error level too, so the
// log and the dialog always say the same thing.
static LaunchResult launch_failure(const std::string &why) {
  Logger::instance().error("Launch failed: " + why);
  LaunchResult r;
  r.error = why;
  return r;
}

namespace {
using Json = nlohmann::json;

Json bind_mounts_json(const std::vector<BindMount> &binds) {
  Json out = Json::array();
  for (const auto &bind : binds)
    out.push_back({{"source", bind.source}, {"target", bind.target}});
  return out;
}

std::vector<uint8_t> encode_launch(const LaunchParams &p, const CgroupHandle &group) {
  Json saved = Json::object();
  for (const auto &[name, value] : process_environment_overrides())
    saved[name] = value ? Json(*value) : Json(nullptr);
  // CBOR preserves arbitrary Linux filename bytes and has no ARG_MAX limit.
  return Json::to_cbor(Json{
      {"executable", p.executable}, {"game", p.game_dir}, {"overwrite", p.overwrite_dir},
      {"appid", p.steam_appid}, {"windows", p.is_windows_exe}, {"platform", p.platform != nullptr},
      {"capture", p.output_capture_dir}, {"cache", p.cache_dir}, {"layers", p.extra_lowerdirs},
      {"overlay", p.use_overlay}, {"runner", p.proton_runner},
      {"compat_data", p.compat_data ? Json(*p.compat_data) : Json(nullptr)},
      {"binds", bind_mounts_json(p.bind_mounts)},
      {"environment", p.environment}, {"args", p.args}, {"cwd", p.cwd},
      {"elevation", elevation_to_string(p.elevation)}, {"saved", saved}, {"group", group.path}});
}

LaunchParams decode_launch(const Json &j, const Platform &platform) {
  LaunchParams p;
  j.at("executable").get_to(p.executable);
  j.at("game").get_to(p.game_dir);
  j.at("overwrite").get_to(p.overwrite_dir);
  j.at("appid").get_to(p.steam_appid);
  j.at("windows").get_to(p.is_windows_exe);
  p.platform = j.at("platform").get<bool>() ? &platform : nullptr;
  j.at("capture").get_to(p.output_capture_dir);
  j.at("cache").get_to(p.cache_dir);
  j.at("layers").get_to(p.extra_lowerdirs);
  j.at("overlay").get_to(p.use_overlay);
  j.at("runner").get_to(p.proton_runner);
  if (j.contains("compat_data") && !j.at("compat_data").is_null())
    p.compat_data = j.at("compat_data").get<fs::path>();
  for (const auto &bind : j.at("binds"))
    p.bind_mounts.push_back({bind.at("source").get<fs::path>(), bind.at("target").get<fs::path>()});
  j.at("environment").get_to(p.environment);
  j.at("args").get_to(p.args);
  j.at("cwd").get_to(p.cwd);
  p.elevation = parse_elevation(j.at("elevation").get<std::string>());
  for (const auto &[name, value] : j.at("saved").items()) {
    auto &original = process_environment_overrides()[name];
    if (!value.is_null())
      original = value.get<std::string>();
  }
  return p;
}

LaunchResult setup_game(const std::vector<uint8_t> &request, const Platform &platform,
                        bool &joined, bool &wait_for_child) {
  const auto j = Json::from_cbor(request);
  const auto params = decode_launch(j, platform);
  joined = join_launch_group(j.at("group").get<std::string>());
  // Report startup first, then collect the command's status, including
  // non-overlay Proton. The helper excludes self-PID wrapper handoffs.
  wait_for_child = true;
  return do_launch(params);
}
}  // namespace

void dispatch_game_launch(const char *name) {
  dispatch_launch_helper(name, setup_game,
                         [](int fd) { Logger::instance().adopt_launch_log(fd); },
                         [](const std::string &line) { Logger::instance().raw_append(line); },
                         get_process_descendants);
}

// -- ProcessRunner implementation --

ProcessRunner::ProcessRunner(LaunchParams params) : params_(std::move(params)) {}

LaunchResult ProcessRunner::run() {
  last_result_ = launch_game(params_);
  return last_result_;
}

const LaunchParams &ProcessRunner::params() const {
  return params_;
}

const LaunchResult &ProcessRunner::last_result() const {
  return last_result_;
}

// -- Backward-compatible free function --

static LaunchResult start_game(const LaunchParams &params) {
  auto exec_path = params.executable;
  // Merged-view pre-check (same semantics as do_launch): the file may be
  // game-native (physical), deployed into .gmm_staging, or only visible
  // through the overlay mount that the launcher child is about to create.
  // A plain fs::exists runs in the caller's namespace where the overlay is
  // NOT mounted, so a staging-only mod executable (e.g. a root-override
  // mod's skse64_loader.exe) would look "missing" and abort the launch.
  const fs::path staging =
      params.extra_lowerdirs.empty() ? fs::path() : params.extra_lowerdirs.back();
  if (!check_launch_executable(params.game_dir, staging, exec_path)) {
    return launch_failure("The executable was not found: " + exec_path.string());
  }

  if (!uses_launch_supervisor)
    return do_launch(params);

  auto group = create_launch_cgroup("launch");
  std::vector<uint8_t> request;
  try {
    request = encode_launch(params, group);
  } catch (const std::exception &) {
    cgroup_remove(group);
    return launch_failure("Could not encode the launch request.");
  }
  auto result = spawn_launch_supervisor(request, std::move(group),
                                        Logger::instance().duplicate_launch_log());
  if (result.pid <= 0) {
    Logger::instance().error("Launch failed: " + result.error);
    return result;
  }
  Logger::instance().debug("launch_game spawned supervisor PID " + std::to_string(result.pid));
  return result;
}

// Core launch logic - extracted so it can run inside the subreaper child
// on Linux. Returns the actual game PID and whether overlay was used.
static LaunchResult do_launch(const LaunchParams &params) {
  Logger::instance().debug("Launching " + params.executable.string());

  // Recheck after dispatch: the merged view may have changed since the
  // caller's early failure check, including a staging-only executable.
  auto exec_path = params.executable;
  const fs::path staging =
      params.extra_lowerdirs.empty() ? fs::path() : params.extra_lowerdirs.back();
  if (!check_launch_executable(params.game_dir, staging, exec_path)) {
    return launch_failure("The executable was not found: " + exec_path.string());
  }

  exec_path = launch_executable_path(exec_path);

  // Normalize the per-executable working directory once here so every
  // launch path below (overlay, LD_PRELOAD, runtime) consumes the same
  // value: empty -> game_dir, relative -> game_dir/<cwd>, absolute -> as-is.
  // A missing cwd (relative path that escapes or does not exist) is
  // downgraded to game_dir rather than aborting the launch.
  fs::path work_dir = params.cwd;
  if (work_dir.empty()) {
    work_dir = params.game_dir;
  } else if (work_dir.is_relative()) {
    work_dir = params.game_dir / work_dir;
  }
  {
    std::error_code wd_ec;
    const auto canonical_wd = fs::weakly_canonical(work_dir, wd_ec);
    if (wd_ec || !fs::is_directory(canonical_wd, wd_ec))
      work_dir = params.game_dir;
    else
      work_dir = canonical_wd;
  }

  int64_t pid = -1;

  // Extra privilege. Rewrites exec_path + params.args into the wrapped argv
  // once, here, so each launch path below stays unaware of elevation: the
  // wrapper becomes argv[0] (an absolute path, so the exists()/execvp() checks
  // in the launch sites still resolve) and the real executable becomes argv[1].
  //
  // Only planning happens here - no helper is executed, so no password prompt
  // can be raised from this forked child. Its stdio is /dev/null and it has no
  // session bus, which is exactly why the desktop environment's authorisation
  // dialog has to be driven from the UI thread instead.
  std::vector<std::string> launch_args = params.args;
  if (params.elevation != Elevation::None) {
    if (params.is_windows_exe) {
      // A Wine/Proton prefix is owned by the invoking user, so a root-owned
      // prefix breaks on the next update, and a Windows binary has no Unix file
      // ownership for fakeroot to fake either. Refuse rather than launching
      // unelevated while the user believes the setting took effect.
      return launch_failure(
          "Elevation is not supported when launching a Windows executable "
          "through Wine or Proton - run the native Linux build, or turn off "
          "\"Run as\" for this entry.");
    }
    if (params.elevation == Elevation::Root) {
      Logger::instance().warn(
          "Elevated launch (root): files written into the game directory by this "
          "process will be root-owned.");
    }
    std::vector<std::pair<std::string, std::string>> elevation_env;
    elevation_env.reserve(params.environment.size());
    for (const auto &entry : params.environment) {
      const auto eq = entry.find('=');
      if (eq != std::string::npos && eq != 0)
        elevation_env.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
    const auto plan = plan_elevation(params.elevation, exec_path, launch_args, work_dir,
                                     elevation_env);
    if (!plan.supported || plan.argv.size() < 2) {
      return launch_failure(
          "Elevation unavailable: " +
          (plan.supported ? std::string("no command was produced") : plan.reason));
    }
    const std::string wrapper = plan.argv.front();
    launch_args.assign(plan.argv.begin() + 1, plan.argv.end());
    exec_path = wrapper;
    Logger::instance().debug("Elevated launch via " + wrapper + ": " +
                             launch_args.front());
  }

  // "Output to mod" sessions capture into a per-launch scratch dir instead
  // of the instance Overwrite folder. The xattr capability probe stays on
  // overwrite_dir, which may be on a different filesystem.
  auto capture_dir = params.output_capture_dir.empty() ? params.overwrite_dir
                                                       : params.output_capture_dir;

  // Restore process variables GMM temporarily changed for its own Chromium
  // WebEngine before constructing the game's environment. This runs in the
  // game-launch child on Linux, so GMM keeps the settings needed by its own UI.
  restore_process_env_overrides();
  sanitize_appimage_environment();

  // Per-executable environment overrides. Set in this (already-forked
  // game-launch) process; the OverlayFS child, Proton, and the game inherit
  // them via fork/exec. Explicit overrides take precedence over inherited
  // values (overwrite=1), which is what lets WINEDEBUG=+file and
  // friends reach the tool while leaving everything else untouched.
  apply_launch_env(params.environment);

  // Proton's STEAM_COMPAT_* defaults go in HERE, once, rather than from inside
  // the branches below. Applied after apply_launch_env they overwrote a value
  // the user had set for the same key, with nothing said - the user pointed the
  // launch at one prefix and the game started in another. Order is the whole
  // contract: the user's entries are in the environment first, and the defaults
  // step around them.
  if (params.is_windows_exe && params.platform) {
    apply_proton_env_defaults(ProtonRuntime::proton_environment_defaults(
                                  params.platform, params.game_dir, params.steam_appid,
                                  params.compat_data),
                              params.environment);
    if (params.compat_data) {
      const auto *actual = std::getenv("STEAM_COMPAT_DATA_PATH");
      if (!actual || *params.compat_data != actual)
        return launch_failure("The Proton compatibility directory changed during launch.");
    }
  }

  auto log_graphical_environment = [](const char *name) {
    const char *value = std::getenv(name);
    Logger::instance().debug(std::string("Launch graph env: ") + name + "=" +
                             (value && value[0] ? value : "<unset>"));
  };
  log_graphical_environment("DISPLAY");
  log_graphical_environment("WAYLAND_DISPLAY");
  log_graphical_environment("XDG_RUNTIME_DIR");
  log_graphical_environment("XDG_SESSION_TYPE");
  log_graphical_environment("DBUS_SESSION_BUS_ADDRESS");
  log_graphical_environment("SDL_VIDEODRIVER");

  const bool requires_bind_mounts = !params.bind_mounts.empty();

#ifdef GMM_PLATFORM_LINUX
  // Priority 1: OverlayFS - kernel VFS level, works for any binary format.
  // Only for overlayfs games (use_overlay): in direct-symlink mode mods are
  // already linked into game_dir, so the overlay (and its write capture into
  // overwrite_dir) is neither needed nor wanted - game writes must land in
  // game_dir itself.
  // Neither fallback can expose staged mods, even when the executable is
  // on disk. Legacy capture-only launches have no layers and can fall back.
  const bool requires_merged_view = params.use_overlay && !params.extra_lowerdirs.empty();
  if (params.use_overlay && OverlayFsLauncher::is_supported(params.overwrite_dir)) {
    // A crashed or killed earlier session can leave whiteouts that hide mod
    // files; the previous one's capture cleans up after a normal exit.
    OverlayFsLauncher::strip_markers(capture_dir);
    if (params.elevation != Elevation::None) {
      // The overlay child is cloned with CLONE_NEWUSER, so it already runs in
      // an unprivileged user namespace mapped to uid 0 inside that namespace.
      // fakeroot has nothing left to fake and pkexec short-circuits for the
      // namespace's uid 0, so wrapping would either do nothing or fail with
      // no usable prompt. Refusing keeps the setting honest instead of
      // launching a game the user believes is elevated and is not.
      return launch_failure(
          "\"Run as\" is not available for the OverlayFS launch path: the game "
          "already runs inside an unprivileged user namespace. Set the instance "
          "to the symlink deploy strategy, or turn off \"Run as\" for this entry.");
    }
    Logger::instance().debug("OverlayFS launcher: supported, trying overlay launch");

    if (params.is_windows_exe) {
      auto proton = ProtonRuntime::find_proton_binary(
          params.platform, params.steam_appid, params.proton_runner);
      if (!proton.empty()) {
        // proton waitforexitandrun <exe> <args...> - the per-executable
        // args are appended after the executable so the game receives them.
        std::vector<std::string> ovl_args = {proton.string(), "waitforexitandrun",
                                             exec_path.string()};
        for (const auto &a : params.args)
          ovl_args.push_back(a);
        pid = OverlayFsLauncher::launch(
            proton, params.game_dir, capture_dir, ovl_args, params.extra_lowerdirs,
            params.bind_mounts, work_dir, params.cache_dir);
      } else if (!params.proton_runner.empty()) {
        return launch_failure("The selected Proton runner could not be found: " +
                              params.proton_runner);
      } else {
        if (requires_merged_view)
          return launch_failure("Proton was not found for the required OverlayFS launch.");
        Logger::instance().warn("OverlayFS: .exe but no Proton found, skipping");
      }
    } else {
      pid = OverlayFsLauncher::launch(
          exec_path, params.game_dir, capture_dir, params.args, params.extra_lowerdirs,
          params.bind_mounts, work_dir, params.cache_dir);
    }

    if (pid > 0) {
      Logger::instance().debug("Launched inside OverlayFS overlay. All writes go to " +
                               capture_dir.string());
      return {pid, true};
    }

    if (requires_merged_view)
      return launch_failure("OverlayFS could not start the game with the staged mods.");
    if (requires_bind_mounts)
      return launch_failure("OverlayFS could not start the game with the requested bind mounts.");
    Logger::instance().error("OverlayFS launcher returned failure, falling back");
  } else if (params.use_overlay) {
    if (requires_merged_view)
      return launch_failure("OverlayFS is unavailable and is required for the staged mods.");
    Logger::instance().warn("OverlayFS not supported for this filesystem, skipping");
  }

  // Priority 2: LD_PRELOAD - intercepts libc calls (native binaries only).
  // Overlay games only: it redirects writes into capture_dir, and direct-mode
  // games must write straight to game_dir.
  if (pid <= 0 && !params.is_windows_exe && params.use_overlay && !requires_bind_mounts) {
    if (PreloadInterceptor::is_supported()) {
      Logger::instance().debug("PreloadInterceptor: trying LD_PRELOAD launch");
      pid = PreloadInterceptor::launch(exec_path, params.game_dir, capture_dir,
                                       launch_args, work_dir);
      if (pid > 0) {
        Logger::instance().debug(
            "Launched with LD_PRELOAD intercept. Writes redirected to " +
            capture_dir.string());
        return {pid, true};
      }
      Logger::instance().warn("PreloadInterceptor returned failure, falling back");
    } else {
      Logger::instance().warn("PreloadInterceptor: .so not found, skipping");
    }
  }
#else
  (void)pid;
#endif

  if (requires_bind_mounts)
    return launch_failure("Cannot launch without the requested profile file and local saves mounts.");

  // Fallback: standard runtime launch without write redirection
  {
    // A native executable that exists only in the merged view (deployed
    // mod file) can only be run by the OverlayFS launcher - neither the
    // LD_PRELOAD interceptor nor a plain fork/exec can reach it. Explain
    // that instead of a bare "not found" when overlay support failed.
    std::error_code phys_ec;
    if (!params.is_windows_exe && !fs::exists(exec_path, phys_ec) &&
        merged_view_file_exists(params.game_dir, staging, exec_path)) {
      Logger::instance().error(
          "Executable exists only in the merged view (deployed mod file); "
          "the OverlayFS launcher is required: " +
          exec_path.string());
    }

    std::unique_ptr<Runtime> runtime;
    if (params.is_windows_exe) {
      // Apply the instance's pinned Proton runner (Workspace-7yrb): without
      // this the fallback path silently ignored LaunchParams::proton_runner
      // while the OverlayFS path above honored it.
      auto proton = std::make_unique<ProtonRuntime>(params.platform);
      proton->set_runner_override(params.proton_runner);
      proton->set_compat_data(params.compat_data);
      // The runtime container shows only what Steam knows about; deployed mods
      // are links into the instance, which may be on another drive.
      if (!std::getenv("STEAM_COMPAT_MOUNTS")) {
        std::string mounts;
        for (const auto &dir : {params.overwrite_dir.parent_path(),
                                params.executable.parent_path()}) {
          const std::string path = dir.string();
          if (!path.empty() && path.find(':') == std::string::npos)
            mounts += (mounts.empty() ? "" : ":") + path;
        }
        (void)set_process_env_var("STEAM_COMPAT_MOUNTS", mounts);
      }
      if (params.platform) {
        const auto runner = ProtonRuntime::find_proton_binary(
            params.platform, params.steam_appid, params.proton_runner);
        if (!runner.empty()) {
          Logger::instance().debug("ProtonRuntime: asked for '" + params.proton_runner +
                                   "', using " + runner.string());
          const auto container =
              ProtonRuntime::steam_runtime_entry(params.platform, runner);
          Logger::instance().debug(
              container.empty()
                  ? "ProtonRuntime: running on the host"
                  : "ProtonRuntime: running in " +
                        container.parent_path().filename().string());
        }
      }
      // Capture the child's stderr (Proton failures) into the instance cache
      // so a failed launch leaves a trace the watchdog can surface.
      {
        std::filesystem::path cache = params.cache_dir;
        if (cache.empty())
          cache = capture_dir.parent_path() / "cache";
        proton->set_stderr_log_path(cache / ".gmm_proton_stderr.log");
      }
      runtime = std::move(proton);
    }
    if (!runtime)
      runtime = std::make_unique<NativeRuntime>();

    Logger::instance().debug("Launching: " + exec_path.string() +
                             " (runtime: " + runtime->name() +
                             ", appid: " + std::to_string(params.steam_appid) + ")");

    if (!runtime->launch(exec_path, params.game_dir, params.steam_appid, launch_args,
                         work_dir)) {
      return launch_failure(runtime->last_error().empty()
                                ? "The " + runtime->name() +
                                      " runtime could not start the game."
                                : runtime->last_error());
    }
    pid = runtime->last_pid();
    Logger::instance().debug("Launch: started pid " + std::to_string(pid) + " in " +
                             work_dir.string());
    for (const char *name :
         {"STEAM_COMPAT_DATA_PATH", "STEAM_COMPAT_CLIENT_INSTALL_PATH",
          "STEAM_COMPAT_INSTALL_PATH", "STEAM_COMPAT_LIBRARY_PATHS",
          "STEAM_COMPAT_MOUNTS", "PROTON_USE_XALIA", "WINEDLLOVERRIDES"}) {
      const char *value = std::getenv(name);
      Logger::instance().debug(std::string("Launch env: ") + name + "=" +
                               (value ? value : "<unset>"));
    }
  }

  return {pid, false};
}

bool is_process_group_alive(int64_t pgid) {
  if (pgid <= 0)
    return false;
  pid_t p = static_cast<pid_t>(pgid);

  int ret = kill(-p, 0);
  if (ret == 0)
    return true;
  if (errno == ESRCH)
    return false;
  if (errno == EPERM)
    return true;

  bool found    = false;
  DIR *proc_dir = opendir("/proc");
  if (!proc_dir)
    return false;

  struct dirent *entry;
  while ((entry = readdir(proc_dir)) && !found) {
    if (entry->d_type != DT_DIR)
      continue;
    pid_t pid = atol(entry->d_name);
    if (pid <= 0)
      continue;

    std::string spath = "/proc/" + std::to_string(pid) + "/stat";
    FILE *f           = fopen(spath.c_str(), "r");
    if (!f)
      continue;
    char buf[4096] = {};
    size_t n       = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    char *cp = strrchr(buf, ')');
    if (!cp)
      continue;
    char *p = cp + 1;
    while (*p == ' ')
      ++p;
    if (*p == 'Z')
      continue;

    while (*p && *p != ' ')
      ++p;
    while (*p == ' ')
      ++p;
    while (*p && *p != ' ')
      ++p;
    while (*p == ' ')
      ++p;

    long pgrp = atol(p);
    found     = (pgrp == static_cast<long>(pgid));
  }
  closedir(proc_dir);
  return found;
}

void wait_for_process_group(int64_t pgid, int poll_ms) {
  while (is_process_group_alive(pgid)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
  }
}

std::vector<int64_t> get_process_descendants(int64_t root_pid) {
  std::vector<int64_t> result;
  if (root_pid <= 0)
    return result;

  struct RawProc {
    pid_t pid;
    pid_t ppid;
  };
  std::vector<RawProc> all;

  DIR *dir = opendir("/proc");
  if (!dir)
    return result;
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (entry->d_type != DT_DIR)
      continue;
    pid_t pid = atol(entry->d_name);
    if (pid <= 0)
      continue;

    std::string spath = "/proc/" + std::to_string(pid) + "/stat";
    FILE *f           = fopen(spath.c_str(), "r");
    if (!f)
      continue;
    char buf[4096] = {};
    size_t n       = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    char *cp = strrchr(buf, ')');
    if (!cp)
      continue;
    char *p = cp + 1;
    while (*p == ' ')
      ++p;
    while (*p && *p != ' ')
      ++p;
    while (*p == ' ')
      ++p;
    pid_t ppid = static_cast<pid_t>(atol(p));
    all.push_back({pid, ppid});
  }
  closedir(dir);

  std::unordered_set<pid_t> descendants;
  descendants.insert(static_cast<pid_t>(root_pid));
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto &r : all) {
      if (descendants.count(r.pid))
        continue;
      if (descendants.count(r.ppid)) {
        descendants.insert(r.pid);
        changed = true;
      }
    }
  }

  result.reserve(descendants.size());
  for (pid_t d : descendants)
    result.push_back(static_cast<int64_t>(d));
  return result;
}

// -- Cgroup v2 ------------------------------------------------------------

void cgroup_add_pid(const CgroupHandle &h, int64_t pid) {
  if (h.path.empty() || pid <= 0)
    return;
  std::ofstream f(h.path + "/cgroup.procs");
  if (f)
    f << pid;
}

std::vector<int64_t> cgroup_members(const CgroupHandle &h) {
  std::vector<int64_t> result;
  if (h.path.empty())
    return result;
  std::ifstream f(h.path + "/cgroup.procs");
  int64_t pid;
  while (f >> pid)
    result.push_back(pid);
  return result;
}

bool cgroup_is_empty(const CgroupHandle &h) {
  return launch_membership(h) == Membership::Empty;
}

#else  // _WIN32 -- stub implementations (POSIX process/cgroup APIs unavailable)

void dispatch_game_launch(const char *) {}

// Windows stub: the full Windows launch path (USVFS) is ticket Workspace-3br4.
// These stubs satisfy the linker; callers on Windows will get empty/default
// results until the native Windows launch is implemented.

// -- ProcessRunner --

ProcessRunner::ProcessRunner(LaunchParams params) : params_(std::move(params)) {}

LaunchResult ProcessRunner::run() {
  last_result_ = launch_game(params_);
  return last_result_;
}

const LaunchParams &ProcessRunner::params() const {
  return params_;
}

const LaunchResult &ProcessRunner::last_result() const {
  return last_result_;
}

// -- Backward-compatible free function --

static LaunchResult start_game(const LaunchParams &params) {
  Logger::instance().debug("launch_game: Windows stub - launch not yet implemented");
  (void)params;
  return {};
}

// -- Cgroup v2 (Linux-only) --

CgroupHandle create_launch_cgroup(const std::string & /*name*/) {
  return {};
}

void cgroup_add_pid(const CgroupHandle & /*h*/, int64_t /*pid*/) {}

std::vector<int64_t> cgroup_members(const CgroupHandle & /*h*/) {
  return {};
}

bool cgroup_is_empty(const CgroupHandle & /*h*/) {
  return true;
}

bool cgroup_kill(const CgroupHandle & /*h*/) { return false; }

void cgroup_remove(const CgroupHandle & /*h*/) {}

// -- Process group monitoring (Linux-only, /proc-based) --

bool is_process_group_alive(int64_t /*pgid*/) {
  return false;
}

void wait_for_process_group(int64_t /*pgid*/, int /*poll_ms*/) {}

std::vector<int64_t> get_process_descendants(int64_t /*root_pid*/) {
  return {};
}

#endif  // !_WIN32

}  // namespace engine
