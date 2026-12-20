#ifndef __linux__
#error "This file should only be compiled on the correct platform"
#endif

#define GMM_POSIX_OUTPUT_IMPLEMENTATION
#include "platform/linux/linux_platform.h"
#undef GMM_POSIX_OUTPUT_IMPLEMENTATION

#include "platform/file_type_dispatch.h"
#include "platform/linux/linux_file_type_dispatch.h"

#include "engine/deploy/launch/launcher.h"
#include <chrono>
#include <thread>
#include <unordered_set>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace engine {

// --- XDG Base Directory resolution ---

std::filesystem::path
LinuxPlatform::resolve_env_dir(const char *env_var,
                               const std::filesystem::path &fallback) {
  auto val = std::getenv(env_var);
  if (val && val[0] != '\0') {
    return std::filesystem::path(val);
  }
  return fallback;
}

std::filesystem::path LinuxPlatform::data_dir() const {
  auto home = std::getenv("HOME");
  if (!home)
    return "/tmp/GameModManager";
  return resolve_env_dir("XDG_DATA_HOME",
                         std::filesystem::path(home) / ".local" / "share") /
         "GameModManager";
}

std::filesystem::path LinuxPlatform::config_dir() const {
  auto home = std::getenv("HOME");
  if (!home)
    return "/tmp/GameModManager";
  return resolve_env_dir("XDG_CONFIG_HOME", std::filesystem::path(home) / ".config") /
         "GameModManager";
}

std::filesystem::path LinuxPlatform::cache_dir() const {
  auto home = std::getenv("HOME");
  if (!home)
    return "/tmp/GameModManager";
  return resolve_env_dir("XDG_CACHE_HOME", std::filesystem::path(home) / ".cache") /
         "GameModManager";
}

// --- Steam discovery ---

std::filesystem::path LinuxPlatform::find_steam_root() const {
  auto home = std::getenv("HOME");
  if (!home)
    return {};

  std::filesystem::path home_path(home);
  std::vector<std::filesystem::path> candidates = {
      home_path / ".local" / "share" / "Steam",
      home_path / ".steam" / "steam",
      home_path / ".steam" / "debian-installation",
      home_path / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" /
          "Steam",
      home_path / "snap" / "steam" / "common" / ".local" / "share" / "Steam",
  };
  if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] != '\0') {
    candidates.push_back(std::filesystem::path(xdg) / "Steam");
  } else {
    candidates.push_back(home_path / ".local" / "share" / "Steam");
  }

  for (const auto &root : candidates) {
    auto vdf = root / "steamapps" / "libraryfolders.vdf";
    if (std::filesystem::exists(vdf)) {
      return root;
    }
  }
  return {};
}

// --- Proton discovery ---

std::vector<Platform::ProtonVersionInfo> LinuxPlatform::scan_proton_runners() const {
  std::vector<ProtonVersionInfo> result;
  auto steam_root = find_steam_root();
  if (steam_root.empty())
    return result;

  // 1. Dirs under steamapps/common with a `proton` script (official Proton
  //    releases, Experimental, Hotfix, and GE-Proton when Steam-managed).
  auto tools = steam_root / "steamapps" / "common";
  std::error_code ec;
  if (std::filesystem::exists(tools)) {
    for (const auto &entry : std::filesystem::directory_iterator(tools, ec)) {
      if (!entry.is_directory())
        continue;
      auto name = entry.path().filename().string();
      if (name.find("Proton") == std::string::npos)
        continue;
      auto proton_bin = entry.path() / "proton";
      if (std::filesystem::exists(proton_bin)) {
        result.push_back({name, proton_bin});
      }
    }
    ec.clear();
  }

  // 2. Compatibility tools registered in compatibilitytool.vdf. These live
  //    outside steamapps/common (e.g. ~/Games/proton-ge-custom).
  auto vdf_path = steam_root / "steamapps" / "compatibilitytool.vdf";
  if (std::filesystem::exists(vdf_path)) {
    std::ifstream f(vdf_path);
    std::string line;
    std::string current_tool;
    while (std::getline(f, line)) {
      auto trimmed = line;
      auto start   = trimmed.find_first_not_of(" \t");
      if (start != std::string::npos)
        trimmed = trimmed.substr(start);

      // A quoted token at the start of a line is a section header
      // (the tool name). Remember it so a following install_path
      // associates with the right tool.
      if (!trimmed.empty() && trimmed[0] == '"' && trimmed.back() == '"' &&
          trimmed.find('=') == std::string::npos &&
          trimmed.find("install_path") == std::string::npos) {
        auto close = trimmed.find('"', 1);
        if (close != std::string::npos) {
          current_tool = trimmed.substr(1, close - 1);
        }
        continue;
      }

      auto install_path = vdf_value_for_key(trimmed, "install_path");
      if (!install_path.empty() && !current_tool.empty()) {
        auto proton_bin = std::filesystem::path(install_path) / "proton";
        if (std::filesystem::exists(proton_bin)) {
          result.push_back({current_tool, proton_bin});
        }
        current_tool.clear();
      }
    }
  }

  // 3. Compatibility tools registered per user in compatibilitytools.d.
  // Modern Steam/GE/UMU/CachyOS setups use this layout and do not place an
  // entry in steamapps/compatibilitytool.vdf.
  auto compat_dir = steam_root / "compatibilitytools.d";
  std::error_code compat_ec;
  if (std::filesystem::is_directory(compat_dir, compat_ec)) {
    for (const auto &entry :
         std::filesystem::directory_iterator(compat_dir, compat_ec)) {
      if (!entry.is_directory())
        continue;
      const auto tool_vdf = entry.path() / "compatibilitytool.vdf";
      if (!std::filesystem::exists(tool_vdf))
        continue;
      std::ifstream f(tool_vdf);
      std::string display_name;
      std::string line;
      while (std::getline(f, line)) {
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos)
          continue;
        const auto trimmed = line.substr(start);
        const auto key     = vdf_value_for_key(trimmed, "display_name");
        if (!key.empty()) {
          display_name = key;
          break;
        }
      }
      if (display_name.empty())
        display_name = entry.path().filename().string();
      const auto proton_bin = entry.path() / "proton";
      if (std::filesystem::exists(proton_bin))
        result.push_back({display_name, proton_bin});
    }
  }

  return result;
}

std::filesystem::path LinuxPlatform::find_proton() const {
  auto runners = scan_proton_runners();
  if (runners.empty())
    return {};

  std::string best_name;
  std::filesystem::path best;
  for (const auto &r : runners) {
    if (best.empty() || r.name > best_name) {
      best_name = r.name;
      best      = r.binary;
    }
  }
  return best;
}

std::vector<Platform::ProtonVersionInfo>
LinuxPlatform::enumerate_proton_versions() const {
  return scan_proton_runners();
}

std::filesystem::path LinuxPlatform::find_proton_named(const std::string &name) const {
  if (name.empty())
    return {};

  // Absolute (or relative-with-slash) path: use it directly.
  auto p = std::filesystem::path(name);
  if (name.find('/') != std::string::npos) {
    if (std::filesystem::exists(p))
      return p;
    return {};
  }

  // Otherwise match against the display names of installed runners.
  for (const auto &r : scan_proton_runners()) {
    if (r.name == name)
      return r.binary;
  }
  return {};
}

std::string LinuxPlatform::vdf_value_for_key(const std::string &line,
                                             const std::string &key) {
  auto pos = line.find("\"" + key + "\"");
  if (pos == std::string::npos)
    return {};

  // Skip past the key
  pos += key.size() + 2;  // +2 for surrounding quotes

  // Find the value (between next pair of quotes)
  auto q1 = line.find('"', pos);
  if (q1 == std::string::npos)
    return {};
  auto q2 = line.find('"', q1 + 1);
  if (q2 == std::string::npos)
    return {};

  return line.substr(q1 + 1, q2 - q1 - 1);
}

std::string LinuxPlatform::read_steam_compat_tool(uint32_t appid) const {
  auto steam_root = find_steam_root();
  if (steam_root.empty())
    return {};

  // Try config/config.vdf first (newer Steam layouts)
  auto config_path = steam_root / "config" / "config.vdf";
  if (!std::filesystem::exists(config_path)) {
    // Fallback: some distros put config.vdf at the root
    config_path = steam_root / "config.vdf";
  }
  if (!std::filesystem::exists(config_path))
    return {};

  std::ifstream f(config_path);
  if (!f)
    return {};

  std::string appid_str = std::to_string(appid);
  std::string line;
  bool in_compat_overrides = false;
  bool in_app_section      = false;

  while (std::getline(f, line)) {
    // Trim leading whitespace for indent tracking
    auto trimmed = line;
    auto start   = trimmed.find_first_not_of(" \t");
    if (start != std::string::npos)
      trimmed = trimmed.substr(start);

    // New Steam layouts use CompatToolMapping; older layouts use
    // CompatToolOverrides. Accept both.
    if (trimmed.find("CompatToolOverrides") != std::string::npos ||
        trimmed.find("CompatToolMapping") != std::string::npos) {
      in_compat_overrides = true;
      continue;
    }

    if (in_compat_overrides) {
      // Look for the app ID section
      if (trimmed.find('"' + appid_str + '"') != std::string::npos) {
        in_app_section = true;
        continue;
      }

      if (in_app_section) {
        // Look for "name" key - this is the tool name
        auto tool_name = vdf_value_for_key(trimmed, "name");
        if (!tool_name.empty()) {
          return tool_name;
        }
        // If we hit a closing brace at the same indent level, we've left the section
        if (trimmed == "}") {
          break;
        }
      }
    }
  }

  return {};
}

std::filesystem::path
LinuxPlatform::resolve_tool_dir(const std::string &tool_name) const {
  auto steam_root = find_steam_root();
  if (steam_root.empty())
    return {};

  // compatibilitytools.d layout used by GE/CachyOS/UMU Proton installers.
  auto compat_dir = steam_root / "compatibilitytools.d";
  std::error_code ec;
  if (std::filesystem::is_directory(compat_dir, ec)) {
    auto norm = [](std::string value) {
      std::string out;
      for (char c : value) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc))
          out.push_back(static_cast<char>(std::tolower(uc)));
        else
          out.push_back('-');
      }
      while (out.find("--") != std::string::npos) {
        const auto pos = out.find("--");
        out.replace(pos, 2, "-");
      }
      return out;
    };
    const std::string wanted = norm(tool_name);
    for (const auto &entry : std::filesystem::directory_iterator(compat_dir, ec)) {
      if (!entry.is_directory())
        continue;
      const std::string folder_name = entry.path().filename().string();
      const std::string folder_norm = norm(folder_name);
      std::string display_name;
      std::ifstream f(entry.path() / "compatibilitytool.vdf");
      std::string line;
      while (std::getline(f, line)) {
        const auto name = vdf_value_for_key(line, "display_name");
        if (!name.empty()) {
          display_name = name;
          break;
        }
      }
      const std::string display_norm = norm(display_name);
      const bool cachyos_alias = (wanted.find("cachyos") != std::string::npos &&
                                  (folder_norm.find("cachyos") != std::string::npos ||
                                   display_norm.find("cachyos") != std::string::npos));
      if (wanted == folder_norm || wanted == display_norm || cachyos_alias ||
          (!wanted.empty() && folder_norm.find(wanted) != std::string::npos) ||
          (!wanted.empty() && wanted.find(folder_norm) != std::string::npos) ||
          (!wanted.empty() && display_norm.find(wanted) != std::string::npos) ||
          (!wanted.empty() && wanted.find(display_norm) != std::string::npos)) {
        if (std::filesystem::exists(entry.path() / "proton"))
          return entry.path();
      }
    }
  }

  auto vdf_path = steam_root / "steamapps" / "compatibilitytool.vdf";
  if (!std::filesystem::exists(vdf_path))
    return {};

  std::ifstream f(vdf_path);
  if (!f)
    return {};

  std::string line;
  bool in_tool_section = false;

  while (std::getline(f, line)) {
    auto trimmed = line;
    auto start   = trimmed.find_first_not_of(" \t");
    if (start != std::string::npos)
      trimmed = trimmed.substr(start);

    // Look for a section matching the tool name
    if (trimmed.find('"' + tool_name + '"') != std::string::npos) {
      in_tool_section = true;
      continue;
    }

    if (in_tool_section) {
      auto install_path = vdf_value_for_key(trimmed, "install_path");
      if (!install_path.empty()) {
        return std::filesystem::path(install_path);
      }
      if (trimmed == "}") {
        break;
      }
    }
  }

  return {};
}

