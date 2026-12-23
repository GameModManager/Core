#pragma once

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif defined(GMM_POSIX_OUTPUT_IMPLEMENTATION)
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace engine {

// URL schemes GameModManager can register itself as the system handler for.
// Every OS implements this differently, so nothing outside src/platform/ may
// name a concrete adaptor's registrars.
enum class ProtocolHandler {
  Nxm,  // nxm://  - Nexus Mods "download with mod manager" links
  Gmm,  // gmm://  - our own deep links
  Modl  // modl:// - mod.pub / MO2 modlhandler
};

// Platform abstraction layer. Each OS provides its own implementation.
// The engine never calls OS-specific APIs directly - always through this
// interface.
//
// Owned by main.cpp, passed to anything that needs platform services.
// Qt-free: lives in engine/, no Qt headers.
class Platform {
public:
  virtual ~Platform() = default;

  // Identity
  [[nodiscard]] virtual std::string platform_name() const = 0;

  // Directory resolution per XDG / Windows conventions
  [[nodiscard]] virtual std::filesystem::path data_dir() const   = 0;
  [[nodiscard]] virtual std::filesystem::path config_dir() const = 0;
  [[nodiscard]] virtual std::filesystem::path cache_dir() const  = 0;

  // Instances directory (under data_dir by default)
  [[nodiscard]] virtual std::filesystem::path instances_dir() const {
    return data_dir() / "instances";
  }

  // Steam discovery - platform-specific paths
  [[nodiscard]] virtual std::filesystem::path find_steam_root() const = 0;

  // A discovered Proton runner: user-facing name + path to the `proton`
  // script/binary. The name is what Steam/the user knows it as and what is
  // persisted as a per-instance runner override.
  struct ProtonVersionInfo {
    std::string name;
    std::filesystem::path binary;
  };

  // Native theme-icon names for a semantic app icon key, best first; empty
  // when the platform has no native artwork for it (the default). macOS maps
  // keys to SF Symbols here so UI code never branches on the OS.
  [[nodiscard]] virtual std::vector<std::string> native_icon_names(std::string_view key) const {
    (void)key;
    return {};
  }

  // Proton discovery - returns path to proton script/binary, empty if
  // unavailable. On Windows this always returns empty (no Proton on Windows).
  // On Linux this searches Steam tools for Proton installations.
  [[nodiscard]] virtual std::filesystem::path find_proton() const { return {}; }

  // Steam per-game mapping, then global mapping (ID zero), then automatic
  // runner preference. Passing zero skips per-game lookup.
  [[nodiscard]] virtual std::filesystem::path
  find_proton_for_game([[maybe_unused]] uint32_t steam_appid) const {
    return find_proton();
  }

  // Every installed Proton runner (name -> proton binary), for the UI's
  // runner selector. Empty on platforms without Proton.
  [[nodiscard]] virtual std::vector<ProtonVersionInfo>
  enumerate_proton_versions() const {
    return {};
  }

  // Resolve a named Proton runner (as persisted in instance.toml) to its
  // proton binary. `name` may be an absolute path (used directly) or the
  // runner's display name (searched among installed runners). Empty when
  // the runner cannot be found.
  [[nodiscard]] virtual std::filesystem::path
  find_proton_named([[maybe_unused]] const std::string &name) const {
    return {};
  }

  // Proton prefix (compatdata) directory for a game. Empty when not
  // applicable (no Steam, or the platform has no Proton).
  [[nodiscard]] virtual std::filesystem::path
  resolve_proton_prefix([[maybe_unused]] uint32_t steam_appid) const {
    return {};
  }

  // nullopt means native lookup. An engaged but empty path means Proton
  // was selected without a usable prefix and must not fall back.
  [[nodiscard]] virtual std::optional<std::filesystem::path>
  launch_proton_prefix(uint32_t, const std::vector<std::string> &) const {
    return std::nullopt;
  }

  [[nodiscard]] virtual std::filesystem::path
  local_appdata_for_prefix(const std::filesystem::path &) const {
    return {};
  }

  [[nodiscard]] virtual std::filesystem::path
  documents_for_prefix(const std::filesystem::path &) const {
    return {};
  }

  // All Steam library folders (paths from libraryfolders.vdf, in priority
  // order). Empty when not applicable. Used to build
  // STEAM_COMPAT_LIBRARY_PATHS.
  [[nodiscard]] virtual std::vector<std::filesystem::path> steam_library_paths() const {
    return {};
  }

  // Windows user "Documents" directory for a game running under this
  // platform's prefix. On Linux this is inside the Proton prefix
  // (drive_c/users/<user>/Documents); on Windows the native
  // %USERPROFILE%\Documents. Empty when not applicable.
  [[nodiscard]] virtual std::filesystem::path
  game_documents_dir([[maybe_unused]] uint32_t steam_appid) const {
    return {};
  }

  // Host-native "Documents" directory: where a game running WITHOUT Proton
  // keeps its files. On Linux this honors ~/.config/user-dirs.dirs
  // (XDG_DOCUMENTS_DIR) with a ~/Documents fallback; on macOS it is
  // ~/Documents; on Windows it matches game_documents_dir(). Empty when the
  // host documents dir cannot be determined.
  [[nodiscard]] virtual std::filesystem::path native_documents_dir() const {
    return {};
  }

  // Host-native Windows %APPDATA% (Roaming): on Windows %APPDATA% (with a
  // %USERPROFILE%\AppData\Roaming fallback); on Linux XDG_CONFIG_HOME or
  // ~/.config; on macOS ~/Library/Application Support. Empty when the host
  // dir cannot be determined.
  [[nodiscard]] virtual std::filesystem::path native_appdata_dir() const { return {}; }

  // Host-native Windows %LOCALAPPDATA%: on Windows %LOCALAPPDATA% (with a
  // %USERPROFILE%\AppData\Local fallback); on Linux XDG_DATA_HOME or
  // ~/.local/share; on macOS ~/Library/Application Support. Empty when the
  // host dir cannot be determined.
  [[nodiscard]] virtual std::filesystem::path native_localappdata_dir() const {
    return {};
  }

  // Host-native Windows %USERPROFILE%\AppData\LocalLow. Windows only; the
  // other hosts have no equivalent, so the base returns empty and %LOCALLOW%
  // expansion on them is a loud error, never a guess.
  [[nodiscard]] virtual std::filesystem::path native_locallow_dir() const { return {}; }

  // Host-native machine-wide data dir: on Windows %PROGRAMDATA%; on macOS
  // /Library/Application Support (the read-only system-wide probe). Linux
  // has no equivalent, so the base returns empty and %PROGRAMDATA%
  // expansion there is a loud error, never a guess.
  [[nodiscard]] virtual std::filesystem::path native_programdata_dir() const {
    return {};
  }

  // Windows user profile dir inside a Proton prefix
  // (drive_c/users/<user>), the %USERPROFILE% a Windows-target template
  // resolves to when the instance launches a Windows exe under Proton.
  // Empty when not applicable (no Steam, no prefix).
  [[nodiscard]] virtual std::filesystem::path
  game_userprofile_dir([[maybe_unused]] uint32_t steam_appid) const {
    return {};
  }

  // Steam "userdata" directory (<steam_install>/userdata/) holding per-user
  // cloud saves (<userid>/<appid>/remote/). Some games (Isaac) keep saves
  // here instead of Documents. Empty when Steam is not installed.
  [[nodiscard]] virtual std::filesystem::path steam_userdata_dir() const { return {}; }

  // Windows user "Local AppData" directory for a game running under this
  // platform's prefix. On Linux this is inside the Proton prefix
  // (drive_c/users/<user>/AppData/Local); on Windows the native
  // %LOCALAPPDATA%. Empty when not applicable.
  [[nodiscard]] virtual std::filesystem::path
  game_local_appdata_dir([[maybe_unused]] uint32_t steam_appid) const {
    return {};
  }

  // Wine discovery - for launching Windows games on Linux without Proton.
  // Returns path to wine binary, empty if unavailable.
  [[nodiscard]] virtual std::filesystem::path find_wine() const { return {}; }

  // --- Protocol handler registration ---
  //
  // GameModManager registers itself as the system handler for the schemes in
  // `ProtocolHandler` so "download with mod manager" links open here. The
  // mechanism differs per OS (XDG desktop files + xdg-mime, the
  // HKCU\Software\Classes registry, LaunchServices), so the UI goes through
  // these and never through a concrete adaptor.

  // Point `protocol` at the manager binary `exe_path`. False on incomplete
  // registration, even if another association path made it effective.
  [[nodiscard]] virtual bool
  register_protocol_handler(ProtocolHandler protocol,
                            const std::filesystem::path &exe_path) const = 0;

  // Hand `protocol` back to the OS default.
  [[nodiscard]] virtual bool
  unregister_protocol_handler(ProtocolHandler protocol) const = 0;

  // True when GameModManager is the current default handler for `protocol`.
  [[nodiscard]] virtual bool
  is_protocol_handler_registered(ProtocolHandler protocol) const = 0;

  // Human-readable name of whatever currently handles `protocol`, for the
  // "current handler: <name>" line. Empty when it cannot be determined.
  [[nodiscard]] virtual std::string
  current_protocol_handler(ProtocolHandler protocol) const = 0;

  // Launch a game executable. Platform handles the actual process creation.
  [[nodiscard]] virtual bool
  launch_executable(const std::filesystem::path &executable,
                    const std::vector<std::string> &args = {}) const = 0;

  // Check if the current user has elevated/admin privileges.
  [[nodiscard]] virtual bool is_elevated() const { return false; }

  // Check if symlinks are available (requires privileges on Windows).
  [[nodiscard]] virtual bool symlinks_available() const { return true; }

  // Check if NTFS junctions are available (Windows only, always true there).
  [[nodiscard]] virtual bool junctions_available() const { return false; }

  // Home directory - Linux/macOS: $HOME, Windows: %USERPROFILE%
  [[nodiscard]] virtual std::filesystem::path home_dir() const = 0;

  // Temporary directory
  [[nodiscard]] virtual std::filesystem::path temp_dir() const = 0;

  // Lower the current thread's CPU priority
  virtual void set_thread_low_priority() const {}
};

// --- Free-function forms -----------------------------------------------------
//
// Code paths that hold no Platform pointer (static utilities, the crash
// handler, anything running before the app shell exists) must not re-implement
// OS logic - the duplicate Steam-root scans and the three wine path lists that
// used to live in engine/ came from exactly this gap. These three forward to
// the virtuals above and resolve to the one implementation CMake compiles for
// this OS.

// "linux", "windows" or "macos".
[[nodiscard]] std::string platform_id();

[[nodiscard]] std::unique_ptr<Platform> make_platform();
[[nodiscard]] std::filesystem::path epic_manifest_dir();
[[nodiscard]] std::filesystem::path gog_install(const std::string &id);
[[nodiscard]] std::vector<std::filesystem::path> executable_fallback_roots();
[[nodiscard]] bool supports_fakeroot();

// Steam install root with a library index or a verified steamapps/common. Empty when
// Steam is not installed.
[[nodiscard]] std::filesystem::path find_steam_root();

// Per-user cache dir. Same value as Platform::cache_dir().
[[nodiscard]] std::filesystem::path default_cache_dir();

// Wine binary for running Windows games without Proton. Same value as
// Platform::find_wine(); empty when Wine is not installed.
[[nodiscard]] std::filesystem::path find_wine();

// Protocol handler registration, free-function form. The UI holds no Platform
// pointer here, so these forward to the virtuals above exactly like
// find_steam_root() does - same forwarding, same "one implementation per OS"
// guarantee. They exist so the UI never names LinuxPlatform/WindowsPlatform.
// Secondary schemes can accompany explicit association, be repaired only
// when unclaimed or ours, or be left alone during a startup prompt.
struct DownloadHandlerPolicy {
  void (*refresh_owned)() = nullptr;
  bool (*needs_secondary_repair)(ProtocolHandler) = nullptr;
  bool include_secondary_at_startup = true;
};
[[nodiscard]] DownloadHandlerPolicy download_handler_policy();

[[nodiscard]] bool register_protocol_handler(ProtocolHandler protocol,
                                             const std::filesystem::path &exe_path);
[[nodiscard]] bool unregister_protocol_handler(ProtocolHandler protocol);
[[nodiscard]] bool is_protocol_handler_registered(ProtocolHandler protocol);
[[nodiscard]] std::string current_protocol_handler(ProtocolHandler protocol);

// Thread-safe local-time breakdown. localtime_r on Linux/macOS,
// localtime_s on Windows. Returns a zeroed tm when the conversion fails,
// which every caller here treats as "no usable time" rather than an error:
// they are formatting a filename or a timestamp, not scheduling anything.
[[nodiscard]] std::tm local_time(std::time_t t);

// Same for UTC. gmtime_r on Linux/macOS, gmtime_s on Windows.
[[nodiscard]] std::tm utc_time(std::time_t t);

// Current process id. Uniqueness is all the callers want (temp-file names,
// cgroup names), not any signal or wait semantics.
[[nodiscard]] long current_process_id();

enum class ExclusiveWriteResult { Written, Exists, Failed };

using FileSink = std::function<bool(std::string_view)>;
using FileProducer = std::function<bool(const FileSink &)>;
[[nodiscard]] ExclusiveWriteResult write_exclusive_stream(
    const std::filesystem::path &path, const FileProducer &produce,
    std::filesystem::perms access);

// Create exclusively, write, sync and close. On failure only a file created
// by this call may be removed. Access bits apply on POSIX only.
[[nodiscard]] ExclusiveWriteResult write_exclusive_file(
    const std::filesystem::path &path, const std::string &content,
    std::filesystem::perms access);

// Same exclusive creation and completion guarantees, with owner-only access
// from creation, including a protected DACL on Windows.
[[nodiscard]] ExclusiveWriteResult write_private_file(
    const std::filesystem::path &path, const std::string &content);

struct IpcPaths {
  std::filesystem::path directory;
  std::filesystem::path url;
  std::filesystem::path focus;
};

[[nodiscard]] IpcPaths resolve_ipc_paths(const std::filesystem::path &runtime,
                                         const std::filesystem::path &home,
                                         const std::filesystem::path &local_data,
                                         const std::string &profile_id);

enum class IpcListenAction { Listen, ProbeAndReclaim, ProbeAndRestrict, Reject };
[[nodiscard]] IpcListenAction ipc_listen_action(const std::filesystem::path &path);

// Sync the containing directory after atomic_replace. Windows requests
// write-through during the move itself.
[[nodiscard]] bool sync_replacement_directory(const std::filesystem::path &directory);

// Atomically rename `from` over `to`. Readers see the whole old or new file.
[[nodiscard]] bool atomic_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to);

