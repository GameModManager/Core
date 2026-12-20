#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace engine {

enum class InstanceKind {
  Mods,
  Profiles,
  Downloads,
  Cache,
  CacheArchives,
  CacheThumbnails,
  Plugins,
  Logs,
  Config,
  Overwrite,
  Masterlists,
};

// Resolve a configured instance path against the instance root `base`.
//
// Expand $BASE_DIRECTORY, ${BASE_DIRECTORY}, %BASE_DIR%, leading ~ and
// $NAME / ${NAME} / %NAME% environment variables in a single pass. Relative
// paths start at base. Parent traversal respects symlinks and may leave base.
// Unavailable substitutions remain literal for inspection.
[[nodiscard]] std::filesystem::path
expand_instance_path(const std::filesystem::path &path,
                     const std::filesystem::path &base);

class Instance {
public:
  // Canonical info struct for an instance's persisted metadata (game id,
  // display name, root, deploy strategy, etc.). Previously a standalone
  // struct at namespace scope; nested here so the qualified name is
  // Instance::Info.
  struct Info {
    std::string game_id;
    // User-friendly instance name as the user typed it (may contain spaces,
    // colons, ...). Persisted to instance.toml as "name"; the folder uses the
    // sanitized form (see Instance::to_instance_name). Empty for instances
    // created before the field existed - display falls back to the folder
    // basename (instance_display_name()).
    std::string display_name;
    std::filesystem::path root;
    std::filesystem::path
        game_dir;  // path to the actual game install (e.g. steamapps/common/...)
    // The game's actual mods folder - the deploy target - when it lives
    // outside the install dir. Resolution order (Workspace-otx): this
    // per-instance override first, then the plugin-declared "game_mods_dir"
    // knowledge hook (Isaac on macOS:
    // ~/Library/Application Support/Binding of Isaac Afterbirth+ Mods),
    // then game_dir via the plugin's deploy_prefix. When set it IS the mods
    // folder: mod files land directly in it (no deploy_prefix appended).
    // Persisted to instance.toml only when non-empty.
    std::filesystem::path game_mods_dir;
    uint32_t steam_appid = 0;
    bool portable        = true;
    // Construction default for reloads, never persisted. Keep beside portable
    // in the alignment gap before the first path.
    bool portable_default = true;
    // Per-folder overrides for the instance's working directories. Empty
    // means "use the default": <root>/mods, <root>/downloads, ... (MO2's
    // base_directory-relative defaults). Persisted to instance.toml only
    // when non-empty.
    std::filesystem::path mods_dir;
    std::filesystem::path downloads_dir;
    std::filesystem::path cache_dir;
    std::filesystem::path profiles_dir;
    std::filesystem::path overwrite_dir;
    // Absolute path for the game's Plugins.txt (MO2's
    // "Ignore plugins.txt on first launch"-adjacent override). Empty means
    // "resolve via platform" (e.g. Proton prefix AppData/Local). Persisted to
    // instance.toml only when non-empty.
    std::filesystem::path plugins_txt_path;
    // Selected Proton runner for this instance (display name or absolute path
    // to a `proton` script). Empty = automatic (Steam per-game override, then
    // latest installed Proton). Persisted to instance.toml.
    std::string proton_runner;
    // Instance-wide environment overrides ("KEY=VALUE"), applied to every
    // executable launched from this instance. Per-executable entries for the
    // same key win. Persisted to instance.toml.
    std::vector<std::string> environment;
    // Per-instance deploy strategy override ("symlink" | "overlayfs"). Empty
    // = the game plugin's "deploy_strategy" knowledge default. Persisted to
    // instance.toml; wins over the knowledge key when set.
    std::string deploy_strategy;
    // Profile used for plugin and mod state at launch. Empty means Default.
    // Persisted to instance.toml.
    std::string active_profile;
    // Game variant / edition chosen at instance creation (e.g. "Steam",
    // "GOG", "Epic"). Empty = none / not specified. Persisted to
    // instance.toml as "game_variant" only when non-empty.
    std::string game_variant;
    // Stable modpack identity for this instance (UUID v4). All modpack
    // exports from this instance reuse it so updated packs are identifiable
    // as revisions of the same pack. Empty = not yet assigned (assigned
    // lazily on first export). Persisted to instance.toml only when
    // non-empty.
    std::string modpack_id;
    // Export counter for this instance's modpack. build_manifest() emits
    // snapshot.modpack_revision + 1 as the new pack revision; the export
    // call-site writes the bumped value back after a successful export.
    // Persisted to instance.toml only when non-zero.
    int64_t modpack_revision = 0;
    // Name of the last selected right-panel tab (capability key, e.g.
    // "plugins", "downloads", "data"). Empty = default to the first tab.
    // Persisted to instance.toml.
    std::string last_tab;
    // Per-instance appearance overrides (Workspace-1065). Empty = unset:
    // readers fall back to the global Settings value. Persisted to
    // instance.toml under [appearance] (theme/style/icon_pack) only when
    // non-empty.
    std::string appearance_theme;
    std::string appearance_style;
    std::string appearance_icon_pack;
    // Per-instance disabled plugin basenames (Workspace-1065). nullopt =
    // unset: readers fall back to the global plugins/disabled list. An
    // explicitly set (possibly empty) list overrides the globals entirely.
    // Persisted to instance.toml under [plugins] as `disabled = [...]`.
    std::optional<std::vector<std::string>> plugins_disabled;
    // Per-instance plugin options (Workspace-1065): outer key is the plugin
    // basename, inner key the option name. Entries present here override the
    // global plugin_setting() value; missing entries fall back to globals.
    // Persisted to instance.toml under [plugin_options] as nested tables
    // ([plugin_options."basename"] key = "value").
    std::map<std::string, std::map<std::string, std::string>> plugin_options;
  };

