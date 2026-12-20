#include "engine/plugin_host/diagnostics_registry.h"

#include "engine/log/logger.h"
#include "engine/game/esp/plugin_database.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace engine {

DiagnosticsRegistry &DiagnosticsRegistry::instance() {
  static DiagnosticsRegistry registry;
  return registry;
}

void DiagnosticsRegistry::register_provider(const std::string &game_id,
                                            GmmDiagnosticsFn fn, void *user_data,
                                            const std::string &plugin_path,
                                            bool background) {
  if (!fn) {
    Logger::instance().warn("Diagnostics provider registered with null fn");
    return;
  }
  providers_.push_back(Provider{game_id, fn, user_data, plugin_path, background});
  Logger::instance().debug("Diagnostics provider registered (game=" +
                           (game_id.empty() ? std::string("any") : game_id) + ")");
}

static std::vector<std::string> read_messages(GmmDiagnosticsFn fn, void *data,
                                              const std::string &name) {
  char buffer[4096]{};
  fn(name.c_str(), buffer, sizeof(buffer), data);
  std::vector<std::string> messages;
  const char *end = buffer + sizeof(buffer);
  for (const char *msg = buffer; msg < end && *msg;) {
    const auto *nul = std::find(msg, end, '\0');
    if (nul == end) {
      Logger::instance().warn("Unterminated diagnostics message for " + name);
      break;
    }
    messages.emplace_back(msg, nul);
    msg = nul + 1;
  }
  return messages;
}

void DiagnosticsRegistry::collect(const std::string &game_id,
                                  PluginDb::Database &db) const {
  auto &plugins = db.plugins_mutable();
  for (auto &p : plugins)
    p.messages.clear();
  for (const auto &prov : providers_) {
    if (!prov.game_id.empty() && prov.game_id != game_id)
      continue;
    for (auto &p : plugins) {
      auto messages = read_messages(prov.fn, prov.user_data, p.name);
      p.messages.insert(p.messages.end(), messages.begin(), messages.end());
    }
  }
}

DiagnosticsRegistry::Job DiagnosticsRegistry::prepare(const std::string &game_id,
                                                      PluginDb::Database &db) const {
  auto &plugins = db.plugins_mutable();
  for (auto &p : plugins)
    p.messages.clear();
  if (plugins.empty())
    return {};

  // Remember how many native messages preceded each deferred provider so
  // interleaved providers still render in registration order.
  struct Deferred {
    GmmDiagnosticsFn fn;
    void *data;
    std::vector<size_t> offsets;
  };
  std::vector<Deferred> deferred;
  for (const auto &prov : providers_) {
    if (!prov.game_id.empty() && prov.game_id != game_id)
      continue;
    if (prov.background) {
      deferred.push_back({prov.fn, prov.user_data, {}});
      for (const auto &p : plugins)
        deferred.back().offsets.push_back(p.messages.size());
    } else {
      for (auto &p : plugins) {
        auto messages = read_messages(prov.fn, prov.user_data, p.name);
        p.messages.insert(p.messages.end(), messages.begin(), messages.end());
      }
    }
  }
  if (deferred.empty())
    return {};

  Messages rows;
  std::vector<std::string> names;
  for (const auto &p : plugins) {
    names.push_back(p.name);
    rows.push_back(p.messages);
  }
  return [workers = workers_, generation = workers_->generation.load(),
          names = std::move(names), rows = std::move(rows),
          deferred = std::move(deferred)](const std::atomic_bool &cancelled) mutable {
    if (rows.empty())  // Already consumed.
      return Messages{};
    std::vector<size_t> added(names.size());
    for (const auto &provider : deferred) {
      for (size_t i = 0; i < names.size(); ++i) {
        std::lock_guard lock(workers->mutex);
        if (cancelled || workers->generation != generation)
          return Messages{};
        auto messages = read_messages(provider.fn, provider.data, names[i]);
        auto &row = rows[i];
        row.insert(row.begin() + provider.offsets[i] + added[i],
                   std::make_move_iterator(messages.begin()),
                   std::make_move_iterator(messages.end()));
        added[i] += messages.size();
      }
    }
    return std::exchange(rows, Messages{});
  };
}

void DiagnosticsRegistry::clear_plugin(const std::string &path) {
  if (path.empty())
    return;
  if (std::erase_if(providers_, [&](const Provider &p) { return p.plugin_path == path; }))
    ++workers_->generation;
}

void DiagnosticsRegistry::clear() {
  ++workers_->generation;
  std::lock_guard drain(workers_->mutex);
  providers_.clear();
}

}  // namespace engine
