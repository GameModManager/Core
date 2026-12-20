#include "engine/deploy/launch/launcher.h"

#include "engine/log/logger.h"
#include "engine/util/debug_env.h"
#include "engine/util/fs_utils.h"
#include "engine/deploy/launch/overlay_launcher.h"
#include "engine/deploy/launch/preload_interceptor.h"
#include "engine/mod/overwrite/overwrite_utils.h"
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
#ifdef GMM_PLATFORM_LINUX
#include "engine/util/process_utils.h"
#include <sys/prctl.h>  // PR_SET_CHILD_SUBREAPER (Linux-only; macOS skips it)
#endif
#ifndef _WIN32
#include <sys/wait.h>
#endif

#ifdef _WIN32
using pid_t = int;
#endif

namespace fs = std::filesystem;

namespace engine {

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

// Returns true when a live game chain (other than ourselves) shares our
// launch cgroup.  Used after the OverlayFS wrapper exits during the grace
// poll: Proton's `waitforexitandrun` hands a Steam game off and exits 0
// while the game's own processes keep running in the launch cgroup.
// Falling back would spawn a SECOND game instance.
static bool game_chain_alive_in_cgroup() {
  std::ifstream f("/proc/self/cgroup");
  std::string line, rel;
  while (std::getline(f, line)) {
    auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    auto slash = line.find(':', colon + 1);
    if (slash == std::string::npos)
      continue;
    rel = line.substr(slash + 1);
    break;
  }
  // Only trust the check when the launch actually joined a GMM cgroup
  // (delegation was available).  Otherwise the ambient cgroup is shared
  // with unrelated processes and would produce a false positive.
  if (rel.find("/gmm-") == std::string::npos)
    return false;

  std::ifstream procs("/sys/fs/cgroup" + rel + "/cgroup.procs");
  int64_t pid;
  while (procs >> pid) {
    if (pid != getpid())
      return true;
  }
  return false;
}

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

// POD-only wire format for the launch result pipe. LaunchResult contains a
// std::string (cgroup_path) whose internal heap pointers are only valid in the
// child's address space after fork(); serializing the whole struct across the
// pipe leaves the parent with garbage pointers, and a later std::string
// assignment operator-deletes memory it never allocated (ASan
// alloc-dealloc-mismatch). Only the trivially copyable fields cross the pipe;
// the parent rebuilds cgroup_path from its own local CgroupHandle.
struct LaunchResultWire {
  int64_t pid           = -1;
  bool overlay_launched = false;
  char error[512]       = {};  // NUL-terminated, truncated; POD so it survives fork
};

// A failed launch result carrying its reason. Logs at error level too, so the
// log and the dialog always say the same thing.
static LaunchResult launch_failure(const std::string &why) {
  Logger::instance().error("Launch failed: " + why);
  LaunchResult r;
  r.error = why;
  return r;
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

LaunchResult launch_game(const LaunchParams &params) {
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

#ifdef GMM_PLATFORM_LINUX
  // HeadlessLauncher reads a normal exit code. Use shell convention for signals.
  const auto exit_code = [](int status) {
    if (WIFEXITED(status))
      return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
  };

  // Create cgroup v2 scope for reliable process tracking.
  // When delegation is available, all game descendants land in this
  // cgroup automatically (fork inherits the parent's cgroup).
  CgroupHandle cgroup;
  {
    std::string cg_name = exec_path.stem().string() + "-" + std::to_string(getpid());
    cgroup              = create_launch_cgroup(cg_name);
  }

  // Fork a subreaper supervisor that claims PR_SET_CHILD_SUBREAPER so
  // orphaned grandchildren (wineserver, steam.exe, REPENTOGONLauncher,
  // etc.) reparent to it instead of PID 1.  This keeps the PPID chain
  // intact for get_process_descendants() and the process-tree display.
  int result_pipe[2];
  // An exec'd game must not keep the pipe open if the reporter dies.
  if (pipe_cloexec(result_pipe) != 0)
    return launch_failure(std::string("Could not create a pipe: ") + std::strerror(errno));

  pid_t supervisor = fork();
  if (supervisor < 0) {
    const std::string why = std::string("Could not fork the launch supervisor: ") +
                            std::strerror(errno);
    close(result_pipe[0]);
    close(result_pipe[1]);
    return launch_failure(why);
  }

  if (supervisor == 0) {
    // ---- subreaper ----
    close(result_pipe[0]);
    prctl(PR_SET_CHILD_SUBREAPER, 1);

    pid_t game = fork();
    if (game < 0)
      _exit(1);

    if (game == 0) {
      // ---- game-launch process ----
      // Join the cgroup BEFORE launching - all future children
      // (overlay clone, proton, steam.exe, etc.) inherit this
      // membership automatically.
      if (!cgroup.path.empty()) {
        std::ofstream(cgroup.path + "/cgroup.procs") << getpid();
      }
      LaunchResult lr = do_launch(params);
      // Never write the full LaunchResult: its std::string (cgroup_path)
      // holds child-heap pointers that are meaningless to the parent.
      // Send only the POD wire fields.
      LaunchResultWire wire;
      wire.pid             = lr.pid;
      wire.overlay_launched = lr.overlay_launched;
      std::strncpy(wire.error, lr.error.c_str(), sizeof(wire.error) - 1);
      const auto *bytes = reinterpret_cast<const char *>(&wire);
      size_t sent = 0;
      while (sent < sizeof(wire)) {
        const ssize_t n = write(result_pipe[1], bytes + sent, sizeof(wire) - sent);
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          _exit(1);
        sent += static_cast<size_t>(n);
      }
      close(result_pipe[1]);
      // Report startup immediately, then wait for the exact native child.
      // A wrapper handoff can return our own PID instead of a waitable child.
      if (!params.is_windows_exe && lr.pid > 0 && lr.pid != getpid()) {
        int status;
        pid_t waited;
        do {
          waited = waitpid(static_cast<pid_t>(lr.pid), &status, 0);
        } while (waited < 0 && errno == EINTR);
        _exit(waited > 0 ? exit_code(status) : 1);
      }
      _exit(0);
    }
    close(result_pipe[1]);

    // Reap-loop: stay alive until no children remain.
    // Because PR_SET_CHILD_SUBREAPER is set, any orphaned
    // grandchildren are reparented here and get reaped.
    // Each reaped child logs its exit status so a game that dies
    // moments after launch leaves a trail (crash signal vs clean
    // exit code) instead of a silent "Watchdog: cgroup empty".
    // raw_append() bypasses the logger mutex + callbacks: this process
    // was forked from a multithreaded Qt app, so taking the mutex here
    // could deadlock on a lock a vanished thread held at fork time.
    int result = params.is_windows_exe ? 0 : 1;
    while (true) {
      int status;
      pid_t p = waitpid(-1, &status, 0);
      if (p < 0) {
        if (errno == EINTR)
          continue;
        _exit(errno == ECHILD ? result : 1);
      }
      // Adopted descendants may outlive the command. Only its launcher
      // supplies the result, and Proton wrappers retain their old behavior.
      if (!params.is_windows_exe && p == game) {
        result = exit_code(status);
        game = -1;
      }
      std::string line;
      if (WIFEXITED(status)) {
        line = "[INF] [supervisor] reaped child " + std::to_string(p) +
               " exited with code " + std::to_string(WEXITSTATUS(status));
      } else if (WIFSIGNALED(status)) {
        line = "[WRN] [supervisor] child " + std::to_string(p) + " killed by signal " +
               std::to_string(WTERMSIG(status));
      } else {
        line = "[INF] [supervisor] reaped child " + std::to_string(p) + " status " +
               std::to_string(status);
      }
      Logger::instance().raw_append(line + "\n");
    }
  }

  // ---- parent (the returned caller) ----
  close(result_pipe[1]);
  LaunchResultWire wire;
  auto *bytes = reinterpret_cast<char *>(&wire);
  size_t received = 0;
  while (received < sizeof(wire)) {
    const ssize_t n = read(result_pipe[0], bytes + received, sizeof(wire) - received);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    received += static_cast<size_t>(n);
  }
  close(result_pipe[0]);

  if (received != sizeof(wire) || wire.pid <= 0) {
    // Even a failed handshake can leave live descendants. No caller will
    // track this supervisor, so reap it without blocking the GUI.
    const auto reap = [supervisor](int options) {
      while (waitpid(supervisor, nullptr, options) < 0 && errno == EINTR) {
      }
    };
    try {
      std::thread(reap, 0).detach();
    } catch (const std::system_error &e) {
      reap(WNOHANG);
      Logger::instance().warn(std::string("Could not start supervisor reaper: ") + e.what());
    }
    if (received != sizeof(wire))
      return launch_failure("The launch process ended before reporting a result.");
    wire.error[sizeof(wire.error) - 1] = '\0';
    LaunchResult failed;
    failed.error = wire.error[0] ? std::string(wire.error)
                                 : std::string("The game could not be started.");
    return failed;
  }

  // Rebuild the full result from the POD wire data + local state:
  // cgroup_path never crosses the pipe (the parent already holds it), and
  // the tracked PID is the subreaper supervisor (existing behavior).
  LaunchResult result;
  result.pid              = static_cast<int64_t>(supervisor);
  result.overlay_launched = wire.overlay_launched;
  result.cgroup_path      = cgroup.path;
  Logger::instance().debug(
      "launch_game spawned supervisor PID " + std::to_string(supervisor) +
      (cgroup.path.empty() ? "" : " (cgroup " + cgroup.path + ")"));
  return result;

#else
  // Non-Linux: launch directly, no subreaper or cgroup needed
  return do_launch(params);
#endif
}

// Core launch logic - extracted so it can run inside the subreaper child
// on Linux. Returns the actual game PID and whether overlay was used.
static LaunchResult do_launch(const LaunchParams &params) {
  Logger::instance().debug("Launching " + params.executable.string());

  auto exec_path = params.executable;
  const fs::path staging =
      params.extra_lowerdirs.empty() ? fs::path() : params.extra_lowerdirs.back();
  if (!check_launch_executable(params.game_dir, staging, exec_path)) {
    return launch_failure("The executable was not found: " + exec_path.string());
  }

  // Launch via the canonical (realpath) spelling so the game's own argv /
  // wine Z: path matches the overlay mountpoint.  The overlay is mounted at
  // the realpath of game_dir (mount() resolves symlinks), but the instance
  // path commonly goes through ~/.steam/steam -> ~/.local/share/Steam.  A
  // walk that crosses that symlink does not enter the namespace-local
  // overlay mount, so the game would silently see the pristine game dir
  // with no mods.  Realpath both so both spellings agree.
  std::error_code ec;
  auto canonical = fs::canonical(exec_path, ec);
  if (!ec)
    exec_path = canonical;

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

  const bool requires_save_mount =
      !params.bind_mount_source.empty() || !params.bind_mount_target.empty();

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
            params.bind_mount_source, params.bind_mount_target, work_dir);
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
          params.bind_mount_source, params.bind_mount_target, work_dir);
    }

    if (pid > 0) {
      Logger::instance().debug("Launched inside OverlayFS overlay. All writes go to " +
                               capture_dir.string());
      // The overlay child's stderr (wine/proton errors) is captured to
      // the instance cache when GMM_DEBUG is off - point at it now so a
      // crash AFTER the 2s grace poll still leaves a trace to read.
      if (params.is_windows_exe) {
        Logger::instance().debug(
            "Game stderr will be captured at " +
            (capture_dir.parent_path() / "cache" / ".gmm_overlay_stderr.log").string());
      }
      return {pid, true};
    }

    // The Proton wrapper (`proton waitforexitandrun <game>`) can exit 0
    // during the grace poll after handing the game off to Steam, while the
    // game's own processes keep running in the launch cgroup. Falling back
    // would start a SECOND game instance (double-launch). If the game chain
    // is still alive in the cgroup, treat the overlay attempt as a success.
    if (game_chain_alive_in_cgroup()) {
      Logger::instance().debug(
          "OverlayFS wrapper exited but game processes remain in the launch "
          "cgroup - treating as launched (no fallback, avoiding "
          "double-launch)");
      return {getpid(), true};
    }
    if (requires_merged_view)
      return launch_failure("OverlayFS could not start the game with the staged mods.");
    if (requires_save_mount)
      return launch_failure("OverlayFS could not start the game with local saves.");
    Logger::instance().error("OverlayFS launcher returned failure, falling back");
  } else if (params.use_overlay) {
    if (requires_merged_view)
      return launch_failure("OverlayFS is unavailable and is required for the staged mods.");
    Logger::instance().warn("OverlayFS not supported for this filesystem, skipping");
  }

  // Priority 2: LD_PRELOAD - intercepts libc calls (native binaries only).
  // Overlay games only: it redirects writes into capture_dir, and direct-mode
  // games must write straight to game_dir.
  if (pid <= 0 && !params.is_windows_exe && params.use_overlay && !requires_save_mount) {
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

  if (requires_save_mount)
    return launch_failure("Cannot launch without the requested local saves mount.");

  // Fallback: standard runtime launch + post-hoc capture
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
      if (params.platform) {
        const auto runner = ProtonRuntime::find_proton_binary(
            params.platform, params.steam_appid, params.proton_runner);
        if (!runner.empty())
          Logger::instance().debug("ProtonRuntime: selected runner " + runner.string());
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
  }

  return {pid, false};
}