// Keep a real directory open so its identity cannot be recycled during a
// confirmation dialog. An empty predicate means the directory was unsafe.
using DirectoryMatch = std::function<bool(const std::filesystem::path &)>;
[[nodiscard]] DirectoryMatch pin_directory(const std::filesystem::path &path);

// Exclusively create a staging directory with owner-only access from creation.
[[nodiscard]] bool create_private_directory(const std::filesystem::path &path);

// Native paths and large-file offsets for archive readers and writers.
// The caller owns the returned stream and closes it with std::fclose.
[[nodiscard]] std::FILE *open_archive_input(const std::filesystem::path &path);
[[nodiscard]] std::FILE *create_archive_output(const std::filesystem::path &path);
[[nodiscard]] int64_t seek_archive_input(std::FILE *file, int64_t offset, int origin);

// Keep libarchive out of the platform library. Its native narrow names
// are filesystem bytes on Unix, but on Windows we need the UTF-8 accessor.
template <typename Reader>
constexpr Reader archive_name_reader([[maybe_unused]] Reader native,
                                     [[maybe_unused]] Reader utf8) {
#ifdef _WIN32
  return utf8;
#else
  return native;
#endif
}

inline void apply_archive_metadata(
    const std::filesystem::path &path, bool executable,
    std::optional<std::chrono::sys_time<std::chrono::nanoseconds>> mtime) {
  namespace fs = std::filesystem;
  std::error_code ec;
#ifndef _WIN32
  // Keep the process umask. Only restore owner execute, never special bits.
  if (executable)
    fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add, ec);
