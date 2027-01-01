#pragma once

#include "engine/game/esp/plugin_file.h"
#include "engine/game/esp/plugin_info.h"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace engine {

class GameKnowledge;
class Platform;
class Instance;

namespace PluginDb {

  // Reconcile one installed folder before discovery/deploy. An empty
  // result means the requested state was verified on disk.
  [[nodiscard]] std::string reconcile_mod_sentinel(
      const GameKnowledge &knowledge, const std::string &game_id,
      const std::filesystem::path &folder, bool enabled);

  // True when the active profile should mirror the game's on-disk disable
  // marker (e.g. Isaac's disable.it) instead of overwriting it from modlist.txt.
  [[nodiscard]] bool default_profile_trusts_disk(
      const GameKnowledge &knowledge, const std::string &game_id,
      const std::string &profile_name);

  // Read a mod folder's enabled state directly from its disable marker without
  // modifying disk (safe even if `folder` is a symlink). nullopt if unreadable.
  [[nodiscard]] std::optional<bool> read_mod_sentinel_enabled(
      const GameKnowledge &knowledge, const std::string &game_id,
      const std::filesystem::path &folder);

  struct DiscoverySettings {
    std::string disable_mechanism;
    std::string game_native;
    bool force_core_files = true;
    std::string creation_club_file = "skyrim.ccc";
  };

  DiscoverySettings discovery_settings(const GameKnowledge &knowledge,
                                       const std::string &game_id, bool force_core);

  class Database {
  public:
    bool discover(const std::filesystem::path &game_dir,
                  const std::filesystem::path &mods_dir,
                  const DiscoverySettings &settings);

    // Discover + parse all plugins from the game's merged Data view.
    //   game_dir   - game install root (Data/ holds vanilla + game-native plugins)
    //   mods_dir   - instance mods dir (per-mod priority lives in each
    //                folder's own meta.ini, MO2-compatible)
    //   disable_mechanism - sentinel filename marking a mod disabled (may be empty)
    //   game_native_plugins - comma-separated vanilla plugins (resolved via
    //   engine::native_plugins_csv(): a registered "game_plugins" game feature,
    //   else the game_native_plugins knowledge hook)
    //   force_core_files - Settings > Workarounds > "Force-enable game core
    //   files". True (the default, and what the app has always done) locks the
    //   base game's own plugins and Creation Club content: they cannot be
    //   disabled or moved, always load, and stay pinned above the user band.
    //   False releases that lock so a total conversion can manage them like
    //   any other plugin - the game then crashes if it needs one of them.
    // Returns false if a plugin directory could not be enumerated. The
    // partial view remains available for display only.
    bool refresh(const std::filesystem::path &game_dir,
                 const std::filesystem::path &mods_dir,
                 const std::string &disable_mechanism,
                 const std::string &game_native_plugins, bool force_core_files = true);

    // Read creation club file (game root, then Data/) and mark listed content as CC
    // (force-loaded, excluded from plugins.txt). Call before sort_load_order().
    // The filename comes from the "creation_club_file" knowledge key (default:
    // skyrim.ccc).
    void load_creation_club(const std::filesystem::path &game_dir,
                            const std::string &ccc_filename = "skyrim.ccc");

    // Parse TES4 headers for all discovered plugins (extension fallbacks
    // apply when a file can't be parsed). Called by refresh().
    void parse_headers();

    // Order plugins: game-native first (declared order), then CC (ccc order),
    // then mod plugins topologically sorted by masters with ties broken by
    // mod priority. Also flags plugins whose masters are absent.
    void sort_load_order();

    // Enable every non-force-loaded plugin. Default state for a first run
    // (no persisted profile yet) - matches the game's own behavior of loading
    // every plugin it finds in Data.
    void set_all_enabled();

    // MO2's plugin-list context-menu pair (pluginlistcontextmenu.cpp:37-49):
    // enable or disable every plugin the user controls at once. Core
    // (force-loaded, game-native) rows are never touched - the game loads
    // them regardless and the engine refuses to move them. Returns false when
    // nothing changed, which is what the caller reports as "already in that
    // state".
    bool set_all_user_enabled(bool enabled);

    // Recompute missing_master flags for the current list.
    void set_missing_masters();

    // Attach per-plugin LOOT reports after a sort (mirrors
    // LootDialog::showReport -> addLootReport, lootdialog.cpp:287-295).
    // Unknown names are ignored. Reports live in a side map keyed by plugin
    // name (MO2 m_AdditionalInfo parity: refresh() rebuilds the plugin rows
    // but never touches the LOOT data), so they survive refresh() and are
    // only replaced by the next set_loot_reports() or dropped by
    // clear_loot_reports().
    void set_loot_reports(const std::map<std::string, LootReport> &reports);
    void clear_loot_reports();