std::filesystem::path LinuxPlatform::find_proton_for_game(uint32_t appid) const {
  // 1. Check Steam's per-game compat tool override
  auto tool_name = read_steam_compat_tool(appid);
  if (!tool_name.empty()) {
    auto tool_dir = resolve_tool_dir(tool_name);
    if (!tool_dir.empty()) {
      // The proton binary can be directly in the tool dir or in a subdirectory
      auto proton_bin = tool_dir / "proton";
      if (std::filesystem::exists(proton_bin)) {
        return proton_bin;
      }
      // Some tools have the proton script in a versioned subdirectory
      if (std::filesystem::exists(tool_dir)) {
        for (const auto &entry : std::filesystem::directory_iterator(tool_dir)) {
          if (entry.is_directory()) {
            auto sub_proton = entry.path() / "proton";
            if (std::filesystem::exists(sub_proton)) {
              return sub_proton;
            }
          }
        }
      }
    }
  }

  // 2. Fallback: find the latest Proton installation
  return find_proton();
}

std::filesystem::path LinuxPlatform::resolve_proton_prefix(uint32_t steam_appid) const {
  auto steam_root = find_steam_root();
  if (steam_root.empty())
    return {};
  if (steam_appid == 0)
    return {};
  const std::string appid_str = std::to_string(steam_appid);

  // Steam libraries are not all under the default root: a game (and its
  // compatdata prefix) may live on a secondary library. Search every
  // library from libraryfolders.vdf instead of assuming the default root.
  // 1. Prefer a library whose compatdata/<appid> already exists.
  for (const auto &lib : steam_library_paths()) {
    auto compat = lib / "steamapps" / "compatdata" / appid_str;
    std::error_code ec;
    if (std::filesystem::exists(compat, ec) &&
        std::filesystem::is_directory(compat, ec))
      return compat;
  }
  // 2. Else the library that owns the game's appmanifest.
  for (const auto &lib : steam_library_paths()) {
    auto manifest = lib / "steamapps" / ("appmanifest_" + appid_str + ".acf");
    std::error_code ec;
    if (std::filesystem::exists(manifest, ec))
      return lib / "steamapps" / "compatdata" / appid_str;
  }
  // 3. Fall back to the default Steam root.
  return steam_root / "steamapps" / "compatdata" / appid_str;
}

std::vector<std::filesystem::path> LinuxPlatform::steam_library_paths() const {
  auto steam_root = find_steam_root();
  if (steam_root.empty())
    return {};

  std::vector<std::filesystem::path> paths;
  auto lib_folders = steam_root / "steamapps" / "libraryfolders.vdf";
  if (std::filesystem::exists(lib_folders)) {
    std::ifstream lf(lib_folders);
    std::string line;
    while (std::getline(lf, line)) {
      auto val = vdf_value_for_key(line, "path");
      if (!val.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(val, ec) && !ec)
          paths.emplace_back(val);
      }
    }
  }
  if (paths.empty()) {
    paths.push_back(steam_root);
  }
  return paths;
}

std::filesystem::path
LinuxPlatform::prefix_user_dir(const std::filesystem::path &prefix) {
  if (prefix.empty())
    return {};

  // Proton prefixes store drive_c under a `pfx` subdirectory
  // (compatdata/<appid>/pfx/drive_c/users/<user>).
  std::error_code ec;
  auto users_dir = prefix / "drive_c" / "users";
  if (!std::filesystem::exists(users_dir, ec)) {
    if (ec)
      return {};
    users_dir = prefix / "pfx" / "drive_c" / "users";
  }
  if (!std::filesystem::is_directory(users_dir, ec))
    return {};

  // Proton prefixes use "steamuser" by default. Prefer it when present,
  // otherwise pick the first non-system user directory.
  const std::filesystem::path steamuser = users_dir / "steamuser";
  if (std::filesystem::is_directory(steamuser, ec))
    return steamuser;
  if (ec && ec != std::errc::no_such_file_or_directory)
    return {};

  static const std::vector<std::string> system_users = {
      "Public",
      "Default",
      "Default User",
      "All Users",
  };

  std::filesystem::path fallback;
  for (std::filesystem::directory_iterator it(users_dir, ec), end;
       !ec && it != end; it.increment(ec)) {
    const auto &entry = *it;
    if (!entry.is_directory(ec))
      continue;
    auto name = entry.path().filename().string();
    if (std::find(system_users.begin(), system_users.end(), name) != system_users.end())
      continue;
    if (name == "steamuser")
      return entry.path();
    if (fallback.empty())
      fallback = entry.path();
  }
  if (ec)
    return {};
  return fallback;
}

std::filesystem::path LinuxPlatform::game_documents_dir(uint32_t steam_appid) const {
  auto user = prefix_user_dir(resolve_proton_prefix(steam_appid));
  if (user.empty())
    return {};
  return user / "Documents";
}

std::filesystem::path
LinuxPlatform::game_local_appdata_dir(uint32_t steam_appid) const {
  auto user = prefix_user_dir(resolve_proton_prefix(steam_appid));
  if (user.empty())
    return {};
  return user / "AppData" / "Local";
}

std::filesystem::path LinuxPlatform::native_documents_dir() const {
  // Host-native Documents: XDG user-dirs first, ~/Documents fallback.
  // user-dirs.dirs declares e.g. XDG_DOCUMENTS_DIR="$HOME/Documents".
  const char *home_env = std::getenv("HOME");
  if (!home_env || home_env[0] == '\0')
    return {};
  const std::filesystem::path home(home_env);

  const char *config_env = std::getenv("XDG_CONFIG_HOME");
  const std::filesystem::path user_dirs =
      (config_env && config_env[0] != '\0' ? std::filesystem::path(config_env)
                                           : home / ".config") /
      "user-dirs.dirs";
  std::ifstream f(user_dirs);
  if (f) {
    std::string line;
    static const char kKey[] = "XDG_DOCUMENTS_DIR=";
    while (std::getline(f, line)) {
      // Strip a trailing CR (file edited on Windows).
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      auto start = line.find_first_not_of(" \t");
      if (start == std::string::npos)
        continue;
      if (line.compare(start, sizeof(kKey) - 1, kKey) != 0)
        continue;
      std::string value = line.substr(start + sizeof(kKey) - 1);
      if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        value = value.substr(1, value.size() - 2);
      if (value.compare(0, 5, "$HOME") == 0) {
        const std::string rest = value.substr(5);
        if (rest.empty())
          return home;
        if (rest.front() == '/')
          return home / rest.substr(1);
        return home / rest;
      }
      std::filesystem::path p(value);
      if (p.is_absolute())
        return p;
      if (!value.empty())
        return home / p;
    }
  }
  return home / "Documents";
}

std::filesystem::path LinuxPlatform::native_appdata_dir() const {
  const char *config_env = std::getenv("XDG_CONFIG_HOME");
  const char *home_env   = std::getenv("HOME");
  if (config_env && config_env[0] != '\0')
    return std::filesystem::path(config_env);
  if (!home_env || home_env[0] == '\0')
    return {};
  return std::filesystem::path(home_env) / ".config";
}

std::filesystem::path LinuxPlatform::native_localappdata_dir() const {
  const char *data_env = std::getenv("XDG_DATA_HOME");
  const char *home_env = std::getenv("HOME");
  if (data_env && data_env[0] != '\0')
    return std::filesystem::path(data_env);
  if (!home_env || home_env[0] == '\0')
    return {};
  return std::filesystem::path(home_env) / ".local" / "share";
}

std::filesystem::path LinuxPlatform::game_userprofile_dir(uint32_t steam_appid) const {
  return prefix_user_dir(resolve_proton_prefix(steam_appid));
}

std::filesystem::path LinuxPlatform::steam_userdata_dir() const {
  auto root = find_steam_root();
  if (root.empty())
    return {};
  return root / "userdata";
}

// --- Wine discovery ---

static std::filesystem::path find_in_path(const std::string &name);

std::filesystem::path LinuxPlatform::find_wine() const {
  if (auto wine = find_in_path("wine"); !wine.empty())
    return wine;

  std::vector<std::filesystem::path> candidates = {
      "/usr/bin/wine",
      "/usr/local/bin/wine",
      "/opt/wine/bin/wine",
  };

  for (const auto &c : candidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(c, ec) && ::access(c.c_str(), X_OK) == 0)
      return c;
  }
  return {};
}

// --- Process launch ---

bool LinuxPlatform::launch_executable(const std::filesystem::path &executable,
                                      const std::vector<std::string> &args) const {
  if (!std::filesystem::exists(executable))
    return false;

  LinuxFileTypeDispatcher dispatcher;
  LaunchOptions opts;
  opts.args       = args;
  opts.background = true;
  return dispatcher.launch(executable, opts).ok;
}

// --- Privilege check ---

bool LinuxPlatform::is_elevated() const {
  return geteuid() == 0;
}

// --- Home / temp / thread priority ---

std::filesystem::path LinuxPlatform::home_dir() const {
  if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
    return std::filesystem::path(home);
  return std::filesystem::temp_directory_path();
}

std::filesystem::path LinuxPlatform::temp_dir() const {
  return std::filesystem::temp_directory_path();
}

void LinuxPlatform::set_thread_low_priority() const {
  setpriority(PRIO_PROCESS, 0, 10);
}

// --- XDG mimeapps helpers (KDE-aware) ---
//
// GIO (used by xdg-desktop-portal) and KService both resolve a scheme's
// default app from the desktop-specific mimeapps file first
// (kde-mimeapps.list under XDG_CURRENT_DESKTOP=KDE), then the generic ones.
// `xdg-mime default` only writes the generic config file, which KDE's
// resolution path downgrades -- so registration must propagate the default to
// every file the resolution path actually consults.

