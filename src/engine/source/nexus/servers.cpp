#include "engine/source/nexus/servers.h"

#include "engine/log/logger.h"
#include "engine/profile/safe_write_file.h"
#include "engine/source/nexus/auth.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>

namespace engine::Source::Nexus {

namespace {
  constexpr int kMaxSamples = 5;

  std::filesystem::path storage_file() {
    return Auth::config_dir() / "nexus_servers.json";
  }

  int today() {
    return static_cast<int>(std::time(nullptr) / 86400);
  }

  bool contains_ci(const std::string &haystack, const std::string &needle) {
    std::string h = haystack, n = needle;
    for (auto &c : h)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto &c : n)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
  }
}  // namespace

int NexusServer::average_speed() const {
  if (speeds.empty())
    return 0;
  long long total = 0;
  for (int s : speeds)
    total += s;
  return static_cast<int>(total / static_cast<long long>(speeds.size()));
}

Servers &Servers::instance() {
  static Servers s;
  return s;
}

void Servers::load_locked() const {
  servers_.clear();
  const auto path = storage_file();
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found) {
    writable_ = true;
    return;
  }
  if (ec || !std::filesystem::is_regular_file(status))
    return;
  std::ifstream f(path);
  if (!f)
    return;
  try {
    auto j = nlohmann::json::parse(f);
    if (!j.is_array())
      return;
    for (const auto &e : j) {
      NexusServer s;
      s.name = e.value("name", "");
      if (s.name.empty())
        continue;
      s.premium   = e.value("premium", false);
      s.preferred = e.value("preferred", 0);
      s.last_seen = e.value("last_seen", 0);
      if (e.contains("speeds") && e["speeds"].is_array())
        for (const auto &v : e["speeds"])
          s.speeds.push_back(v.get<int>());
      servers_.push_back(std::move(s));
    }
    writable_ = true;
  } catch (const std::exception &) {
    servers_.clear();
    return;
  }
}

void Servers::save_and_unlock(std::unique_lock<std::mutex> &lock) {
  if (!writable_) {
    lock.unlock();
    Logger::instance().warn("[Nexus] Cannot safely replace server preferences");
    return;
  }
  const auto snapshot = servers_;
  lock.unlock();

  nlohmann::json arr = nlohmann::json::array();
  for (const auto &s : snapshot) {
    arr.push_back({{"name", s.name},
                   {"premium", s.premium},
                   {"preferred", s.preferred},
                   {"last_seen", s.last_seen},
                   {"speeds", s.speeds}});
  }
  dirty_ = !profile::safe_write_file(storage_file(), arr.dump(2) + "\n");
  if (dirty_)
    Logger::instance().warn("[Nexus] Failed to save server preferences");
}

std::vector<NexusServer> Servers::all() const {
  std::lock_guard<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  loaded_ = true;
  return servers_;
}

int Servers::preferred_rank(const std::string &name) const {
  std::lock_guard<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  loaded_ = true;
  for (const auto &s : servers_)
    if (s.name == name)
      return s.preferred;
  return 0;
}

std::vector<NexusServer> Servers::known() const {
  std::vector<NexusServer> out;
  for (const auto &s : all())
    if (s.preferred <= 0)
      out.push_back(s);
  return out;
}

std::vector<NexusServer> Servers::preferred() const {
  std::vector<NexusServer> out;
  for (const auto &s : all())
    if (s.preferred > 0)
      out.push_back(s);
  std::stable_sort(out.begin(), out.end(),
                   [](const NexusServer &a, const NexusServer &b) {
                     return a.preferred > b.preferred;
                   });
  return out;
}

void Servers::record_discovered(const std::string &name, bool premium) {
  if (!name.empty())
    record_discovered({{name, premium}});
}

void Servers::record_discovered(const std::vector<Discovery> &mirrors) {
  if (mirrors.empty())
    return;
  std::lock_guard<std::mutex> writer(writer_mutex_);
  std::unique_lock<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  loaded_ = true;

  const int day = today();
  for (const auto &mirror : mirrors) {
    if (mirror.name.empty())
      continue;
    auto it = std::find_if(servers_.begin(), servers_.end(),
                           [&](const NexusServer &s) { return s.name == mirror.name; });
    if (it == servers_.end()) {
      // Only new CDNs start preferred. Respect an explicit demotion.
      const int rank = contains_ci(mirror.name, "CDN") ? 1 : 0;
      servers_.push_back({mirror.name, mirror.premium, rank, day, {}});
    } else {
      if (it->premium == mirror.premium && it->last_seen == day)
        continue;
      it->premium   = mirror.premium;
      it->last_seen = day;
    }
    dirty_ = true;
  }
  if (dirty_)
    save_and_unlock(g);
}

void Servers::record_speed(const std::string &name, double bps) {
  if (name.empty() || bps <= 0)
    return;
  std::lock_guard<std::mutex> writer(writer_mutex_);
  std::unique_lock<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  loaded_ = true;

  for (auto &s : servers_) {
    if (s.name == name) {
      s.last_seen = today();
      if (s.speeds.size() >= static_cast<size_t>(kMaxSamples)) {
        // Rolling buffer: drop the oldest sample.
        std::rotate(s.speeds.begin(), s.speeds.begin() + 1, s.speeds.end());
        s.speeds.back() = static_cast<int>(bps);
      } else {
        s.speeds.push_back(static_cast<int>(bps));
      }
      save_and_unlock(g);
      return;
    }
  }

  // Speed for a server we've never seen in a link list (e.g. the effective
  // host of a redirect) - register it as a known server.
  NexusServer s;
  s.name      = name;
  s.last_seen = today();
  s.speeds.push_back(static_cast<int>(bps));
  servers_.push_back(std::move(s));
  save_and_unlock(g);
}

void Servers::set_preferred(const std::vector<std::string> &ordered_names) {
  std::lock_guard<std::mutex> writer(writer_mutex_);
  std::unique_lock<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  loaded_ = true;

  for (auto &s : servers_)
    s.preferred = 0;

  const int count = static_cast<int>(ordered_names.size());
  for (int i = 0; i < count; ++i) {
    const int rank = count - i;  // top of the list = highest rank
    for (auto &s : servers_) {
      if (s.name == ordered_names[i]) {
        s.preferred = rank;
        break;
      }
    }
  }
  save_and_unlock(g);
}

void Servers::clear_all() {
  std::lock_guard<std::mutex> writer(writer_mutex_);
  std::unique_lock<std::mutex> g(mutex_);
  if (!loaded_)
    load_locked();
  servers_.clear();
  loaded_ = true;
  save_and_unlock(g);
}

}  // namespace engine::Source::Nexus
