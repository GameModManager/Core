#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/deploy/launch/elevation.h"

namespace engine {

class Platform;
class LocalSaveRedirect;
namespace PluginDb {
  struct LaunchOrder;
}

// Shared across queued GUI delivery and headless StartedLaunch copies.
// Dropping an abandoned preparation releases only its own lowerdir.
class OverlayStaging {
 public:
  static std::shared_ptr<OverlayStaging> reserve(const std::filesystem::path &instance,
                                                 std::string &error);
  ~OverlayStaging();
  OverlayStaging(const OverlayStaging &) = delete;
  OverlayStaging &operator=(const OverlayStaging &) = delete;
  const std::filesystem::path &root() const { return root_; }
  // Once launched, only confirmed session completion authorizes cleanup.
  void retain() { retained_ = true; }
  bool cleanup();

 private:
  OverlayStaging() = default;
  std::filesystem::path root_;
  std::filesystem::path marker_;
  bool retained_ = false;
};

struct LaunchParams {
  std::filesystem::path executable;
  std::filesystem::path game_dir;
  std::filesystem::path overwrite_dir;
  uint32_t steam_appid = 0;
  bool is_windows_exe  = false;

  // Platform services (Steam/Proton discovery, prefix resolution, user dirs).
  // All platform-specific path resolution in the launch path goes through this.
  // Null = platform services unavailable (discovery returns empty, no Proton).
  const Platform *platform = nullptr;

  // Transient per-session capture dir for "Output to mod" launches. When
  // non-empty, all game writes are captured here instead of overwrite_dir,
  // so the caller can relay the session's files into a specific mod folder
  // after the game exits. Empty = default Overwrite capture.
  std::filesystem::path output_capture_dir;

  // Instance cache directory (for stderr capture files etc.). Empty = derive
  // from capture_dir/overwrite_dir.
  std::filesystem::path cache_dir;

  // OverlayFS mod layer directories (priority order, first = highest).
  // When non-empty, the OverlayFsLauncher layers these over game_dir as
  // additional read-only overlay lowerdirs, enabling mod deployment without
  // touching game_dir.  Empty = legacy behavior (no mod layers, write capture
  // only).
  std::vector<std::filesystem::path> extra_lowerdirs;

  // True when the launch runs inside the OverlayFS sandbox (mount namespace
  // + overlay over game_dir + write capture into overwrite_dir). Set from the
  // instance's deploy_strategy: overlayfs games launch sandboxed, symlink
  // (default) games launch plain - mods are already linked into game_dir, so
  // no overlay is mounted and game writes go straight to game_dir.
  bool use_overlay = false;

  // Selected Proton runner (display name or absolute path to a `proton`
  // script). Empty = automatic (Steam per-game override, then latest).
  std::string proton_runner;

  // Optional extra bind mount inside the launch mount namespace (e.g. the
  // per-profile local-saves dir over the game-facing My Games __MO_Saves
  // folder). When both are non-empty, the OverlayFsLauncher mounts source
  // over target before exec so the game writes to dummy path land in the
  // profile dir. Empty = no extra bind.
  std::filesystem::path bind_mount_source;
  std::filesystem::path bind_mount_target;

  // Per-executable environment overrides, each "KEY=VALUE". Applied to the
  // launched process (inherited by the overlay child / Proton / the game).
  // Entries without '=' are ignored with a warning. Empty = inherit the
  // parent environment unchanged.
  std::vector<std::string> environment;

  // Command-line arguments appended after the executable (Issue #34). The
  // exact argv the game sees is <executable> <args...>; for Windows
  // executables launched through Proton the same list is appended to
  // `proton waitforexitandrun <executable> <args...>`. Empty = no args.
  std::vector<std::string> args;

  // Working directory for the launched process. Empty = game_dir (the
  // pre-existing behavior). Relative paths are resolved against game_dir.
  // Applies to every launch path (overlay, LD_PRELOAD, native, Proton).
  std::filesystem::path cwd;

  // Extra privilege requested for the launch: None, Fakeroot (unprivileged,
  // fakes uid 0) or Root (the desktop environment's own authorisation prompt).
  // Fakeroot is the usual answer on Linux and macOS; Root is discouraged.
  Elevation elevation = Elevation::None;
  // Set by launch preparation when deployment or staging validation blocks
  // a safe launch. Callers must surface this instead of invoking launch_game.
  bool launch_blocked = false;
  std::string launch_block_reason;
  std::shared_ptr<OverlayStaging> overlay_staging;

