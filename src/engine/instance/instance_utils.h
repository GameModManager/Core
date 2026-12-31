#pragma once

#include "engine/deploy/launch/elevation.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/game/detect/game_detector.h"
#include "engine/instance/instance.h"
#include "engine/profile/profile_creation.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/game/esp/plugin_database.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace engine {
struct LaunchParams;
class Platform;
}  // namespace engine

namespace engine {

// Resolve the instance edition before consulting the cross-store game catalog.
[[nodiscard]] uint32_t instance_steam_appid(const Instance::Info &info,
                                            const GameKnowledge *knowledge);

// Defaults to the instances subdirectory of application_data_dir().
[[nodiscard]] std::filesystem::path default_instances_dir();

// Override the canonical instances directory (from app Settings at startup).
// Passing an empty path clears the override. The override takes precedence
// over the default XDG location.
void set_instances_dir_override(const std::filesystem::path &dir);

// Canonical last_instance file path
[[nodiscard]] std::filesystem::path last_instance_file_path();

// Read/write the last-used instance name
[[nodiscard]] std::string read_last_instance();
void write_last_instance(const std::string &name);

// Scan for existing instances. Returns instance names (directory basenames).
[[nodiscard]] std::vector<std::string> scan_instances();

// All directories scanned for instances: the default (or override) plus any
// registered extra roots. Always includes default_instances_dir().
[[nodiscard]] std::vector<std::filesystem::path> instance_roots();

// Register an extra instance root (persisted). Idempotent. A root equal to
// the default is ignored.
void register_instance_root(const std::filesystem::path &root);

// True for a registered root or its direct child after canonicalization.
[[nodiscard]] bool is_allowed_instance_root(const std::filesystem::path &root);

// Sanitize a user-chosen instance name into a filesystem-safe folder name
// (Instance::to_instance_name) and make it unique under instances_root by
// appending " 2", " 3", ... while a directory or file of that name exists.
// The existence check goes through the filesystem, so it is case-aware on
// case-insensitive volumes (macOS). Degenerate names ("...", "") fall back
// to "New Instance". Never returns empty.
// Advisory only. Creation reserves the directory independently.
[[nodiscard]] std::string
unique_instance_name(const std::string &display_name,
                     const std::filesystem::path &instances_root);

// User-friendly instance name for display: the "name" key from
// instance.toml when set, else the folder basename (legacy instances).
[[nodiscard]] std::string
instance_display_name(const std::filesystem::path &instance_root);

// Delete an instance by its bare folder name. `name` must be a bare folder
// name (no separators, not "."/".."); the instance must live under
// default_instances_dir(). Returns false (and deletes nothing) otherwise or on
// I/O failure. `permanent` selects remove_all vs. the platform trash.
[[nodiscard]] bool delete_instance(const std::string &name, bool permanent = false);

// Paths of override folders (mods/downloads/cache/profiles/overwrite) that
// live OUTSIDE the instance root and currently exist. Feeds the delete
// confirmation dialog only; never deleted silently.
[[nodiscard]] std::vector<std::filesystem::path> instance_external_paths(
    const std::string &name);

// Rename the display name (instance.toml "name") of an instance. Folder name
// is unchanged. Trims; refuses empty. Returns false on I/O failure.
[[nodiscard]] bool rename_instance_display_name(const std::string &name,
                                               const std::string &new_display_name);

// Clone an instance: copy its root folder to a new folder named from
// `new_display_name`, with a fresh display name. External override folders are
// NOT cloned - the clone gets default paths under its own root. Returns an
// Instance with empty root on failure. The clone retains the pack identity,
// game installation, deployment target and symlink contents.
[[nodiscard]] Instance clone_instance(const std::string &source_name,
                                      const std::string &new_display_name);
// Cancellation leaves error empty unless cleanup fails.
[[nodiscard]] Instance clone_instance(
    const std::string &source_name, const std::string &new_display_name,
    const std::function<bool()> &cancelled, std::string *error = nullptr);

// Resolve an instance path from a short name or absolute path.
// If name_or_path is absolute, checks for a regular instance.toml there.
// If relative, searches all registered roots in order.
// Returns empty path if not found.
[[nodiscard]] std::filesystem::path
resolve_instance_path(const std::string &name_or_path);

// Use the same leaf for previews, duplicate checks, cloning and creation.
// Empty means the requested name cannot be used as an instance folder.
[[nodiscard]] std::string instance_folder_name(const std::string &display_name);

// Create an instance for a detected game under the given instances root.
// Returns the fully initialized Instance (dirs created, toml written).
// Returns an Instance with empty game_id on failure.
//
// display_name (Workspace-4fu): user-chosen instance name. It is sanitized
// with instance_folder_name() (spaces preserved) and becomes the folder
// name. Creation requires a new folder of at most 255 bytes.
// An empty or dot-only display_name is refused (returns an Instance with
// empty game_id).
[[nodiscard]] Instance
create_instance_for_game(const DetectedGame &game,
                         const std::filesystem::path &instances_root,
                         const std::string &display_name);

// Options collected by the instance creation wizard (and any other caller).
// All fields default to "no override / current behavior" so the existing
// overloads delegate with a default-constructed options object.
struct InstanceCreationOptions {
  // Game variant / edition chosen by the user (e.g. "Steam", "GOG", "Epic").
  // Empty = none. Persisted on the instance (Instance::Info::game_variant).
  std::string game_variant;
  // Optional parent directory (instances root) override. Empty = use the
  // instances_root argument passed to create_instance_for_game. Either field
  // name is accepted for compatibility.
  std::filesystem::path parent_dir;
  std::filesystem::path instance_root;
  // Per-folder overrides (empty = default under root). Written through
  // Instance::set_path_override before write_toml.
  std::filesystem::path mods_dir;
  std::filesystem::path downloads_dir;
  std::filesystem::path cache_dir;
  std::filesystem::path profiles_dir;
  std::filesystem::path overwrite_dir;
  // Profile seed for the Default profile created by the caller. The engine
  // does not create the profile itself; the caller passes this to
  // create_fresh_profile. Stored here so there is one options struct.
  engine::profile::ProfileSeed profile_seed;
  bool create_default_profile = true;
};

// Options-aware overload: applies game_variant and per-folder overrides to
// the instance before write_toml. Returns an Instance with empty game_id on
// failure (duplicate name, empty name, directory/toml write failure), logs an
// ERROR, and writes the reason to `error` when non-null (cleared on success).
[[nodiscard]] Instance create_instance_for_game(
    const DetectedGame &game, const std::filesystem::path &instances_root,
    const std::string &display_name, const InstanceCreationOptions &options,
    std::string *error = nullptr);

// Legacy form: no custom name - folder derived from the game name via
// Instance::to_instance_name (internal spaces preserved), numbered on collision.
[[nodiscard]] Instance
create_instance_for_game(const DetectedGame &game,
                         const std::filesystem::path &instances_root);

// Overload: uses default_instances_dir() as root
[[nodiscard]] inline Instance create_instance_for_game(const DetectedGame &game) {
  return create_instance_for_game(game, default_instances_dir());
}

namespace profile {
class ProfileManager;
}

struct ArchiveInvalidationResult {
  bool supported = false;
  std::string error;  // Nonempty aborts switch/launch. Unsupported is a no-op.
};

// Inspect the registered existing INI for the selected profile. Only switch
// and launch pass apply=true. Tab refreshes must never modify the file.
[[nodiscard]] ArchiveInvalidationResult archive_invalidation(
    const profile::ProfileManager &selected, const std::string &game_id,
    const GameKnowledge &knowledge, const Platform *platform, bool is_windows_exe,
    bool apply, const std::optional<std::filesystem::path> &compat_data = {});

// Write the profile's ordered archive list (the game's vanilla archives, then
// archives.txt) into the INI setting the game registered for it. A no-op unless
// the game registered a list key and the profile has archives to list, so an
// unconfigured game or an empty list never touches the INI. Only launch passes
// apply=true.
[[nodiscard]] ArchiveInvalidationResult apply_archive_list(
    const profile::ProfileManager &selected, const std::string &game_id,
    const GameKnowledge &knowledge, const Platform *platform, bool is_windows_exe,
    bool apply, const std::optional<std::filesystem::path> &compat_data = {});

// Snapshot of everything prepare_launch_params needs, captured on the calling
// thread so a worker can run the deploy off the main thread (P8.4). Held by
// value; GameKnowledge is a read-only key/value store copied cheaply.
struct LaunchPrepRequest {
  std::filesystem::path instance_root;
  std::filesystem::path game_dir;
  std::filesystem::path executable;
  GameKnowledge knowledge;
  std::string game_id;
  uint32_t steam_appid = 0;
  bool is_windows_exe  = false;
  // Local-saves redirect (MO2 GamebryoLocalSavegames): when true and the
  // game has a registered local_savegames feature, prepare_launch_params
  // rewrites the game INI to save under __MO_Saves and installs the profile
  // dir bind mount into LaunchParams. Only honored for Windows executables
  // when the overlay launcher is available (a bind mount needs the mount
  // namespace). Unsupported redirects block launch.
  bool local_saves_enabled       = false;
  const class Platform *platform = nullptr;
  // Per-executable environment overrides ("KEY=VALUE"), forwarded verbatim to
  // LaunchParams so the launched process gets them (empty = inherit).
  std::vector<std::string> environment;
  // Per-executable command-line arguments, forwarded verbatim to
  // LaunchParams (empty = none).
  std::vector<std::string> args;
  // Per-executable working directory (empty = game_dir), forwarded verbatim
  // to LaunchParams.
  std::filesystem::path cwd;
  // Per-executable extra privilege, forwarded verbatim to LaunchParams.
  // Fakeroot is the usual choice on Linux and macOS; Root is discouraged.
  Elevation elevation = Elevation::None;
  // GUI snapshots the selected directory. Headless callers can select a name
  // under the instance profiles override, defaulting to the persisted selection.
  std::filesystem::path profile_dir;
  std::string profile_name;
  std::string argument_error;
  // Snapshot registry hooks and UI preferences before worker dispatch.
  // Non-launch callers can prepare deployment without plugin discovery.
  std::optional<PluginDb::DiscoverySettings> plugin_settings;
  std::string plugin_profile;
  // GUI snapshot. Headless callers resolve the same override from instance.toml.
  std::filesystem::path overwrite_dir;
};

// THE launch-argument splitter (GUI, CLI and the executables-entry lookup all
// call it). POSIX word rules without expansion: '...' literal; inside "..." only
// \" and \\ are escapes, so Windows paths keep their backslashes; quoted parts
// may abut plain text; "" is an empty argument. Empty input -> empty vector.
// Tokens are literal argv values. No shell expansion or Steam %command% wrapper.
// The checked form reports unmatched delimiters before deployment.
struct LaunchArguments {
  std::vector<std::string> values;
  std::string error;
};
[[nodiscard]] LaunchArguments parse_launch_arguments(const std::string &args);
// Compatibility API for vector-only callers. Logs malformed input.
[[nodiscard]] std::vector<std::string> split_launch_arguments(const std::string &args);

// Working-directory resolver (Qt-free mirror of the GUI resolve_start_in in
// launch_controller.cpp): empty stays empty (the launcher defaults to
// game_dir), relative resolves against game_dir, absolute passes through.
[[nodiscard]] std::filesystem::path
resolve_launch_cwd(const std::filesystem::path &game_dir, const std::string &start_in);

// Per-executable launch config from the instance.toml executables array.
struct ExecutableLaunchConfig {
  bool found = false;
  std::vector<std::string> args;
  std::vector<std::string> environment;
  std::filesystem::path cwd;
  std::string argument_error;
};

// Match the logical game-relative filename first, then a unique folded
// spelling. Resolve parent directories for containment, never the leaf link.
// A legacy string has no settings. Lookup does not authorize the launch.
[[nodiscard]] ExecutableLaunchConfig
lookup_executable_launch_config(const std::filesystem::path &instance_root,
                                const std::filesystem::path &game_dir,
                                const std::filesystem::path &executable);

// Direct-symlink deploy parameters gathered once from instance.toml + game
// knowledge. The single source of truth for direct-mode deploys: both
// prepare_launch_params and the UI's "Deploy management" actions consume it
// (golden rule: never re-derive these per caller).
struct DeployConfig {
  std::filesystem::path mods_dir;
  std::filesystem::path game_dir;
  // Deploy-target override (instance.toml "game_mods_dir"): the game's
  // actual mods folder when it lives outside the install dir (Isaac on
  // macOS). Empty = deploy into game_dir via deploy_prefix, exactly like
  // before this field existed. When set it IS the mods folder: mod files
  // land directly in it and deploy_prefix is not appended (see
  // deploy_config_for).
  std::filesystem::path game_mods_dir;
  std::string deploy_prefix;
  bool deploy_include_mod_id = false;
  std::string disable_mechanism;
  bool case_sensitive = true;
  std::filesystem::path ledger_file;
  // Where originals displaced by the deploy are parked (<game_dir>/
  // kOriginalFilesDirName); empty when a caller opts out of backup/restore.
  std::filesystem::path backup_root;
  bool conflict_reversed = false;
  std::string error;  // Nonempty means deployment must not proceed.
  std::string game_id;