void capture_overwrite(const fs::path &game_dir, const fs::path &overwrite_dir,
                       fs::file_time_type capture_time, bool case_insensitive) {
  if (game_dir.empty() || overwrite_dir.empty())
    return;

  try {
    std::error_code ec;
    if (!fs::exists(overwrite_dir))
      fs::create_directories(overwrite_dir, ec);

    std::vector<std::string> captured;

    // Walk game_dir and capture files written since capture_time
    {
      fs::recursive_directory_iterator it(
          game_dir, fs::directory_options::skip_permission_denied, ec);
      auto end = fs::recursive_directory_iterator();
      while (it != end && !ec) {
        auto &entry = *it;
        if (entry.is_regular_file() && !entry.is_symlink()) {
          auto ft = entry.last_write_time(ec);
          if (!ec && ft >= capture_time) {
            auto ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext != ".tmp" && ext != ".temp" && ext != ".bak") {
              auto rel = fs::relative(entry.path(), game_dir, ec);
              if (!ec) {
                auto dest = overwrite_dir / rel;
                fs::create_directories(dest.parent_path(), ec);
                fs::copy_file(entry.path(), dest, fs::copy_options::overwrite_existing,
                              ec);
                if (!ec) {
                  captured.push_back(rel.string());
                }
              }
            }
          }
          ec.clear();
        }
        it.increment(ec);
        if (ec) {
          ec.clear();
          it = fs::recursive_directory_iterator(
              game_dir, fs::directory_options::skip_permission_denied, ec);
        }
      }
    }

    // Clean up empty directories
    bool any_removed = true;
    while (any_removed) {
      any_removed = false;
      fs::recursive_directory_iterator it(
          game_dir, fs::directory_options::skip_permission_denied, ec);
      auto end = fs::recursive_directory_iterator();
      while (it != end && !ec) {
        auto &entry = *it;
        if (entry.is_directory() && !entry.is_symlink()) {
          auto dir = entry.path();
          if (fs::is_empty(dir, ec) && !ec) {
            fs::remove(dir, ec);
            if (!ec)
              any_removed = true;
          }
          ec.clear();
        }
        it.increment(ec);
        if (ec) {
          ec.clear();
          it = fs::recursive_directory_iterator(
              game_dir, fs::directory_options::skip_permission_denied, ec);
        }
      }
    }

    // The game's raw writes can split one logical directory across two
    // casings ("Meshes" + "meshes" - the overlay upperdir is case-sensitive
    // but Windows games resolve paths case-insensitively). Fold CI-equal
    // directories back together so Overwrite follows the same rule the
    // deploy and conflict registry use.
    if (case_insensitive && normalize_overwrite_casing(overwrite_dir) > 0) {
      Logger::instance().debug("Overwrite capture: merged case-insensitive directory "
                               "duplicates in Overwrite");
    }

    if (!captured.empty()) {
      Logger::instance().debug("Overwrite capture: " + std::to_string(captured.size()) +
                               " file(s) moved to Overwrite after process exit");
    }
  } catch (const std::exception &e) {
    Logger::instance().error("Overwrite capture failed: " + std::string(e.what()));
  }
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