  // Keep the worker's result copyable across the queued Qt signal. Only
  // the GUI or headless owner may commit it before spawning the game.
  std::optional<std::filesystem::path> compat_data;
  std::shared_ptr<const PluginDb::LaunchOrder> plugin_order;
  std::filesystem::path instance_root;
  std::shared_ptr<LocalSaveRedirect> save_redirect;
  std::string rollback_local_saves() const;
};

struct LaunchResult {
  int64_t pid           = -1;
  bool overlay_launched = false;
  // Cgroup v2 path for reliable process tracking (empty = not available).
  // When non-empty, all game descendants are members of this cgroup.
  // Contains a std::string: never serialize LaunchResult across the
  // fork() result pipe as raw bytes - send only the POD fields (pid,
  // overlay_launched) and rebuild this from the parent's CgroupHandle.
  std::string cgroup_path;
  // Why the launch failed (pid <= 0), user-presentable. Empty on success.
  // Crosses the fork pipe as a fixed-size char buffer (see LaunchResultWire).
  std::string error;
  // A missing PID alone does not establish that setup left no descendants.
  bool ownership_uncertain = false;
};

// ProcessRunner wraps the game launch logic into a class interface.
// Construct with LaunchParams, call run() to execute the game process.
class ProcessRunner {
public:
  explicit ProcessRunner(LaunchParams params);

  // Execute the game process with the stored parameters.
  // Returns the result containing PID, overlay status, and cgroup path.
  LaunchResult run();

  // Access the stored parameters (read-only).
  const LaunchParams &params() const;

  // Access the last result (only valid after run() has been called).
  const LaunchResult &last_result() const;

private:
  LaunchParams params_;
  LaunchResult last_result_;
};

// Backward-compatible free function wrapper
LaunchResult launch_game(const LaunchParams &params);
void dispatch_game_launch(const char *name);

// Applies the per-executable "Environment" entries (NAME=value) to this
// process before fork/exec, so an explicit override wins over the inherited
// value. Logs each name with its value redacted, and drops an entry that has no
// NAME= prefix entirely rather than echoing it. Extracted from the launch path
// so the handling is reachable without forking a game.
void apply_launch_env(const std::vector<std::string> &vars);

// Applies Proton's computed STEAM_COMPAT_* defaults (NAME=value) to this
// process, skipping every key named in `user_entries` - the launch
// Environment entries, already applied by apply_launch_env, which are the
// user's decision and do not get replaced by Proton's value for the same key.
// Each skipped key is logged: the two values point at different prefixes, and a
// launch that quietly ran the other one is not something the user can see.
// `user_entries` are the raw "NAME=value" strings from LaunchParams::environment
// (empty = apply all of them), so this reads the same entry list the launcher
// applied rather than a second, possibly different one.
void apply_proton_env_defaults(
    const std::vector<std::pair<std::string, std::string>> &defaults,
    const std::vector<std::string> &user_entries = {});

// Compatibility entry point for timestamp-only callers. Never harvest the
// game tree without a record of which files the session wrote.
void capture_overwrite(const std::filesystem::path &game_dir,
                       const std::filesystem::path &overwrite_dir,
                       std::filesystem::file_time_type capture_time,
                       bool case_insensitive = false);

// -- Cgroup v2 process tracking (primary) --------------------------------

struct CgroupHandle {
  std::string path;  // empty = not available / delegation failed
};

// Create a cgroup v2 directory under the user's delegated subtree.
// Returns empty handle when delegation isn't available (caller should
// fall back to subreaper + PPID walking).
CgroupHandle create_launch_cgroup(const std::string &name);

// Move a PID into the cgroup.  Once the root game process is in the
// cgroup, all its future descendants are automatically included.
void cgroup_add_pid(const CgroupHandle &h, int64_t pid);

// Read all PIDs currently in the cgroup (all game descendants).
std::vector<int64_t> cgroup_members(const CgroupHandle &h);

enum class Membership { Unknown, Empty, Populated };
Membership launch_membership(const CgroupHandle &h);
// The caller owns the unreaped child until finish/waitpid.
enum class SupervisorState { Unknown, Running, Finished, Signaled };
SupervisorState supervisor_state(int64_t pid);

// Only a normal supervisor exit certifies that ungrouped descendants are gone.
inline Membership session_membership(SupervisorState state, const CgroupHandle &group) {
  if (state == SupervisorState::Unknown ||
      (state == SupervisorState::Signaled && group.path.empty()))
    return Membership::Unknown;
  return launch_membership(group);
}

std::string request_launch_stop(int64_t pid, const CgroupHandle &h);

// Returns true only for confirmed empty membership or no group.
bool cgroup_is_empty(const CgroupHandle &h);

// Kill every process in the cgroup (writes "1" to cgroup.kill).
// Significantly more reliable than kill(-pgid, SIGTERM).
bool cgroup_kill(const CgroupHandle &h);

// Remove a launch cgroup directory after the session ends.  Best-effort:
// a v2 cgroup can only be rmdir'd once empty, so this fails silently if
// processes still linger (or the path is already gone).
void cgroup_remove(const CgroupHandle &h);

// -- Process group monitoring (fallback) ----------------------------------

// Returns true if any non-zombie process still exists in the given PGID.
bool is_process_group_alive(int64_t pgid);

// Blocks until the entire process group has exited.
void wait_for_process_group(int64_t pgid, int poll_ms = 500);

// Walk /proc via PPID chains to find ALL descendants of a root PID.
// Catches processes that created new sessions via setsid().
// Used as fallback when cgroup delegation is unavailable.
std::vector<int64_t> get_process_descendants(int64_t root_pid);

}  // namespace engine