namespace {

  struct MimeEntry {
    std::string key;
    std::string value;
  };

  using MimeGroup = std::pair<std::string, std::vector<MimeEntry>>;

  std::filesystem::path xdg_dir_or(const char *env_var,
                                   const std::filesystem::path &fallback) {
    if (const char *val = std::getenv(env_var); val && val[0] != '\0') {
      return std::filesystem::path(val);
    }
    return fallback;
  }

  bool read_mimeapps_groups(const std::filesystem::path &path,
                            std::vector<MimeGroup> &groups) {
    std::ifstream f(path);
    if (!f)
      return false;
    groups.clear();
    std::string line;
    while (std::getline(f, line)) {
      if (line.empty() || line[0] == '#')
        continue;
      if (line.front() == '[' && line.back() == ']') {
        groups.emplace_back(line.substr(1, line.size() - 2), std::vector<MimeEntry>{});
        continue;
      }
      if (groups.empty())
        continue;
      const auto eq = line.find('=');
      if (eq == std::string::npos)
        continue;
      auto &entries           = groups.back().second;
      const std::string key   = line.substr(0, eq);
      const std::string value = line.substr(eq + 1);
      bool replaced           = false;
      for (auto &e : entries) {
        if (e.key == key) {
          e.value  = value;
          replaced = true;
          break;
        }
      }
      if (!replaced)
        entries.push_back({key, value});
    }
    return true;
  }

  // Replaces `path` all-or-nothing: temp sibling, fsync, rename. A symlinked
  // target (dotfile managers) is resolved first so the link survives.
  bool atomic_write_text(const std::filesystem::path &path, const std::string &text) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path target = path;
    if (fs::is_symlink(target, ec)) {
      auto resolved = fs::weakly_canonical(target, ec);
      if (!ec)
        target = resolved;
    }
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".gmm_tmp." + std::to_string(static_cast<long>(::getpid()));
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f)
      return false;
    bool ok =
        text.empty() || std::fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = (std::fflush(f) == 0) && ok;
    ok = (::fsync(::fileno(f)) == 0) && ok;
    ok = (std::fclose(f) == 0) && ok;
    if (ok)
      fs::rename(tmp, target, ec);
    if (!ok || ec) {
      fs::remove(tmp, ec);
      return false;
    }
    return true;
  }

  // Written atomically (temp file + rename) so a crash or full disk can never
  // leave a truncated mimeapps.list that wipes the user's other associations.
  bool write_mimeapps_groups(const std::filesystem::path &path,
                             const std::vector<MimeGroup> &groups) {
    std::ostringstream out;
    for (const auto &[name, entries] : groups) {
      out << '[' << name << "]\n";
      for (const auto &e : entries) {
        out << e.key << '=' << e.value << '\n';
      }
    }
    return atomic_write_text(path, out.str());
  }

  void set_entry(std::vector<MimeEntry> &entries, const std::string &key,
                 const std::string &value) {
    for (auto &e : entries) {
      if (e.key == key) {
        e.value = value;
        return;
      }
    }
    entries.push_back({key, value});
  }

  void remove_entry(std::vector<MimeEntry> &entries, const std::string &key) {
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const MimeEntry &e) {
                                   return e.key == key;
                                 }),
                  entries.end());
  }

  // Sets/updates the default app for `scheme` in one mimeapps file.
  // Desktop-specific files (e.g. kde-mimeapps.list) may only override defaults;
  // the spec-invalid association entry is dropped there so GIO stops warning.
  void set_mimeapps_scheme(const std::filesystem::path &path, const std::string &scheme,
                           const std::string &desktop_id, bool desktop_specific) {
    std::vector<MimeGroup> groups;
    // An existing file that cannot be read must be left alone: continuing with
    // empty groups would overwrite it with only our entry.
    std::error_code exists_ec;
    if (!read_mimeapps_groups(path, groups) &&
        std::filesystem::exists(path, exists_ec)) {
      return;
    }

    bool found_defaults = false;
    for (auto &[name, entries] : groups) {
      if (name == "Default Applications") {
        found_defaults = true;
        set_entry(entries, scheme, desktop_id + ".desktop");
      } else if (name == "Added Associations") {
        if (desktop_specific) {
          remove_entry(entries, scheme);
        } else {
          set_entry(entries, scheme, desktop_id + ".desktop;");
        }
      }
    }
    if (!found_defaults) {
      groups.push_back({"Default Applications", {{scheme, desktop_id + ".desktop"}}});
    }

    if (desktop_specific) {
      groups.erase(std::remove_if(groups.begin(), groups.end(),
                                  [](const MimeGroup &g) {
                                    return g.first == "Added Associations" &&
                                           g.second.empty();
                                  }),
                   groups.end());
    }

    write_mimeapps_groups(path, groups);
  }

  // The mimeapps files that resolve defaults for the current desktop, in spec
  // priority order.
  std::vector<std::filesystem::path> mimeapps_files() {
    const char *home = std::getenv("HOME");
    std::vector<std::filesystem::path> files;
    if (!home)
      return files;
    const auto config_home =
        xdg_dir_or("XDG_CONFIG_HOME", std::filesystem::path(home) / ".config");
    const auto data_home =
        xdg_dir_or("XDG_DATA_HOME", std::filesystem::path(home) / ".local" / "share");

    if (const char *desktop = std::getenv("XDG_CURRENT_DESKTOP"); desktop) {
      std::string d = desktop;
      for (auto &c : d)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (d.find("kde") != std::string::npos) {
        files.push_back(config_home / "kde-mimeapps.list");
      }
    }
    files.push_back(config_home / "mimeapps.list");
    files.push_back(data_home / "applications" / "mimeapps.list");
    return files;
  }

  // Propagates `desktop_id` as the default for `scheme` across all mimeapps
  // files the resolution path consults.
  void set_mimeapps_defaults(const std::string &scheme, const std::string &desktop_id) {
    const char *home = std::getenv("HOME");
    if (!home)
      return;
    const auto config_home =
        xdg_dir_or("XDG_CONFIG_HOME", std::filesystem::path(home) / ".config");
    const auto data_home =
        xdg_dir_or("XDG_DATA_HOME", std::filesystem::path(home) / ".local" / "share");

    set_mimeapps_scheme(config_home / "kde-mimeapps.list", scheme, desktop_id, true);
    set_mimeapps_scheme(config_home / "mimeapps.list", scheme, desktop_id, false);
    const auto data_file = data_home / "applications" / "mimeapps.list";
    if (std::filesystem::exists(data_file)) {
      set_mimeapps_scheme(data_file, scheme, desktop_id, false);
    }
  }

  // The effective default app for `scheme` per the mimeapps files, or empty.
  std::string default_for_scheme(const std::string &scheme) {
    for (const auto &path : mimeapps_files()) {
      std::vector<MimeGroup> groups;
      if (!read_mimeapps_groups(path, groups))
        continue;
      for (const auto &[name, entries] : groups) {
        if (name != "Default Applications")
          continue;
        for (const auto &e : entries) {
          if (e.key == scheme)
            return e.value;
        }
      }
    }
    return {};
  }

  // Runtime default handler for `scheme` via xdg-mime query default.
  // Returns empty string on failure (xdg-mime missing, error, etc.).
  std::string runtime_default_for_scheme(const std::string &scheme) {
    std::string cmd = "xdg-mime query default " + scheme + " 2>/dev/null";
    FILE *pipe      = popen(cmd.c_str(), "r");
    if (!pipe)
      return {};
    char buf[256];
    std::string result;
    while (fgets(buf, sizeof(buf), pipe))
      result += buf;
    pclose(pipe);
    while (!result.empty() &&
           (result.back() == '\n' || result.back() == '\r' || result.back() == ' '))
      result.pop_back();
    return result;
  }

}  // namespace

// --- NXM protocol handler registration (XDG) ---

static const char *NXM_DESKTOP_FILE = "gamemodmanager-nxm.desktop";
static const char *NXM_DESKTOP_ID   = "gamemodmanager-nxm";

static std::string handler_exec_command(const std::filesystem::path &exe,
                                        const char *handler_arg) {
  if (const char *appimage = std::getenv("APPIMAGE"); appimage && appimage[0]) {
    return std::string("\"") + appimage + "\" " + handler_arg + " %u";
  }
  if (const char *flatpak = std::getenv("FLATPAK_ID"); flatpak && flatpak[0]) {
    return std::string("flatpak run ") + flatpak + " " + handler_arg + " %u";
  }
  return "\"" + exe.string() + "\" " + handler_arg + " %u";
}

static std::filesystem::path nxm_desktop_path() {
  auto home = std::getenv("HOME");
  if (!home)
    return {};
  const char *xdg = std::getenv("XDG_DATA_HOME");
  auto data_dir   = (xdg && xdg[0] != '\0')
                        ? std::filesystem::path(xdg)
                        : std::filesystem::path(home) / ".local" / "share";
  return data_dir / "applications" / NXM_DESKTOP_FILE;
}

bool LinuxPlatform::register_nxm_handler(const std::filesystem::path &exe_path) {
  auto desktop = nxm_desktop_path();
  if (desktop.empty())
    return false;

  std::error_code ec;
  std::filesystem::create_directories(desktop.parent_path(), ec);

  std::ofstream f(desktop);
  if (!f)
    return false;

  // Quote the Exec path only when it contains whitespace. xdg-mime's
  // desktop_file_to_binary() runs `command -v` on the raw first word and does
  // NOT strip quotes, so a quoted path makes `xdg-mime query default` skip
  // this entry entirely and is_nxm_handler_registered() reports false even
  // when we are the default.
  const std::string exec = handler_exec_command(exe_path, "--handle-nxm");

  f << "[Desktop Entry]\n"
    << "Type=Application\n"
    << "Name=GameModManager\n"
    << "Comment=Download Nexus Mods via nxm:// links\n"
    << "Exec=" << exec << "\n"
    << "Terminal=false\n"
    << "MimeType=x-scheme-handler/nxm;\n"
    << "NoDisplay=true\n"
    << "Categories=Game;\n";

  f.close();
  if (!f.good())
    return false;

  // Register with xdg-mime as the default handler (generic config file;
  // keeps non-KDE desktops correct)
  std::string cmd = "xdg-mime default " + std::string(NXM_DESKTOP_ID) +
                    ".desktop x-scheme-handler/nxm 2>/dev/null";
  std::system(cmd.c_str());

  // KDE's resolution (GIO + KService/KSycoca) reads kde-mimeapps.list and
  // the data-level mimeapps file before/along the generic one, so propagate
  // the default to every file the resolution path consults.
  set_mimeapps_defaults("x-scheme-handler/nxm", NXM_DESKTOP_ID);

  // Refresh the KService database so portals/choosers pick the change up
  // without a logout. Best-effort.
  std::system("kbuildsycoca6 --noincremental 2>/dev/null");

  return true;
}