    // Assign formID prefixes (Mod Index column) after the load order is set.
    void generate_mod_indexes();

    // Toggle a plugin. Force-loaded plugins (game-native, CC) reject disable.
    // Enabling a plugin transitively enables its masters; disabling a plugin
    // that enabled plugins depend on is blocked with a message.
    // Returns false with *error set on failure.
    bool set_enabled(const std::string &name, bool enabled,
                     std::string *error = nullptr);

    // Move a plugin within the user band (below the fixed game-native + CC
    // rows). Fixed rows are rejected; out-of-range drops are clamped. Priority
    // is recomputed as the row index and mod indexes regenerated afterwards.
    // Locked plugins are rejected both as the source (they never move) and as
    // the destination (a drop there would displace them).
    // Returns false with *error set on failure.
    bool move_plugin(int from_row, int to_row, std::string *error = nullptr);

    // Shift a set of plugin rows by `offset` places (MO2
    // PluginList::shiftPluginsPriority, pluginlist.cpp:604-621, driven by the
    // plugin list's Ctrl+Up / Ctrl+Down keyboard move). Every row moves one
    // slot further than the row above it, so a multi-row selection swaps as a
    // block instead of collapsing onto itself; `offset` < 0 walks toward row
    // 0, `offset` > 0 toward the last row.
    //
    // A row that would leave the list is dropped, which is what MO2 does by
    // testing `newPriority` against rowCount(). Locked and force-loaded rows
    // are skipped rather than failing the whole shift: they are pinned, so
    // moving them is impossible, but the rest of the selection is still
    // movable and a keyboard nudge must not become a no-op because one row in
    // it is locked.
    //
    // Returns the rows that actually moved.
    std::vector<int> shift_priorities(const std::vector<int> &rows, int offset);

    // Pin/unpin a plugin at its current position (MO2 lock load order). A
    // locked plugin can never move again: move_plugin rejects it and any
    // auto-sort (sort_load_order, LOOT) re-places it at its locked priority.
    // Force-loaded rows (game-native, CC) cannot be locked.
    // Returns false with *error set on failure.
    bool set_locked(const std::string &name, bool lock, std::string *error = nullptr);
    [[nodiscard]] bool is_locked(const std::string &name) const;

    // Reorder the user plugin band to the given load order (e.g. LOOT's sorted
    // output). Game-native and Creation Club rows keep their fixed band; locked
    // plugins are re-inserted at their pinned priorities; mod indexes are
    // regenerated. Every name in `order` must resolve to a known plugin
    // (case-insensitively) or the call fails with *error set and nothing changed.
    bool apply_load_order(const std::vector<std::string> &order,
                          std::string *error = nullptr);

    // Load profile state (plugins.txt/loadorder.txt/lockedorder.txt) from
    // <profiles_dir>/<profile_name>/. Returns true when state was applied.
    // *repaired (optional) is set when the loaded order violated the native/CC
    // band invariant (a core plugin below user plugins) and was healed.
    // With read_error, stop on a failed stream and report its path so a
    // launch cannot mistake an unreadable profile for first run.
    bool load_profile(const std::filesystem::path &profiles_dir,
                      const std::string &profile_name, bool *repaired = nullptr,
                      std::filesystem::path *read_error = nullptr);

    // Check all files before mutating live state. Missing is valid on first run.
    enum class ProfileLoad { Missing, Loaded, Error };
    [[nodiscard]] ProfileLoad load_profile_checked(const std::filesystem::path &profiles_dir,
                                                   const std::string &profile_name,
                                                   bool *repaired = nullptr);

    // Persist the current state in MO2-compatible files.
    bool save_profile(const std::filesystem::path &profiles_dir,
                      const std::string &profile_name) const;

    // Write the game's plugins.txt (enabled = '*', game-native + CC excluded).
    bool write_game_plugins_txt(const std::filesystem::path &path) const;

    // Write MO2-style loadorder.txt (all plugins, first line = first-loaded).
    bool write_load_order_txt(const std::filesystem::path &path) const;

    [[nodiscard]] const std::vector<GamePlugin> &plugins() const { return plugins_; }
    [[nodiscard]] const GamePlugin *find(const std::string &name) const;

    // Mutable access for engine-side consumers that attach per-plugin data
    // (e.g. DiagnosticsRegistry populating GamePlugin::messages after refresh).
    std::vector<GamePlugin> &plugins_mutable() { return plugins_; }

    // --- Launch-time helpers ---------------------------------------------

    // Canonical resolve of the game's plugins.txt target: an explicit
    // override wins; else platform-resolved
    // %LOCALAPPDATA%/<localappdata_folder>/Plugins.txt. Returns empty when the game has
    // no plugin support (no localappdata_folder hook) or the target can't be resolved.
    static std::filesystem::path
    resolve_plugins_txt_target(const GameKnowledge &knowledge,
                               const std::string &game_id, uint32_t steam_appid,
                               const Platform *platform,
                               const std::filesystem::path &override_path = {});

