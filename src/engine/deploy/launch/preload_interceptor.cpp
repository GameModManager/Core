#include "engine/deploy/launch/preload_interceptor.h"

#include "engine/util/debug_env.h"
#include "engine/log/logger.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
using pid_t = int;
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace engine {

static std::filesystem::path find_so() {
  std::error_code ec;
  std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", ec);
  std::vector<std::filesystem::path> candidates;
  if (!ec) {
    const auto dir = self.parent_path();
    candidates.push_back(dir / "libgmm_overlay_intercept.so");
    candidates.push_back(dir.parent_path() / "lib" / "libgmm_overlay_intercept.so");
    candidates.push_back(dir.parent_path() / "lib64" / "libgmm_overlay_intercept.so");
  } else {
    Logger::instance().warn("Preload: cannot read /proc/self/exe: " + ec.message());
  }

  candidates.emplace_back("/usr/lib/gamemodmanager/libgmm_overlay_intercept.so");
  candidates.emplace_back("/usr/lib64/gamemodmanager/libgmm_overlay_intercept.so");
  candidates.emplace_back("/usr/local/lib/gamemodmanager/libgmm_overlay_intercept.so");
  candidates.emplace_back("/app/lib/libgmm_overlay_intercept.so");
  candidates.emplace_back("/app/lib/gamemodmanager/libgmm_overlay_intercept.so");

  for (const auto &candidate : candidates) {
    if (std::filesystem::is_regular_file(candidate, ec)) {
      Logger::instance().debug("Preload: found .so at " + candidate.string());
      return candidate;
    }
  }

  Logger::instance().warn("Preload: .so not found in binary or install lib dirs");
  return {};
}

bool PreloadInterceptor::is_supported() {
  bool supported = !so_path().empty();
  Logger::instance().debug("PreloadInterceptor::is_supported() = " +
                           std::string(supported ? "true" : "false"));
  return supported;
}

std::filesystem::path PreloadInterceptor::so_path() {
  static const auto cached = find_so();
  return cached;
}

int64_t PreloadInterceptor::launch(const std::filesystem::path &executable,
                                   const std::filesystem::path &game_dir,
                                   const std::filesystem::path &overwrite_dir,
                                   const std::vector<std::string> &args,
                                   const std::filesystem::path &cwd) {
  Logger::instance().debug(
      "PreloadInterceptor::launch() executable=" + executable.string() +
      " game_dir=" + game_dir.string() + " overwrite_dir=" + overwrite_dir.string());

  if (!is_supported()) {
    Logger::instance().error("Preload: not supported (.so not found)");
    return -1;
  }
  {
    std::error_code check_ec;
    if (!std::filesystem::exists(executable, check_ec)) {
      Logger::instance().error("Preload: executable not found: " + executable.string());
      return -1;
    }
    if (!std::filesystem::is_directory(game_dir, check_ec)) {
      Logger::instance().error("Preload: game_dir not found: " + game_dir.string());
      return -1;
    }
  }

  auto so                  = so_path();
  auto exe_str             = executable.string();
  auto game_str            = game_dir.string();
  auto overwrite_str       = overwrite_dir.string();
  auto cwd_str             = cwd.empty() ? game_str : cwd.string();
  const bool debug_enabled = gmm_debug_enabled();

  // Ensure executable permission (same as NativeRuntime)
  std::error_code ec;
  auto st = std::filesystem::status(executable, ec);
  if (!ec) {
    auto perms = st.permissions();
    if ((perms & std::filesystem::perms::owner_exec) == std::filesystem::perms::none) {
      std::filesystem::permissions(executable,
                                   perms | std::filesystem::perms::owner_exec |
                                       std::filesystem::perms::group_exec |
                                       std::filesystem::perms::others_exec,
                                   ec);
    }
  }

  // Build argv, sh_argv, and envp in the parent BEFORE fork() so the child
  // executes zero heap allocations, locks, or Logger calls between fork() and
  // execve().
  std::vector<std::string> argv_storage;
  argv_storage.reserve(args.size() + 1);
  argv_storage.push_back(exe_str);
  for (const auto &a : args)
    argv_storage.push_back(a);

  std::vector<char *> argv;
  argv.reserve(argv_storage.size() + 1);
  for (const auto &s : argv_storage)
    argv.push_back(const_cast<char *>(s.c_str()));
  argv.push_back(nullptr);

  std::vector<char *> sh_argv;
  sh_argv.reserve(argv_storage.size() + 2);
  sh_argv.push_back(const_cast<char *>("sh"));
  for (const auto &s : argv_storage)
    sh_argv.push_back(const_cast<char *>(s.c_str()));
  sh_argv.push_back(nullptr);

  std::vector<std::string> env_storage;
  std::string cur_preload;
  if (environ) {
    for (char **ep = environ; *ep != nullptr; ++ep) {
      const char *entry = *ep;
      if (std::strncmp(entry, "GMM_GAME_DIR=", 13) == 0 ||
          std::strncmp(entry, "GMM_OVERWRITE_DIR=", 18) == 0) {
        continue;
      }
      if (std::strncmp(entry, "LD_PRELOAD=", 11) == 0) {
        cur_preload = entry + 11;
        continue;
      }
      env_storage.emplace_back(entry);
    }
  }

  std::string new_preload = so.string();
  if (!cur_preload.empty()) {
    new_preload += ":";
    new_preload += cur_preload;
  }
  env_storage.emplace_back("GMM_GAME_DIR=" + game_str);
  env_storage.emplace_back("GMM_OVERWRITE_DIR=" + overwrite_str);
  env_storage.emplace_back("LD_PRELOAD=" + new_preload);

  std::vector<char *> envp;
  envp.reserve(env_storage.size() + 1);
  for (const auto &s : env_storage)
    envp.push_back(const_cast<char *>(s.c_str()));
  envp.push_back(nullptr);

  Logger::instance().debug("Preload: .so=" + so.string() +
                           " LD_PRELOAD=" + new_preload);

  const char *cwd_cstr = cwd_str.c_str();
  char **argv_ptr      = argv.data();
  char **sh_argv_ptr   = sh_argv.data();
  char **envp_ptr      = envp.data();

  pid_t pid = fork();
  if (pid == 0) {
    // ---- Child (async-signal-safe calls only) ----
    setsid();

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      if (!debug_enabled)
        dup2(devnull, STDERR_FILENO);
      close(devnull);
    }

    if (chdir(cwd_cstr) != 0)
      _exit(12);

    execve(argv_ptr[0], argv_ptr, envp_ptr);

    // Fallback for scripts (args preserved)
    execve("/bin/sh", sh_argv_ptr, envp_ptr);
    _exit(5);
  }

  if (pid < 0) {
    Logger::instance().error("Preload: fork() failed: " + std::string(strerror(errno)));
    return -1;
  }

  // Check if child fails quickly (before or during exec)
  for (int retry = 0; retry < 20; retry++) {
    int status;
    pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid) {
      int code = -1;
      std::string reason;
      if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
        switch (code) {
        case 5:
          reason = "execv + execl both failed";
          break;
        case 12:
          reason = "chdir(game_dir) failed";
          break;
        case 13:
          reason = "setenv(GMM_GAME_DIR) failed";
          break;
        case 14:
          reason = "setenv(GMM_OVERWRITE_DIR) failed";
          break;
        case 15:
          reason = "setenv(LD_PRELOAD) failed";
          break;
        default:
          reason = "exit code " + std::to_string(code);
          break;
        }
      } else if (WIFSIGNALED(status)) {
        code   = -WTERMSIG(status);
        reason = "signal " + std::to_string(WTERMSIG(status));
      }
      Logger::instance().warn("Preload: child exited immediately, code=" +
                              std::to_string(code) + " (" + reason + ")");
      return -1;
    }
    usleep(5000);  // 5ms
  }

  Logger::instance().debug("Preload: child PID " + std::to_string(pid) + " running");
  return static_cast<int64_t>(pid);
}

