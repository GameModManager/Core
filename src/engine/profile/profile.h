#pragma once

#include "engine/profile/delayed_file_writer.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace engine::profile {

// One entry of the profile's mod list (modlist.txt).
//
// mod_id is the mod's on-disk folder name (mod identity - never the display
// name). priority is 0-based; higher priority wins conflicts and is written
// FIRST in modlist.txt (MO2 convention: the file's first line is the highest
// priority mod).
struct ModListEntry {
  std::string mod_id;
  bool enabled = true;   // '+' enabled / '-' disabled
  bool foreign = false;  // '*' unmanaged (DLC etc.), never written as +/- toggle
  int priority = 0;
};

// Only exact peer names are safe when multiple folders fold to the same id.
std::string folded_mod_id(const std::string &id);
struct ModRename {
  std::string from, to;
  std::vector<std::string> peers;
  enum class Match { Other, Source, Conflict };
  [[nodiscard]] Match match(const std::string &id) const;
};

// A worker takes one immutable snapshot for its whole directory walk. The
// active manager owns the publication, so closing a profile drops the binding
// even while a worker is finishing a previous scan. Non-UI callers without
// a binding retain the legacy on-disk inputs.
struct ActiveModOrder {
  bool reversed = false;
  std::unordered_map<std::string, int> enabled;

  static std::shared_ptr<const ActiveModOrder> for_directory(
      const std::filesystem::path &dir) {
    std::lock_guard lock(mutex_);
    auto it = bindings_.find(dir.lexically_normal());
    if (it == bindings_.end())
      return {};
    auto binding = it->second.lock();
    if (!binding) {
      bindings_.erase(it);
      return {};
    }
    return *binding;
  }

private:
  friend class ProfileManager;
  using Binding = std::shared_ptr<const ActiveModOrder>;
  inline static std::mutex mutex_;
  inline static std::unordered_map<std::filesystem::path, std::weak_ptr<Binding>> bindings_;
};

// One locked plugin priority entry (lockedorder.txt, "name|priority").
struct LockedPlugin {
  std::string name;
  int priority = 0;
};

// Outcome of Profile::remove(). The engine is Qt-free and never shows
// dialogs: the caller (UI) is expected to confirm with the user BEFORE
// calling remove() and to react to the result afterwards (MO2 shows a
// QMessageBox before deleting; the result enum replaces the dialog's
// success/failure handling).
enum class ProfileRemoveResult {
  Removed,           // directory and all contents deleted
  NotFound,          // directory did not exist (nothing to delete)
  ActiveProfile,     // refused: the profile is the active one
  PermissionDenied,  // could not delete (permissions, locked files, I/O error)
  PartialFailure,    // some contents deleted, the directory still exists
};

// Ordered INI model of settings.ini (root section first, keys in file order).
// Unknown keys/sections are preserved on save (read-before-write - never
// overwrite a shared config with a partial view).
struct IniSection {
  std::string name;  // empty = root section (before any [header])
  std::vector<std::pair<std::string, std::string>> entries;
};

// Profile directory manager - the core data model of the profile system.
//
// A profile is a directory holding:
//   settings.ini    QSettings INI format (LocalSaves, LocalSettings,
//                   AutomaticArchiveInvalidation)
//   modlist.txt     "+Name" enabled / "-Name" disabled / "*Name" foreign,
//                   first line = highest priority
//   plugins.txt     plugin enable/disable (game-specific)
//   loadorder.txt   plugin load order (game-specific)
//   lockedorder.txt locked plugin priorities ("name|priority")
//   archives.txt    BSA/BA2 enable/disable (game-specific)
//
// The engine is Qt-free, so settings.ini is handled by a small INI
// reader/writer instead of QSettings, and the modlist debounce (~5s) is
// implemented by DelayedFileWriter's background thread instead of a QTimer.
// All file writes go through safe_write_file (temp file + atomic rename).
//
// The mod list is mutated from the UI thread (set_mod_enabled,
// set_mod_priority) and read by the DelayedFileWriter thread
// (do_write_modlist); mods_ is protected by mods_mutex_.
//
// NOTE: this class is distinct from engine::ProfileModel (mod/model/profile.h),
// which is the in-memory mod-list model exposed to plugins via the ABI
// bridge. This class owns the profile DIRECTORY and its files.
class ProfileManager {
public:
  // Default debounce delay for modlist.txt writes (MO2 parity).
  static constexpr std::chrono::milliseconds kModlistWriteDelay{5000};

  // Construct from an existing profile directory. The directory is NOT
  // created here (that is profile creation, a separate concern); read
  // methods return empty state and write methods create the directory on
  // demand. `modlist_delay` is the DelayedFileWriter debounce (tests pass a
  // short delay).
  explicit ProfileManager(std::filesystem::path directory,
                          std::chrono::milliseconds modlist_delay = kModlistWriteDelay);
  ~ProfileManager();

