#include "engine/deploy/launch/overlay_launcher.h"

#include "engine/util/debug_env.h"
#include "engine/util/fs_utils.h"
#include "engine/log/logger.h"
#include "platform/platform.h"

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <deque>
#include <sstream>
#include <limits.h>
#include <string>
#include <vector>
#include <system_error>

namespace engine {

int64_t OverlayFsLauncher::launch(
    const std::filesystem::path &executable, const std::filesystem::path &game_dir,
    const std::filesystem::path &upper_dir, const std::vector<std::string> &args,
    const std::vector<std::filesystem::path> &extra_lowerdirs,
    const std::vector<BindMount> &bind_mounts, const std::filesystem::path &cwd) {
  return launch(executable, game_dir, upper_dir, args, extra_lowerdirs,
                bind_mounts, cwd, {});
}

}  // namespace engine

#ifdef _WIN32
using pid_t = int;
using uid_t = int;
using gid_t = int;
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <sys/xattr.h>

namespace engine {

namespace {

// Walk `dir` removing whiteouts and clearing markers. The dir is unmounted and
// ours; symlinks are inspected with lstat and never followed or descended.
std::size_t strip_dir(const std::filesystem::path &dir) {
  std::size_t removed = 0;
  for (const char *marker : {"user.overlay.opaque", "user.overlay.redirect"})
    if (lremovexattr(dir.c_str(), marker) == 0)
      ++removed;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    struct stat st{};
    if (lstat(it->path().c_str(), &st) != 0)
      continue;
    if (S_ISCHR(st.st_mode) && st.st_rdev == 0) {
      if (unlink(it->path().c_str()) == 0)
        ++removed;
    } else if (S_ISDIR(st.st_mode)) {
      removed += strip_dir(it->path());
    }
  }
  return removed;
}

}  // namespace

std::size_t OverlayFsLauncher::strip_markers(const std::filesystem::path &upper_dir) {
  if (upper_dir.empty())
    return 0;
  const auto removed = strip_dir(upper_dir);
  if (removed)
    Logger::instance().info("Overlay: removed " + std::to_string(removed) +
                            " whiteout/opaque marker(s) from " + upper_dir.string());
  return removed;
}

static void log_overlay_stderr_tail(const std::filesystem::path &path) {
  constexpr std::streamoff max_bytes = 16 * 1024;
  constexpr size_t max_lines = 32;
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  const std::streamoff size = file.tellg();
  if (size <= 0)
    return;

  // Read one extra byte to detect a line starting exactly at the boundary.
  const auto start = size > max_bytes ? size - max_bytes - 1 : 0;
  std::string tail(size - start, '\0');
  if (!file.seekg(start) || !file.read(tail.data(), size - start))
    return;

  std::istringstream input(tail);
  std::string line;
  if (size > max_bytes)
    std::getline(input, line);  // Discard the leading fragment.
  std::deque<std::string> lines;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty())
      continue;
    if (lines.size() == max_lines)
      lines.pop_front();
    lines.push_back(line);
  }
  for (const auto &entry : lines)
    Logger::instance().warn("[game] " + entry);
}

