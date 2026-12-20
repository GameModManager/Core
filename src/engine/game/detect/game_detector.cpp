#include "engine/game/detect/game_detector.h"
#include "platform/platform.h"

#include <charconv>

namespace engine {

std::optional<GameDetector::SteamPaths> GameDetector::find_steam() {
  const auto root = engine::find_steam_root();
  if (root.empty())
    return std::nullopt;

  SteamPaths paths;
  paths.steam_root = root;
  for (const auto &library : steam_metadata::libraries(root))
    paths.library_folders.push_back(library / "steamapps");
  return paths;
}

std::optional<std::filesystem::path>
GameDetector::find_app_install(const std::filesystem::path &library_folder,
                               uint32_t appid) {
  const auto acf = library_folder / ("appmanifest_" + std::to_string(appid) + ".acf");
  std::string dir, state;
  if (!steam_metadata::read_pairs(acf, [&](const auto &sections, const auto &key,
                                            const auto &value) {
        if (sections.size() != 1 || sections.front() != "AppState")
          return;
        if (key == "installdir")
          dir = value;
        else if (key == "StateFlags")
          state = value;
      }))
    return std::nullopt;

  if (dir.empty() || dir == "." || dir == ".." ||
      dir.find_first_of("/\\") != std::string::npos)
    return std::nullopt;

  // A required/in-progress update may clear FullyInstalled (e.g. 1026).
  // Missing or malformed flags leave the directory as the source of truth.
  uint32_t flags = 0;
  const auto end = state.data() + state.size();
  const auto parsed = std::from_chars(state.data(), end, flags);
  constexpr uint32_t usable = 4u | 2u | 1024u;
  if (parsed.ec == std::errc{} && parsed.ptr == end && !(flags & usable))
    return std::nullopt;

  try {
    const auto name = std::filesystem::u8path(dir);
    if (name.has_root_path())
      return std::nullopt;
    const auto install = library_folder / "common" / name;
    std::error_code ec;
    if (std::filesystem::is_directory(install, ec))
      return install;
    if (ec)
      std::clog << "Unavailable Steam installation " << steam_metadata::display_path(install)
                << ": " << ec.message() << '\n';
  } catch (const std::filesystem::filesystem_error &) {
    std::clog << "Invalid Steam installation path encoding\n";
  }
  return std::nullopt;
}

std::vector<DetectedGame>
GameDetector::detect_steam_games(uint32_t steam_appid, const std::string &game_id,
                                 const std::string &game_name) {
  return detect_steam_games_multi({{steam_appid, {game_id, game_name}}});
}

std::vector<DetectedGame> GameDetector::detect_steam_games_multi(
    const std::vector<std::pair<uint32_t, std::pair<std::string, std::string>>>
        &games) {
  std::vector<DetectedGame> results;

  auto steam = find_steam();
  if (!steam)
    return results;

  for (const auto &[appid, info] : games) {
    const auto &[game_id, game_name] = info;

    for (const auto &lib : steam->library_folders) {
      auto path = find_app_install(lib, appid);
      if (path) {
        DetectedGame detected;
        detected.game_id      = game_id;
        detected.name         = game_name;
        detected.steam_appid  = appid;
        detected.install_path = *path;
        results.push_back(std::move(detected));
        break;
      }
    }
  }

  return results;
}

}  // namespace engine
