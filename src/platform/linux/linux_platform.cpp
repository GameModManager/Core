#ifndef __linux__
#error "This file should only be compiled on the correct platform"
#endif

#include "platform/linux/linux_platform.h"

#include "platform/file_type_dispatch.h"
#include "platform/linux/linux_file_type_dispatch.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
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

std::filesystem::path configured_data_dir() {
  return LinuxPlatform{}.data_dir();
}

std::filesystem::path LinuxPlatform::data_dir() const {
  if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
    return std::filesystem::path(xdg) / "GameModManager";
  const auto *home = std::getenv("HOME");
  if (!home || !*home)
    return "/tmp/GameModManager";
  return std::filesystem::path(home) / ".local/share/GameModManager";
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

  // Keep the original bytes, including line endings, for every untouched line.
  struct MimeGroup {
    std::string header;
    std::vector<std::string> lines;
  };

  struct DesktopFile {
    std::filesystem::path target;
    std::string newline = "\n";
    std::vector<MimeGroup> groups = {MimeGroup{}};  // Preamble
    std::optional<struct stat> original;
  };

  std::string_view trimmed(std::string_view line) {
    const auto start = line.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos)
      return {};
    return line.substr(start, line.find_last_not_of(" \t\r\n") - start + 1);
  }

  std::filesystem::path xdg_dir_or(const char *env_var,
                                   const std::filesystem::path &fallback) {
    if (const char *val = std::getenv(env_var); val && val[0] != '\0') {
      return std::filesystem::path(val);
    }
    return fallback;
  }

  bool read_desktop_file(const std::filesystem::path &path, DesktopFile &file) {
    namespace fs = std::filesystem;
    std::error_code ec;
    file.target = path;
    const auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      return true;
    if (ec)
      return false;
    if (fs::is_symlink(status)) {
      file.target = fs::canonical(path, ec);
      if (ec)
        return false;
    }
    struct stat info {};
    if (::lstat(file.target.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
      return false;

    std::ifstream input(file.target, std::ios::binary);
    if (!input)
      return false;
    file.original = info;
    std::uintmax_t bytes = 0;
    bool first = true;
    std::string line;
    while (std::getline(input, line)) {
      if (first && !line.empty() && line.back() == '\r')
        file.newline = "\r\n";
      first = false;
      if (!input.eof())
        line += '\n';
      bytes += line.size();
      const auto content = trimmed(line);
      if (!content.empty() && content.front() == '[' && content.back() == ']')
        file.groups.push_back({line, {}});
      else
        file.groups.back().lines.push_back(line);
    }
    return input.eof() && !input.bad() &&
           bytes == static_cast<std::uintmax_t>(info.st_size);
  }

  // Reject changed or newly appeared targets before committing the sibling.
  bool unchanged_target(const DesktopFile &file) {
    struct stat current {};
    if (::lstat(file.target.c_str(), &current) != 0)
      return !file.original && errno == ENOENT;
    if (!file.original)
      return false;
    const auto &prior = *file.original;
    return current.st_dev == prior.st_dev && current.st_ino == prior.st_ino &&
           current.st_size == prior.st_size &&
           current.st_ctim.tv_sec == prior.st_ctim.tv_sec &&
           current.st_ctim.tv_nsec == prior.st_ctim.tv_nsec;
  }

  std::string desktop_contents(const DesktopFile &file) {
    std::string text;
    for (const auto &group : file.groups) {
      text += group.header;
      for (const auto &line : group.lines)
        text += line;
    }
    return text;
  }

  bool write_desktop_file(const DesktopFile &file) {
    namespace fs = std::filesystem;
    const auto text = desktop_contents(file);
    std::error_code ec;
    const auto &target = file.target;
    fs::create_directories(target.parent_path(), ec);
    if (ec)
      return false;
    // Exclusive creation prevents a stale sibling or symlink being truncated.
    std::string tmp = target.string() + ".gmm_tmp.XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0)
      return false;
    FILE *f = ::fdopen(fd, "wb");
    if (!f) {
      ::close(fd);
      fs::remove(tmp, ec);
      return false;
    }
    bool ok =
        text.empty() || std::fwrite(text.data(), 1, text.size(), f) == text.size();
    ok = (std::fflush(f) == 0) && ok;
    if (ok && file.original)
      ok = ::fchmod(fd, file.original->st_mode & 0777) == 0;
    ok = (::fsync(fd) == 0) && ok;
    ok = (std::fclose(f) == 0) && ok;
    ok = ok && unchanged_target(file);
    if (ok)
      fs::rename(tmp, target, ec);
    if (!ok || ec) {
      fs::remove(tmp, ec);
      return false;
    }
    return true;
  }

  bool matches_key(std::string_view line, std::string_view key) {
    const auto eq = line.find('=');
    return eq != std::string_view::npos && trimmed(line.substr(0, eq)) == key;
  }

  void append_line(MimeGroup &group, const std::string &line,
                   const std::string &newline) {
    auto &previous = group.lines.empty() ? group.header : group.lines.back();
    if (!previous.empty() && previous.back() != '\n')
      previous += newline;
    group.lines.push_back(line + newline);
  }

  MimeGroup &append_group(DesktopFile &file, const std::string &header) {
    auto &last = file.groups.back();
    auto &previous = last.lines.empty() ? last.header : last.lines.back();
    if (!previous.empty() && previous.back() != '\n')
      previous += file.newline;
    file.groups.push_back({header + file.newline, {}});
    return file.groups.back();
  }

  void set_entry(MimeGroup &group, const std::string &key, const std::string &value,
                 const std::string &newline) {
    bool found = false;
    for (auto &line : group.lines) {
      if (!matches_key(line, key))
        continue;
      found = true;
      const auto begin = line.find('=') + 1;
      const auto end = line.find_last_not_of(" \t\r\n") + 1;
      line.replace(begin, end - begin, value);
    }
    if (!found)
      append_line(group, key + "=" + value, newline);
  }

  bool set_mimeapps_scheme(const std::filesystem::path &path, const std::string &scheme,
                           const std::string &desktop_id, bool desktop_specific) {
    DesktopFile file;
    if (!read_desktop_file(path, file))
      return false;

    const auto app = desktop_id + ".desktop";
    bool found_defaults = false;
    for (auto &group : file.groups) {
      const auto header = trimmed(group.header);
      if (header == "[Default Applications]") {
        found_defaults = true;
        set_entry(group, scheme, app, file.newline);
      } else if (header == "[Added Associations]") {
        if (!desktop_specific) {
          set_entry(group, scheme, app + ";", file.newline);
          continue;
        }
        // Desktop-specific files may only override defaults. Drop the invalid
        // header only if removing our association emptied the group.
        auto &lines = group.lines;
        const auto old_size = lines.size();
        const auto match = [&](const auto &line) { return matches_key(line, scheme); };
        lines.erase(std::remove_if(lines.begin(), lines.end(), match), lines.end());
        if (lines.size() != old_size && lines.empty())
          group.header.clear();
      }
    }
    if (!found_defaults)
      append_line(append_group(file, "[Default Applications]"), scheme + "=" + app,
                  file.newline);
    return write_desktop_file(file);
  }

  bool kde_desktop() {
    const char *desktop = std::getenv("XDG_CURRENT_DESKTOP");
    std::istringstream names(desktop ? desktop : "");
    std::string name;
    while (std::getline(names, name, ':')) {
      for (auto &c : name)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (name == "kde")
        return true;
    }
    return false;
  }

  struct MimeAppsFile {
    std::filesystem::path path;
    bool desktop_specific;
  };

  // Read in priority order. Explicit registration creates every applicable
  // user file, including the legacy file for older data-only consumers.
  std::vector<MimeAppsFile> mimeapps_files() {
    const char *home = std::getenv("HOME");
    if (!home)
      return {};
    const auto config =
        xdg_dir_or("XDG_CONFIG_HOME", std::filesystem::path(home) / ".config");
    const auto data =
        xdg_dir_or("XDG_DATA_HOME", std::filesystem::path(home) / ".local" / "share");
    std::vector<MimeAppsFile> files;
    if (kde_desktop())
      files.push_back({config / "kde-mimeapps.list", true});
    files.push_back({config / "mimeapps.list", false});
    files.push_back({data / "applications" / "mimeapps.list", false});
    return files;
  }

  bool set_mimeapps_defaults(const std::string &scheme, const std::string &desktop_id) {
    const auto files = mimeapps_files();
    bool complete = !files.empty();
    for (const auto &[path, desktop_specific] : files) {
      if (!set_mimeapps_scheme(path, scheme, desktop_id, desktop_specific)) {
        std::fprintf(stderr, "Failed to update %s in %s\n", scheme.c_str(), path.c_str());
        complete = false;
      }
    }
    return complete;
  }

  std::string default_for_scheme(const std::string &scheme) {
    for (const auto &entry : mimeapps_files()) {
      const auto &path = entry.path;
      DesktopFile file;
      if (!read_desktop_file(path, file))
        return {};
      for (const auto &group : file.groups) {
        if (trimmed(group.header) != "[Default Applications]")
          continue;
        for (auto it = group.lines.rbegin(); it != group.lines.rend(); ++it) {
          if (matches_key(*it, scheme)) {
            const std::string_view line = *it;
            return std::string(trimmed(line.substr(line.find('=') + 1)));
          }
        }
      }
    }
    return {};
  }

  // Runtime default handler for `scheme` via xdg-mime query default.
  // Distinguish tool failure from a successful query with no answer.
  std::optional<std::string> query_runtime_default(const std::string &scheme) {
    std::string cmd = "xdg-mime query default " + scheme + " 2>/dev/null";
    FILE *pipe      = popen(cmd.c_str(), "r");
    if (!pipe)
      return {};
    char buf[256];
    std::string result;
    while (fgets(buf, sizeof(buf), pipe))
      result += buf;
    const bool read_ok = !std::ferror(pipe);
    if (pclose(pipe) != 0 || !read_ok)
      return std::nullopt;
    while (!result.empty() &&
           (result.back() == '\n' || result.back() == '\r' || result.back() == ' '))
      result.pop_back();
    return result;
  }

  std::string runtime_default_for_scheme(const std::string &scheme) {
    return query_runtime_default(scheme).value_or("");
  }

  bool refresh_handler_cache() {
    if (!kde_desktop())
      return true;
    if (!find_in_path("kbuildsycoca6").empty())
      return std::system("kbuildsycoca6 --noincremental 2>/dev/null") == 0;
    if (!find_in_path("kbuildsycoca5").empty())
      return std::system("kbuildsycoca5 --noincremental 2>/dev/null") == 0;
    return false;
  }

}  // namespace

// --- NXM protocol handler registration (XDG) ---

static const char *NXM_DESKTOP_FILE = "gamemodmanager-nxm.desktop";
static const char *NXM_DESKTOP_ID   = "gamemodmanager-nxm";

// Desktop Entry string escaping is undone before Exec argument quoting.
static std::string desktop_string(const std::string &value) {
  std::string out;
  for (char c : value) {
    switch (c) {
    case '\\': out += "\\\\"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default: out += c;
    }
  }
  return out;
}

static std::string desktop_argument(const std::string &value) {
  std::string quoted = "\"";
  for (char c : value) {
    if (c == '"' || c == '\\' || c == '$' || c == '`')
      quoted += '\\';
    if (c == '%')
      quoted += '%';
    quoted += c;
  }
  return desktop_string(quoted + '"');
}

static std::string handler_exec_command(const std::filesystem::path &exe,
                                        const std::string &scheme,
                                        const std::string &appimage) {
  std::string command;
  if (!appimage.empty())
    command = desktop_argument(appimage);
  else if (const char *id = std::getenv("FLATPAK_ID"); id && *id)
    command = "flatpak run " + desktop_argument(id);
  else
    command = desktop_argument(exe.string());
  return command + " --handle-" + scheme + " %u";
}

static std::string handler_entry(const std::string &scheme,
                                 const std::filesystem::path &exe,
                                 const std::string &appimage) {
  const std::string name = scheme == "nxm" ? "" : " (" + scheme + "://)";
  const std::string comment = scheme == "nxm" ? "Download Nexus Mods via nxm:// links"
      : scheme == "gmm" ? "Download mods via gmm:// links"
                        : "Download mods via modl:// links (mod.pub and other sites)";
  std::ostringstream out;
  out << "[Desktop Entry]\nType=Application\nName=GameModManager" << name
      << "\nComment=" << comment
      << "\nExec=" << handler_exec_command(exe, scheme, appimage)
      << "\nTerminal=false\nMimeType=x-scheme-handler/" << scheme
      << ";\nNoDisplay=true\nCategories=Game;\n";
  if (!appimage.empty())
    out << "X-GMM-AppImage=" << desktop_string(appimage) << '\n';
  return out.str();
}

static std::string current_appimage() {
  const char *path = std::getenv("APPIMAGE");
  return path ? path : "";
}

static std::optional<std::string>
read_handler_entry(const std::filesystem::path &desktop, struct stat &st) {
  if (::lstat(desktop.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != ::geteuid() || st.st_nlink != 1 || st.st_size > 65536)
    return {};
  std::ifstream file(desktop);
  std::ostringstream contents;
  contents << file.rdbuf();
  if (!contents || contents.str().size() != static_cast<size_t>(st.st_size))
    return {};
  return contents.str();
}

static std::string registered_appimage(const std::string &original,
                                       const std::string &scheme) {
  const std::string marker = "\nX-GMM-AppImage=";
  const auto pos = original.find(marker);
  if (pos == std::string::npos || !original.ends_with('\n'))
    return {};
  std::string old;
  for (size_t i = pos + marker.size(); i + 1 < original.size(); ++i) {
    if (original[i] != '\\') {
      old += original[i];
      continue;
    }
    switch (original[++i]) {
    case '\\': old += '\\'; break;
    case 'n': old += '\n'; break;
    case 'r': old += '\r'; break;
    case 't': old += '\t'; break;
    default: return {};
    }
  }
  if (!old.starts_with('/') || old.find('\0') != std::string::npos ||
      original != handler_entry(scheme, {}, old))
    return {};
  return old;
}

static bool write_handler_entry(const std::filesystem::path &desktop,
                                const std::string &scheme,
                                const std::filesystem::path &exe) {
  DesktopFile file;
  if (desktop.empty() || !read_desktop_file(desktop, file))
    return false;
  if (file.original && (file.original->st_uid != ::geteuid() ||
                        file.original->st_nlink != 1 || file.original->st_size > 65536))
    return false;
  const auto original = desktop_contents(file);
  if (file.original && registered_appimage(original, scheme).empty()) {
    // Explicit re-registration may replace our legacy, unmarked template.
    // Only the executable can differ, never extra keys or arguments.
    const auto legacy = handler_entry(scheme, exe, {});
    const auto start = legacy.find("\nExec=") + 6;
    const auto end = legacy.rfind(" --handle-");
    const auto suffix = legacy.substr(end);
    if (!original.starts_with(legacy.substr(0, start)) ||
        !original.ends_with(suffix) || original.size() <= start + suffix.size())
      return false;
    const auto command =
        original.substr(start, original.size() - start - suffix.size());
    if (command.find_first_of("\r\n") != std::string::npos)
      return false;
    if (command.starts_with("flatpak run ")) {
      if (command.find_first_of(" \t", 12) != std::string::npos)
        return false;
    } else {
      if (!command.starts_with("\"/") || !command.ends_with('"'))
        return false;
      for (size_t i = 1; i + 1 < command.size(); ++i) {
        if (command[i] == '"' && command[i - 1] != '\\')
          return false;
      }
    }
  }
  file.groups = {{handler_entry(scheme, exe, current_appimage()), {}}};
  return write_desktop_file(file);
}

static bool handler_registered(const std::filesystem::path &desktop,
                               const std::string &scheme) {
  std::error_code ec;
  const auto target = std::filesystem::canonical(desktop, ec);
  if (ec)
    return false;
  struct stat st {};
  const auto original = read_handler_entry(target, st);
  if (!original)
    return false;
  const auto expected = "\nExec=" + handler_exec_command(current_executable_path(),
                                                        scheme, current_appimage()) +
                        "\n";
  if (original->find(expected) == std::string::npos ||
      original->find("\nExec=") != original->rfind("\nExec="))
    return false;

  // Require the first file-based default and reject any conflicting runtime
  // result. xdg-mime can return nothing for quoted executable paths.
  const auto mime = "x-scheme-handler/" + scheme;
  const auto value = default_for_scheme(mime);
  const auto id = desktop.filename().string();
  if (value.substr(0, value.find(';')) != id)
    return false;
  const auto runtime = query_runtime_default(mime);
  return runtime && (runtime->empty() || *runtime == id);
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
  const std::string scheme = "x-scheme-handler/nxm";
  if (!write_handler_entry(nxm_desktop_path(), "nxm", exe_path))
    return false;
  const bool complete = set_mimeapps_defaults(scheme, NXM_DESKTOP_ID);
  const bool refreshed = refresh_handler_cache();
  return is_nxm_handler_registered() && complete && refreshed;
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
  return handler_registered(nxm_desktop_path(), "nxm");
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
  const std::string scheme = "x-scheme-handler/gmm";
  if (!write_handler_entry(gmm_desktop_path(), "gmm", exe_path))
    return false;
  const bool complete = set_mimeapps_defaults(scheme, GMM_DESKTOP_ID);
  const bool refreshed = refresh_handler_cache();
  return is_gmm_handler_registered() && complete && refreshed;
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
  return handler_registered(gmm_desktop_path(), "gmm");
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
  const std::string scheme = "x-scheme-handler/modl";
  if (!write_handler_entry(modl_desktop_path(), "modl", exe_path))
    return false;
  const bool complete = set_mimeapps_defaults(scheme, MODL_DESKTOP_ID);
  const bool refreshed = refresh_handler_cache();
  return is_modl_handler_registered() && complete && refreshed;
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
  return handler_registered(modl_desktop_path(), "modl");
}

// Only entries created by explicit AppImage registration carry the old path.
// Rebuild the entire old entry before replacing it, preserving custom commands.
static void refresh_appimage_entry(const std::filesystem::path &desktop,
                                   const std::string &scheme,
                                   const std::string &current) {
  struct stat st {};
  const auto original = read_handler_entry(desktop, st);
  if (!original)
    return;
  const auto old = registered_appimage(*original, scheme);
  if (old.empty() || old == current)
    return;

  // A second installation is not a move. Require a definitively missing path.
  struct stat previous {};
  if (::lstat(old.c_str(), &previous) == 0 || errno != ENOENT)
    return;
  const auto mime = "x-scheme-handler/" + scheme;
  const auto value = default_for_scheme(mime);
  const auto id = desktop.filename().string();
  if (value.substr(0, value.find(';')) != id)
    return;
  const auto runtime = query_runtime_default(mime);
  if (!runtime || (!runtime->empty() && *runtime != id))
    return;

  // Recheck after the external query. Never change mimeapps or call registration.
  if (default_for_scheme(mime) == value) {
    DesktopFile file;
    file.target = desktop;
    file.original = st;
    file.groups = {{handler_entry(scheme, {}, current), {}}};
    write_desktop_file(file);
  }
}

void refresh_appimage_handlers() {
  const auto current = current_appimage();
  std::error_code ec;
  if (!current.starts_with('/') || !std::filesystem::is_regular_file(current, ec) ||
      ::access(current.c_str(), X_OK) != 0)
    return;
  refresh_appimage_entry(nxm_desktop_path(), "nxm", current);
  refresh_appimage_entry(gmm_desktop_path(), "gmm", current);
  refresh_appimage_entry(modl_desktop_path(), "modl", current);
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

DownloadHandlerPolicy download_handler_policy() {
  return {&refresh_appimage_handlers, nullptr, false};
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

ExclusiveWriteResult write_private_file(const std::filesystem::path &path,
                                         const std::string &content) {
  using std::filesystem::perms;
  return write_exclusive_file(path, content, perms::owner_read | perms::owner_write);
}

IpcPaths resolve_ipc_paths(const std::filesystem::path &runtime,
                           const std::filesystem::path &home,
                           const std::filesystem::path &,
                           const std::string &) {
  // Check the longest encoded endpoint before creating a fallback. Never
  // follow a planted symlink or change an existing directory's permissions.
  const auto private_dir = [](const std::filesystem::path &dir, bool create) {
    if (!dir.is_absolute() || dir.filename().empty() ||
        (dir / "gmm-focus.sock").native().size() >= 100)
      return false;
    if (create && ::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
      return false;
    struct stat info {};
    return ::lstat(dir.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
           info.st_uid == ::geteuid() && (info.st_mode & 0777) == 0700;
  };
  auto dir = runtime;
  if (!private_dir(dir, false)) {
    dir = home / ".gmm-ipc";
    if (!private_dir(dir, true)) {
      dir = "/tmp/gmm-" + std::to_string(::geteuid());
      if (!private_dir(dir, true))
        return {};
    }
  }
  return {dir, dir / "gmm.sock", dir / "gmm-focus.sock"};
}

IpcListenAction ipc_listen_action(const std::filesystem::path &path) {
  struct stat info {};
  if (::lstat(path.c_str(), &info) != 0)
    return errno == ENOENT ? IpcListenAction::Listen : IpcListenAction::Reject;
  return S_ISSOCK(info.st_mode) && info.st_uid == ::geteuid()
             ? IpcListenAction::ProbeAndReclaim
             : IpcListenAction::Reject;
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

void terminate_process(std::int64_t pid) {
  if (pid > 0)
    ::kill(static_cast<pid_t>(pid), SIGTERM);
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

  const pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    // Child. Async-signal-safe calls only: setsid, chdir, open/dup2, exec.
    ::setsid();
    if (!wdir.empty())
      (void)::chdir(wdir.c_str());
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    if (!err_log.empty()) {
      const int errfd = ::open(err_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (errfd >= 0) {
        ::dup2(errfd, STDERR_FILENO);
        ::close(errfd);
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
  // Parent: return immediately. The child is fully detached and must never be
  // waited for here - that is what the setsid above bought.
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

  if (sanitize_appimage_env && has_appimage_environment()) {
    for (const auto &key : appimage_environment_keys())
      unset_env_k(key);
  }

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

}  // namespace engine