bool OverlayFsLauncher::is_supported(const std::filesystem::path &upper_dir) {
  auto probe_stderr_debug = [](const std::string &message) {
    if (gmm_debug_enabled())
      std::fprintf(stderr, "[GMM DBG] %s\n", message.c_str());
  };
  Logger::instance().debug("Overlay probe: starting support check");
  probe_stderr_debug("Overlay probe: starting support check");
  // 1. Kernel must support overlay filesystem
  std::ifstream fs("/proc/filesystems");
  if (!fs.is_open()) {
    Logger::instance().warn("Overlay: cannot open /proc/filesystems");
    return false;
  }
  std::string line;
  bool has_overlay = false;
  while (std::getline(fs, line)) {
    if (line.find("overlay") != std::string::npos) {
      has_overlay = true;
      break;
    }
  }
  if (!has_overlay) {
    Logger::instance().warn("Overlay: 'overlay' not found in /proc/filesystems");
    return false;
  }
  Logger::instance().debug("Overlay probe: overlay appears in /proc/filesystems");

  // 2. Kernel >= 5.11 for unprivileged overlay with userxattr
  std::ifstream ver("/proc/version");
  if (!ver.is_open()) {
    Logger::instance().warn("Overlay: cannot open /proc/version");
    return false;
  }
  std::getline(ver, line);
  ver.close();

  auto dot1 = line.find('.');
  if (dot1 == std::string::npos) {
    Logger::instance().warn("Overlay: can't parse kernel version");
    return false;
  }
  auto space_before = line.rfind(' ', dot1);
  if (space_before == std::string::npos) {
    Logger::instance().warn("Overlay: can't find version number start");
    return false;
  }
  int major = std::atoi(line.substr(space_before + 1, dot1 - space_before - 1).c_str());
  Logger::instance().debug("Overlay probe: detected kernel major=" +
                           std::to_string(major));
  if (major < 5) {
    Logger::instance().warn("Overlay: kernel major " + std::to_string(major) + " < 5");
    return false;
  }

  if (major == 5) {
    auto dot2 = line.find('.', dot1 + 1);
    if (dot2 == std::string::npos) {
      Logger::instance().warn("Overlay: can't parse kernel minor version");
      return false;
    }
    int minor = std::atoi(line.substr(dot1 + 1, dot2 - dot1 - 1).c_str());
    Logger::instance().debug("Overlay probe: detected kernel minor=" +
                             std::to_string(minor));
    if (minor < 11) {
      Logger::instance().warn("Overlay: kernel " + std::to_string(major) + "." +
                              std::to_string(minor) + " < 5.11");
      return false;
    }
  }

  // 3. If upper_dir is given, probe that the filesystem supports user xattrs
  if (!upper_dir.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(upper_dir, ec);
    auto probe = upper_dir / ".gmm_xattr_probe";
    {
      std::ofstream ofs(probe.string());
      ofs << "x";
    }
    int ret = setxattr(probe.string().c_str(), "user.gmm.test", "1", 1, 0);
    Logger::instance().debug(
        "Overlay probe: user xattr check for " + upper_dir.string() + " returned " +
        std::to_string(ret) +
        (ret == 0 ? "" : " errno=" + std::string(strerror(errno))));
    probe_stderr_debug("Overlay probe: user xattr check for " + upper_dir.string() +
                       " returned " + std::to_string(ret) +
                       (ret == 0 ? "" : " errno=" + std::string(strerror(errno))));
    std::filesystem::remove(probe, ec);
    if (ret != 0) {
      Logger::instance().warn(
          "Overlay: filesystem at " + upper_dir.string() +
          " does NOT support user xattr (errno=" + std::to_string(errno) +
          "). OverlayFS unavailable on this filesystem.");
      return false;
    }
  }

  // Probe with util-linux's unshare helper instead of manually recreating
  // uid/gid mapping inside the forked child. Writing uid_map from the child
  // can be refused even when unshare -Urnm works because the mapping must be
  // established through the namespace helper/parent process.
  int result_pipe[2];
  if (pipe(result_pipe) != 0) {
    Logger::instance().warn("Overlay probe: cannot create diagnostic pipe: " +
                            std::string(strerror(errno)));
    return false;
  }
  char lower_template[] = "/tmp/gmm-overlay-lower-XXXXXX";
  char upper_template[] = "/tmp/gmm-overlay-upper-XXXXXX";
  char work_template[]  = "/tmp/gmm-overlay-work-XXXXXX";
  char merge_template[] = "/tmp/gmm-overlay-merge-XXXXXX";
  char *lower           = mkdtemp(lower_template);
  char *upper           = mkdtemp(upper_template);
  char *work            = mkdtemp(work_template);
  char *merge           = mkdtemp(merge_template);
  if (!lower || !upper || !work || !merge) {
    close(result_pipe[0]);
    close(result_pipe[1]);
    if (lower)
      rmdir(lower_template);
    if (upper)
      rmdir(upper_template);
    if (work)
      rmdir(work_template);
    if (merge)
      rmdir(merge_template);
    Logger::instance().warn("Overlay probe: cannot create throwaway directories: " +
                            std::string(strerror(errno)));
    return false;
  }
  const std::string data = std::string("lowerdir=") + lower_template +
                           ",upperdir=" + upper_template + ",workdir=" +
                           work_template + ",userxattr";
  pid_t probe = fork();
  if (probe == 0) {
    close(result_pipe[0]);
    auto report_probe_failure = [result_pipe](int stage) {
      int result[2] = {stage, errno};
      (void)write(result_pipe[1], result, sizeof(result));
      close(result_pipe[1]);
    };
    execlp("unshare", "unshare", "-Urnm", "mount", "-t", "overlay", "overlay",
           merge_template, "-o", data.c_str(), nullptr);
    report_probe_failure(1);
    _exit(127);
  }
  if (probe > 0) {
    close(result_pipe[1]);
    int status    = 0;
    int result[2] = {0, 0};
    ssize_t got   = read(result_pipe[0], result, sizeof(result));
    close(result_pipe[0]);
    if (waitpid(probe, &status, 0) != probe || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      rmdir(merge_template);
      rmdir(upper_template);
      rmdir(work_template);
      rmdir(lower_template);
      const char *stage_name = "unknown";
      if (got == sizeof(result)) {
        if (result[0] == 1)
          stage_name = "unshare(CLONE_NEWUSER|CLONE_NEWNS)";
        else if (result[0] == 2)
          stage_name = "namespace uid/gid mapping or private mount";
        else if (result[0] == 5)
          stage_name = "setgroups(/proc/self/setgroups)";
        else if (result[0] == 6)
          stage_name = "uid_map mapping";
        else if (result[0] == 7)
          stage_name = "gid_map mapping";
        else if (result[0] == 8)
          stage_name = "private mount propagation setup";
        else if (result[0] == 3)
          stage_name = "throwaway directory creation";
        else if (result[0] == 4)
          stage_name = "throwaway overlay mount";
      }
      if (got == sizeof(result)) {
        Logger::instance().warn(
            "Overlay: cannot create an unprivileged user/mount namespace - failed at " +
            std::string(stage_name) + " (errno=" + std::to_string(result[1]) + ": " +
            std::string(strerror(result[1])) + ")");
        probe_stderr_debug(
            "Overlay: cannot create an unprivileged user/mount namespace - failed at " +
            std::string(stage_name) + " (errno=" + std::to_string(result[1]) + ": " +
            std::string(strerror(result[1])) + ")");
      } else {
        Logger::instance().warn(
            "Overlay: cannot create an unprivileged user/mount namespace");
        probe_stderr_debug("Overlay: cannot create an unprivileged user/mount "
                           "namespace (no diagnostic result)");
      }
      return false;
    }
    Logger::instance().debug("Overlay probe: unshare, uid/gid mapping, private mount, "
                             "and throwaway overlay mount succeeded");
    probe_stderr_debug("Overlay probe: unshare, uid/gid mapping, private mount, and "
                       "throwaway overlay mount succeeded");
  } else {
    close(result_pipe[0]);
    close(result_pipe[1]);
    Logger::instance().warn("Overlay: failed to fork the support probe");
    return false;
  }

  return true;
}