#else
  (void)executable;
#endif
  if (mtime && *mtime >= std::chrono::sys_days{std::chrono::year{1902}/1/1}) {
#ifdef _MSC_VER
    const auto time = std::chrono::clock_cast<fs::file_time_type::clock>(
        std::chrono::time_point_cast<fs::file_time_type::duration>(*mtime));
#else
    const auto time = fs::file_time_type::clock::from_sys(*mtime);
#endif
    fs::last_write_time(
        path, std::chrono::time_point_cast<fs::file_time_type::duration>(time), ec);
  }
}

// Maximum filename length in native path units, or zero when unknown.
[[nodiscard]] std::size_t filename_limit(const std::filesystem::path &directory);

#ifdef _WIN32
[[nodiscard]] bool probe_file_symlink(const std::filesystem::path &directory);
#else
inline bool probe_file_symlink(const std::filesystem::path &) { return true; }
#endif

// Atomically rename a file or directory on the same filesystem. An existing
// destination (even a dangling symlink) blocks the move. On failure, including
// lack of native support, leave the source in place.
[[nodiscard]] std::error_code rename_no_replace(const std::filesystem::path &from,
                                                const std::filesystem::path &to);

// Create `path` as an empty file, truncating an existing one. Reports why it
// failed through `ec` (std::generic_category): std::filesystem has no
// create-file operation and a bare std::ofstream cannot say why it failed,
// which is exactly the case the caller has to show the user.
[[nodiscard]] bool create_truncated_file(const std::filesystem::path &path,
                                         std::error_code &ec);

