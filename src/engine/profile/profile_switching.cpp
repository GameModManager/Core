#include "engine/profile/profile_switching.h"

#include "engine/events/event_bus.h"
#include "engine/log/logger.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/profile/profile_creation.h"
#include "engine/profile/safe_write_file.h"

#include <system_error>

namespace engine::profile {

bool write_tweaked_ini(const std::filesystem::path &profile_dir,
                       const std::string &content, std::string *error) {
  if (!safe_write_file(profile_dir / "initweaks.ini", content)) {
    const std::string message =
        "failed to write initweaks.ini in " + profile_dir.string();
    if (error) {
      *error = message;
    }
    Logger::instance().error(message);
    return false;
  }
  return true;
}

bool save_current_profile(ProfileManager &profile, const ProfileSaveState &state,
                          engine::PluginDb::Database *plugin_db, std::string *error) {
  if (!profile_state_readable(profile.directory(), error))
    return false;

  // 1. Flush modlist.txt immediately. The in-memory mod list is the source
  //    of truth (the UI converges it with the mods dir via
  //    refresh_mod_status at scan time); the delayed writer must never hold
  //    a profile switch hostage (MO2's writeModlistNow(true) in
  //    refreshDirectoryStructure).
  //
  //    Defensive guard: never flush an empty in-memory list over a populated
  //    modlist.txt. The ProfileManager constructor only loads settings.ini - a
  //    caller that forgot to refresh_mod_status() would otherwise wipe the
  //    profile's per-mod enabled/disabled state on every switch. When mods_
  //    is empty but the file has content, load the file first so the flush
  //    preserves the on-disk state.
  if (profile.mods().empty() && std::filesystem::exists(profile.modlist_path())) {
    profile.refresh_mod_status(state.known_mods, state.foreign_mods);
  }
  if (!ProfileManager::flush_for_copy(profile.directory())) {
    if (error)
      *error = "failed to flush modlist.txt in " + profile.directory().string();
    return false;
  }

  // 2. Plugin state (plugins.txt / loadorder.txt / lockedorder.txt) from
  //    the live plugin database - the in-memory plugin list is the source
  //    of truth, not per-toggle disk reads.
  if (plugin_db != nullptr) {
    const auto profiles_dir = profile.directory().parent_path();
    if (!plugin_db->save_profile(profiles_dir, profile.name())) {
      const std::string message = "failed to save plugin profile state in " +
                                  (profiles_dir / profile.name()).string();
      if (error)
        *error = message;
      Logger::instance().error(message);
      return false;
    }
  }

  // 3. archives.txt (always written; an empty list is a valid state).
  //
  //    Same defensive guard as modlist.txt above, and for the same reason. The
  //    Archives tab holds no state yet, so archives.txt on disk is the only
  //    truth there is; a caller that never fills state.archives would
  //    otherwise truncate a populated file to nothing on every switch and
  //    destroy the enabled-archive set for good. state is const, so fold the
  //    file in locally rather than through the caller's copy.
  std::vector<std::string> archives = state.archives;
  if (archives.empty() && std::filesystem::exists(profile.archives_path())) {
    archives = profile.read_archives();
  }
  if (!profile.write_archives(archives)) {
    const std::string message =
        "failed to write archives.txt in " + profile.directory().string();
    if (error) {
      *error = message;
    }
    Logger::instance().error(message);
    return false;
  }

  // 4. Tweaked INI file (initweaks.ini) - only when the caller gathered
  //    tweaks (MO2's createTweakedIniFile "if needed").
  if (!state.tweaked_ini.empty() &&
      !write_tweaked_ini(profile.directory(), state.tweaked_ini, error)) {
    return false;
  }

  // 5. settings.ini (LocalSaves / LocalSettings /
  //    AutomaticArchiveInvalidation and any unknown preserved keys).
  if (!profile.save_settings()) {
    const std::string message =
        "failed to write settings.ini in " + profile.directory().string();
    if (error) {
      *error = message;
    }
    Logger::instance().error(message);
    return false;
  }

  return true;
}

ProfileSwitchResult switch_profile(const std::filesystem::path &profiles_dir,
                                   const std::string &name, ProfileManager *current,
                                   const ProfileSaveState &current_state,
                                   engine::PluginDb::Database *plugin_db,
                                   const ProfileSwitchCallbacks &callbacks) {
  ProfileSwitchResult result;

  const auto profile_dir = resolve_profile_directory(profiles_dir, name, &result.error);
  if (profile_dir.empty()) {
    Logger::instance().error("profile switch: " + result.error);
    return result;
  }
  std::error_code ec;
  if (current && std::filesystem::equivalent(current->directory(), profile_dir, ec)) {
    result.success = true;
    result.changed = false;
    return result;
  }
  if (!profile_state_readable(profile_dir, &result.error))
    return result;

  // Save the current profile's state before switching away. On failure the
  // current profile is left untouched - the new ProfileManager is only constructed
  // after the save succeeded.
  if (current != nullptr) {
    std::string save_error;
    if (!save_current_profile(*current, current_state, plugin_db, &save_error)) {
      result.error = "failed to save current profile: " + save_error;
      Logger::instance().error("profile switch: " + result.error);
      return result;
    }
  }

  // Construct the new ProfileManager from its directory (MO2's
  // make_unique<ProfileManager>(profileDir, ...)).
  auto new_profile = std::make_unique<ProfileManager>(profile_dir);

  // Restore mod enable/disable + priorities from the new profile's
  // modlist.txt (MO2's refreshModStatus on profile load). This is the
  // "set profile on ModList" step: the ProfileManager's in-memory mod list now
  // mirrors the new profile, and the UI rebuilds its ModList in the
  // refresh_directory_structure callback.
  new_profile->refresh_mod_status(current_state.known_mods, current_state.foreign_mods);

  // Restore plugin state (plugins.txt / loadorder.txt / lockedorder.txt)
  // into the live plugin database.
  if (plugin_db != nullptr) {
    bool repaired = false;
    if (plugin_db->load_profile_checked(profiles_dir, new_profile->name(), &repaired) ==
        engine::PluginDb::Database::ProfileLoad::Error) {
      result.error = "failed to load plugin state in " + profile_dir.string();
      return result;
    }
    if (repaired) {
      Logger::instance().debug("profile switch: load order repaired for profile '" +
                               new_profile->name() + "'");
    }
  }

  // Activate/deactivate archive invalidation per the new profile's
  // AutomaticArchiveInvalidation setting (MO2's activateInvalidation /
  // deactivateInvalidation).
  if (callbacks.set_archive_invalidation) {
    callbacks.set_archive_invalidation(new_profile->automatic_archive_invalidation());
  }

  // Refresh the UI-owned views (MO2's refreshDirectoryStructure +
  // refreshLists).
  if (callbacks.refresh_directory_structure) {
    callbacks.refresh_directory_structure();
  }
  if (callbacks.refresh_plugin_list) {
    callbacks.refresh_plugin_list();
  }
  if (callbacks.refresh_bsa_list) {
    callbacks.refresh_bsa_list();
  }

  // P1.3 event bus: mirror MO2's onProfileChanged.
  EventBus::instance().dispatch(
      events::kProfileChanged,
      json_obj({{"profile", new_profile->name()},
                {"old_profile", current != nullptr ? current->name() : ""}}));

  result.success = true;
  result.changed = true;
  result.profile = std::move(new_profile);
  return result;
}

}  // namespace engine::profile