  ProfileManager(const ProfileManager &)            = delete;
  ProfileManager &operator=(const ProfileManager &) = delete;
  ProfileManager(ProfileManager &&)                 = delete;
  ProfileManager &operator=(ProfileManager &&)      = delete;

  // --- directory ---------------------------------------------------------

  [[nodiscard]] const std::filesystem::path &directory() const { return directory_; }
  [[nodiscard]] std::string name() const { return directory_.filename().string(); }
  [[nodiscard]] bool exists() const { return std::filesystem::exists(directory_); }

  // Permanently delete the profile directory and all its contents
  // (settings.ini, modlist.txt, plugins.txt, profile-specific save games,
  // ...) - MO2's "remove profile" behavior.
  //
  // is_active must be true when this profile is the currently active one:
  // deletion is then refused with ActiveProfile. The caller is expected to
  // check first (defense in depth - MO2 refuses in the dialog too).
  //
  // Any pending delayed modlist write is cancelled first so the
  // DelayedFileWriter thread never recreates files inside a directory that
  // is being deleted. After a successful removal the Profile object is a
  // shell: exists() returns false and the caller should drop it.
  //
  // The caller is responsible for removing the profile from any in-memory
  // list and cleaning up references (UI list, active-profile state).
  ProfileRemoveResult remove(bool is_active = false);

  // --- repair ------------------------------------------------------------

  // Repair a broken profile directory: create any missing required files
  // (settings.ini, modlist.txt, archives.txt) with sensible defaults -
  // settings.ini gets LocalSaves=false, LocalSettings=false,
  // AutomaticArchiveInvalidation=false; modlist.txt and archives.txt are
  // created empty. Existing files are never touched or overwritten.
  //
  // Returns the list of filenames that were generated (empty when the
  // profile was already complete). Failures are logged and omitted from
  // the result, so a caller can detect a still-broken profile by comparing
  // the result against the required set.
  [[nodiscard]] std::vector<std::string> repair();

  // --- settings.ini ------------------------------------------------------
  // Values are cached in memory (loaded at construction) and persisted by
  // save_settings(). Unknown keys/sections are preserved on write
  // (read-before-write - never overwrite a shared config with a partial
  // view).

  [[nodiscard]] bool settings_readable() const { return settings_readable_; }
  [[nodiscard]] bool local_saves() const;
  void set_local_saves(bool value);

  [[nodiscard]] bool local_settings() const;
  void set_local_settings(bool value);

  [[nodiscard]] bool automatic_archive_invalidation() const;
  // Only an explicit preference authorizes changing a shared game INI.
  [[nodiscard]] std::optional<bool> archive_invalidation_preference() const;
  void set_automatic_archive_invalidation(bool value);

  // Set an arbitrary root-section key in settings.ini (e.g. "ProfileName",
  // written by profile creation when a profile is copied). Unknown
  // keys/sections are preserved on save (read-before-write).
  void set_root_setting(const std::string &key, const std::string &value);

  // Re-read settings.ini from disk into the in-memory cache. Returns false
  // if the file exists but could not be read.
  bool reload_settings();

  // Atomically write settings.ini. Returns true on success.
  bool save_settings();

  // --- modlist.txt -------------------------------------------------------

  // Re-read modlist.txt and rebuild the mod list + priority map.
  //
  // known_mods is the full set of mod ids present in the instance's mods
  // directory; foreign_mods is the subset that is unmanaged (DLC etc.).
  // Mods in the file keep their file order (first line = highest priority).
  // Mods NOT in the file are appended: foreign mods get the lowest
  // priorities, managed (new) mods the highest, only foreign mods enabled.
  // Unavailable entries retain their priority and choices for reinstalls.
  // When new mods are added the file is rewritten (delayed, batched) so the
  // on-disk state converges - MO2's refreshModStatus behavior.
  void refresh_mod_status(const std::vector<std::string> &known_mods,
                          const std::vector<std::string> &foreign_mods = {});

  // Headless deployment needs the same import rules without scheduling
  // a rewrite of the selected profile.
  void load_for_launch(const std::vector<std::string> &known_mods);

  // False after a failed read/write or ambiguous case import. Launch must
  // not apply an uncertain profile to the installed mods.
  [[nodiscard]] bool modlist_ready() const;

  // Mods sorted by priority ascending (index 0 = lowest priority). Returns
  // a copy: the live collection is protected by mods_mutex_ and must never
  // be handed out by reference.
  [[nodiscard]] std::vector<ModListEntry> mods() const;

  // Priority of a mod, or -1 when the mod is not in the profile.
  [[nodiscard]] int priority_of(const std::string &mod_id) const;