  // Effective deploy root for direct/symlink strategies: the override when
  // set, else game_dir. The single resolution point every deploy consumer
  // (prepare_launch_params, Deploy Management) goes through.
  [[nodiscard]] std::filesystem::path deploy_target() const {
    return game_mods_dir.empty() ? game_dir : game_mods_dir;
  }
};

// Gather the DeployConfig for a direct-symlink deploy of an instance's enabled
// mods into its game dir. Honors the same knowledge keys and GMM_CASE_SENSITIVE
// override as prepare_launch_params. Unset uses game knowledge, exactly "1"
// enables case sensitivity and any other set value disables it.
[[nodiscard]] DeployConfig deploy_config_for(const std::filesystem::path &instance_root,
                                             const std::filesystem::path &game_dir,
                                             const GameKnowledge &knowledge,
                                             const std::string &game_id);

// Repoint only verified deployed links belonging to a renamed mod. A false
// result requires deployment reconciliation before playing outside the manager.
[[nodiscard]] bool retarget_deployed_mod(const DeployConfig &config,
                                          const std::filesystem::path &old_path,
                                          const std::filesystem::path &new_path);

// Effective deploy strategy for an instance: the per-instance
// "deploy_strategy" override in instance.toml when set, else the game plugin's
// knowledge default (deploy_strategy_for). The single source of truth both the
// launch path and the UI's strategy selector consume, so a user picking a
// strategy in Deploy Management is honored at launch.
[[nodiscard]] std::string
effective_deploy_strategy(const std::filesystem::path &instance_root,
                          const GameKnowledge &knowledge, const std::string &game_id);

// Prepare LaunchParams for launching a game from an instance.
// If OverlayFS is supported on the instance:
//   - Reserves a fresh session directory under .gmm_staging
//   - Deploys all enabled mods to staging (creates symlinks)
//   - Populates extra_lowerdirs with staging dir
// Otherwise: returns basic LaunchParams with no extra lowerdirs.
//
// The deploy runs on the parallel executor (PLAN §13.3). progress, if set, is
// invoked with link-operation progress as the deploy runs (see
// deploy_utils.h); the engine function itself is synchronous and only returns
// once the staging tree is fully populated.
[[nodiscard]] LaunchParams prepare_launch_params(const LaunchPrepRequest &req,
                                                 const DeployProgressFn &progress = {});

// Convenience overload keeping the old argument order (tests, CLI).
[[nodiscard]] LaunchParams prepare_launch_params(
    const std::filesystem::path &instance_root, const std::filesystem::path &game_dir,
    const std::filesystem::path &executable, const GameKnowledge &knowledge,
    const std::string &game_id, uint32_t steam_appid, bool is_windows_exe);

}  // namespace engine
