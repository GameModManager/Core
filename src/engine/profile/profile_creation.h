#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace engine::profile {

// Result of a profile creation attempt. `success` is false and `error` holds
// a human-readable reason when the profile could not be created; on success
// `directory` is the created profile directory.
struct ProfileCreationResult {
  bool success = false;
  std::string error;
  std::filesystem::path directory;
};

// Game-specific initialization callback (MO2's IPluginGame::initializeProfile
// parity). Called with the created profile directory after the base files
// (settings.ini, modlist.txt, archives.txt) exist, so the callback can create
// game-specific files (game INIs, load order, saves). May be empty when no
// game plugin is available.
using ProfileGameInitFn = std::function<void(const std::filesystem::path &)>;

// Seed values for a freshly created profile (MO2's profile settings). When
// provided to create_fresh_profile, these override the auto-detected defaults
// for the three profile flags. Empty/absent seed keeps the current
// false/false/false default behavior.
struct ProfileSeed {
  bool local_settings       = false;
  bool local_saves          = false;
  bool archive_invalidation = false;
};

// Create a fresh profile directory under profiles_dir (MO2's
// Profile::Profile(name, gamePlugin, features, useDefaultSettings)).
//
// Steps:
//   1. Validate the name (see is_valid_profile_name) and fail when the
//      profile already exists.
//   2. Create the profile directory (and profiles_dir when missing).
//   3. Create empty modlist.txt and archives.txt.
//   4. Call game_init (when set) so the game plugin can create game-specific
//      files.
//   5. Auto-detect LocalSaves/LocalSettings from the resulting directory
//      state (MO2's findProfileSettings): a saves/ subdir implies
//      LocalSaves=true, a _saves subdir implies false; any game INI file
//      (a *.ini other than settings.ini) in the profile implies
//      LocalSettings=true.
//   6. Write settings.ini with the detected values (defaults when nothing
//      was detected: LocalSaves=false, LocalSettings=false,
//      AutomaticArchiveInvalidation=false).
//
// On failure the partially-created directory is removed and the error is
// returned. The created profile is NOT loaded into a Profile object - callers
// construct one from `directory` when they need to mutate it.
ProfileCreationResult create_fresh_profile(const std::filesystem::path &profiles_dir,
                                           const std::string &name,
                                           ProfileGameInitFn game_init = {},
                                           const ProfileSeed *seed     = nullptr);

// Copy an existing profile directory to a new name under profiles_dir (MO2's
// Profile::createPtrFrom(name, reference, gamePlugin)).
//
// - Validates the new name and fails when the target already exists.
// - Flushes live modlist writers. Only direct, profile-internal relative links
//   are supported. settings.ini must not be a link.
// - Recursively copies the source profile directory (modlist.txt,
//   plugins.txt, loadorder.txt, lockedorder.txt, archives.txt, saves/, game
//   INIs - all mod/plugin state is preserved verbatim).
// - Updates settings.ini with the new profile name (root key "ProfileName").
//
// On failure the partially-copied directory is removed and the error is
// returned.
ProfileCreationResult copy_profile(const std::filesystem::path &profiles_dir,
                                   const std::string &new_name,
                                   const std::filesystem::path &source_dir);

// Rename an inactive profile and update ProfileName in settings.ini. The
// caller owns the active-profile check. Validate both names and reject occupied
// destinations except for a spelling change of the same directory. Restore the
// original directory on pre-publication failure. If restoration is blocked or
// publication may have succeeded, return false with recovery details in *error.
[[nodiscard]] bool rename_profile(const std::filesystem::path &profiles_dir,
                                  const std::string &old_name,
                                  const std::string &new_name,
                                  std::string *error = nullptr);

// List existing profile names (directories) under profiles_dir, sorted
// lexicographically. A missing profiles_dir yields an empty list.
[[nodiscard]] std::vector<std::string>
list_profiles(const std::filesystem::path &profiles_dir);

// Missing optional state is valid. Existing files must be fully readable.
[[nodiscard]] bool profile_settings_readable(const std::filesystem::path &dir,
                                             std::string *error = nullptr);
[[nodiscard]] bool profile_state_readable(const std::filesystem::path &dir,
                                          std::string *error = nullptr);

// Exact directory spelling wins. Otherwise only a unique NFC case-folded
// match is usable. An empty path signals a lookup failure. First-run callers
// may request the prospective path when no match exists with allow_missing.
[[nodiscard]] std::filesystem::path
resolve_profile_directory(const std::filesystem::path &root, const std::string &name,
                          std::string *error = nullptr, bool allow_missing = false);

// One valid UTF-8 component of 1–255 bytes. Reject leading dots, trailing
// dots/spaces, controls, reserved filename characters and Windows devices.
// New destinations must also be unique under NFC Unicode case folding.
[[nodiscard]] bool is_valid_profile_name(const std::string &name,
                                         std::string *error = nullptr);

struct ModRename;
struct ProfileModRenameResult {
  std::size_t rewritten = 0;
  std::vector<std::string> failed;
  std::vector<std::string> rollback_failed;
};

// Prepare all replacements before moving the folder. Keep original bytes for
// rollback, including mixed line endings and any missing final newline.
struct ModRenameEdit {
  std::filesystem::path path;
  std::string before, after;
};
struct ModRenamePlan {
  std::vector<ModRenameEdit> edits;
  std::vector<std::string> failed;
  // Profile-scoped journals can outlive a missing or empty modlist.
  std::vector<std::filesystem::path> profile_dirs;
  [[nodiscard]] ProfileModRenameResult apply() const;
};

[[nodiscard]] ModRenamePlan prepare_mod_rename(const std::filesystem::path &profiles_dir,
                                                const ModRename &rename);

ProfileModRenameResult
rename_mod_in_all_profiles(const std::filesystem::path &profiles_dir,
                           const std::string &old_name, const std::string &new_name);

}  // namespace engine::profile