bool LinuxPlatform::unregister_nxm_handler() {
  auto desktop = nxm_desktop_path();
  if (!desktop.empty()) {
    std::error_code ec;
    std::filesystem::remove(desktop, ec);
  }

  // Reset to the previous default (or remove)
  std::string cmd =
      "xdg-mime default org.gnome.Nautilus.desktop x-scheme-handler/nxm 2>/dev/null";
  // Note: this is a best-effort reset; the user may have had a different handler
  // A more correct approach would be to read the old value before registering
  std::system(cmd.c_str());
  return true;
}

bool LinuxPlatform::is_nxm_handler_registered() {
  auto desktop = nxm_desktop_path();
  if (!std::filesystem::exists(desktop))
    return false;

  // KDE-aware: read the mimeapps files in spec priority order. `xdg-mime
  // query default` is not used here because its desktop_file_to_binary()
  // skips entries whose Exec cannot be resolved (e.g. amethyst's quoted
  // path), which makes it report us as the default even when the KDE state
  // still names a stale competitor.
  const std::string value = default_for_scheme("x-scheme-handler/nxm");
  if (value.empty())
    return false;
  const auto first = value.substr(0, value.find(';'));
  if (first != (std::string(NXM_DESKTOP_ID) + ".desktop"))
    return false;

  // Layer 2: KDE runtime resolution agrees (xdg-mime query default).
  // Without this, a stale competitor desktop entry (e.g. amethyst) can
  // win at runtime while our entry sits unused in the mimeapps files.
  // Run xdg-mime and compare the result; on failure (xdg-mime missing),
  // fall back to the file-based check.
  FILE *pipe = popen("xdg-mime query default x-scheme-handler/nxm 2>/dev/null", "r");
  if (pipe) {
    char buf[256];
    std::string runtime_default;
    while (fgets(buf, sizeof(buf), pipe))
      runtime_default += buf;
    pclose(pipe);
    // Trim trailing whitespace/newline
    while (!runtime_default.empty() &&
           (runtime_default.back() == '\n' || runtime_default.back() == '\r' ||
            runtime_default.back() == ' '))
      runtime_default.pop_back();
    if (!runtime_default.empty() && runtime_default != first) {
      return false;
    }
  }

  return true;
}

// --- GMM protocol handler registration (XDG) ---

static const char *GMM_DESKTOP_FILE = "gamemodmanager-gmm.desktop";
static const char *GMM_DESKTOP_ID   = "gamemodmanager-gmm";

static std::filesystem::path gmm_desktop_path() {
  auto home = std::getenv("HOME");
  if (!home)
    return {};
  const char *xdg = std::getenv("XDG_DATA_HOME");
  auto data_dir   = (xdg && xdg[0] != '\0')
                        ? std::filesystem::path(xdg)
                        : std::filesystem::path(home) / ".local" / "share";
  return data_dir / "applications" / GMM_DESKTOP_FILE;
}

bool LinuxPlatform::register_gmm_handler(const std::filesystem::path &exe_path) {
  auto desktop = gmm_desktop_path();
  if (desktop.empty())
    return false;

  std::error_code ec;
  std::filesystem::create_directories(desktop.parent_path(), ec);

  std::ofstream f(desktop);
  if (!f)
    return false;

  // Same quoting rule as register_nxm_handler: keep the path unquoted unless
  // it contains whitespace so xdg-mime can resolve this entry.
  const std::string exec = handler_exec_command(exe_path, "--handle-gmm");

  f << "[Desktop Entry]\n"
    << "Type=Application\n"
    << "Name=GameModManager (gmm://)\n"
    << "Comment=Download mods via gmm:// links\n"
    << "Exec=" << exec << "\n"
    << "Terminal=false\n"
    << "MimeType=x-scheme-handler/gmm;\n"
    << "NoDisplay=true\n"
    << "Categories=Game;\n";

  f.close();
  if (!f.good())
    return false;

  std::string cmd = "xdg-mime default " + std::string(GMM_DESKTOP_ID) +
                    ".desktop x-scheme-handler/gmm 2>/dev/null";
  std::system(cmd.c_str());

  // Same KDE-aware propagation as register_nxm_handler.
  set_mimeapps_defaults("x-scheme-handler/gmm", GMM_DESKTOP_ID);
  std::system("kbuildsycoca6 --noincremental 2>/dev/null");

  return true;
}

bool LinuxPlatform::unregister_gmm_handler() {
  auto desktop = gmm_desktop_path();
  if (!desktop.empty()) {
    std::error_code ec;
    std::filesystem::remove(desktop, ec);
  }

  std::string cmd =
      "xdg-mime default org.gnome.Nautilus.desktop x-scheme-handler/gmm 2>/dev/null";
  std::system(cmd.c_str());
  return true;
}

bool LinuxPlatform::is_gmm_handler_registered() {
  auto desktop = gmm_desktop_path();
  if (!std::filesystem::exists(desktop))
    return false;

  // KDE-aware, same rationale as is_nxm_handler_registered.
  const std::string value = default_for_scheme("x-scheme-handler/gmm");
  if (value.empty())
    return false;
  const auto first = value.substr(0, value.find(';'));
  if (first != (std::string(GMM_DESKTOP_ID) + ".desktop"))
    return false;

  // Layer 2: KDE runtime resolution agrees (xdg-mime query default).
  FILE *pipe = popen("xdg-mime query default x-scheme-handler/gmm 2>/dev/null", "r");
  if (pipe) {
    char buf[256];
    std::string runtime_default;
    while (fgets(buf, sizeof(buf), pipe))
      runtime_default += buf;
    pclose(pipe);
    while (!runtime_default.empty() &&
           (runtime_default.back() == '\n' || runtime_default.back() == '\r' ||
            runtime_default.back() == ' '))
      runtime_default.pop_back();
    if (!runtime_default.empty() && runtime_default != first) {
      return false;
    }
  }

  return true;
}

// --- modl:// protocol handler registration (XDG) ---

static const char *MODL_DESKTOP_FILE = "gamemodmanager-modl.desktop";
static const char *MODL_DESKTOP_ID   = "gamemodmanager-modl";

static std::filesystem::path modl_desktop_path() {
  auto home = std::getenv("HOME");
  if (!home)
    return {};
  const char *xdg = std::getenv("XDG_DATA_HOME");
  auto data_dir   = (xdg && xdg[0] != '\0')
                        ? std::filesystem::path(xdg)
                        : std::filesystem::path(home) / ".local" / "share";
  return data_dir / "applications" / MODL_DESKTOP_FILE;
}

bool LinuxPlatform::register_modl_handler(const std::filesystem::path &exe_path) {
  auto desktop = modl_desktop_path();
  if (desktop.empty())
    return false;

  std::error_code ec;
  std::filesystem::create_directories(desktop.parent_path(), ec);

  std::ofstream f(desktop);
  if (!f)
    return false;

  // Same quoting rule as register_nxm_handler: only quote when the path
  // contains whitespace so xdg-mime can resolve this entry.
  const std::string exec = handler_exec_command(exe_path, "--handle-modl");

  f << "[Desktop Entry]\n"
    << "Type=Application\n"
    << "Name=GameModManager (modl://)\n"
    << "Comment=Download mods via modl:// links (mod.pub and other sites)\n"
    << "Exec=" << exec << "\n"
    << "Terminal=false\n"
    << "MimeType=x-scheme-handler/modl;\n"
    << "NoDisplay=true\n"
    << "Categories=Game;\n";

  f.close();
  if (!f.good())
    return false;

  std::string cmd = "xdg-mime default " + std::string(MODL_DESKTOP_ID) +
                    ".desktop x-scheme-handler/modl 2>/dev/null";
  std::system(cmd.c_str());

  // Same KDE-aware propagation as the nxm/gmm registration paths.
  set_mimeapps_defaults("x-scheme-handler/modl", MODL_DESKTOP_ID);
  std::system("kbuildsycoca6 --noincremental 2>/dev/null");

  return true;
}

bool LinuxPlatform::unregister_modl_handler() {
  auto desktop = modl_desktop_path();
  if (!desktop.empty()) {
    std::error_code ec;
    std::filesystem::remove(desktop, ec);
  }

  std::string cmd =
      "xdg-mime default org.gnome.Nautilus.desktop x-scheme-handler/modl 2>/dev/null";
  std::system(cmd.c_str());
  return true;
}

bool LinuxPlatform::is_modl_handler_registered() {
  auto desktop = modl_desktop_path();
  if (!std::filesystem::exists(desktop))
    return false;

  const std::string value = default_for_scheme("x-scheme-handler/modl");
  if (value.empty())
    return false;
  const auto first = value.substr(0, value.find(';'));
  if (first != (std::string(MODL_DESKTOP_ID) + ".desktop"))
    return false;

  // Layer 2: KDE runtime resolution agrees (xdg-mime query default).
  FILE *pipe = popen("xdg-mime query default x-scheme-handler/modl 2>/dev/null", "r");
  if (pipe) {
    char buf[256];
    std::string runtime_default;
    while (fgets(buf, sizeof(buf), pipe))
      runtime_default += buf;
    pclose(pipe);
    while (!runtime_default.empty() &&
           (runtime_default.back() == '\n' || runtime_default.back() == '\r' ||
            runtime_default.back() == ' '))
      runtime_default.pop_back();
    if (!runtime_default.empty() && runtime_default != first) {
      return false;
    }
  }

  return true;
}

std::string LinuxPlatform::nxm_runtime_default_handler() {
  return runtime_default_for_scheme("x-scheme-handler/nxm");
}

std::string LinuxPlatform::nxm_file_based_default_handler() {
  return default_for_scheme("x-scheme-handler/nxm");
}

std::string LinuxPlatform::gmm_runtime_default_handler() {
  return runtime_default_for_scheme("x-scheme-handler/gmm");
}

std::string LinuxPlatform::gmm_file_based_default_handler() {
  return default_for_scheme("x-scheme-handler/gmm");
}

std::string LinuxPlatform::modl_runtime_default_handler() {
  return runtime_default_for_scheme("x-scheme-handler/modl");
}

std::string LinuxPlatform::modl_file_based_default_handler() {
  return default_for_scheme("x-scheme-handler/modl");
}

// --- Platform protocol handler virtuals ---
//
// Thin dispatch onto the per-protocol statics above. The statics stay public
// because the XDG mimeapps tests exercise them directly; everything outside
// src/platform/ goes through here so no OS branch leaks into the UI.

bool LinuxPlatform::register_protocol_handler(
    ProtocolHandler protocol, const std::filesystem::path &exe_path) const {
  switch (protocol) {
  case ProtocolHandler::Nxm:
    return register_nxm_handler(exe_path);
  case ProtocolHandler::Gmm:
    return register_gmm_handler(exe_path);
  case ProtocolHandler::Modl:
    return register_modl_handler(exe_path);
  }
  return false;
}

bool LinuxPlatform::unregister_protocol_handler(ProtocolHandler protocol) const {
  switch (protocol) {
  case ProtocolHandler::Nxm:
    return unregister_nxm_handler();
  case ProtocolHandler::Gmm:
    return unregister_gmm_handler();
  case ProtocolHandler::Modl:
    return unregister_modl_handler();
  }
  return false;
}

