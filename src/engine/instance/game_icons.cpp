#include "engine/instance/game_icons.h"
#include "engine/network/network_manager.h"
#include "engine/source/download/curl_download.h"

#include <QImage>
#include <QImageReader>

#include <chrono>

namespace fs = std::filesystem;

namespace engine {

fs::path icon_cache_dir() {
  return download::game_cache_root() / "icons";
}

fs::path cached_icon_path(const std::string &game_id) {
  if (!download::valid_game_component(game_id))
    return {};
  const auto path = icon_cache_dir() / (game_id + ".png");
  return download::safe_cache_path(path) ? path : fs::path{};
}

std::string icon_url_for(const GameKnowledge &knowledge, const std::string &game_id) {
  const auto url = knowledge.get(game_id, kIconUrlKey, "");
  return network::valid_download_url(url) ? url : std::string{};
}

static bool valid_icon(const fs::path &path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec))
    return false;
  QImageReader reader(QString::fromStdString(path.string()));
  reader.setDecideFormatFromContent(true);  // Fallout 4 supplies ICO, others PNG.
  return !reader.read().isNull();
}

bool icon_needs_refresh(const fs::path &path) {
  std::error_code ec;
  const auto modified = fs::last_write_time(path, ec);
  const auto now = fs::file_time_type::clock::now();
  return ec || modified > now || now - modified >= std::chrono::hours(24);
}

bool ensure_icon_cached(const std::string &game_id, const std::string &url,
                        std::string &error) {
  const auto path = cached_icon_path(game_id);
  if (!path.empty() && network::valid_download_url(url) &&
      !icon_needs_refresh(path) && valid_icon(path)) {
    error.clear();
    return true;
  }
  return download::refresh_game_asset(url, path, valid_icon, error);
}

}  // namespace engine