  static Instance portable(const std::filesystem::path &root);
  static Instance installed(const std::string &name,
                            const std::filesystem::path &instances_root);
  static Instance from_root(const std::filesystem::path &root);

  [[nodiscard]] Info &info() { return info_; }
  [[nodiscard]] const Info &info() const { return info_; }
  // For inspection, unresolved substitutions remain visible. Use resolved_paths()
  // before performing filesystem operations on configured directories.
  struct Paths {
    std::filesystem::path mods, downloads, cache, profiles, overwrite;
  };
  [[nodiscard]] std::optional<Paths> resolved_paths() const;
  [[nodiscard]] std::filesystem::path path_for(InstanceKind kind) const;

  // Durable, instance-private launch output. Never use a shared/purgeable cache.
  [[nodiscard]] std::filesystem::path
  output_sessions_dir(const std::filesystem::path &game_dir) const;
  [[nodiscard]] std::filesystem::path toml_path() const;

  // Set/clear a per-folder override (empty clears -> default under root).
  void set_path_override(InstanceKind kind, const std::filesystem::path &path);
  [[nodiscard]] std::filesystem::path path_override(InstanceKind kind) const;

  // Surgically set/replace a single string key in instance.toml without
  // touching any other keys (the file also holds app-owned sections like
  // `executables`, so a full rewrite would clobber them). Removes the key
  // when `value` is empty. Returns false on parse or I/O failure.
  bool write_key(const std::string &key, const std::string &value) const;
  // Mutable callers installing this snapshot after a runner edit need the
  // committed value (including a return to automatic selection).
  bool write_key(const std::string &key, const std::string &value);

  // Switching requires an existing, readable instance.
  [[nodiscard]] bool save_active_profile(const std::string &name) const;
  [[nodiscard]] bool save_toolbar_shortcuts(const std::vector<std::string> &paths) const;

  bool create_directories() const;
  bool write_toml() const;
  bool read_toml();

  // Convert a display name to a filesystem-safe instance folder name.
  // Spaces are kept (safe on all platforms); stripped: /\:*?"<>| and
  // control characters (incl. NUL); leading/trailing dots and whitespace
  // are trimmed so ".", ".." and "..." degrade to "".
  // "The Binding of Isaac: Rebirth" → "The Binding of Isaac Rebirth"
  // "My Skyrim Setup"               → "My Skyrim Setup"
  // Device names are prefixed with "_". Returns "" for degenerate or
  // oversized input (more than 255 bytes after conversion).
  // For empty results, callers pick a fallback
  // (unique_instance_name does).
  static std::string to_instance_name(const std::string &display_name);

  static std::filesystem::path
  resolve_portable_root(const std::filesystem::path &exe_dir);
  static bool is_portable(const std::filesystem::path &exe_dir);

  // Default-constructed instance (empty root). Use portable()/installed()/
  // from_root() for real instances; the default ctor exists so clients can
  // hold a by-value member that is only populated once a root is known.
  Instance() = default;

private:
  std::filesystem::path resolve_path(InstanceKind kind, bool strict) const;
  Info info_;
};

// Backward-compat alias (deprecated - use Instance::Info directly).
using InstanceInfo = Instance::Info;

}  // namespace engine
