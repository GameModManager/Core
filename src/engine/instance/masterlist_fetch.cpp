#include "engine/instance/masterlist_fetch.h"
#include "engine/source/download/curl_download.h"

#include <yaml-cpp/yaml.h>

#include <cstdint>
#include <fstream>
#include <string_view>

namespace fs = std::filesystem;

namespace engine {

fs::path masterlist_cache_dir() {
  return download::game_cache_root() / "masterlists";
}

fs::path cached_masterlist_path(const std::string &game_id) {
  if (!download::valid_game_component(game_id))
    return {};
  const auto path = masterlist_cache_dir() / game_id / kMasterlistFilename;
  return download::safe_cache_path(path) ? path : fs::path{};
}

std::string masterlist_url_for(const GameKnowledge &knowledge,
                               const std::string &game_id) {
  return knowledge.get(game_id, kMasterlistUrlKey, "");
}

static std::string read_masterlist(const fs::path &path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec))
    return {};
  std::ifstream input(path, std::ios::binary);
  std::string content;
  char buffer[8192];
  while (input) {
    input.read(buffer, sizeof(buffer));
    content.append(buffer, static_cast<size_t>(input.gcount()));
  }
  if (input.bad() || !input.eof())
    return {};

  try {
    const auto docs = YAML::LoadAll(content);
    if (docs.size() != 1 || !docs.front().IsMap())
      return {};
    const auto &root = docs.front();
    bool recognized = false;
    for (const auto *key : {"groups", "mods", "plugins"}) {
      const auto entries = root[key];
      if (!entries)
        continue;
      if (!entries.IsSequence())
        return {};
      for (const auto &entry : entries) {
        if (!entry.IsMap())
          return {};
        const auto has_text = [&](const char *field) {
          const auto value = entry[field];
          return value && value.IsScalar() && !value.Scalar().empty();
        };
        if (!has_text("name") &&
            (std::string_view(key) != "mods" ||
             (!has_text("id") && !has_text("pattern") && !has_text("tag"))))
          return {};
        if (std::string_view(key) == "groups" && entry["priority"])
          (void)entry["priority"].as<int>();
        if (std::string_view(key) == "mods" && entry["id"])
          (void)entry["id"].as<int64_t>();
      }
      recognized = true;
    }
    if (recognized)
      return content;
  } catch (const YAML::Exception &) {
    return {};
  }
  return {};
}

bool ensure_masterlist_cached(const std::string &game_id, const std::string &url,
                              std::string &error) {
  // Called once at startup. Refresh even a valid hit so upstream revisions land.
  return download::refresh_game_asset(url, cached_masterlist_path(game_id),
                                      [](const fs::path &path) {
                                        return !read_masterlist(path).empty();
                                      }, error);
}

std::string read_cached_masterlist(const std::string &game_id) {
  return read_masterlist(cached_masterlist_path(game_id));
}

}  // namespace engine
