#pragma once

// Canonical download API - use engine::download::*
#include "engine/source/download/manager.h"

namespace engine::download {

// Game knowledge assets share a per-user cache independent of instance paths.
std::filesystem::path game_cache_root();
bool valid_game_component(const std::string &id);
bool safe_cache_path(const std::filesystem::path &path);
bool refresh_game_asset(const std::string &url, const std::filesystem::path &path,
                        bool (*validate)(const std::filesystem::path &),
                        std::string &error);

}  // namespace engine::download
