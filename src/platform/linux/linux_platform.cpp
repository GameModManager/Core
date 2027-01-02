#ifndef __linux__
#error "This file should only be compiled on the correct platform"
#endif

#define GMM_POSIX_OUTPUT_IMPLEMENTATION
#include "platform/linux/linux_platform.h"
#undef GMM_POSIX_OUTPUT_IMPLEMENTATION

#include "engine/game/detect/game_detector.h"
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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <tuple>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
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

namespace {
  std::filesystem::path xdg_application_data_dir() {
    const char *xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && std::filesystem::path(xdg).is_absolute())
      return std::filesystem::path(xdg) / "GameModManager";
    return safe_home_dir() / ".local/share/GameModManager";
  }
}  // namespace

std::filesystem::path application_data_dir() {
  namespace fs = std::filesystem;
  const auto preferred = xdg_application_data_dir();
  const auto legacy    = safe_home_dir() / ".local/share/GameModManager";
  if (preferred == legacy)
    return preferred;

  // LOOT or IPC may already have created either directory. Only fall back
  // for existing application state, and never mix two installations.
  auto has_state = [](const fs::path &dir, bool on_error) {
    std::error_code ec;
    for (const auto *name : {"instances", "instance_roots.txt", "last_instance",
                             "workshop_cache.db"}) {
      if (fs::exists(dir / name, ec))
        return true;
      if (ec)
        return on_error;
    }
    return false;
  };
  // An inaccessible legacy path must not divert sandboxed installs from XDG.
  if (!has_state(preferred, true) && has_state(legacy, false))
    return legacy;
  return preferred;
}

std::filesystem::path configured_data_dir() {
  return LinuxPlatform{}.data_dir();
}

std::filesystem::path LinuxPlatform::data_dir() const {
  return xdg_application_data_dir();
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

namespace {
using Path = std::filesystem::path;

void report_scan_error(const Path &path, std::error_code ec) {
  if (ec && ec != std::errc::no_such_file_or_directory)
    std::fprintf(stderr, "Steam discovery: %s: %s\n", path.c_str(), ec.message().c_str());
}

bool regular_file(const Path &path) {
  std::error_code ec;
  bool found = std::filesystem::is_regular_file(path, ec);
  report_scan_error(path, ec);
  return found;
}

std::vector<Path> steam_libraries(const Path &root) {
  auto libraries = steam_metadata::libraries(root);
  // Steam may list the physical target of the selected client symlink.
  for (auto &library : libraries) {
    std::error_code ec;
    if (std::filesystem::equivalent(library, root, ec)) {
      library = root;
      break;
    }
    report_scan_error(library, ec);
  }
  return libraries;
}
}  // namespace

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
  }

  std::filesystem::path fallback;
  for (const auto &root : candidates) {
    std::error_code ec;
    const auto apps = root / "steamapps";
    if (!root.is_absolute())
      continue;
    if (!std::filesystem::is_directory(apps, ec)) {
      report_scan_error(apps, ec);
      continue;
    }
    if (regular_file(apps / "libraryfolders.vdf"))
      return root;
    if (fallback.empty() && std::filesystem::is_directory(apps / "common", ec))
      fallback = root;
  }
  return fallback;
}

// --- Proton discovery ---

namespace {
template <typename Visit>
void visit_dirs(const Path &path, Visit visit) {
  std::error_code ec;
  std::filesystem::directory_iterator it(path, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    std::error_code entry_error;
    if (it->is_directory(entry_error))
      visit(it->path());
    report_scan_error(it->path(), entry_error);
  }
  report_scan_error(path, ec);
}

struct VdfEntry {
  std::string key, value;
  std::vector<VdfEntry> children;

  const VdfEntry *child(const std::string &name) const {
    for (const auto &entry : children)
      if (entry.key == name)
        return &entry;
    return nullptr;
  }

  std::string field(const std::string &name) const {
    const auto *entry = child(name);
    return entry ? entry->value : "";
  }
};

// Steam KeyValues uses braces for scope. Line breaks are just whitespace.
int next_char(std::istream &in) {
  while (in >> std::ws && in.peek() == '/') {
    in.get();
    if (in.peek() != '/') {
      in.unget();
      break;
    }
    in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  }
  return in.peek();
}

bool read_token(std::istream &in, std::string &token) {
  if (in.peek() == '"')
    return bool(in >> std::quoted(token));
  for (int c = in.peek(); c != EOF && !std::isspace(c) && c != '{' && c != '}';
       c = in.peek())
    token.push_back(static_cast<char>(in.get()));
  return !token.empty();
}

bool read_entries(std::istream &in, VdfEntry &parent, int depth = 0) {
  if (depth > 64)
    return false;
  while (true) {
    int c = next_char(in);
    if (c == EOF)
      return depth == 0 && !in.bad();
    if (c == '}') {
      in.get();
      return depth > 0;
    }
    auto &entry = parent.children.emplace_back();
    if (!read_token(in, entry.key))
      return false;
    if (next_char(in) == '{') {
      in.get();
      if (!read_entries(in, entry, depth + 1))
        return false;
    } else if (!read_token(in, entry.value)) {
      return false;
    }
  }
}

VdfEntry read_vdf(const Path &path) {
  if (!regular_file(path))
    return {};
  std::ifstream in(path);
  VdfEntry root;
  if (!in || !read_entries(in, root)) {
    std::fprintf(stderr, "Steam discovery: cannot read VDF %s\n", path.c_str());
    return {};
  }
  return root;
}

std::string normalized(const std::string &name) {
  std::string result;
  for (unsigned char c : name) {
    if (std::isalnum(c))
      result += static_cast<char>(std::tolower(c));
    else if (!result.empty() && result.back() != '-')
      result += '-';
  }
  if (!result.empty() && result.back() == '-')
    result.pop_back();
  return result;
}

struct Runner {
  Platform::ProtonVersionInfo info;
  std::vector<std::string> ids, aliases;
};

auto preference(const Runner &runner) {
  const auto name = normalized(runner.info.name);
  std::vector<unsigned> version;
  for (size_t i = 0; i < name.size();) {
    if (!std::isdigit(static_cast<unsigned char>(name[i]))) {
      ++i;
      continue;
    }
    unsigned part = 0;
    do {
      part = part * 10 + (name[i++] - '0');
    } while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i])));
    version.push_back(part);
  }
  // Prefer numbered official releases, GE, other custom builds, Experimental,
  // then Hotfix. Compare version components numerically within each channel.
  int channel = 2;
  if (name.find("hotfix") != std::string::npos)
    channel = 0;
  else if (name.find("experimental") != std::string::npos)
    channel = 1;
  else if (name.starts_with("ge-proton") || name.starts_with("proton-ge"))
    channel = 3;
  else if (name.starts_with("proton-") && name.size() > 7 && std::isdigit(name[7]))
    channel = 4;
  return std::make_tuple(channel, version, name, runner.info.binary);
}