// Move the entry to the OS trash. A failed cross-device cleanup may
// leave an incomplete source alongside a complete, restorable trash entry.
[[nodiscard]] bool move_to_recycle_bin(const std::filesystem::path &path);

// On failure, report the parked original or published copy when available.
#ifdef __linux__
[[nodiscard]] bool recycle_with_recovery(const std::filesystem::path &path,
                                         std::filesystem::path &recovery);
#else
[[nodiscard]] inline bool recycle_with_recovery(const std::filesystem::path &path,
                                                std::filesystem::path &recovery) {
  recovery.clear();
  return move_to_recycle_bin(path);
}
#endif

// Open `path` with the OS default handler for its file type: xdg-open on
// Linux, `open` (LaunchServices) on macOS, ShellExecuteW "open" on Windows.
// Pure hand-off: whether a file can be opened is the OS's decision, so GMM
// does not pre-judge it by extension. Returns false only when the hand-off
// itself could not be performed (the file does not exist, or the OS handler
// could not be started); the handler's own report (no association, ...) is
// the OS's to give, not ours to pre-empt.
[[nodiscard]] bool open_with_default_handler(const std::filesystem::path &path);

// Prefix helpers require host Wine support and an absolute executable from PATH.
[[nodiscard]] bool supports_wine_tools();
[[nodiscard]] std::filesystem::path find_wine_helper(const std::string &name);

// True when `path` exists and the current user may execute it.
[[nodiscard]] bool path_is_executable(const std::filesystem::path &path);

// Whether callers can rely on native case-insensitive lookup. macOS queries
// the volume containing root or its nearest existing parent, returning false
// if unknown. Windows assumes true and Linux assumes false.
[[nodiscard]] bool filesystem_is_case_insensitive(const std::filesystem::path &root);
// Without a root, use the temporary directory's volume on macOS.
[[nodiscard]] bool filesystem_is_case_insensitive();

// Stable per-machine identifier, used to bind locally-stored key material to
// this installation. Linux: /etc/machine-id then /var/lib/dbus/machine-id.
// Windows: the MachineGuid registry value. macOS: the IOPlatformUUID hardware
// UUID, read through ioreg. Empty when the OS offers none, which callers
// already treat as "no machine binding available" and fall back to a
// per-install seed.
[[nodiscard]] std::string machine_id();

// Creation time of `path` as Unix epoch seconds, when the filesystem records
// one (statx STATX_BTIME, GetFileTime, st_birthtimespec). nullopt when the
// filesystem has no birth time or the read failed; callers fall back to mtime.
[[nodiscard]] std::optional<std::int64_t>
file_birth_time(const std::filesystem::path &path);

// A raw, unbuffered file descriptor, as the logger needs it: the forked launch
// supervisor must append a line without taking the logger's mutex (a GUI
// thread could have held it at fork) and without a C++ stream object that the
// child inherited in an indeterminate state. Returns -1 when the file cannot
// be opened.
[[nodiscard]] int open_truncated_write_fd(const std::string &path);

// Best-effort write of the whole buffer to a descriptor from
// open_truncated_write_fd(). Partial writes and errors are both swallowed: a
// log line is not worth the recovery path, and the caller has no better
// place to report it than the log it is writing to.
void write_raw_fd(int fd, const char *data, std::size_t size);

// Close a descriptor from open_truncated_write_fd().
void close_raw_fd(int fd);

// Free-function form of Platform::set_thread_low_priority(), for callers that
// hold no Platform pointer (the archive extractor runs on a worker thread
// before the app shell exists).
void set_thread_low_priority();

// The absolute path of the running executable, or empty when the OS will not
// say. Windows: GetModuleFileNameW with a buffer that grows until the value
// fits, because a per-user install under a long profile can exceed MAX_PATH.
// macOS: _NSGetExecutablePath, which can return a path containing symlinks,
// then weakly_canonical. Linux: readlink of /proc/self/exe.
[[nodiscard]] std::filesystem::path current_executable_path();

// The current user's home directory, or empty when the environment does not
// name one. This is deliberately NOT Platform::home_dir(), which falls back to
// the temp directory: a caller that has to tell "no home configured" from "home
// is the temp directory" needs the distinction, and guessing wrong there would
// write files somewhere the user never chose.
[[nodiscard]] std::filesystem::path home_dir_or_empty();

