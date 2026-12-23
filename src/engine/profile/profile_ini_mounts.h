#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "engine/deploy/launch/bind_mount.h"

namespace engine::profile {

// True for the INI files GMM itself keeps in a profile directory. Everything
// else ending in .ini there is a game INI (Skyrim.ini, SkyrimPrefs.ini, ...).
bool is_profile_game_ini(const std::filesystem::path &file);

// Profile-specific game INIs, MO2 style. For a profile with local settings:
// every game INI in `mygames_dir` that the profile lacks is copied in once
// (the profile starts from the player's current settings), then each profile
// game INI is returned as a bind of profile file over the game's file. The
// real INIs in `mygames_dir` are never modified. Returns false and sets
// `error` when a copy fails.
bool profile_ini_mounts(const std::filesystem::path &profile_dir,
                        const std::filesystem::path &mygames_dir,
                        std::vector<BindMount> &mounts, std::string &error);

}  // namespace engine::profile