std::vector<Runner> scan_runners(const LinuxPlatform &platform) {
  std::vector<Runner> runners;
  const auto root = platform.find_steam_root();
  if (root.empty())
    return runners;

  // Keep the original launch path, but merge all registrations of its target.
  std::map<Path, size_t> targets;
  auto add = [&](const Path &bin, const std::string &id, const std::string &display,
                 const std::string &folder) {
    if (!regular_file(bin) || ::access(bin.c_str(), X_OK) != 0)
      return;
    std::error_code ec;
    auto target = std::filesystem::canonical(bin, ec);
    if (ec) {
      report_scan_error(bin, ec);
      return;
    }
    auto [it, inserted] = targets.emplace(target, runners.size());
    if (inserted)
      runners.push_back({{display.empty() ? folder : display, bin}, {}, {}});
    auto &runner = runners[it->second];
    if (!display.empty() && runner.ids.empty())
      runner.info.name = display;
    if (!id.empty())
      runner.ids.push_back(id);
    if (!display.empty())
      runner.aliases.push_back(display);
    if (!folder.empty())
      runner.aliases.push_back(folder);
  };

  auto registrations = [&](const Path &dir, bool local) {
    auto doc = read_vdf(dir / "compatibilitytool.vdf");
    const auto *tools = doc.child("compatibilitytools");
    if (!tools)
      tools = &doc;
    if (auto *entries = tools->child("compat_tools"))
      tools = entries;
    for (const auto &tool : tools->children) {
      auto install = tool.field("install_path");
      if (tool.key.empty() || (install.empty() && (!local || tool.children.empty())))
        continue;
      auto base = install.empty() ? dir : (dir / install).lexically_normal();
      auto display = tool.field("display_name");
      auto folder = local ? dir.filename().string() : tool.key;
      if (regular_file(base / "proton") && ::access((base / "proton").c_str(), X_OK) == 0) {
        add(base / "proton", tool.key, display, folder);
      } else if (!local) {
        visit_dirs(base, [&](const Path &sub) {
          add(sub / "proton", tool.key, display, folder);
        });
      }
    }
  };

  auto libraries = platform.steam_library_paths();
  for (const auto &library : libraries) {
    const auto apps = library / "steamapps";
    visit_dirs(apps / "common", [&](const Path &dir) {
      auto folder = dir.filename().string();
      if (normalized(folder).find("proton") != std::string::npos)
        add(dir / "proton", {}, {}, folder);
      registrations(dir, true);
    });
    registrations(apps, false);
    visit_dirs(library / "compatibilitytools.d", [&](const Path &dir) {
      registrations(dir, true);
      add(dir / "proton", {}, {}, dir.filename().string());
    });
  }
  std::sort(runners.begin(), runners.end(), [](const Runner &a, const Runner &b) {
    return preference(a) > preference(b);
  });
  return runners;
}

Path resolve_runner(const std::vector<Runner> &runners, const std::string &name,
                    bool steam_mapping = false) {
  if (name.empty())
    return {};
  for (const auto &r : runners)
    if (std::find(r.ids.begin(), r.ids.end(), name) != r.ids.end())
      return r.info.binary;

  auto wanted = normalized(name);
  if (wanted.empty())
    return {};
  for (const auto &r : runners)
    for (const auto &alias : r.aliases)
      if (normalized(alias) == wanted)
        return r.info.binary;

  // Steam's major-version pins (proton_9) can refer to a Proton 9.0 folder.
  for (const auto &r : runners) {
    for (const auto &alias : r.aliases) {
      auto key = normalized(alias);
      if (key == wanted + "-0" ||
          (steam_mapping && wanted.find("cachyos") != std::string::npos &&
           key.find("cachyos") != std::string::npos))
        return r.info.binary;
    }
  }
  return {};
}

const VdfEntry *find_mapping(const VdfEntry &root, const std::string &key) {
  if (auto *mapping = root.child(key))
    return mapping;
  for (const auto &section : root.children)
    if (auto *mapping = find_mapping(section, key))
      return mapping;
  return nullptr;
}
}  // namespace

std::filesystem::path LinuxPlatform::find_proton() const {
  auto runners = scan_runners(*this);
  return runners.empty() ? Path{} : runners.front().info.binary;
}

std::vector<Platform::ProtonVersionInfo>
LinuxPlatform::enumerate_proton_versions() const {
  std::vector<ProtonVersionInfo> result;
  for (const auto &runner : scan_runners(*this))
    result.push_back(runner.info);
  return result;
}