// A single-use directory walk for mod output. Never reopen the checked
// destination by its original path. Callers validate mod and mapped names.
class OutputDirectory {
public:
  [[nodiscard]] static bool remove_empty(const std::filesystem::path &path);
  OutputDirectory() = default;
  OutputDirectory(const OutputDirectory &) = delete;
  OutputDirectory &operator=(const OutputDirectory &) = delete;
  ~OutputDirectory();
  [[nodiscard]] bool open_tree(const std::filesystem::path &path, bool create,
                               bool &created);
  [[nodiscard]] bool matches(const std::filesystem::path &path) const;
  // Publish a fully initialized child without replacing an existing folder.
  [[nodiscard]] bool create_mod(const std::filesystem::path &name,
                                const std::filesystem::path &temp,
                                const std::filesystem::path &metadata,
                                const std::string &contents);
  // Enumerate only ordinary directories and single-link regular files.
  struct Child {
    std::filesystem::path name;
    bool directory;
  };
  [[nodiscard]] bool list_children(std::vector<Child> &children) const;
  [[nodiscard]] bool move_child_exclusive(const OutputDirectory &from,
                                          const Child &child) const;
  [[nodiscard]] bool move_in(const std::filesystem::path &source,
                             const std::filesystem::path &name);

private:
#ifdef _WIN32
  std::vector<HANDLE> parents_;
  std::filesystem::path path_;
#else
  int fd_ = -1;
  static bool write_all(int fd, const char *data, size_t size);
#endif
};