int64_t OverlayFsLauncher::launch(
    const std::filesystem::path &executable, const std::filesystem::path &game_dir,
    const std::filesystem::path &upper_dir, const std::vector<std::string> &args,
    const std::vector<std::filesystem::path> &extra_lowerdirs,
    const std::vector<BindMount> &bind_mounts, const std::filesystem::path &cwd,
    const std::filesystem::path &cache_dir) {
  Logger::instance().debug(
      "OverlayFsLauncher::launch() executable=" + executable.string() +
      " game_dir=" + game_dir.string() + " upper_dir=" + upper_dir.string());

  if (!args.empty() && !extra_lowerdirs.empty()) {
    std::string dirs_log;
    for (auto &d : extra_lowerdirs) {
      if (!dirs_log.empty())
        dirs_log += ", ";
      dirs_log += d.string();
    }
    Logger::instance().debug("Overlay: " + std::to_string(extra_lowerdirs.size()) +
                             " extra lowerdir(s): " + dirs_log);
  }

  // Merged-view-aware gate. The executable may be physical (native game
  // file, the Proton binary for .exe entries), or it may be a merged-view
  // path that only resolves once the overlay is mounted over game_dir (a
  // mod-provided native executable, e.g. a root-override loader or a
  // Data-scoped tool). The child mounts BEFORE execv, so a staging-reachable
  // path resolves there; the gate only rejects what the overlay can never
  // provide. Directories (a mod's bin/ folder) are rejected up front too -
  // execv'ing them would otherwise fail cryptically inside the child.
  const std::filesystem::path staging =
      extra_lowerdirs.empty() ? std::filesystem::path() : extra_lowerdirs.back();
  if (!merged_view_executable_reachable(game_dir, staging, executable)) {
    Logger::instance().error("Overlay: executable not reachable as a regular file "
                             "in merged view: " +
                             executable.string());
    return -1;
  }
  {
    std::error_code dir_ec;
    if (!std::filesystem::is_directory(game_dir, dir_ec)) {
      Logger::instance().error("Overlay: game_dir not found: " + game_dir.string());
      return -1;
    }
    for (const auto &d : extra_lowerdirs) {
      if (!std::filesystem::is_directory(d, dir_ec) ||
          ::access(d.c_str(), R_OK | X_OK) != 0) {
        Logger::instance().error("Overlay: extra lowerdir missing or unreadable: " +
                                 d.string());
        return -1;
      }
    }
  }

  std::error_code ec;
  std::filesystem::create_directories(upper_dir, ec);
  if (ec) {
    Logger::instance().error("Overlay: failed to create upper_dir " +
                             upper_dir.string() + ": " + ec.message());
    return -1;
  }

  auto work_dir = upper_dir.parent_path() / ".gmm_overlay_work";
  std::filesystem::create_directories(work_dir, ec);
  if (ec) {
    Logger::instance().error("Overlay: failed to create work_dir " + work_dir.string() +
                             ": " + ec.message());
    return -1;
  }
  auto mount_point = work_dir / "mount";
  std::filesystem::create_directories(mount_point, ec);
  if (ec) {
    Logger::instance().error("Overlay: failed to create mount_point " +
                             mount_point.string() + ": " + ec.message());
    return -1;
  }
  auto overlay_work = work_dir / "overlay_work";
  std::filesystem::create_directories(overlay_work, ec);
  if (ec) {
    Logger::instance().error("Overlay: failed to create overlay_work " +
                             overlay_work.string() + ": " + ec.message());
    return -1;
  }
  std::filesystem::path orig_dir;
  if (!extra_lowerdirs.empty()) {
    orig_dir = work_dir / "orig_game";
    std::filesystem::create_directories(orig_dir, ec);
    if (ec) {
      Logger::instance().error("Overlay: failed to create orig_game dir " +
                               orig_dir.string() + ": " + ec.message());
      return -1;
    }
  }

  Logger::instance().debug("Overlay: work_dir=" + work_dir.string() +
                           " mount_point=" + mount_point.string());

  // Ensure executable permission (same as NativeRuntime). Only applies to
  // physically present executables: merged-view-only paths (e.g. a deployed
  // tool) resolve through the overlay, and the deploy already sets the exec
  // bit on staged copies. fs::status() without an error_code would THROW for
  // a merged-only path, so probe with one.
  {
    std::error_code perm_ec;
    auto st = std::filesystem::status(executable, perm_ec);
    if (!perm_ec) {
      auto perms = st.permissions();
      if ((perms & std::filesystem::perms::owner_exec) ==
          std::filesystem::perms::none) {
        std::filesystem::permissions(executable,
                                     perms | std::filesystem::perms::owner_exec |
                                         std::filesystem::perms::group_exec |
                                         std::filesystem::perms::others_exec,
                                     ec);
      }
    }
  }

  // Collect paths, mount strings, argv and outer UID/GID in the parent BEFORE
  // clone() so the clone child runs zero heap allocations, locks, or locale-
  // dependent libc calls in a multithreaded Qt process.
  // UID/GID MUST be captured before clone() - calling getuid() inside the
  // new user namespace returns 65534 (nobody) because no mapping exists yet.
  const uid_t outer_uid         = getuid();
  const gid_t outer_gid         = getgid();
  const std::string uid_map_str = "0 " + std::to_string(outer_uid) + " 1";
  const std::string gid_map_str = "0 " + std::to_string(outer_gid) + " 1";

  auto escape_overlay_value = [](const std::string &value) {
    std::string escaped;
    escaped.reserve(value.size());
    for (char c : value) {
      if (c == '\\' || c == ':' || c == ',')
        escaped.push_back('\\');
      escaped.push_back(c);
    }
    return escaped;
  };

  std::string lowerdir_str;
  if (!extra_lowerdirs.empty()) {
    for (size_t i = 0; i < extra_lowerdirs.size(); ++i) {
      if (i > 0)
        lowerdir_str += ":";
      lowerdir_str += escape_overlay_value(extra_lowerdirs[i].string());
    }
    lowerdir_str += ":" + escape_overlay_value(orig_dir.string());
  } else {
    lowerdir_str = escape_overlay_value(game_dir.string());
  }
  const std::string overlay_data_str =
      "lowerdir=" + lowerdir_str +
      ",upperdir=" + escape_overlay_value(upper_dir.string()) +
      ",workdir=" + escape_overlay_value(overlay_work.string()) + ",userxattr";

  const std::string executable_str  = executable.string();
  const std::string game_dir_str    = game_dir.string();
  const std::string mount_point_str = mount_point.string();
  const std::string orig_dir_str    = orig_dir.string();
  // Flat NULL-terminated source,target,... list for the allocation-free child.
  // File targets must exist to be bind-mounted over, so reserve them here in
  // the parent, never in the child.
  std::vector<std::string> bind_storage;
  for (const auto &bind : bind_mounts) {
    std::error_code bind_ec;
    if (std::filesystem::is_regular_file(bind.source, bind_ec) &&
        !std::filesystem::exists(bind.target, bind_ec)) {
      std::filesystem::create_directories(bind.target.parent_path(), bind_ec);
      std::ofstream(bind.target, std::ios::app).close();
    }
    bind_storage.push_back(bind.source.string());
    bind_storage.push_back(bind.target.string());
  }
  std::vector<const char *> bind_argv;
  for (const auto &s : bind_storage)
    bind_argv.push_back(s.c_str());
  bind_argv.push_back(nullptr);
  const std::string cwd_str         = cwd.empty() ? game_dir_str : cwd.string();
  const bool is_wrapper             = !args.empty() && args.front() == executable_str;

  std::vector<std::string> exec_args_storage;
  if (is_wrapper) {
    exec_args_storage = args;
  } else {
    exec_args_storage.reserve(args.size() + 1);
    exec_args_storage.push_back(executable_str);
    exec_args_storage.insert(exec_args_storage.end(), args.begin(), args.end());
  }
  std::vector<char *> exec_argv;
  exec_argv.reserve(exec_args_storage.size() + 1);
  for (const auto &s : exec_args_storage)
    exec_argv.push_back(const_cast<char *>(s.c_str()));
  exec_argv.push_back(nullptr);

  std::vector<char *> sh_argv;
  if (!is_wrapper) {
    sh_argv.reserve(exec_args_storage.size() + 2);
    sh_argv.push_back(const_cast<char *>("sh"));
    for (const auto &s : exec_args_storage)
      sh_argv.push_back(const_cast<char *>(s.c_str()));
    sh_argv.push_back(nullptr);
  }

  // Open the stderr log file in the PARENT's namespace (before clone), so
  // the child inherits the fd and can dup2 it regardless of mount namespace.
  // GMM-owned artifacts go into the instance cache, never into Overwrite.
  const auto cache = cache_dir.empty() ? upper_dir.parent_path() / "cache" : cache_dir;
  const auto log_path = cache / ".gmm_overlay_stderr.log";
  std::filesystem::create_directories(cache, ec);
  OverlayLaunchArgs ca{game_dir_str.c_str(),
                       mount_point_str.c_str(),
                       orig_dir_str.c_str(),
                       overlay_data_str.c_str(),
                       bind_argv.data(),
                       cwd_str.c_str(),
                       uid_map_str.c_str(),
                       uid_map_str.size(),
                       gid_map_str.c_str(),
                       gid_map_str.size(),
                       exec_argv.data(),
                       sh_argv.empty() ? nullptr : sh_argv.data(),
                       !extra_lowerdirs.empty(),
                       is_wrapper};
  int code = 0;
  bool capturing = false;
  const auto pid = spawn_overlay(ca, log_path, code, capturing);
  if (!capturing)
    Logger::instance().warn("Overlay: cannot capture stderr at " + log_path.string());
  else
    Logger::instance().debug("Overlay: capturing stderr at " + log_path.string());
  if (pid < 0) {
    std::string reason;
    switch (code) {
    case -1:
      reason = "could not prepare or clone the overlay process";
      break;
    case 17:
      reason = "stderr redirection failed";
      break;
    case 18:
      reason = "bind mount for profile files or local saves failed";
      break;
    case 6:
      reason = "open(/proc/self/uid_map) failed";
      break;
    case 7:
      reason = "open(/proc/self/gid_map) failed";
      break;
    case 8:
      reason = "mount(MS_PRIVATE) failed";
      break;
    case 12:
      reason = "write(/proc/self/setgroups) failed";
      break;
    case 13:
      reason = "write(/proc/self/uid_map) failed";
      break;
    case 14:
      reason = "write(/proc/self/gid_map) failed";
      break;
    case 9:
      reason = "mount(overlay) failed";
      break;
    case 10:
      reason = "mount(bind overlay over game_dir) failed";
      break;
    case 11:
      reason = "exec failed";
      break;
    case 16:
      reason = "mount(bind original game_dir to work directory) failed";
      break;
    default:
      reason = "unknown exit code";
      break;
    }
    Logger::instance().warn("Overlay: child exited during setup, code=" +
                            std::to_string(code) + " (" + reason + ")");
    if (capturing)
      log_overlay_stderr_tail(log_path);
    return -1;
  }

  // An uncertain handoff must never launch a second copy.
  if (code < 0)
    Logger::instance().warn("Overlay: could not read child setup status");
  Logger::instance().debug("Overlay: tracking child PID " + std::to_string(pid));
  return static_cast<int64_t>(pid);
}