    // Build the plugin list from on-disk state and write plugins.txt to the
    // game's target (an instance.toml plugins_txt_path entry, or the
    // platform-resolved default). Honors a persisted profile's enable state;
    // without one, enables everything so installed mods actually load.
    // False with an empty error means unsupported (skip). A nonempty
    // error means synchronization failed and launch must stop.
    static bool write_plugins_txt_for_launch(const std::filesystem::path &game_dir,
                                             const std::filesystem::path &instance_root,
                                             const std::string &game_id,
                                             uint32_t steam_appid,
                                             const GameKnowledge &knowledge,
                                             const Platform *platform,
                                             const std::string &profile_name,
                                             std::string *error = nullptr);

    // Discover plugins on a worker. Invoke the returned writer only after the
    // GUI has checked that the instance and profile are still current.
    // An empty writer means unsupported. Discovery errors return a writer
    // that fails so launch cannot silently skip synchronization.
    static std::function<bool()> prepare_plugin_writer(
        const std::filesystem::path &game_dir, const std::filesystem::path &instance_root,
        const std::string &game_id, uint32_t steam_appid, const GameKnowledge &knowledge,
        const Platform *platform, const std::string &profile_name);

    // Default profile name (matches MO2's "Default" profile).
    static constexpr const char *kDefaultProfile = "Default";

  private:
    void rebuild_index();
    bool write_plugin_list(const std::filesystem::path &path, bool profile_copy) const;

    // Reassert the fixed band invariant: game-native plugins first (declared
    // order, then any remaining), then Creation Club (ccc order, then any
    // remaining), then everything else in its current (user/LOOT) relative
    // order. Returns true when the order was actually changed. Called after
    // profile order restore and defensively after every move, so a stale or
    // hand-edited loadorder.txt can never park a core plugin below user ones.
    bool reassert_band();

    // Re-insert every locked plugin at its locked priority (ascending order),
    // so auto-sorts can never move a pinned plugin. Non-locked plugins are
    // pushed down to fill the gaps. Mirrors MO2's PluginList::refreshLoadOrder.
    void apply_locked_order();

    // Copy the side-map LOOT reports onto the current plugin rows
    // (case-insensitive, MO2 FileNameComparator parity). Called by
    // set_loot_reports() and at the end of refresh() so a disk rescan never
    // wipes the findings of the last LOOT run.
    void apply_loot_reports();

    // Plugin indices by name for lookup + ordering.
    std::map<std::string, size_t> by_name_;
    // Lowercased-key index for master lookups. Master names come from TES4
    // header MAST records, which are byte-exact; plugin names come from
    // on-disk filenames. Games run on a case-insensitive filesystem
    // (Windows), so matching must ignore case or a "skyrim.esm" header
    // reference fails against an on-disk "Skyrim.esm".
    std::map<std::string, size_t> by_name_ci_;
    std::vector<GamePlugin> plugins_;

    // Locked plugin name -> priority (MO2 lockedorder.txt state). Names of
    // plugins not currently present are kept so the pin survives uninstall.
    std::map<std::string, int> locked_order_;

    // Per-plugin LOOT findings from the last sort, keyed by lowercased plugin
    // name (MO2 PluginList::m_AdditionalInfo parity). Lives outside the
    // rebuilt plugin rows so refresh() cannot wipe it; only the next
    // set_loot_reports()/clear_loot_reports() replaces or drops it.
    std::map<std::string, LootReport> loot_reports_;

    // Game-native plugins in the order declared by the game module.
    std::vector<std::string> native_order_;
    // CC plugins in the order listed by the creation club file.
    std::vector<std::string> ccc_order_;
    // Settings > Workarounds > "Force-enable game core files", carried from
    // refresh() into load_creation_club() (which runs after it). True locks
    // native + CC plugins; false leaves them ordinary draggable plugins.
    bool force_core_files_ = true;
  };

  // Prepared off-thread. Only commit after checking the active instance/profile.
  struct LaunchOrder {
    Database db;
    std::filesystem::path target, profiles_dir;
    // When non-empty, commit() writes the game's Plugins.txt here instead of
    // `target`; the launch bind-mounts this file over `target` so the game's
    // real AppData is never modified (what MO2's VFS does).
    std::filesystem::path bind_source;
    std::string profile, game_id;
    bool first_run = false;

    bool prepare(const Instance &inst, const std::filesystem::path &game_dir,
                 const DiscoverySettings &settings, std::string &error);
    bool commit(std::string &error) const;
  };

}  // namespace PluginDb

// Backward-compat alias so existing consumers compile without changes.
using PluginDatabase = PluginDb::Database;

}  // namespace engine