std::filesystem::path LinuxPlatform::find_proton_named(const std::string &name) const {
  if (name.empty())
    return {};
  if (name.find('/') != std::string::npos)
    return regular_file(name) ? Path(name) : Path{};
  auto runners = scan_runners(*this);
  // Persisted user choices are display names, even if another tool uses
  // the same string as its Steam ID.
  for (const auto &runner : runners)
    if (runner.info.name == name)
      return runner.info.binary;
  return resolve_runner(runners, name);
}

std::filesystem::path LinuxPlatform::find_proton_for_game(uint32_t appid) const {
  auto runners = scan_runners(*this);
  if (runners.empty())
    return {};
  const auto root = find_steam_root();
  auto config = root / "config" / "config.vdf";
  auto doc = read_vdf(regular_file(config) ? config : root / "config.vdf");
  auto *mapping = find_mapping(doc, "CompatToolMapping");
  auto *legacy = find_mapping(doc, "CompatToolOverrides");
  auto pinned = [&](uint32_t id) -> Path {
    for (auto *section : {mapping, legacy}) {
      if (!section)
        continue;
      if (auto *entry = section->child(std::to_string(id))) {
        auto path = resolve_runner(runners, entry->field("name"), true);
        if (!path.empty())
          return path;
      }
    }
    return {};
  };
  if (appid != 0) {
    auto game = pinned(appid);
    if (!game.empty())
      return game;
  }
  auto global = pinned(0);
  return global.empty() ? runners.front().info.binary : global;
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
  const auto libraries = steam_libraries(steam_root);
  // 1. Prefer a library whose compatdata/<appid> already exists.
  for (const auto &lib : libraries) {
    auto compat = lib / "steamapps" / "compatdata" / appid_str;
    std::error_code ec;
    if (std::filesystem::exists(compat, ec) &&
        std::filesystem::is_directory(compat, ec))
      return compat;
  }
  // 2. Else the library that owns the game's appmanifest.
  for (const auto &lib : libraries) {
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

  return steam_libraries(steam_root);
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
  return documents_for_prefix(resolve_proton_prefix(steam_appid));
}

std::filesystem::path
LinuxPlatform::documents_for_prefix(const std::filesystem::path &prefix) const {
  auto user = prefix_user_dir(prefix);
  if (user.empty())
    return {};
  return user / "Documents";
}

std::filesystem::path
LinuxPlatform::game_local_appdata_dir(uint32_t steam_appid) const {
  return local_appdata_for_prefix(resolve_proton_prefix(steam_appid));
}

std::optional<std::filesystem::path> LinuxPlatform::launch_proton_prefix(
    uint32_t steam_appid, const std::vector<std::string> &environment) const {
  // Match apply_launch_env: the last assignment wins, even when empty.
  const std::string key = "STEAM_COMPAT_DATA_PATH=";
  for (auto it = environment.rbegin(); it != environment.rend(); ++it) {
    if (it->compare(0, key.size(), key) == 0)
      return std::filesystem::path(it->substr(key.size()));
  }
  if (const char *inherited = std::getenv("STEAM_COMPAT_DATA_PATH"))
    return std::filesystem::path(inherited);
  return resolve_proton_prefix(steam_appid);
}

std::filesystem::path
LinuxPlatform::local_appdata_for_prefix(const std::filesystem::path &prefix) const {
  auto user = prefix_user_dir(prefix);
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

static std::filesystem::path find_in_path(const std::string &name, bool absolute_only = false);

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

  // MIME Applications lists are ordered. Promote our entry once, leaving the
  // user's other choices in order so removing our ID restores the old default.
  void prefer_handler(MimeGroup &group, const std::string &key, const std::string &id,
                      const std::string &newline, bool association = false) {
    bool found = false;
    for (auto &line : group.lines) {
      if (!matches_key(line, key))
        continue;
      found = true;
      const auto begin = line.find('=') + 1;
      const auto end = line.find_last_not_of(" \t\r\n") + 1;
      std::string_view rest(line.data() + begin, end - begin);
      std::string alternatives;
      while (!rest.empty()) {
        const auto sep = rest.find(';');
        const auto length = sep == rest.npos ? rest.size() : sep + 1;
        if (trimmed(rest.substr(0, sep)) != id)
          alternatives.append(rest.substr(0, length));
        rest.remove_prefix(length);
      }
      if (alternatives.find_first_not_of(" ;\t") == std::string::npos)
        alternatives.clear();
      const auto separator = association || !alternatives.empty() ? ";" : "";
      line.replace(begin, end - begin, id + separator + alternatives);
    }
    if (!found)
      append_line(group, key + "=" + id + (association ? ";" : ""), newline);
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
        prefer_handler(group, scheme, app, file.newline);
      } else if (header == "[Added Associations]") {
        if (!desktop_specific) {
          prefer_handler(group, scheme, app, file.newline, true);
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
  std::vector<MimeAppsFile> mimeapps_files(bool include_kde = false) {
    const char *home = std::getenv("HOME");
    if (!home)
      return {};
    const auto config =
        xdg_dir_or("XDG_CONFIG_HOME", std::filesystem::path(home) / ".config");
    const auto data =
        xdg_dir_or("XDG_DATA_HOME", std::filesystem::path(home) / ".local" / "share");
    std::vector<MimeAppsFile> files;
    if (include_kde || kde_desktop())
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

// Freedesktop Desktop Entry Exec reserved characters. Only quote when needed
// because xdg-mime's desktop_file_to_binary does not strip quotes around Exec=.
static bool needs_exec_quoting(std::string_view value) {
  if (value.empty())
    return true;
  for (char ch : value) {
    const auto c = static_cast<unsigned char>(ch);
    if (c <= 0x20 || c == 0x7f)
      return true;
    switch (ch) {
    case '"': case '\'': case '\\': case '>': case '<': case '~':
    case '|': case '&': case ';': case '$': case '*': case '?':
    case '#': case '(': case ')': case '`':
      return true;
    default:
      break;
    }
  }
  return false;
}

static std::string desktop_argument(const std::string &value) {
  if (!needs_exec_quoting(value)) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
      if (c == '%')
        out += '%';
      out += c;
    }
    return out;
  }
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
    } else if (command.starts_with("\"/") && command.ends_with('"')) {
      for (size_t i = 1; i + 1 < command.size(); ++i) {
        if (command[i] == '"' && command[i - 1] != '\\')
          return false;
      }
    } else if (command.starts_with('/') && !needs_exec_quoting(command)) {
      for (size_t i = 0; i < command.size(); ++i) {
        if (command[i] == '%') {
          if (i + 1 >= command.size() || command[i + 1] != '%')
            return false;
          ++i;
        }
      }
    } else {
      return false;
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

namespace {
  // Pin each parent through the last rename/unlink. Reject redirects at every
  // component, including XDG roots, even if they point to another owned file.
  struct RemovalTarget {
    int parent = -1;
    DesktopFile file;
    bool changed = false;

    RemovalTarget() = default;
    RemovalTarget(const RemovalTarget &) = delete;
    RemovalTarget &operator=(const RemovalTarget &) = delete;
    ~RemovalTarget() {
      if (parent >= 0)
        ::close(parent);
    }

    bool load(const std::filesystem::path &path, bool handler = false) {
      if (!path.is_absolute())
        return false;
      constexpr int flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
      parent = ::open("/", flags);
      if (parent < 0)
        return false;
      for (const auto &part : path.parent_path().relative_path()) {
        if (part == "..")
          return false;
        const int next = ::openat(parent, part.c_str(), flags);
        if (next < 0)
          return !handler && errno == ENOENT;
        ::close(parent);
        parent = next;
      }
      file.target = std::filesystem::path("/proc/self/fd") /
                    std::to_string(parent) / path.filename();
      struct stat st {};
      if (::lstat(file.target.c_str(), &st) != 0)
        return !handler && errno == ENOENT;
      if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink != 1 ||
          (handler && st.st_size > 65536))
        return false;
      DesktopFile parsed;
      file.original = st;
      if (!read_desktop_file(file.target, parsed) || parsed.target != file.target ||
          !parsed.original || !unchanged_target(file))
        return false;
      file = std::move(parsed);
      return true;
    }
  };

  bool remove_association(DesktopFile &file, const std::string &key,
                          const std::string &id) {
    bool changed = false;
    for (auto &group : file.groups) {
      const auto header = trimmed(group.header);
      if (header != "[Default Applications]" && header != "[Added Associations]")
        continue;
      for (auto &line : group.lines) {
        if (!matches_key(line, key))
          continue;
        const auto start = line.find('=') + 1;
        const auto end = line.find_last_not_of(" \t\r\n") + 1;
        std::string_view rest(line.data() + start, end - start);
        std::string kept;
        bool found = false;
        while (!rest.empty()) {
          const auto sep = rest.find(';');
          const auto count = sep == rest.npos ? rest.size() : sep + 1;
          if (trimmed(rest.substr(0, sep)) == id)
            found = true;
          else
            kept.append(rest.substr(0, count));
          rest.remove_prefix(count);
        }
        if (!found)
          continue;
        changed = true;
        if (kept.find_first_not_of(" ;\t") == std::string::npos)
          line.clear();
        else
          line.replace(start, end - start, kept);
      }
    }
    return changed;
  }

  bool unregister_handler(const std::filesystem::path &desktop,
                          const std::string &scheme) {
    RemovalTarget handler;
    if (!handler.load(desktop, true))
      return false;
    const auto exe = current_executable_path();
    if (exe.empty() ||
        desktop_contents(handler.file) != handler_entry(scheme, exe, current_appimage()))
      return false;

    // KDE overrides survive switching desktops. Preflight every file before
    // writing, and leave the launcher available for retry on partial failure.
    const auto paths = mimeapps_files(true);
    if (paths.empty())
      return false;
    std::vector<RemovalTarget> targets(paths.size());
    for (size_t i = 0; i < paths.size(); ++i) {
      auto &target = targets[i];
      if (!target.load(paths[i].path))
        return false;
      target.changed = remove_association(target.file, "x-scheme-handler/" + scheme,
                                          desktop.filename().string());
    }
    for (const auto &target : targets) {
      if (target.changed &&
          (!unchanged_target(handler.file) || !write_desktop_file(target.file)))
        return false;
    }
    return unchanged_target(handler.file) && ::unlink(handler.file.target.c_str()) == 0;
  }
} // namespace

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
  return unregister_handler(nxm_desktop_path(), "nxm");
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
  return unregister_handler(gmm_desktop_path(), "gmm");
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
  return unregister_handler(modl_desktop_path(), "modl");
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

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<LinuxPlatform>();
}

bool supports_fakeroot() {
  return true;
}

std::vector<std::filesystem::path> executable_fallback_roots() {
  return {};
}

std::filesystem::path epic_manifest_dir() {
  return {};
}

std::filesystem::path gog_install(const std::string &) {
  return {};
}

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
  return write_exclusive_stream(path, [&](const FileSink &sink) { return sink(content); },
                                access);
}

ExclusiveWriteResult write_exclusive_stream(const std::filesystem::path &path,
                                          const FileProducer &produce,
                                          std::filesystem::perms access) {
  const mode_t mode = static_cast<mode_t>(access) & 0777;
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0600);
  if (fd < 0)
    return errno == EEXIST ? ExclusiveWriteResult::Exists : ExclusiveWriteResult::Failed;

  bool complete = false;
  try {
    complete = produce([&](std::string_view content) {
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
      return offset == content.size();
    });
  } catch (...) {
    // Close and remove the incomplete file even if the producer throws.
  }
  const bool synced = complete &&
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

std::FILE *open_archive_input(const std::filesystem::path &path) {
  return std::fopen(path.c_str(), "rb");
}

std::FILE *create_archive_output(const std::filesystem::path &path) {
  return std::fopen(path.c_str(), "wbx");
}

int64_t seek_archive_input(std::FILE *file, int64_t offset, int origin) {
  if (::fseeko(file, offset, origin) != 0)
    return -1;
  return ::ftello(file);
}

DirectoryMatch pin_directory(const std::filesystem::path &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return {};
  const std::shared_ptr<int> held(new int(fd), [](int *value) {
    ::close(*value);
    delete value;
  });
  return [held](const std::filesystem::path &candidate) {
    struct stat expected{}, actual{};
    return ::fstat(*held, &expected) == 0 && ::lstat(candidate.c_str(), &actual) == 0 &&
           S_ISDIR(actual.st_mode) && actual.st_dev == expected.st_dev &&
           actual.st_ino == expected.st_ino;
  };
}

SaveRedirectMatch pin_save_redirect(const std::filesystem::path &path) {
  const int fd = ::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return {};
  const std::shared_ptr<int> held(new int(fd), [](int *value) {
    ::close(*value);
    delete value;
  });
  struct stat expected{};
  if (::fstat(fd, &expected) != 0 || !S_ISREG(expected.st_mode) || expected.st_nlink != 1)
    return {};
  return [held, changed = expected.st_ctim](const std::filesystem::path &candidate) {
    struct stat pinned{}, actual{};
    return ::fstat(*held, &pinned) == 0 && ::lstat(candidate.c_str(), &actual) == 0 &&
           S_ISREG(actual.st_mode) && actual.st_nlink == 1 &&
           actual.st_dev == pinned.st_dev && actual.st_ino == pinned.st_ino &&
           actual.st_ctim.tv_sec == changed.tv_sec && actual.st_ctim.tv_nsec == changed.tv_nsec;
  };
}

bool create_private_directory(const std::filesystem::path &path) {
  return ::mkdir(path.c_str(), 0700) == 0;
}

std::size_t filename_limit(const std::filesystem::path &directory) {
  const long limit = ::pathconf(directory.c_str(), _PC_NAME_MAX);
  return limit > 0 ? static_cast<std::size_t>(limit) : 0;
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

// Distinguish bind mounts too when the kernel exposes mount IDs.
static bool same_mount(const std::filesystem::path &a, const std::filesystem::path &b) {
#ifdef STATX_MNT_ID
  struct statx x {}, y {};
  if (::statx(AT_FDCWD, a.c_str(), 0, STATX_MNT_ID, &x) == 0 &&
      ::statx(AT_FDCWD, b.c_str(), 0, STATX_MNT_ID, &y) == 0 &&
      (x.stx_mask & y.stx_mask & STATX_MNT_ID))
    return x.stx_mnt_id == y.stx_mnt_id;
#endif
  struct stat left {}, right {};
  return ::stat(a.c_str(), &left) == 0 && ::stat(b.c_str(), &right) == 0 &&
         left.st_dev == right.st_dev;
}

static bool private_trash_dir(const std::filesystem::path &dir) {
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
    return false;
  struct stat st {};
  return ::lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
         st.st_uid == ::geteuid() && !(st.st_mode & 0077) &&
         ::access(dir.c_str(), W_OK | X_OK) == 0;
}

static std::filesystem::path volume_trash(const std::filesystem::path &top) {
  const auto uid = std::to_string(::geteuid());
  const auto shared = top / ".Trash";
  struct stat st {};
  if (::lstat(shared.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
      (st.st_mode & S_ISVTX) && same_mount(top, shared) &&
      private_trash_dir(shared / uid))
    return shared / uid;

  const auto local = top / (".Trash-" + uid);
  return private_trash_dir(local) ? local : std::filesystem::path{};
}

// A parked directory can still be modified through open handles. Record every
// approved name before copying and never recursively delete an enumerated path.
struct TrashEntry {
  std::filesystem::path name;
  struct stat source {}, copy {};
  std::vector<TrashEntry> children;
};

static bool same_entry(const struct stat &a, const struct stat &b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_mode == b.st_mode;
}

static bool same_version(const struct stat &a, const struct stat &b) {
  return same_entry(a, b) && a.st_size == b.st_size &&
         a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec &&
         a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec;
}

static bool snapshot_trash_entry(const std::filesystem::path &path, TrashEntry &item) {
  if (::lstat(path.c_str(), &item.source) != 0)
    return false;
  item.name = path.filename();
  if (!S_ISDIR(item.source.st_mode))
    return S_ISREG(item.source.st_mode) || S_ISLNK(item.source.st_mode);
  if (!same_mount(path.parent_path(), path))
    return false;

  std::error_code ec;
  for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (!snapshot_trash_entry(it->path(), item.children.emplace_back()))
      return false;
  }
  return !ec;
}

static bool equal_trash_files(const std::filesystem::path &a,
                              const std::filesystem::path &b) {
  std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
  char x[16384], y[16384];
  for (;;) {
    left.read(x, sizeof(x));
    right.read(y, sizeof(y));
    if (left.bad() || right.bad() || left.gcount() != right.gcount() ||
        std::memcmp(x, y, left.gcount()) != 0)
      return false;
    if (!left || !right)
      return left.eof() && right.eof();
  }
}

static bool has_entry_count(const std::filesystem::path &path, size_t expected) {
  std::error_code ec;
  size_t count = 0;
  for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end;
       it.increment(ec))
    ++count;
  return !ec && count == expected;
}

static bool verify_trash_copy(const std::filesystem::path &source,
                              const std::filesystem::path &copy, TrashEntry &item) {
  namespace fs = std::filesystem;
  struct stat current {};
  if (::lstat(source.c_str(), &current) != 0 || !same_version(current, item.source) ||
      ::lstat(copy.c_str(), &item.copy) != 0 ||
      (current.st_mode & S_IFMT) != (item.copy.st_mode & S_IFMT))
    return false;
  if (S_ISREG(current.st_mode))
    return current.st_size == item.copy.st_size && equal_trash_files(source, copy);
  std::error_code ec;
  if (S_ISLNK(current.st_mode)) {
    const auto link = fs::read_symlink(source, ec);
    return !ec && link.native() == fs::read_symlink(copy, ec).native() && !ec;
  }
  if (!has_entry_count(copy, item.children.size()))
    return false;
  for (auto &child : item.children)
    if (!verify_trash_copy(source / child.name, copy / child.name, child))
      return false;
  return true;
}

static bool trash_tree_unchanged(const std::filesystem::path &source,
                                 const std::filesystem::path &copy, const TrashEntry &item) {
  struct stat a {}, b {};
  if (::lstat(source.c_str(), &a) != 0 || !same_version(a, item.source) ||
      ::lstat(copy.c_str(), &b) != 0 || !same_version(b, item.copy))
    return false;
  if (S_ISDIR(a.st_mode) && (!has_entry_count(source, item.children.size()) ||
                           !has_entry_count(copy, item.children.size())))
    return false;
  for (const auto &child : item.children)
    if (!trash_tree_unchanged(source / child.name, copy / child.name, child))
      return false;
  return true;
}

static bool remove_verified_entry(int parent, const std::filesystem::path &copy,
                                  const TrashEntry &item) {
  struct stat a {}, b {};
  const auto *name = item.name.c_str();
  if (::fstatat(parent, name, &a, AT_SYMLINK_NOFOLLOW) != 0 || !same_version(a, item.source) ||
      ::lstat(copy.c_str(), &b) != 0 || !same_version(b, item.copy))
    return false;
  if (!S_ISDIR(a.st_mode))
    return ::unlinkat(parent, name, 0) == 0;

  const int dir = ::openat(parent, name, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
  if (dir < 0)
    return false;
  bool ok = ::fstat(dir, &a) == 0 && same_version(a, item.source);
  for (const auto &child : item.children) {
    if (!ok)
      break;
    ok = remove_verified_entry(dir, copy / child.name, child);
  }
  ::close(dir);
  // Removing children changes timestamps. AT_REMOVEDIR rejects late arrivals.
  return ok && ::fstatat(parent, name, &a, AT_SYMLINK_NOFOLLOW) == 0 &&
         same_entry(a, item.source) && ::unlinkat(parent, name, AT_REMOVEDIR) == 0;
}

// Copy into a private directory so a concurrent arrival at the final name
// cannot turn a cross-device copy into a merge with an existing directory.
static std::error_code copy_to_trash(const std::filesystem::path &path,
                                     const std::filesystem::path &target,
                                     TrashEntry &tree) {
  namespace fs = std::filesystem;
  auto staging = (target.parent_path() / ".gmm-XXXXXX").string();
  if (!::mkdtemp(staging.data()))
    return {errno, std::generic_category()};

  const auto copy = fs::path(staging) / "item";
  std::error_code ec;
  fs::copy(path, copy, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
  if (!ec && !verify_trash_copy(path, copy, tree))
    ec = std::make_error_code(std::errc::io_error);
  if (!ec)
    ec = rename_no_replace(copy, target);
  std::error_code cleanup_ec;
  fs::remove_all(staging, cleanup_ec);
  return ec;
}

bool move_to_recycle_bin(const std::filesystem::path &path) {
  std::filesystem::path recovery;
  return recycle_with_recovery(path, recovery);
}

bool recycle_with_recovery(const std::filesystem::path &path,
                           std::filesystem::path &recovery) {
  namespace fs = std::filesystem;
  recovery.clear();
  if (path.empty() || path.native().find('\0') != std::string::npos)
    return false;
  const auto leaf = path.filename().empty() ? path.parent_path() : path;
  if (leaf.filename().empty() || leaf.filename() == "." || leaf.filename() == "..")
    return false;

  // Resolve only the parent. Trashing a link must never trash its referent.
  std::error_code ec;
  const auto parent = fs::canonical(leaf.has_parent_path() ? leaf.parent_path() : ".", ec);
  if (ec)
    return false;
  const auto source = parent / leaf.filename();
  struct stat before {};
  if (::lstat(source.c_str(), &before) != 0 ||
      (S_ISDIR(before.st_mode) && !same_mount(parent, source)))
    return false;

  auto trash = trash_root();
  if (!trash.is_absolute())
    return false;
  auto ancestor = trash;
  struct stat existing {};
  while (::stat(ancestor.c_str(), &existing) != 0) {
    if (errno != ENOENT || ancestor == ancestor.root_path())
      return false;
    ancestor = ancestor.parent_path();
  }

  auto original = source;
  if (!same_mount(parent, ancestor)) {
    auto top = parent;
    while (top != top.root_path() && same_mount(top, top.parent_path()))
      top = top.parent_path();
    const auto local = volume_trash(top);
    if (!local.empty() && same_mount(top, local)) {
      trash = local;
      original = source.lexically_relative(top);
    }
  }

  // Never stage a recursive copy inside the tree being removed.
  const auto resolved = fs::weakly_canonical(trash, ec);
  if (ec)
    return false;
  const auto relative = resolved.lexically_relative(source);
  if (relative.empty() || *relative.begin() != "..")
    return false;
  fs::create_directories(trash.parent_path(), ec);
  if (ec)
    return false;
  const auto files_dir = trash / "files";
  const auto info_dir = trash / "info";
  for (const auto &dir : {trash, files_dir, info_dir}) {
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
      return false;
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != ::geteuid() || (st.st_mode & 0022) || !same_mount(dir, trash))
      return false;
  }

  // Home entries use absolute paths, volume entries are relative to the mount.
  char date_buf[32];
  char offset_buf[16];
  const auto now   = std::time(nullptr);
  const std::tm tm = local_time(now);
  std::strftime(date_buf, sizeof(date_buf), "%Y-%m-%dT%H:%M:%S", &tm);
  std::strftime(offset_buf, sizeof(offset_buf), "%z", &tm);  // +HHMM / -HHMM
  std::string offset(offset_buf);
  if (offset.size() == 5 && (offset[0] == '+' || offset[0] == '-'))
    offset = offset.substr(0, 3) + ":" + offset.substr(3);

  const auto info = "[Trash Info]\nPath=" + url_encode_path(original) +
                    "\nDeletionDate=" + date_buf + offset + "\n";

  const auto base = source.filename().string();
  for (size_t n = 0;; ++n) {
    const auto name = n == 0 ? base : base + "." + std::to_string(n);
    const auto target = files_dir / name;
    struct stat entry {};
    if (::lstat(target.c_str(), &entry) == 0)
      continue;
    if (errno != ENOENT)
      return false;

    const auto info_path = info_dir / (name + ".trashinfo");
    const int fd = ::open(info_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
      if (errno == EEXIST)
        continue;
      return false;
    }

    struct stat owned {};
    if (::fstat(fd, &owned) != 0) {
      ::close(fd);
      return false;
    }
    std::size_t done = 0;
    while (done < info.size()) {
      const auto count = ::write(fd, info.data() + done, info.size() - done);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        break;
      done += static_cast<std::size_t>(count);
    }
    const bool written = done == info.size() && ::fsync(fd) == 0;
    const bool closed = ::close(fd) == 0;
    const auto owns_info = [&] {
      return ::lstat(info_path.c_str(), &entry) == 0 &&
             entry.st_dev == owned.st_dev && entry.st_ino == owned.st_ino;
    };
    if (!owns_info())
      return false;
    if (!written || !closed) {
      ::unlink(info_path.c_str());
      return false;
    }

    const auto unchanged = [&](const fs::path &file, const struct stat &expected) {
      struct stat current {};
      return ::lstat(file.c_str(), &current) == 0 &&
             current.st_dev == expected.st_dev && current.st_ino == expected.st_ino;
    };
    if (!unchanged(source, before)) {
      if (owns_info())
        ::unlink(info_path.c_str());
      return false;
    }
    ec = rename_no_replace(source, target);
    if (!ec)
      return true;
    if (ec == std::errc::cross_device_link) {
      auto parking = (parent / ".gmm_trash-XXXXXX").string();
      if (::mkdtemp(parking.data())) {
        const auto parked = fs::path(parking) / "item";
        ec = rename_no_replace(source, parked);
        if (!ec) {
          TrashEntry tree;
          if (!snapshot_trash_entry(parked, tree) || !same_entry(tree.source, before))
            ec = std::make_error_code(std::errc::io_error);
          else
            ec = copy_to_trash(parked, target, tree);

          if (!ec) {
            // Publication changes the root ctime. Keep the sidecar and both
            // locations on uncertainty, including a recreated original name.
            struct stat published {};
            recovery = parked;
            if (!owns_info() || ::lstat(target.c_str(), &published) != 0 ||
                !same_entry(published, tree.copy) || ::lstat(source.c_str(), &entry) == 0 ||
                errno != ENOENT)
              return false;
            tree.copy.st_ctim = published.st_ctim;
            if (!trash_tree_unchanged(parked, target, tree) || !owns_info())
              return false;
            const int dir = ::open(parking.c_str(),
                                   O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
            if (dir < 0)
              return false;
            const bool removed = remove_verified_entry(dir, target, tree);
            ::close(dir);
            if (!removed) {
              // Restore any remaining children when the old name is free.
              // Otherwise report the parked remainder, keeping the trash copy.
              if (rename_no_replace(parked, source))
                return false;
              recovery = target;
            } else {
              recovery.clear();
            }
            ::rmdir(parking.c_str());
            return removed;
          }
          // A failed copy must never overwrite a replacement at the old name.
          if (rename_no_replace(parked, source))
            recovery = parked;
        }
        ::rmdir(parking.c_str());
      }
    }
    if (!owns_info() || ::unlink(info_path.c_str()) != 0 || !recovery.empty() ||
        ec != std::errc::file_exists)
      return false;
  }
}

bool supports_wine_tools() {
  return true;
}

std::filesystem::path find_wine_helper(const std::string &name) {
  return find_in_path(name, true);
}

bool path_is_executable(const std::filesystem::path &path) {
  return ::access(path.c_str(), X_OK) == 0;
}

// xdg-open resolved through PATH, or empty. The detached spawn cannot report
// an exec failure back to the parent, so a missing handler would report as
// success - resolve it first instead.
static std::filesystem::path find_in_path(const std::string &name, bool absolute_only) {
  const char *path_env = std::getenv("PATH");
  if (!path_env)
    return {};
  std::istringstream ss(path_env);
  std::string dir;
  while (std::getline(ss, dir, ':')) {
    if (dir.empty() || (absolute_only && !std::filesystem::path(dir).is_absolute()))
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

int wait_process_exit(std::int64_t pid) {
  if (pid <= 0)
    return -1;
  int status;
  pid_t result;
  do {
    result = ::waitpid(static_cast<pid_t>(pid), &status, 0);
  } while (result < 0 && errno == EINTR);
  return result > 0 ? status : -1;
}

int process_exit_code(int status, bool include_signal) {
  if (status < 0)
    return -1;
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  return include_signal && WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
}

bool process_alive(std::int64_t pid) {
  return pid > 0 && (::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM);
}

std::error_code terminate_process_group(std::int64_t pgid, bool force) {
  if (pgid <= 1 || pgid > INT32_MAX)
    return std::make_error_code(std::errc::invalid_argument);
  if (::kill(-static_cast<pid_t>(pgid), force ? SIGKILL : SIGTERM) == 0)
    return {};
  return {errno, std::generic_category()};
}

std::vector<ProcessInfo>
process_snapshot(const std::optional<std::vector<std::int64_t>> &members) {
  std::vector<ProcessInfo> result;
  auto read_stat = [&](const std::filesystem::path &dir) {
    std::ifstream file(dir / "stat");
    std::string line;
    if (!std::getline(file, line))
      return;
    const auto start = line.find('(');
    const auto end = line.rfind(')');
    if (start == std::string::npos || end == std::string::npos || end <= start)
      return;
    ProcessInfo info{};
    if (!(std::istringstream(line.substr(0, start)) >> info.pid) ||
        !(std::istringstream(line.substr(end + 1)) >> info.state >> info.ppid))
      return;
    info.name = line.substr(start + 1, end - start - 1);
    result.push_back(std::move(info));
  };
  if (members) {
    for (auto pid : *members)
      read_stat(std::filesystem::path("/proc") / std::to_string(pid));
  } else {
    std::error_code ec;
    for (std::filesystem::directory_iterator it("/proc", ec), end;
         !ec && it != end; it.increment(ec)) {
      if (it->path().filename().string().find_first_not_of("0123456789") ==
          std::string::npos)
        read_stat(it->path());
    }
  }
  return result;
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

  // The grandchild writes its PID first, then a negative errno on failure.
  // O_CLOEXEC closes the only remaining writer on successful execve. Keep
  // stderr inherited for diagnostics emitted after the launch handshake.
  auto send_status = [](int fd, pid_t value) {
    ssize_t n;
    do {
      n = ::write(fd, &value, sizeof(value));
    } while (n < 0 && errno == EINTR);
    if (n != static_cast<ssize_t>(sizeof(value)))
      ::_exit(127);
  };
  auto exec_child = [&](int status_fd) {
    ::setsid();
    if (!wdir.empty() && ::chdir(wdir.c_str()) < 0 && status_fd >= 0) {
      send_status(status_fd, -errno);
      ::_exit(127);
    }
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull > STDIN_FILENO) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::execve(exe.c_str(), args.data(), envp.data());
    if (status_fd >= 0)
      send_status(status_fd, -errno);
    ::_exit(127);
  };

  if (!double_fork) {
    const pid_t pid = ::fork();
    if (pid < 0)
      return -1;
    if (pid == 0)
      exec_child(-1);
    return static_cast<std::int64_t>(pid);
  }

  int pid_pipe[2];
  if (::pipe2(pid_pipe, O_CLOEXEC) != 0)
    return -1;

  const pid_t child1 = ::fork();
  if (child1 < 0) {
    const int error = errno;
    ::close(pid_pipe[0]);
    ::close(pid_pipe[1]);
    errno = error;
    return -1;
  }
  if (child1 == 0) {
    ::close(pid_pipe[0]);
    ::setsid();
    const pid_t child2 = ::fork();
    if (child2 < 0) {
      send_status(pid_pipe[1], -errno);
      ::_exit(1);
    }
    if (child2 == 0) {
      send_status(pid_pipe[1], ::getpid());
      exec_child(pid_pipe[1]);
    }
    ::_exit(0);
  }

  ::close(pid_pipe[1]);
  pid_t grandchild_pid = -1;
  int error = EIO;
  for (;;) {
    pid_t value;
    const ssize_t n = ::read(pid_pipe[0], &value, sizeof(value));
    if (n < 0 && errno == EINTR)
      continue;
    if (n == 0 && grandchild_pid > 0) {
      error = 0;
      break;
    }
    if (n != static_cast<ssize_t>(sizeof(value)))
      break;
    if (value < 0) {
      error = -value;
      break;
    }
    grandchild_pid = value;
  }
  ::close(pid_pipe[0]);
  while (::waitpid(child1, nullptr, 0) < 0 && errno == EINTR) {
  }
  if (error) {
    errno = error;
    return -1;
  }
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
      int status;
      pid_t waited;
      do {
        waited = waitpid(supervisor, &status, 0);
      } while (waited < 0 && errno == EINTR);
      const bool finished = waited == supervisor && WIFEXITED(status) &&
                            launch_membership(cgroup) == Membership::Empty;
      cgroup_remove(cgroup);
      return finished;
    };
    // A negative reply is safe to unwind only after the subreaper has
    // collected every descendant. Bound the wait even if a child is stuck.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    auto state = supervisor_state(supervisor);
    while (state == SupervisorState::Running && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      state = supervisor_state(supervisor);
    }
    bool finished = false;
    if (state == SupervisorState::Finished || state == SupervisorState::Signaled) {
      finished = reap();
    } else {
      try {
        std::thread(reap).detach();
      } catch (const std::system_error &) {
        finished = reap();
      }
    }
    wire.error[sizeof(wire.error) - 1] = '\0';
    const char *reason = wire.error[0] ? wire.error : "The game could not be started.";
    auto failed = launch_failure(received ? reason :
        "The launch process ended before reporting a result.");
    failed.ownership_uncertain = !received || !finished;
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

        // Never start the game against the shared saves when a profile
        // requested its own directory. Report setup failure before exec.
        for (const char *const *bind = ca->bind_mounts; bind && bind[0]; bind += 2) {
          if (!bind[1] || !bind[1][0] || !bind[0][0]) {
            write_str("Overlay: incomplete bind mount\n");
            fail(18);
          }
          if (access(bind[0], R_OK | W_OK) != 0 ||
              mount(bind[0], bind[1], "", MS_BIND, nullptr) != 0) {
            write_err("Overlay: bind mount (profile files / local saves) failed, errno=",
                      errno);
            fail(18);
          }
          write_str("Overlay: bind mount installed\n");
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