bool PreloadInterceptor::has_exited(int64_t pid) {
  if (pid <= 0)
    return true;
  int status;
  pid_t result = waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
  if (result == pid) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    Logger::instance().debug("Preload: child " + std::to_string(pid) +
                             " exited with code " + std::to_string(code));
    return true;
  }
  if (result == 0)
    return false;
  return true;
}

}  // namespace engine

#else  // _WIN32 -- stub implementations (LD_PRELOAD is Linux-only)

namespace engine {

static std::filesystem::path find_so() {
  return {};  // LD_PRELOAD interceptor is Linux-only
}

bool PreloadInterceptor::is_supported() {
  return false;  // LD_PRELOAD is Linux-only
}

std::filesystem::path PreloadInterceptor::so_path() {
  return {};  // LD_PRELOAD is Linux-only
}

int64_t PreloadInterceptor::launch(const std::filesystem::path & /*executable*/,
                                   const std::filesystem::path & /*game_dir*/,
                                   const std::filesystem::path & /*overwrite_dir*/,
                                   const std::vector<std::string> & /*args*/,
                                   const std::filesystem::path & /*cwd*/) {
  return -1;  // LD_PRELOAD is Linux-only
}

bool PreloadInterceptor::has_exited(int64_t /*pid*/) {
  return true;  // No process tracking on Windows stub
}

}  // namespace engine

#endif  // !_WIN32