CgroupHandle create_launch_cgroup(const std::string &name) {
  CgroupHandle h;
  std::string uid = std::to_string(getuid());
  std::error_code ec;

  // Try user@.service/app.slice/ (systemd >= 244 delegates this subtree)
  fs::path base = "/sys/fs/cgroup/user.slice/user-" + uid + ".slice/user@" + uid +
                  ".service/app.slice";
  fs::create_directories(base, ec);
  ec = {};

  fs::path cg = base / ("gmm-" + name);
  if (fs::create_directory(cg, ec) || !ec) {
    h.path = cg.string();
    return h;
  }

  // Fallback: directly under user@.service/ (some distros omit app.slice)
  base = "/sys/fs/cgroup/user.slice/user-" + uid + ".slice/user@" + uid + ".service";
  cg   = base / ("gmm-" + name);
  ec   = {};
  if (fs::create_directory(cg, ec) || !ec) {
    h.path = cg.string();
    return h;
  }

  return h;
}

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
  if (h.path.empty())
    return true;
  std::ifstream f(h.path + "/cgroup.procs");
  return f.peek() == std::ifstream::traits_type::eof();
}

void cgroup_kill(const CgroupHandle &h) {
  if (h.path.empty())
    return;
  std::ofstream f(h.path + "/cgroup.kill");
  if (f)
    f << "1";
}

void cgroup_remove(const CgroupHandle &h) {
  if (h.path.empty())
    return;
  // fs::remove (rmdir) on the cgroup directory itself - recursive delete
  // (remove_all) is wrong here: cgroup control files can't be unlinked
  // (EPERM), while rmdir on an empty v2 cgroup works.
  std::error_code ec;
  fs::remove(h.path, ec);
}

#else  // _WIN32 -- stub implementations (POSIX process/cgroup APIs unavailable)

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

LaunchResult launch_game(const LaunchParams &params) {
  Logger::instance().debug("launch_game: Windows stub - launch not yet implemented");
  (void)params;
  return {};
}

// -- Overwrite capture (cross-platform std::filesystem, but cgroup path unused on
// Windows) --

void capture_overwrite(const fs::path & /*game_dir*/,
                       const fs::path & /*overwrite_dir*/,
                       fs::file_time_type /*capture_time*/, bool /*case_insensitive*/) {
  // No-op on Windows until the Windows launch path is implemented.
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

void cgroup_kill(const CgroupHandle & /*h*/) {}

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
