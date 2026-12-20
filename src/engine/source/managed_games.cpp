#include "engine/source/managed_games.h"

#include "engine/profile/safe_write_file.h"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <utility>

namespace engine {
namespace {

  // Separate ManagedGames instances can point to the same settings file.
  std::mutex games_mutex;

  bool read_snapshot(const std::filesystem::path &path, std::string &content) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found)
      return !ec || ec == std::errc::no_such_file_or_directory;
    if (ec || !std::filesystem::is_regular_file(status))
      return false;

    std::ifstream in(path, std::ios::binary);
    char buffer[4096];
    while (in.read(buffer, sizeof(buffer)) || in.gcount())
      content.append(buffer, in.gcount());
    return in.eof() && !in.bad() && !content.empty() &&
           content.find('\0') == std::string::npos;
  }

  nlohmann::json document(const std::string &snapshot) {
    if (snapshot.empty())
      return nlohmann::json::object();

    // The default parser silently replaces duplicate object keys.
    using Event = nlohmann::json::parse_event_t;
    std::vector<std::set<std::string>> keys;
    bool duplicate = false;
    auto check_keys = [&](int, Event event, nlohmann::json &value) {
      if (event == Event::object_start)
        keys.emplace_back();
      else if (event == Event::object_end)
        keys.pop_back();
      else if (event == Event::key &&
               !keys.back().insert(value.get<std::string>()).second)
        duplicate = true;
      return true;
    };
    auto parsed = nlohmann::json::parse(snapshot, check_keys);
    if (duplicate)
      return nullptr;
    return parsed;
  }

}  // namespace

ManagedGames::ManagedGames(const std::filesystem::path &json_path)
    : json_path_(json_path) {}

void ManagedGames::load() {
  std::lock_guard lock(games_mutex);
  load_locked();
}

bool ManagedGames::load_locked() {
  load_attempted_ = true;
  writable_ = false;
  std::string snapshot;
  if (!read_snapshot(json_path_, snapshot))
    return false;

  std::vector<ManagedGameEntry> entries;
  try {
    const auto root = document(snapshot);
    if (!root.is_object())
      return false;
    for (const auto &[game_id, game] : root.items()) {
      if (game_id.empty() || !game.is_object() || !game.at("sources").is_array())
        return false;

      ManagedGameEntry entry{game_id, {}};
      for (const auto &src : game.at("sources")) {
        GameSource source{src.at("source_id").get<std::string>(),
                          src.value("website_url", ""), src.value("nexus_domain", "")};
        if (source.source_id.empty())
          return false;
        entry.sources.push_back(std::move(source));
      }
      if (!entry.sources.empty())
        entries.push_back(std::move(entry));
    }
  } catch (const nlohmann::json::exception &) {
    return false;
  }

  entries_.swap(entries);
  snapshot_.swap(snapshot);
  writable_ = true;
  return true;
}

bool ManagedGames::write_locked(std::string content) const {
  std::string current;
  if (!writable_ || !read_snapshot(json_path_, current) || current != snapshot_)
    return false;
  if (!profile::safe_write_file(json_path_, content)) {
    if (content == current)
      return false;
    // A directory sync can fail after the replacement has already committed.
    std::string installed;
    if (!read_snapshot(json_path_, installed) || installed != content)
      return false;
  }
  snapshot_.swap(content);
  return true;
}

bool ManagedGames::save() const {
  std::lock_guard lock(games_mutex);
  return write_locked(snapshot_.empty() ? "{}\n" : snapshot_);
}

std::vector<ManagedGameEntry> ManagedGames::entries() const {
  std::lock_guard lock(games_mutex);
  return entries_;
}

bool ManagedGames::is_managed(const std::string &game_id) const {
  std::lock_guard lock(games_mutex);
  for (const auto &e : entries_) {
    if (e.game_id == game_id)
      return true;
  }
  return false;
}

bool ManagedGames::has_source(const std::string &game_id,
                              const std::string &source_id) const {
  std::lock_guard lock(games_mutex);
  for (const auto &e : entries_) {
    if (e.game_id == game_id) {
      for (const auto &s : e.sources) {
        if (s.source_id == source_id)
          return true;
      }
    }
  }
  return false;
}

bool ManagedGames::add_source(const std::string &game_id, const GameSource &source) {
  std::lock_guard lock(games_mutex);
  if (!load_attempted_)
    load_locked();
  if (!writable_ || game_id.empty() || source.source_id.empty())
    return false;

  auto next = entries_;
  auto game = std::find_if(next.begin(), next.end(),
                           [&](const auto &e) { return e.game_id == game_id; });
  if (game == next.end()) {
    next.push_back({game_id, {source}});
  } else {
    for (const auto &s : game->sources) {
      if (s.source_id == source.source_id)
        return true;
    }
    game->sources.push_back(source);
  }

  try {
    auto root = document(snapshot_);
    root[game_id]["sources"].push_back({{"source_id", source.source_id},
                                       {"website_url", source.website_url},
                                       {"nexus_domain", source.nexus_domain}});
    if (!write_locked(root.dump(2) + "\n"))
      return false;
  } catch (const nlohmann::json::exception &) {
    return false;
  }
  entries_.swap(next);
  return true;
}

bool ManagedGames::remove_source(const std::string &game_id,
                                 const std::string &source_id) {
  std::lock_guard lock(games_mutex);
  if (!load_attempted_)
    load_locked();
  if (!writable_ || game_id.empty() || source_id.empty())
    return false;

  auto next = entries_;
  auto game = std::find_if(next.begin(), next.end(),
                           [&](const auto &e) { return e.game_id == game_id; });
  if (game == next.end())
    return true;
  const auto matches = [&](const GameSource &s) { return s.source_id == source_id; };
  if (!std::erase_if(game->sources, matches))
    return true;
  if (game->sources.empty())
    next.erase(game);

  auto root = document(snapshot_);
  auto &sources = root[game_id]["sources"];
  const auto removed = std::remove_if(sources.begin(), sources.end(), [&](const auto &s) {
    return s.at("source_id") == source_id;
  });
  sources.erase(removed, sources.end());
  if (sources.empty() && root[game_id].size() == 1)
    root.erase(game_id);
  if (!write_locked(root.dump(2) + "\n"))
    return false;
  entries_.swap(next);
  return true;
}

std::string ManagedGames::game_id_for_domain(const std::string &nexus_domain) const {
  if (nexus_domain.empty())
    return {};
  std::lock_guard lock(games_mutex);
  for (const auto &e : entries_) {
    for (const auto &s : e.sources) {
      if (s.nexus_domain == nexus_domain)
        return e.game_id;
    }
  }
  return {};
}

}  // namespace engine