  // Check before flushing, then update the cache after persistence succeeds.
  [[nodiscard]] bool can_rename_mod(const ModRename &rename) const;
  void rename_cached_mod(const ModRename &rename);
  void rename_cached_mod(const std::string &old_id, const std::string &new_id);

  // Enable/disable a mod. Schedules a delayed modlist.txt write.
  void set_mod_enabled(const std::string &mod_id, bool enabled);

  // Move a mod to a new priority (0 = lowest). Clamped to the valid range;
  // other mods shift to keep priorities contiguous. Schedules a delayed
  // modlist.txt write. Returns true when the priority changed.
  bool set_mod_priority(const std::string &mod_id, int new_priority);

  // Preserve missing and unmanaged entries in their original slots.
  void set_visible_order(const std::vector<std::string> &ids);
  void publish_order(const std::filesystem::path &dir, ActiveModOrder order);

  // Schedule a delayed modlist.txt write (~5s, debounced).
  void write_modlist();
  // Flush a pending modlist.txt write immediately.
  void write_modlist_now();
  // Path-based copies must drain the actual writer, including an in-flight write.
  static bool flush_for_copy(const std::filesystem::path &directory);
  // Drain pending edits and report whether the latest write succeeded.
  [[nodiscard]] bool flush_modlist_checked();
  // Discard a pending modlist.txt write.
  void cancel_modlist_write();

  // --- plugins.txt / loadorder.txt / lockedorder.txt / archives.txt ------
  // Game-specific files; the game plugin interprets them. Generic
  // line-based I/O here, atomic writes.

  [[nodiscard]] std::vector<std::string> read_plugins() const;
  bool write_plugins(const std::vector<std::string> &plugins);

  [[nodiscard]] std::vector<std::string> read_load_order() const;
  bool write_load_order(const std::vector<std::string> &order);

  [[nodiscard]] std::vector<LockedPlugin> read_locked_order() const;
  bool write_locked_order(const std::vector<LockedPlugin> &locked);

  [[nodiscard]] std::vector<std::string> read_archives() const;
  bool write_archives(const std::vector<std::string> &archives);

  // --- file paths --------------------------------------------------------

  [[nodiscard]] std::filesystem::path settings_path() const {
    return directory_ / "settings.ini";
  }
  [[nodiscard]] std::filesystem::path modlist_path() const {
    return directory_ / "modlist.txt";
  }
  [[nodiscard]] std::filesystem::path plugins_path() const {
    return directory_ / "plugins.txt";
  }
  [[nodiscard]] std::filesystem::path loadorder_path() const {
    return directory_ / "loadorder.txt";
  }
  [[nodiscard]] std::filesystem::path lockedorder_path() const {
    return directory_ / "lockedorder.txt";
  }
  [[nodiscard]] std::filesystem::path archives_path() const {
    return directory_ / "archives.txt";
  }

private:
  void import_modlist(const std::vector<std::string> &known_mods,
                      const std::vector<std::string> &foreign_mods, bool persist);

  // The writer is destroyed first so its final callback can still use all state.
  void do_write_modlist();

  // --- settings.ini helpers (INI model) ---
  [[nodiscard]] std::string get_setting(const std::string &key) const;
  void set_setting(const std::string &key, const std::string &value);
  [[nodiscard]] bool get_setting_bool(const std::string &key) const;
  void set_setting_bool(const std::string &key, bool value);

  std::filesystem::path directory_;

  // Edit only root values in place, retaining all other bytes.
  std::string ini_;
  bool settings_readable_ = true;

  // Publication lifetime is tied to this profile, independent of file writes.
  std::shared_ptr<ActiveModOrder::Binding> published_;

  // Mod list state - protected by mods_mutex_ (UI thread mutates,
  // DelayedFileWriter thread reads).
  std::mutex modlist_io_mutex_;
  mutable std::mutex mods_mutex_;
  bool modlist_loaded_ = false;
  bool write_failed_ = false;
  std::vector<ModListEntry> mods_;

  DelayedFileWriter modlist_writer_;
};

// Recreate decision for the cached active profile (Workspace-gzbs).
//
// Compares the full profile DIRECTORY, not just the name: two instances may
// each own a profile named "Default" in different directories, and a
// name-only check keeps the stale instance's ProfileManager - whose delayed
// writer then persists the new instance's mods into the wrong modlist.txt.
// Paths are compared lexically-normalized so equivalent spellings (trailing
// slash, "/./" segments) do not trigger spurious recreates.
[[nodiscard]] bool
profile_needs_recreate(const ProfileManager *active,
                       const std::filesystem::path &expected_directory);

// Backward-compat alias - remove once all call sites use ProfileManager.
using Profile = ProfileManager;

}  // namespace engine::profile