bool LinuxPlatform::is_protocol_handler_registered(ProtocolHandler protocol) const {
  switch (protocol) {
  case ProtocolHandler::Nxm:
    return is_nxm_handler_registered();
  case ProtocolHandler::Gmm:
    return is_gmm_handler_registered();
  case ProtocolHandler::Modl:
    return is_modl_handler_registered();
  }
  return false;
}

std::string LinuxPlatform::current_protocol_handler(ProtocolHandler protocol) const {
  switch (protocol) {
  case ProtocolHandler::Nxm:
    return nxm_runtime_default_handler();
  case ProtocolHandler::Gmm:
    return gmm_runtime_default_handler();
  case ProtocolHandler::Modl:
    return modl_runtime_default_handler();
  }
  return {};
}

// --- Free-function forms (see platform.h) ---

std::string platform_id() {
  return LinuxPlatform().platform_name();
}

std::filesystem::path find_steam_root() {
  return LinuxPlatform().find_steam_root();
}

std::filesystem::path default_cache_dir() {
  return LinuxPlatform().cache_dir();
}

std::filesystem::path find_wine() {
  return LinuxPlatform().find_wine();
}

bool register_protocol_handler(ProtocolHandler protocol,
                               const std::filesystem::path &exe_path) {
  return LinuxPlatform().register_protocol_handler(protocol, exe_path);
}

bool unregister_protocol_handler(ProtocolHandler protocol) {
  return LinuxPlatform().unregister_protocol_handler(protocol);
}

bool is_protocol_handler_registered(ProtocolHandler protocol) {
  return LinuxPlatform().is_protocol_handler_registered(protocol);
}

std::string current_protocol_handler(ProtocolHandler protocol) {
  return LinuxPlatform().current_protocol_handler(protocol);
}

// --- OS primitives that have no Platform instance to hang off ---

std::tm local_time(std::time_t t) {
  std::tm out{};
  if (!localtime_r(&t, &out))
    return {};
  return out;
}

std::tm utc_time(std::time_t t) {
  std::tm out{};
  if (!gmtime_r(&t, &out))
    return {};
  return out;
}

long current_process_id() {
  return static_cast<long>(getpid());
}

void set_thread_low_priority() {
  LinuxPlatform().set_thread_low_priority();
}

ExclusiveWriteResult write_exclusive_file(const std::filesystem::path &path,
                                          const std::string &content,
                                          std::filesystem::perms access) {
  const mode_t mode = static_cast<mode_t>(access) & 0777;
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0600);
  if (fd < 0)
    return errno == EEXIST ? ExclusiveWriteResult::Exists : ExclusiveWriteResult::Failed;

  std::size_t offset = 0;
  while (offset < content.size()) {
    const auto n = ::write(fd, content.data() + offset,
                           std::min<std::size_t>(content.size() - offset, 1 << 20));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    offset += static_cast<std::size_t>(n);
  }
  // Keep the staging file private until the complete payload is present.
  const bool synced = offset == content.size() &&
                      ::fchmod(fd, mode) == 0 &&
                      ::fsync(fd) == 0;
  if (::close(fd) != 0 || !synced) {
    ::unlink(path.c_str());
    return ExclusiveWriteResult::Failed;
  }
  return ExclusiveWriteResult::Written;
}

bool sync_replacement_directory(const std::filesystem::path &directory) {
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  const bool synced = ::fsync(fd) == 0;
  return ::close(fd) == 0 && synced;
}

bool atomic_replace(const std::filesystem::path &from,
                    const std::filesystem::path &to) {
  std::error_code ec;
  std::filesystem::rename(from, to, ec);
  return !ec;
}

std::error_code rename_no_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to) {
#if defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
  if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(),
                RENAME_NOREPLACE) == 0)
    return {};
  return {errno, std::generic_category()};
#else
  (void)from;
  (void)to;
  return std::make_error_code(std::errc::operation_not_supported);
#endif
}

bool create_truncated_file(const std::filesystem::path &path, std::error_code &ec) {
  ec.clear();
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    ec.assign(errno, std::generic_category());
    return false;
  }
  ::close(fd);
  return true;
}

// Percent-encode a filesystem path for a freedesktop .trashinfo file.
std::string url_encode_path(const std::filesystem::path &path) {
  const std::string in = path.string();
  std::string out;
  out.reserve(in.size() + 8);
  for (unsigned char c : in) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '/' || c == '.' || c == '-' || c == '_' || c == '~') {
      out += static_cast<char>(c);
    } else {
      char buf[4];
      std::snprintf(buf, sizeof(buf), "%%%02X", c);
      out += buf;
    }
  }
  return out;
}

std::filesystem::path trash_root() {
  if (const char *data_home = std::getenv("XDG_DATA_HOME"); data_home && *data_home)
    return std::filesystem::path(data_home) / "Trash";
  return LinuxPlatform().home_dir() / ".local" / "share" / "Trash";
}

// freedesktop.org Trash spec (home.trashinfo is the per-volume fallback; the
// home trash covers every path the user can delete from the UI, which is all
// this is ever asked to handle).
bool move_to_recycle_bin(const std::filesystem::path &path) {
  const auto trash = trash_root();
  if (trash.empty())
    return false;

  const auto files_dir = trash / "files";
  const auto info_dir  = trash / "info";

  std::error_code ec;
  std::filesystem::create_directories(files_dir, ec);
  std::filesystem::create_directories(info_dir, ec);
  if (ec)
    return false;

  // Collision-free name: name, name.1, name.2, ...
  const auto base = path.filename();
  auto target     = files_dir / base;
  int n           = 0;
  for (;;) {
    ec.clear();
    if (!std::filesystem::exists(target, ec))
      break;
    target = files_dir / (base.string() + "." + std::to_string(++n));
  }

  std::error_code move_ec;
  std::filesystem::rename(path, target, move_ec);
  if (move_ec) {
    // Cross-device fallback: copy recursively, then remove the source.
    std::error_code copy_ec;
    std::filesystem::copy(path, target,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::copy_symlinks,
                          copy_ec);
    if (copy_ec)
      return false;
    std::filesystem::remove_all(path, ec);
    if (ec)
      return false;
  }

  // The .trashinfo sidecar is what makes the entry restorable rather than just
  // a file in a folder: it records the original absolute path and the time.
  char date_buf[32];
  char offset_buf[16];
  const auto now   = std::time(nullptr);
  const std::tm tm = local_time(now);
  std::strftime(date_buf, sizeof(date_buf), "%Y-%m-%dT%H:%M:%S", &tm);
  std::strftime(offset_buf, sizeof(offset_buf), "%z", &tm);  // +HHMM / -HHMM
  std::string offset(offset_buf);
  if (offset.size() == 5 && (offset[0] == '+' || offset[0] == '-'))
    offset = offset.substr(0, 3) + ":" + offset.substr(3);

  const auto info_path = info_dir / (target.filename().string() + ".trashinfo");
  std::ofstream info(info_path);
  if (!info)
    return false;
  info << "[Trash Info]\n"
       << "Path=" << url_encode_path(std::filesystem::absolute(path)) << "\n"
       << "DeletionDate=" << date_buf << offset << "\n";
  return true;
}

bool path_is_executable(const std::filesystem::path &path) {
  return ::access(path.c_str(), X_OK) == 0;
}

// xdg-open resolved through PATH, or empty. The detached spawn cannot report
// an exec failure back to the parent, so a missing handler would report as
// success - resolve it first instead.
static std::filesystem::path find_in_path(const std::string &name) {
  const char *path_env = std::getenv("PATH");
  if (!path_env)
    return {};
  std::istringstream ss(path_env);
  std::string dir;
  while (std::getline(ss, dir, ':')) {
    if (dir.empty())
      continue;
    const auto candidate = std::filesystem::path(dir) / name;
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec) &&
        ::access(candidate.c_str(), X_OK) == 0)
      return candidate;
  }
  return {};
}

bool open_with_default_handler(const std::filesystem::path &path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec))
    return false;
  // xdg-open delegates to the desktop environment's default handler for the
  // file type and returns once the handler is started, so the detached spawn
  // never waits on the opened application.
  const auto xdg_open = find_in_path("xdg-open");
  if (xdg_open.empty())
    return false;
  return spawn_detached_process(xdg_open, {"xdg-open", path.string()}, {}, false) > 0;
}

std::filesystem::path current_executable_path() {
  std::error_code ec;
  auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec)
    return {};
  return p;
}

std::filesystem::path home_dir_or_empty() {
  const char *home = std::getenv("HOME");
  return (home && home[0] != '\0') ? std::filesystem::path(home)
                                   : std::filesystem::path{};
}

bool path_is_writable(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  return ::access(dir.c_str(), W_OK) == 0;
}

std::filesystem::path volume_root_of(const std::filesystem::path &p) {
  if (p.empty())
    return {};
  // A directory is a mount point exactly when it sits on a different device
  // than its parent. Compared by st_dev rather than through
  // std::filesystem::is_mount_point, which this libstdc++ does not provide.
  struct stat here{};
  if (::stat(p.c_str(), &here) != 0)
    return {};
  const auto parent = p.parent_path();
  struct stat up{};
  if (::stat(parent.empty() ? "/" : parent.c_str(), &up) != 0)
    return {};
  if (here.st_dev == up.st_dev)
    return p;  // no mount between p and its parent: p is its own volume root
  for (auto dir = p; !dir.empty() && dir != dir.root_path(); dir = dir.parent_path()) {
    struct stat d{};
    if (::stat(dir.c_str(), &d) != 0)
      break;
    struct stat dparent{};
    if (::stat(dir.parent_path().c_str(), &dparent) != 0)
      break;
    if (d.st_dev != dparent.st_dev)
      return dir;
  }
  return p;
}

std::filesystem::path recorded_install_location() {
  // Linux has no registry, and no Linux install method (QtIFW, AppImage,
  // Flatpak) records a location the way a Windows installer does. Returning
  // empty is the honest answer here: "nothing recorded one" is what a caller
  // has to be able to represent, and inventing a path would make the caller
  // treat an arbitrary directory as the install root.
  return {};
}

void *load_shared_library(const std::filesystem::path &path) {
  // RTLD_LOCAL, not RTLD_GLOBAL: a GMM plugin's symbols must not leak into the
  // process-wide namespace, where they could interpose on another plugin that
  // ships the same symbol. RTLD_LAZY so a plugin that resolves a symbol only
  // on a rarely-taken path does not fail to load over it.
  return ::dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
}

void *shared_library_symbol(void *handle, const char *name) {
  return handle ? ::dlsym(handle, name) : nullptr;
}

void unload_shared_library(void *handle) noexcept {
  if (handle)
    ::dlclose(handle);
}

const char *dlerror_message() {
  const char *msg = ::dlerror();
  return msg ? msg : "";
}

bool poll_process_exit(std::int64_t pid, int &status) {
  pid_t r = -1;
  if (pid > 0) {
    do {
      r = ::waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    } while (r < 0 && errno == EINTR);
  }
  if (r < 0) {
    if (pid > 0 && errno != ECHILD)
      return false;
    status = -1;
  }
  return r != 0;
}

