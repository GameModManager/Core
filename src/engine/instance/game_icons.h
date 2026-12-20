#pragma once

#include "engine/game/registry/game_knowledge.h"

#include <filesystem>
#include <string>

namespace engine {

// Knowledge key game plugins use to declare their icon URL (register_hook).
// The engine downloads the URL into its global icon cache on first use and
// the UI enforces the target size when rendering.
inline constexpr const char *kIconUrlKey = "game_icon_url";

// Per-user game-icon cache directory.
[[nodiscard]] std::filesystem::path icon_cache_dir();

// Full path of a game's cached icon (keyed by game_id, .png).
[[nodiscard]] std::filesystem::path cached_icon_path(const std::string &game_id);

// Declared icon URL for a game; empty when the plugin declares none.
[[nodiscard]] std::string icon_url_for(const GameKnowledge &knowledge,
                                       const std::string &game_id);

[[nodiscard]] bool icon_needs_refresh(const std::filesystem::path &path);

// Refresh stale or unreadable icons without replacing a good file on failure.
[[nodiscard]] bool ensure_icon_cached(const std::string &game_id,
                                      const std::string &url, std::string &error);

}  // namespace engine