// Compiled once, in the selected Linux or macOS platform adapter.
#ifdef GMM_POSIX_OUTPUT_IMPLEMENTATION
bool OutputDirectory::write_all(int fd, const char *data, size_t size) {
  while (size) {
    const auto n = ::write(fd, data, size);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    data += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

bool OutputDirectory::remove_empty(const std::filesystem::path &path) {
  OutputDirectory parent;
  bool created = false;
  return parent.open_tree(path.parent_path(), false, created) &&
         ::unlinkat(parent.fd_, path.filename().c_str(), AT_REMOVEDIR) == 0;
}

OutputDirectory::~OutputDirectory() {
  if (fd_ >= 0)
    ::close(fd_);
}

bool OutputDirectory::open_tree(const std::filesystem::path &path, bool create,
                                bool &created) {
  constexpr int flags = O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY;
  if (fd_ >= 0 || path.empty() || path.native().find('\0') != std::string::npos)
    return false;
  fd_ = ::open(path.is_absolute() ? "/" : ".", flags);
  if (fd_ < 0)
    return false;
  created = false;
  auto relative = path.relative_path();
#ifdef __APPLE__
  // macOS exposes /var (including the session temp directory) and /tmp
  // as system aliases. Walk their fixed targets without following a link.
  if (path.is_absolute() && !relative.empty()) {
    const auto first = *relative.begin();
    if (first == "var" || first == "tmp" || first == "etc") {
      char link[32];
      const auto n = ::readlinkat(fd_, first.c_str(), link, sizeof(link));
      if (n > 0 && std::string(link, static_cast<size_t>(n)) ==
                       "private/" + first.string())
        relative = "private" / relative;
    }
  }
#endif
  for (const auto &part : relative) {
    if (part.empty() || part == ".")
      continue;
    if (part == "..")
      return false;
    created = false;
    int next = ::openat(fd_, part.c_str(), flags);
    if (next < 0 && create && errno == ENOENT) {
      if (::mkdirat(fd_, part.c_str(), 0777) != 0)
        return false;
      created = true;
      next = ::openat(fd_, part.c_str(), flags);
    }
    if (next < 0)
      return false;
    ::close(fd_);
    fd_ = next;
  }
  return true;
}

bool OutputDirectory::matches(const std::filesystem::path &path) const {
  OutputDirectory current;
  bool created = false;
  struct stat before{}, after{};
  return current.open_tree(path, false, created) &&
         ::fstat(fd_, &before) == 0 && ::fstat(current.fd_, &after) == 0 &&
         before.st_dev == after.st_dev && before.st_ino == after.st_ino;
}

bool OutputDirectory::list_children(std::vector<Child> &children) const {
  const int fd = ::openat(fd_, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  DIR *dir = ::fdopendir(fd);
  if (!dir) {
    ::close(fd);
    return false;
  }
  bool ok = false;
  for (;;) {
    errno = 0;
    const auto *entry = ::readdir(dir);
    if (!entry) {
      ok = errno == 0;
      break;
    }
    const std::filesystem::path name(entry->d_name);
    if (name == "." || name == "..")
      continue;
    struct stat st{};
    if (::fstatat(fd_, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 ||
        !(S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink == 1)))
      break;
    children.push_back({name, S_ISDIR(st.st_mode)});
  }
  return ::closedir(dir) == 0 && ok;
}

bool OutputDirectory::move_child_exclusive(const OutputDirectory &from,
                                            const Child &child) const {
  const auto &name = child.name;
  struct stat st{};
  if (name.has_parent_path() || name == "." || name == ".." ||
      ::fstatat(from.fd_, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 ||
      !(child.directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1))
    return false;
#ifdef __APPLE__
  return ::renameatx_np(from.fd_, name.c_str(), fd_, name.c_str(), RENAME_EXCL) == 0;
#else
  return ::renameat2(from.fd_, name.c_str(), fd_, name.c_str(), RENAME_NOREPLACE) == 0;
#endif
}

bool OutputDirectory::create_mod(const std::filesystem::path &name,
                                 const std::filesystem::path &temp,
                                 const std::filesystem::path &metadata,
                                 const std::string &contents) {
  if (name.has_parent_path() || temp.has_parent_path() || metadata.has_parent_path() ||
      name == temp || ::mkdirat(fd_, temp.c_str(), 0777) != 0)
    return false;

  OutputDirectory child;
  child.fd_ = ::openat(fd_, temp.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
  struct stat dir{}, current{};
  if (child.fd_ < 0 || ::fstat(child.fd_, &dir) != 0)
    return false;
  const auto owns_dir = [&] {
    return ::fstatat(fd_, temp.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
           current.st_dev == dir.st_dev && current.st_ino == dir.st_ino;
  };
  const int file = ::openat(child.fd_, metadata.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  struct stat original{};
  const bool identified = file >= 0 && ::fstat(file, &original) == 0;
  bool ok = identified && write_all(file, contents.data(), contents.size());
  if (file >= 0)
    ok = ::close(file) == 0 && ok;
  const auto owns_file = [&] {
    return identified &&
           ::fstatat(child.fd_, metadata.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
           current.st_dev == original.st_dev && current.st_ino == original.st_ino;
  };
  if (ok && owns_file() && owns_dir()) {
#ifdef __APPLE__
    if (::renameatx_np(fd_, temp.c_str(), fd_, name.c_str(), RENAME_EXCL) == 0)
#else
    if (::renameat2(fd_, temp.c_str(), fd_, name.c_str(), RENAME_NOREPLACE) == 0)
#endif
      return true;
  }
  if (owns_file())
    ::unlinkat(child.fd_, metadata.c_str(), 0);
  if (owns_dir())
    ::unlinkat(fd_, temp.c_str(), AT_REMOVEDIR);
  return false;
}

bool OutputDirectory::move_in(const std::filesystem::path &source,
                              const std::filesystem::path &name) {
  OutputDirectory from;
  bool created = false;
  if (name.has_parent_path() || !from.open_tree(source.parent_path(), false, created))
    return false;
  const auto leaf = source.filename();
  struct stat src{}, dest{};
  if (::fstatat(from.fd_, leaf.c_str(), &src, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISREG(src.st_mode) || src.st_nlink != 1)
    return false;
  if (::fstatat(fd_, name.c_str(), &dest, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!S_ISREG(dest.st_mode) ||
        (src.st_dev == dest.st_dev && src.st_ino == dest.st_ino))
      return false;
  } else if (errno != ENOENT) {
    return false;
  }
  if (::renameat(from.fd_, leaf.c_str(), fd_, name.c_str()) == 0)
    return true;
  if (errno != EXDEV)
    return false;

  // Stage cross-device copies exclusively. Never truncate a destination
  // inode (it may also be linked outside the mod).
  const auto temp = ".gmm-output-" + std::to_string(::getpid()) + "-" +
                    std::to_string(src.st_ino);
  if (name == temp)
    return false;
  const int in = ::openat(from.fd_, leaf.c_str(),
                          O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (in < 0)
    return false;
  struct stat opened{};
  bool ok = ::fstat(in, &opened) == 0 && opened.st_dev == src.st_dev &&
            opened.st_ino == src.st_ino && opened.st_nlink == 1;
  const int out = ok ? ::openat(fd_, temp.c_str(),
                                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                src.st_mode & 0777)
                     : -1;
  ok = out >= 0;
  char buffer[65536];
  while (ok) {
    const auto n = ::read(in, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR)
      continue;
    if (n == 0)
      break;
    ok = n > 0 && write_all(out, buffer, static_cast<size_t>(n));
  }
  ::close(in);
  if (out < 0)
    return false;
  struct stat staged{}, current{};
  const bool identified = ::fstat(out, &staged) == 0;
  ok = ::close(out) == 0 && ok;
  if (!identified || ::fstatat(fd_, temp.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0 ||
      current.st_dev != staged.st_dev || current.st_ino != staged.st_ino)
    return false;
  if (!ok || ::renameat(fd_, temp.c_str(), fd_, name.c_str()) != 0) {
    ::unlinkat(fd_, temp.c_str(), 0);
    return false;
  }
  return ::fstatat(fd_, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
         current.st_dev == staged.st_dev && current.st_ino == staged.st_ino &&
         ::fstatat(from.fd_, leaf.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
         current.st_dev == src.st_dev && current.st_ino == src.st_ino &&
         ::unlinkat(from.fd_, leaf.c_str(), 0) == 0;
}
#endif

// True when the current user may create files in `dir`. Asked as a permission
// question rather than answered by attempting a write, so a probe never leaves
// a byte behind. Windows: GetFileAttributesW, because POSIX access() semantics
// and W_OK do not exist there. Linux/macOS: access(dir, W_OK).
[[nodiscard]] bool path_is_writable(const std::filesystem::path &dir);

// The mount point that `p` lives on, or empty when the platform does not
// express one. macOS: walk up to the first ancestor that is a mount point, so
// the answer does not depend on the bundle sitting at a fixed depth below
// /Volumes. Linux: the same walk. Windows: GetVolumePathNameW. Callers that
// only ask on macOS (a mounted disk image is read-only) still get a real
// answer everywhere rather than an empty stub.
[[nodiscard]] std::filesystem::path volume_root_of(const std::filesystem::path &p);

// Start `executable` as a fully detached child process: its own session, so it
// survives this process exiting and is not taken down by a Ctrl-C aimed at
// our terminal; `work_dir` as its working directory when non-empty; stdin from
// the null device, so it can never inherit a terminal and block on input.
//
// `argv` is the argument vector as the child sees it; argv[0] is passed through
// verbatim and does NOT have to be `executable`. The two differ in real use: a
// Proton runner is invoked by its full path but reports itself to the game by
// its bare filename. `executable` is what gets executed, and is resolved
// through PATH when it names no path.
//
// When `shell_fallback` is set and exec fails, the same argv is retried through
// /bin/sh, which is what lets a script carrying no shebang still start. Returns
// the child pid, or -1 when the process could not be started. The caller must
// not wait on it: that is the whole contract, and an implementation that waits
// would hang the launch path for the lifetime of the game.
[[nodiscard]] std::int64_t
spawn_detached_process(const std::filesystem::path &executable,
                       const std::vector<std::string> &argv,
                       const std::filesystem::path &work_dir, bool shell_fallback,
                       const std::filesystem::path &stderr_log_path = {});

// Scope handle retention to a synchronous game launch on the calling thread.
// Ordinary detached launches still release their handles immediately.
class GameProcessCapture {
public:
#ifdef _WIN32
  GameProcessCapture();
  ~GameProcessCapture();
  GameProcessCapture(const GameProcessCapture &) = delete;
  GameProcessCapture &operator=(const GameProcessCapture &) = delete;
  std::shared_ptr<void> take(std::int64_t pid);

private:
  std::shared_ptr<void> process_;
  std::shared_ptr<void> *previous_;
#else
  // POSIX waitpid retains the result until the parent collects it.
  std::shared_ptr<void> take(std::int64_t) const { return {}; }
#endif
};

// Non-blocking reap check for a detached child: true once it has exited and
// been reaped, with its wait status in `status`. On POSIX an invalid PID or
// ECHILD ends polling with status -1. Terminate asks a child to stop.
// Both live here so callers outside src/platform/ carry no OS headers.
[[nodiscard]] bool poll_process_exit(std::int64_t pid, int &status);
void terminate_process(std::int64_t pid);
[[nodiscard]] int wait_process_exit(std::int64_t pid);
// Decode a native wait status. The session log includes signal exits as
// 128 + signal, while the CLI treats abnormal termination as a launch error.
[[nodiscard]] int process_exit_code(int status, bool include_signal = true);
[[nodiscard]] bool process_alive(std::int64_t pid);
[[nodiscard]] std::error_code terminate_process_group(std::int64_t pgid, bool force);

struct ProcessInfo {
  std::int64_t pid;
  std::int64_t ppid;
  std::string name;
  char state;
};

// An engaged filter restricts the snapshot to the supplied process IDs.
[[nodiscard]] std::vector<ProcessInfo>
process_snapshot(const std::optional<std::vector<std::int64_t>> &members);

struct GameProcessInfo {
  std::int64_t pid, ppid;
  std::string name;
  char state;
};
[[nodiscard]] std::vector<GameProcessInfo>
game_process_info(const std::vector<std::int64_t> &pids);

// False while running. On completion, code is the exit code or -1 if unavailable.
[[nodiscard]] bool poll_game_exit(std::int64_t pid, int &code);
[[nodiscard]] bool terminate_game_group(std::int64_t pid);

// Variant of spawn_detached_process that builds an explicit child environment
// in the parent before fork() (no setenv in the child) and optionally uses a
// double-fork so the intermediate child is reaped immediately (preventing
// zombies when the caller does not waitpid on the returned PID).
[[nodiscard]] std::int64_t spawn_detached_process_with_env(
    const std::filesystem::path &executable, const std::vector<std::string> &argv,
    const std::filesystem::path &work_dir,
    const std::vector<std::pair<std::string, std::string>> &env_overrides,
    bool sanitize_appimage_env = true, bool double_fork = false);

// Guarded stack allocation for raw clone() children on Linux. `top` points to
// the high end of the usable region (stack grows downward toward a PROT_NONE
// guard page at `base`). Stubbed on non-Linux platforms.
struct GuardedStack {
  void *base             = nullptr;
  void *top              = nullptr;
  std::size_t total_size = 0;
  [[nodiscard]] bool valid() const { return base != nullptr && top != nullptr; }
};

[[nodiscard]] GuardedStack allocate_guarded_stack(std::size_t usable_bytes);
void free_guarded_stack(GuardedStack &stack) noexcept;

// Set one variable in THIS process's environment, replacing whatever was there
// (setenv(key, value, 1) / SetEnvironmentVariableW). Set per variable on
// purpose: replacing the block wholesale would drop PATH, HOME and DISPLAY,
// and a game launched without them does not start.
//
// The value reaches children spawned afterwards unless that launch path
// explicitly restores or sanitizes the environment for the child.
//
// Not a Platform virtual: this is a libc call on POSIX and one Win32 call on
// Windows, so it belongs with spawn_detached_process and load_shared_library as
// a free function rather than as something every Platform has to implement.
[[nodiscard]] bool set_process_env_var(const std::string &key,
                                       const std::string &value);
[[nodiscard]] bool unset_process_env_var(const std::string &key);

using ProcessEnvironmentOverrides = std::map<std::string, std::optional<std::string>>;

// Preserve the host values of environment variables GMM temporarily changes
// for its own UI, so child-launch paths can restore them before exec.
inline ProcessEnvironmentOverrides &process_environment_overrides() {
  static ProcessEnvironmentOverrides overrides;
  return overrides;
}

inline void remember_process_env_var(const std::string &key) {
  auto &overrides = process_environment_overrides();
  if (overrides.find(key) != overrides.end())
    return;
  const char *value = std::getenv(key.c_str());
  overrides.emplace(key, value ? std::optional<std::string>(value) : std::nullopt);
}

inline void restore_process_env_overrides() {
  for (const auto &[key, value] : process_environment_overrides()) {
    if (value)
      (void)set_process_env_var(key, *value);
    else
      (void)unset_process_env_var(key);
  }
}

inline const std::vector<std::string> &appimage_environment_keys() {
  static const std::vector<std::string> keys = {
      "APPDIR",          "APPIMAGE",       "ARGV0",      "OWD",
      "LD_LIBRARY_PATH", "QT_PLUGIN_PATH", "PYTHONHOME", "PYTHONPATH"};
  return keys;
}

inline bool has_appimage_environment() {
  const char *appimage = std::getenv("APPIMAGE");
  const char *appdir   = std::getenv("APPDIR");
  return (appimage && appimage[0] != '\0') || (appdir && appdir[0] != '\0');
}

// A Qt or library path alone is also a valid host setting. Only strip
// bundle variables for an AppImage, before applying explicit child overrides.
template <typename Unset>
inline void sanitize_child_appimage_environment(Unset unset) {
  if (!has_appimage_environment())
    return;
  for (const auto &key : appimage_environment_keys())
    unset(key);
}

inline void sanitize_appimage_environment() {
  sanitize_child_appimage_environment(
      [](const std::string &key) { (void)unset_process_env_var(key); });
}

// --- Shared libraries --------------------------------------------------------
//
// dlopen/dlsym/dlclose versus LoadLibraryExW/GetProcAddress/FreeLibrary, behind
// one spelling. This exists because two call sites each hand-rolled the
// Windows side, and one of them (plugin_loader.cpp) shipped four inline shims
// named dlopen, dlsym, dlclose and dlerror that shadowed the real symbols.

// Load the shared library at `path`, lazily bound and private to this process.
// Returns an opaque handle, or nullptr on failure. `dlerror_message()` then
// says why.
[[nodiscard]] void *load_shared_library(const std::filesystem::path &path);

// Look up an exported symbol by name. nullptr when absent or the handle is
// null.
[[nodiscard]] void *shared_library_symbol(void *handle, const char *name);

// Release a handle from load_shared_library(). Null-safe.
void unload_shared_library(void *handle) noexcept;

// Why the last load_shared_library() failed, or an empty string. Never null,
// because the callers log it directly.
[[nodiscard]] const char *dlerror_message();

// Install location this application's own installer recorded, or empty when
// nothing recorded one. Windows: the InstallLocation value under the
// uninstall subkey our installer writes. Linux/macOS: empty, because neither
// has a registry and neither install method (QtIFW, AppImage, Flatpak) records
// a location in one. An installer that writes a different subkey therefore
// reports as "not installed by the installer", which is a visible report rather
// than a silent wrong answer.
[[nodiscard]] std::filesystem::path recorded_install_location();

// Shared by instance storage and the Workshop cache, including headless startup.
// Keeps existing installations in place without migrating files.
[[nodiscard]] std::filesystem::path application_data_dir();

// Available during GUI construction, before MainWindow receives its Platform.
[[nodiscard]] std::filesystem::path configured_data_dir();

inline std::string workshop_cache_path() {
  const auto path = (configured_data_dir() / "workshop_cache.db").u8string();
  return {path.begin(), path.end()};
}

// Centralized home dir lookup for code paths without a Platform pointer.
inline std::filesystem::path safe_home_dir() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH + 1];
  if (GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH))
    return std::filesystem::path(buf);
#else
  if (const char *home = std::getenv("HOME"))
    return std::filesystem::path(home);
#endif
  return std::filesystem::temp_directory_path();
}

// The platform owns the private self-exec channel, child identity and signals.
// The engine supplies setup callbacks so the platform library stays standalone.
struct LaunchResult;
struct CgroupHandle;
using LaunchSetup = LaunchResult (*)(const std::vector<uint8_t> &, const Platform &,
                                     bool &joined, bool &wait_for_child);
using LaunchLog = void (*)(int);
using LaunchTrace = void (*)(const std::string &);
using LaunchDescendants = std::vector<int64_t> (*)(int64_t);
using SaveRedirectMatch = std::function<bool(const std::filesystem::path &)>;
#ifdef GMM_PLATFORM_LINUX
inline constexpr bool uses_launch_supervisor = true;
// Keep the newly written INI pinned until the OverlayFS setup reply.
[[nodiscard]] SaveRedirectMatch pin_save_redirect(const std::filesystem::path &path);
struct OverlayLaunchArgs {
  const char *game_dir;
  const char *mount_point;
  const char *orig_dir;
  const char *overlay_data;
  // NULL-terminated source,target,... pairs, bind-mounted in order.
  const char *const *bind_mounts;
  const char *cwd;
  const char *uid_map;
  size_t uid_map_len;
  const char *gid_map;
  size_t gid_map_len;
  char *const *exec_argv;
  char *const *sh_argv;
  bool has_extra_lowerdirs;
  bool is_wrapper;
  int stderr_fd = -1;
  int setup_fd = -1;
};

// Returns the child PID, or -1 with a setup code. Zero means exec closed
// the status pipe. A negative setup code with a PID is an uncertain handoff.
int64_t spawn_overlay(OverlayLaunchArgs args, const std::filesystem::path &log_path,
                      int &setup_code, bool &capturing);

#else
inline constexpr bool uses_launch_supervisor = false;
// No launch-time local save bind mounts on these platforms.
inline SaveRedirectMatch pin_save_redirect(const std::filesystem::path &) { return {}; }
#endif
int duplicate_launch_descriptor(int fd);
void dispatch_launch_helper(const char *name, LaunchSetup setup, LaunchLog adopt,
                            LaunchTrace trace, LaunchDescendants descendants);
LaunchResult spawn_launch_supervisor(const std::vector<uint8_t> &request,
                                     CgroupHandle group, int log);
bool join_launch_group(const std::string &path);
std::filesystem::path launch_executable_path(const std::filesystem::path &path);

}  // namespace engine