std::vector<GameProcessInfo> game_process_info(const std::vector<std::int64_t> &pids) {
  std::vector<GameProcessInfo> result;
  for (const auto pid : pids) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(stat, line))
      continue;
    const auto begin = line.find('(');
    const auto end = line.rfind(')');
    if (begin == std::string::npos || end == std::string::npos || begin >= end)
      continue;
    char state;
    long long parent;
    if (std::sscanf(line.c_str() + end + 1, " %c %lld", &state, &parent) == 2)
      result.push_back({pid, parent, line.substr(begin + 1, end - begin - 1), state});
  }
  return result;
}

bool poll_game_exit(std::int64_t pid, int &code) {
  int status = -1;
  if (!poll_process_exit(pid, status))
    return false;
  code = -1;
  if (status >= 0 && WIFEXITED(status))
    code = WEXITSTATUS(status);
  else if (status >= 0 && WIFSIGNALED(status))
    code = 128 + WTERMSIG(status);
  return true;
}

bool terminate_game_group(std::int64_t pid) {
  if (pid <= 1)
    return false;
  const auto group = -static_cast<pid_t>(pid);
  return ::kill(group, SIGTERM) == 0 || errno == ESRCH ||
         ::kill(group, SIGKILL) == 0 || errno == ESRCH;
}

void terminate_process(std::int64_t pid) {
  if (pid > 0)
    ::kill(static_cast<pid_t>(pid), SIGTERM);
}

void close_child_descriptors(unsigned first, long limit) noexcept {
#ifdef SYS_close_range
  if (::syscall(SYS_close_range, first, ~0U, 0) == 0)
    return;
#endif
  for (long fd = first; fd < limit; ++fd)
    ::close(static_cast<int>(fd));
}

std::int64_t spawn_detached_process(const std::filesystem::path &executable,
                                    const std::vector<std::string> &argv,
                                    const std::filesystem::path &work_dir,
                                    bool shell_fallback,
                                    const std::filesystem::path &stderr_log_path) {
  if (argv.empty() || executable.empty())
    return -1;

  // Both the argv array, optional /bin/sh fallback argv, and the executable
  // string are prepared BEFORE the fork, so no allocation happens in the child
  // where it could deadlock against a malloc lock the parent held at fork time.
  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (const auto &a : argv)
    args.push_back(const_cast<char *>(a.c_str()));
  args.push_back(nullptr);

  std::vector<char *> sh_args;
  if (shell_fallback) {
    sh_args.reserve(args.size() + 2);
    sh_args.push_back(const_cast<char *>("sh"));
    for (std::size_t i = 0; args[i] != nullptr; ++i)
      sh_args.push_back(args[i]);
    sh_args.push_back(nullptr);
  }
  const std::string exe(executable.string());
  const std::string wdir(work_dir.string());
  const std::string err_log(stderr_log_path.string());

  const long limit = ::sysconf(_SC_OPEN_MAX);
  if (limit < 0)
    return -1;
  const pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    if (::setsid() < 0 || (!wdir.empty() && ::chdir(wdir.c_str()) != 0))
      ::_exit(1);
    // Keep stdout and, unless capture succeeds, stderr. An open may
    // itself return the destination when a standard descriptor was closed.
    close_child_descriptors(3, limit);
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull < 0 || ::dup2(devnull, STDIN_FILENO) < 0)
      ::_exit(1);
    if (devnull != STDIN_FILENO)
      ::close(devnull);
    if (!err_log.empty()) {
      // Verify the opened object before truncating it. A symlink, hard
      // link or FIFO in the cache must not redirect or stall the launch.
      const int errfd = ::open(err_log.c_str(),
                               O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK, 0600);
      if (errfd >= 0) {
        struct stat st {};
        if (::fstat(errfd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_uid == ::geteuid() && st.st_nlink == 1 &&
            ::ftruncate(errfd, 0) == 0) {
          if (::dup2(errfd, STDERR_FILENO) < 0)
            ::_exit(1);
          if (errfd != STDERR_FILENO)
            ::close(errfd);
        } else {
          ::close(errfd);
        }
      }
    }
    // execvp, not execv: a bare name is resolved through PATH the way the
    // native launcher always has, and a path containing a separator is exec'd
    // directly, which is what the Proton path needs.
    ::execvp(exe.c_str(), args.data());
    if (shell_fallback)
      ::execv("/bin/sh", sh_args.data());
    ::_exit(1);
  }
  // setsid isolates the terminal but preserves parentage. Return the waitable
  // child so the launcher can report startup before collecting its status.
  return static_cast<std::int64_t>(pid);
}

std::int64_t spawn_detached_process_with_env(
    const std::filesystem::path &executable, const std::vector<std::string> &argv,
    const std::filesystem::path &work_dir,
    const std::vector<std::pair<std::string, std::string>> &env_overrides,
    bool sanitize_appimage_env, bool double_fork) {
  if (argv.empty() || executable.empty())
    return -1;

  std::filesystem::path resolved = executable;
  if (resolved.string().find('/') == std::string::npos) {
    resolved = find_in_path(resolved.string());
    if (resolved.empty())
      return -1;
  }

  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (const auto &a : argv)
    args.push_back(const_cast<char *>(a.c_str()));
  args.push_back(nullptr);

  // Build the complete child environment in the parent before fork().
  std::vector<std::pair<std::string, std::string>> env_map;
  auto set_env_kv = [&env_map](const std::string &k, const std::string &v) {
    for (auto &kv : env_map) {
      if (kv.first == k) {
        kv.second = v;
        return;
      }
    }
    env_map.emplace_back(k, v);
  };
  auto unset_env_k = [&env_map](const std::string &k) {
    env_map.erase(std::remove_if(env_map.begin(), env_map.end(),
                                 [&k](const auto &kv) {
                                   return kv.first == k;
                                 }),
                  env_map.end());
  };

  if (environ) {
    for (char **ep = environ; *ep != nullptr; ++ep) {
      const char *entry = *ep;
      const char *eq    = std::strchr(entry, '=');
      if (!eq || eq == entry)
        continue;
      env_map.emplace_back(std::string(entry, eq), std::string(eq + 1));
    }
  }

  for (const auto &[key, orig] : process_environment_overrides()) {
    if (orig)
      set_env_kv(key, *orig);
    else
      unset_env_k(key);
  }

  if (sanitize_appimage_env)
    sanitize_child_appimage_environment(unset_env_k);

  for (const auto &[key, val] : env_overrides) {
    if (!key.empty() && key.find('=') == std::string::npos)
      set_env_kv(key, val);
  }

  std::vector<std::string> env_storage;
  env_storage.reserve(env_map.size());
  for (const auto &[k, v] : env_map)
    env_storage.push_back(k + "=" + v);

  std::vector<char *> envp;
  envp.reserve(env_storage.size() + 1);
  for (const auto &s : env_storage)
    envp.push_back(const_cast<char *>(s.c_str()));
  envp.push_back(nullptr);

  const std::string exe(resolved.string());
  const std::string wdir(work_dir.string());

  auto exec_child = [&]() {
    ::setsid();
    if (!wdir.empty())
      (void)::chdir(wdir.c_str());
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::execve(exe.c_str(), args.data(), envp.data());
    ::_exit(127);
  };

  if (!double_fork) {
    const pid_t pid = ::fork();
    if (pid < 0)
      return -1;
    if (pid == 0)
      exec_child();
    return static_cast<std::int64_t>(pid);
  }

  int pid_pipe[2] = {-1, -1};
  if (::pipe2(pid_pipe, O_CLOEXEC) != 0)
    return -1;

  const pid_t child1 = ::fork();
  if (child1 < 0) {
    ::close(pid_pipe[0]);
    ::close(pid_pipe[1]);
    return -1;
  }
  if (child1 == 0) {
    ::close(pid_pipe[0]);
    ::setsid();
    const pid_t child2 = ::fork();
    if (child2 < 0) {
      ::close(pid_pipe[1]);
      ::_exit(1);
    }
    if (child2 == 0) {
      ::close(pid_pipe[1]);
      exec_child();
    }
    (void)::write(pid_pipe[1], &child2, sizeof(child2));
    ::close(pid_pipe[1]);
    ::_exit(0);
  }

  ::close(pid_pipe[1]);
  pid_t grandchild_pid = -1;
  const ssize_t got    = ::read(pid_pipe[0], &grandchild_pid, sizeof(grandchild_pid));
  ::close(pid_pipe[0]);

  int status = 0;
  while (::waitpid(child1, &status, 0) < 0 && errno == EINTR) {
  }

  if (got != static_cast<ssize_t>(sizeof(grandchild_pid)) || grandchild_pid <= 0)
    return -1;
  return static_cast<std::int64_t>(grandchild_pid);
}