bool OverlayFsLauncher::has_exited(int64_t pid) {
  if (pid <= 0)
    return true;
  int status;
  pid_t result = waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
  if (result == pid) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    Logger::instance().debug("Overlay: child " + std::to_string(pid) +
                             " exited with code " + std::to_string(code));
    return true;
  }
  if (result == 0)
    return false;
  return true;
}

}  // namespace engine

#else  // _WIN32 -- stub implementations (OverlayFS is Linux-only)

namespace engine {

std::size_t OverlayFsLauncher::strip_markers(const std::filesystem::path & /*upper_dir*/) {
  return 0;
}

bool OverlayFsLauncher::is_supported(const std::filesystem::path & /*upper_dir*/) {
  return false;  // OverlayFS is Linux-only
}

int64_t OverlayFsLauncher::launch(
    const std::filesystem::path & /*executable*/,
    const std::filesystem::path & /*game_dir*/,
    const std::filesystem::path & /*upper_dir*/,
    const std::vector<std::string> & /*args*/,
    const std::vector<std::filesystem::path> & /*extra_lowerdirs*/,
    const std::vector<BindMount> & /*bind_mounts*/,
    const std::filesystem::path & /*cwd*/,
    const std::filesystem::path & /*cache_dir*/) {
  return -1;  // OverlayFS is Linux-only
}

bool OverlayFsLauncher::has_exited(int64_t /*pid*/) {
  return true;  // No process tracking on Windows stub
}

}  // namespace engine

#endif  // !_WIN32