GuardedStack allocate_guarded_stack(std::size_t usable_bytes) {
  if (usable_bytes == 0)
    return {};
  long page_sz                = ::sysconf(_SC_PAGESIZE);
  const std::size_t page_size = page_sz > 0 ? static_cast<std::size_t>(page_sz) : 4096U;
  const std::size_t rounded_usable =
      ((usable_bytes + page_size - 1) / page_size) * page_size;
  if (rounded_usable > SIZE_MAX - page_size)
    return {};
  const std::size_t total_size = page_size + rounded_usable;

  void *mem = ::mmap(nullptr, total_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
  if (mem == MAP_FAILED)
    return {};

  if (::mprotect(mem, page_size, PROT_NONE) != 0) {
    ::munmap(mem, total_size);
    return {};
  }

  return GuardedStack{mem, static_cast<char *>(mem) + total_size, total_size};
}

void free_guarded_stack(GuardedStack &stack) noexcept {
  if (stack.base && stack.total_size > 0)
    ::munmap(stack.base, stack.total_size);
  stack = {};
}

bool set_process_env_var(const std::string &key, const std::string &value) {
  // overwrite = 1: the caller's value replaces the inherited one, which is the
  // whole point of an explicit launch override.
  return ::setenv(key.c_str(), value.c_str(), 1) == 0;
}

bool unset_process_env_var(const std::string &key) {
  return ::unsetenv(key.c_str()) == 0;
}

bool filesystem_is_case_insensitive() {
  // The build target is Linux; the filesystem could still be NTFS via ntfs-3g
  // or exFAT via a driver, so this is not a compile-time constant in
  // principle. In practice every path index here is built per-game-directory
  // on an ext4/btrfs/XFS volume, and answering "false" is the conservative
  // choice: a case-sensitive index on a case-insensitive volume still resolves
  // every path it can see, while the reverse silently misses files.
  return false;
}

bool filesystem_is_case_insensitive(const std::filesystem::path &) {
  return filesystem_is_case_insensitive();
}

std::string machine_id() {
  // /etc/machine-id is the systemd location and is authoritative on a current
  // install; /var/lib/dbus/machine-id is the older dbus copy of the same value
  // and is all a non-systemd system has.
  for (const char *const path : {"/etc/machine-id", "/var/lib/dbus/machine-id"}) {
    std::ifstream f(path);
    std::string id;
    f >> id;
    if (!id.empty())
      return id;
  }
  return {};
}

std::optional<std::int64_t> file_birth_time(const std::filesystem::path &path) {
  struct statx stx{};
  // statx is Linux-only and only available from glibc 2.28 / kernel 4.11.
  // Without it the caller falls back to mtime, which is what it did before.
  if (::statx(AT_FDCWD, path.c_str(), 0, STATX_BTIME, &stx) != 0 ||
      !(stx.stx_mask & STATX_BTIME))
    return std::nullopt;
  return static_cast<std::int64_t>(stx.stx_btime.tv_sec);
}

int open_truncated_write_fd(const std::string &path) {
  return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

void write_raw_fd(int fd, const char *data, std::size_t size) {
  while (size > 0) {
    const auto n = ::write(fd, data, size);
    if (n <= 0)
      return;
    data += n;
    size -= static_cast<std::size_t>(n);
  }
}

void close_raw_fd(int fd) {
  ::close(fd);
}

CgroupHandle create_launch_cgroup(const std::string &name) {
  namespace fs = std::filesystem;
  const auto uid = std::to_string(getuid());
  const fs::path base = "/sys/fs/cgroup/user.slice/user-" + uid + ".slice/user@" +
                        uid + ".service";
  // Never create a delegation base or adopt a previous session directory.
  for (const auto &parent : {base / "app.slice", base}) {
    auto path = (parent / ("gmm-" + fs::path(name).filename().string() + "-XXXXXX")).string();
    if (mkdtemp(path.data()))
      return {path};
  }
  return {};
}

Membership launch_membership(const CgroupHandle &h) {
  if (h.path.empty())
    return Membership::Empty;
  const int fd = open((h.path + "/cgroup.procs").c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return Membership::Unknown;
  char byte;
  const auto count = read(fd, &byte, 1);
  close(fd);
  if (count < 0)
    return Membership::Unknown;
  if (count > 0)
    return Membership::Populated;
  // populated includes nested groups. Missing, malformed or unreadable
  // events never authorize session cleanup.
  std::ifstream events(h.path + "/cgroup.events");
  std::string key;
  int value;
  while (events >> key >> value) {
    if (key == "populated")
      return value ? Membership::Populated : Membership::Empty;
  }
  return Membership::Unknown;
}

bool cgroup_kill(const CgroupHandle &h) {
  if (h.path.empty())
    return false;
  const int fd = open((h.path + "/cgroup.kill").c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  const auto written = write(fd, "1", 1);
  return close(fd) == 0 && written == 1;
}

void cgroup_remove(const CgroupHandle &h) {
  if (h.path.empty())
    return;
  // Remove only an empty directory, never a file, symlink or populated group.
  (void)::rmdir(h.path.c_str());
}

static bool peek_child(int64_t pid, siginfo_t &info) {
  if (pid <= 0)
    return false;
  int result;
  do {
    result = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

SupervisorState supervisor_state(int64_t pid) {
  siginfo_t info{};
  if (!peek_child(pid, info))
    return SupervisorState::Unknown;
  if (!info.si_pid)
    return SupervisorState::Running;
  if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED)
    return SupervisorState::Signaled;
  // A normal exit carries the command status after ECHILD, including failures.
  return info.si_code == CLD_EXITED ? SupervisorState::Finished : SupervisorState::Unknown;
}

std::string request_launch_stop(int64_t pid, const CgroupHandle &h) {
  const auto state = supervisor_state(pid);
  const auto members = session_membership(state, h);
  if (members == Membership::Unknown)
    return "Cannot verify launch processes. Close the game and its helpers manually.";
  if (members == Membership::Populated && !cgroup_kill(h))
    return "Could not write cgroup.kill.";
  // Also cover children handed off outside the original cgroup. The
  // unreaped direct child pins this PID even if it exits before kill().
  if (state == SupervisorState::Running && kill(pid, SIGTERM) != 0)
    return std::string("Could not stop the launch supervisor: ") + std::strerror(errno);
  return {};
}

namespace {
// POD-only wire format for the launch result pipe. LaunchResult contains a
// std::string (cgroup_path) whose internal heap pointers are only valid in the
// child's address space after fork(); serializing the whole struct across the
// pipe leaves the parent with garbage pointers, and a later std::string
// assignment operator-deletes memory it never allocated (ASan
// alloc-dealloc-mismatch). Only the trivially copyable fields cross the pipe;
// the parent rebuilds cgroup_path from its own local CgroupHandle.
struct LaunchResultWire {
  int64_t pid           = -1;
  bool joined_cgroup    = false;
  bool overlay_launched = false;
  char error[512]       = {};  // NUL-terminated, truncated; POD so it survives fork
};

constexpr char helper_name[] = "gmm-internal-launch-supervisor";
constexpr char logged_helper_name[] = "gmm-internal-launch-supervisor-with-log";
constexpr int control_fd = 3;
constexpr int helper_log_fd = 4;

bool send_all(int fd, const void *data, size_t size) {
  auto *bytes = static_cast<const char *>(data);
  while (size) {
    const auto n = send(fd, bytes, size, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    bytes += n;
    size -= n;
  }
  return true;
}

bool receive_result(int fd, LaunchResultWire &wire) {
  auto *bytes = reinterpret_cast<char *>(&wire);
  size_t remaining = sizeof(wire);
  while (remaining) {
    const auto n = recv(fd, bytes, remaining, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    bytes += n;
    remaining -= n;
  }
  return true;
}

// Only signal direct, waitable children. This single-threaded subreaper
// cannot reuse their PIDs until it reaps them. On each parent's exit its
// surviving children (including setsid helpers) become direct children.
static void stop_children(int sig, std::unordered_set<pid_t> &requested,
                          LaunchDescendants descendants) {
  auto signal_child = [&](pid_t child) {
    siginfo_t info{};
    if (!peek_child(child, info) || info.si_pid || (sig == SIGTERM && requested.count(child)))
      return;
    if (kill(child, sig) == 0)
      requested.insert(child);
  };
  std::ifstream children("/proc/thread-self/children");
  if (children) {
    pid_t child;
    while (children >> child)
      signal_child(child);
  } else {
    // Older kernels may lack CONFIG_PROC_CHILDREN. The snapshot only
    // supplies candidates, never authority to signal a numeric PID.
    for (auto pid : descendants(getpid()))
      signal_child(static_cast<pid_t>(pid));
  }
}

[[noreturn]] void supervise_launch(bool has_log, LaunchSetup setup, LaunchLog adopt,
                                   LaunchTrace trace, LaunchDescendants descendants) {
  if (fcntl(control_fd, F_SETFD, FD_CLOEXEC) < 0)
    _exit(1);
  if (has_log) {
    if (fcntl(helper_log_fd, F_SETFD, FD_CLOEXEC) < 0)
      _exit(1);
    adopt(helper_log_fd);
  }
  // HeadlessLauncher reads a normal exit code. Use shell convention for signals.
  const auto exit_code = [](int status) {
    if (WIFEXITED(status))
      return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
  };

  sigset_t events, previous;
  sigemptyset(&events);
  sigaddset(&events, SIGTERM);
  sigaddset(&events, SIGCHLD);
  if (prctl(PR_SET_CHILD_SUBREAPER, 1) != 0 || setpgid(0, 0) != 0 ||
      sigprocmask(SIG_BLOCK, &events, &previous) != 0 ||
      signal(SIGCHLD, SIG_DFL) == SIG_ERR || signal(SIGTERM, SIG_DFL) == SIG_ERR)
    _exit(1);

  pid_t game = fork();
  if (game < 0)
    _exit(1);

  if (game == 0) {
    if (sigprocmask(SIG_SETMASK, &previous, nullptr) != 0)
      _exit(1);
    std::vector<uint8_t> request;
    uint8_t buffer[8192];
    for (;;) {
      const auto n = recv(control_fd, buffer, sizeof(buffer), 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        _exit(1);
      if (!n)
        break;
      request.insert(request.end(), buffer, buffer + n);
    }
    LaunchResultWire wire;
    bool wait_for_child = false;
    try {
      LinuxPlatform platform;
      const auto result = setup(request, platform, wire.joined_cgroup, wait_for_child);
      wire.pid = result.pid;
      wire.overlay_launched = result.overlay_launched;
      std::strncpy(wire.error, result.error.c_str(), sizeof(wire.error) - 1);
    } catch (const std::exception &) {
      std::strcpy(wire.error, "The launch helper could not prepare the game.");
    }
    const bool reported = send_all(control_fd, &wire, sizeof(wire));
    close(control_fd);
    if (wait_for_child && wire.pid > 0 && wire.pid != getpid()) {
      int status;
      pid_t waited;
      do {
        waited = waitpid(static_cast<pid_t>(wire.pid), &status, 0);
      } while (waited < 0 && errno == EINTR);
      _exit(waited > 0 ? exit_code(status) : 1);
    }
    _exit(reported && wire.pid > 0 ? 0 : 1);
  }
  close(control_fd);
  // Only the launcher supplies the exit code. Reap adopted descendants too.
  int result = 1;
  using Clock = std::chrono::steady_clock;
  auto deadline = Clock::time_point::max();
  std::unordered_set<pid_t> requested;
  while (true) {
    int status;
    pid_t p = waitpid(-1, &status, WNOHANG);
    if (p < 0) {
      if (errno == ECHILD)
        break;
      if (errno == EINTR)
        continue;
      std::abort();
    }
    if (!p) {
      // Synchronous signal consumption avoids a lost TERM between
      // checking for children and sleeping. Never reset the grace period.
      const bool stopping = deadline != Clock::time_point::max();
      if (stopping)
        stop_children(Clock::now() >= deadline ? SIGKILL : SIGTERM, requested, descendants);
      const timespec interval{0, 100000000};
      if (sigtimedwait(&events, nullptr, stopping ? &interval : nullptr) == SIGTERM &&
          !stopping)
        deadline = Clock::now() + std::chrono::seconds(3);
      continue;
    }
    if (p == game) {
      result = exit_code(status);
      game = -1;
    }
    requested.erase(p);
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
    trace(line + "\n");
  }
  _exit(result);
}
}  // namespace

void dispatch_launch_helper(const char *name, LaunchSetup setup, LaunchLog adopt,
                            LaunchTrace trace, LaunchDescendants descendants) {
  if (!name)
    return;
  const bool logged = std::strcmp(name, logged_helper_name) == 0;
  if (logged || std::strcmp(name, helper_name) == 0)
    supervise_launch(logged, setup, adopt, trace, descendants);
}

int duplicate_launch_descriptor(int fd) {
  return fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 5);
}

bool join_launch_group(const std::string &path) {
  if (path.empty())
    return false;
  std::ofstream membership(path + "/cgroup.procs");
  membership << getpid();
  membership.close();
  return bool(membership);
}

std::filesystem::path launch_executable_path(const std::filesystem::path &exec_path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  // Resolve linked game directories to match the overlay mount, but keep
  // the final name (including an explicit executable symlink) for sibling
  // lookup. A copied loader under a linked directory gets the same real
  // parent. Missing staging-only components remain in the logical path.
  const auto directory = exec_path.has_parent_path() ? exec_path.parent_path() : fs::path(".");
  const auto parent = fs::weakly_canonical(directory, ec);
  return !ec && !parent.empty() ? parent / exec_path.filename() : exec_path;
}

LaunchResult spawn_launch_supervisor(const std::vector<uint8_t> &request,
                                     CgroupHandle cgroup, int log) {
  const auto launch_failure = [](const std::string &why) {
    LaunchResult failed;
    failed.error = why;
    return failed;
  };
  const long limit = sysconf(_SC_OPEN_MAX);
  int channel[2];
  if (limit < 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel) != 0) {
    const int error = errno;
    if (log >= 0)
      close(log);
    cgroup_remove(cgroup);
    return launch_failure(std::string("Could not prepare launch: ") + std::strerror(error));
  }

  const char *name = log >= 0 ? logged_helper_name : helper_name;
  char *const argv[] = {const_cast<char *>(name), nullptr};
  const pid_t supervisor = fork();
  if (supervisor == 0) {
    // No locks, callbacks, allocations or filesystem traversal in the
    // threaded parent's child. dup2(fd, fd) would leave CLOEXEC set.
    if (dup2(channel[1], control_fd) < 0 || fcntl(control_fd, F_SETFD, 0) < 0)
      _exit(1);
    if (channel[0] < control_fd)
      close(channel[0]);
    if (channel[1] < control_fd)
      close(channel[1]);
    if (log >= 0 && dup2(log, helper_log_fd) < 0)
      _exit(1);
    close_child_descriptors(log >= 0 ? 5 : 4, limit);
    execv("/proc/self/exe", argv);
    _exit(1);
  }
  const int fork_error = errno;
  if (log >= 0)
    close(log);
  close(channel[1]);
  if (supervisor < 0) {
    close(channel[0]);
    cgroup_remove(cgroup);
    return launch_failure(std::string("Could not fork the launch supervisor: ") +
                          std::strerror(fork_error));
  }

  LaunchResultWire wire;
  const bool sent = send_all(channel[0], request.data(), request.size());
  shutdown(channel[0], SHUT_WR);
  const bool received = sent && receive_result(channel[0], wire);
  close(channel[0]);

  // Never publish the supervisor PID for a failed or incomplete launch.
  if (!received || wire.pid <= 0) {
    // A reporter can die with live descendants. Request cancellation and
    // retain ownership of the child and group until the final reap.
    (void)kill(supervisor, SIGTERM);
    const auto reap = [supervisor, cgroup] {
      while (waitpid(supervisor, nullptr, 0) < 0 && errno == EINTR) {}
      cgroup_remove(cgroup);
    };
    try {
      std::thread(reap).detach();
    } catch (const std::system_error &) {
      reap();
    }
    if (!received)
      return launch_failure("The launch process ended before reporting a result.");
    wire.error[sizeof(wire.error) - 1] = '\0';
    LaunchResult failed;
    failed.error = wire.error[0] ? std::string(wire.error)
                                 : std::string("The game could not be started.");
    return failed;
  }

  // Rebuild the full result from the POD wire data + local state:
  // cgroup_path is already held by the parent, and
  // the tracked PID is the subreaper supervisor (existing behavior).
  LaunchResult result;
  result.pid              = static_cast<int64_t>(supervisor);
  result.overlay_launched = wire.overlay_launched;
  if (!wire.joined_cgroup) {
    cgroup_remove(cgroup);
    cgroup.path.clear();
  }
  result.cgroup_path = cgroup.path;
  return result;
}

int64_t spawn_overlay(OverlayLaunchArgs ca, const std::filesystem::path &log_path,
                      int &setup_code, bool &capturing) {
  setup_code = -1;
  // Publish a private file without truncating through a link or sharing an
  // inode with a previous session that may still have the file open.
  auto temporary = log_path.string() + ".XXXXXX";
  int stderr_fd = mkostemp(temporary.data(), O_CLOEXEC);
  if (stderr_fd >= 0 && rename(temporary.c_str(), log_path.c_str()) != 0) {
    close(stderr_fd);
    unlink(temporary.c_str());
    stderr_fd = -1;
  }
  capturing = stderr_fd >= 0;

  // A setup error writes one byte. Successful exec closes the pipe even
  // when the new executable immediately exits with a setup-like exit code.
  int setup[2];
  if (pipe2(setup, O_CLOEXEC) != 0) {
    if (stderr_fd >= 0)
      close(stderr_fd);
    return -1;
  }

  // Redirection below may replace any standard descriptor that was closed
  // on entry. Keep the setup writer outside that range.
  if (setup[1] <= STDERR_FILENO) {
    const int writer = fcntl(setup[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    close(setup[1]);
    if (writer < 0) {
      close(setup[0]);
      if (stderr_fd >= 0)
        close(stderr_fd);
      return -1;
    }
    setup[1] = writer;
  }

  ca.stderr_fd = stderr_fd;
  ca.setup_fd = setup[1];
  constexpr size_t STACK_SIZE = 256U * 1024U;

  // Clone into new user + mount namespace.
  // With CLONE_NEWUSER the child starts with the parent's UID in the new
  // namespace, and IS the namespace owner, so it can write its own uid_map.
  // CLONE_VFORK blocks the parent until the child execs or exits - after
  // clone() returns the child's stack is no longer live, so we can unmap it
  // immediately (no waiting needed).
  GuardedStack stack = allocate_guarded_stack(STACK_SIZE);
  if (!stack.valid()) {
    close(setup[0]);
    close(setup[1]);
    if (stderr_fd >= 0)
      close(stderr_fd);
    return -1;
  }

  pid_t pid = clone(
      [](void *arg) -> int {
        auto *ca       = static_cast<const OverlayLaunchArgs *>(arg);
        auto write_str = [](const char *s) {
          if (!s)
            return;
          size_t n = 0;
          while (s[n] != '\0')
            ++n;
          (void)write(STDERR_FILENO, s, n);
        };
        auto write_err = [&write_str](const char *prefix, int err) {
          write_str(prefix);
          char buf[24];
          size_t pos     = sizeof(buf);
          unsigned int u = err >= 0 ? static_cast<unsigned int>(err) : 0U;
          if (err < 0) {
            write_str("-");
            u = static_cast<unsigned int>(-(err + 1)) + 1U;
          }
          do {
            buf[--pos] = static_cast<char>('0' + (u % 10U));
            u /= 10U;
          } while (u > 0U && pos > 0U);
          (void)write(STDERR_FILENO, buf + pos, sizeof(buf) - pos);
          write_str("\n");
        };

        // ---- In new user + mount namespace ----
        // Namespace zero maps to the invoking host UID/GID. An executable
        // sees namespace root, with no additional privileges on the host.
        auto fail = [ca](unsigned char code) {
          ssize_t n;
          do {
            n = write(ca->setup_fd, &code, sizeof(code));
          } while (n < 0 && errno == EINTR);
          _exit(code);
        };
        if (ca->stderr_fd >= 0) {
          if (ca->stderr_fd == STDERR_FILENO) {
            if (fcntl(STDERR_FILENO, F_SETFD, 0) < 0)
              fail(17);
          } else {
            if (dup2(ca->stderr_fd, STDERR_FILENO) < 0)
              fail(17);
            close(ca->stderr_fd);
          }
        }
        int fd = open("/proc/self/setgroups", O_WRONLY);
        if (fd >= 0) {
          if (write(fd, "deny", 4) < 0) {
            close(fd);
            fail(12);
          }
          close(fd);
        }

        fd = open("/proc/self/uid_map", O_WRONLY);
        if (fd < 0)
          fail(6);
        if (write(fd, ca->uid_map, ca->uid_map_len) < 0) {
          close(fd);
          fail(13);
        }
        close(fd);

        fd = open("/proc/self/gid_map", O_WRONLY);
        if (fd < 0)
          fail(7);
        if (write(fd, ca->gid_map, ca->gid_map_len) < 0) {
          close(fd);
          fail(14);
        }
        close(fd);

        // We retain full ns-owner capabilities - mount overlay
        if (mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
          write_err("Overlay: mount(MS_PRIVATE) failed, errno=", errno);
          fail(8);
        }

        if (ca->has_extra_lowerdirs) {
          if (mount(ca->game_dir, ca->orig_dir, "", MS_BIND, NULL) != 0) {
            write_err("Overlay: mount(bind orig game_dir) failed, errno=", errno);
            fail(16);
          }
        }

        if (mount("overlay", ca->mount_point, "overlay", 0, ca->overlay_data) != 0) {
          write_str("Overlay: mount(overlay) failed, data=");
          write_str(ca->overlay_data);
          write_err(" errno=", errno);
          fail(9);
        }

        if (mount(ca->mount_point, ca->game_dir, "", MS_BIND, NULL) != 0) {
          write_err("Overlay: mount(bind overlay mount over game_dir) failed, errno=",
                    errno);
          fail(10);
        }

        // Optional extra bind mount (e.g. per-profile local saves): mount the
        // real source dir over the game-facing target dir so the game's writes
        // to the target land in the source. Best-effort - a missing source or a
        // mount failure logs to stderr but does not abort the launch (the game
        // runs with plain (non-local) saves in that case).
        if (ca->bind_mount_source[0] != '\0' && ca->bind_mount_target[0] != '\0') {
          if (access(ca->bind_mount_source, R_OK | W_OK) == 0) {
            if (mount(ca->bind_mount_source, ca->bind_mount_target, "", MS_BIND,
                      NULL) != 0) {
              write_err("Overlay: bind mount (local saves) failed, errno=", errno);
            } else {
              write_str("Overlay: bind mount (local saves) installed\n");
            }
          } else {
            write_str("Overlay: bind mount (local saves) source missing, skipping\n");
          }
        }

        setsid();

        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          dup2(devnull, STDIN_FILENO);
          dup2(devnull, STDOUT_FILENO);
          if (devnull > STDERR_FILENO)
            close(devnull);
        }

        // Per-executable working directory (cwd, empty = game_dir). The
        // overlay mount is already in place at this point, so a cwd inside
        // the game dir resolves to the merged view.
        (void)chdir(ca->cwd);

        execv(ca->exec_argv[0], ca->exec_argv);

        if (!ca->is_wrapper && ca->sh_argv)
          execv("/bin/sh", ca->sh_argv);
        write_err("Overlay: exec failed, errno=", errno);
        fail(11);
        return 11;
      },
      stack.top, CLONE_VFORK | CLONE_NEWUSER | CLONE_NEWNS | SIGCHLD, &ca);

  close(setup[1]);
  if (stderr_fd >= 0)
    close(stderr_fd);
  free_guarded_stack(stack);
  if (pid < 0) {
    close(setup[0]);
    return -1;
  }

  unsigned char code = 0;
  ssize_t n;
  do {
    n = read(setup[0], &code, sizeof(code));
  } while (n < 0 && errno == EINTR);
  close(setup[0]);
  if (n > 0) {
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    setup_code = code;
    return -1;
  }
  setup_code = n < 0 ? -1 : 0;
  return pid;
}

}  // namespace engine
