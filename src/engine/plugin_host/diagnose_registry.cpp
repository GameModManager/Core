#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/diagnose_registry.h"

#include "engine/log/logger.h"

#include <algorithm>

namespace engine {

DiagnoseRegistry &DiagnoseRegistry::instance() {
  static DiagnoseRegistry registry;
  return registry;
}

void DiagnoseRegistry::register_diagnostics(const std::string &game_id,
                                            GmmDiagnoseFn fn, void *user_data,
                                            const std::string &plugin_path) {
  if (!fn) {
    Logger::instance().warn("Diagnose provider registered with null fn");
    return;
  }
  {
    std::lock_guard lock(mutex_);
    entries_.push_back(std::make_shared<const Entry>(
        Entry{game_id, fn, user_data, plugin_path}));
  }
  Logger::instance().debug("Diagnose provider registered (game=" +
                           (game_id.empty() ? std::string("any") : game_id) +
                           ", plugin=" + plugin_path + ")");
}

void DiagnoseRegistry::register_leased(const std::string &game_id, LeasedFn fn,
                                       void *user_data, const std::string &plugin_path) {
  if (!fn)
    return;
  std::lock_guard lock(mutex_);
  entries_.push_back(std::make_shared<const Entry>(
      Entry{game_id, nullptr, user_data, plugin_path, fn}));
}

std::vector<DiagnoseRegistry::Problem>
DiagnoseRegistry::collect_diagnostics(const std::string &game_id) const {
  std::vector<Problem> out;
  PluginCallbackScope call;
  std::vector<std::shared_ptr<const Entry>> providers;
  {
    std::lock_guard lock(mutex_);
    providers = entries_;
  }
  for (const auto &provider : providers) {
    const auto &e = *provider;
    if (!e.fn && !e.leased)
      continue;
    if (!e.game_id.empty() && e.game_id != game_id)
      continue;

    auto result_lock = PluginCallbackScope::lock_results();
    size_t count = 0;
    GmmDiagnosticProblem *problems = nullptr;
    std::shared_ptr<void> lease;
    try {
      problems = e.leased ? e.leased(&count, e.user_data, lease)
                          : e.fn(&count, e.user_data);
    } catch (...) {
      Logger::instance().warn("DiagnoseRegistry: provider threw (plugin=" +
                              e.plugin_path + ")");
      continue;
    }
    if (!problems)
      continue;

    for (size_t i = 0; i < count; ++i) {
      const auto &item = problems[i];
      auto &snapshot = out.emplace_back();
      if (item.short_description)
        snapshot.short_description = item.short_description;
      if (item.full_description)
        snapshot.full_description = item.full_description;
      snapshot.has_guided_fix = item.has_guided_fix;
      if (item.start_guided_fix) {
        // Enter the unload barrier before checking registration. A result
        // must never keep the registration alive across plugin reloads.
        snapshot.start_guided_fix = [alive = std::weak_ptr(provider),
                                     fn = item.start_guided_fix,
                                     data = item.user_data, lease] {
          (void)lease;  // Keep the fix context alive across provider calls.
          PluginCallbackScope fix_call;
          if (alive.expired())
            return;
          auto fix_lock = PluginCallbackScope::lock_results();
          if (alive.expired())
            return;
          try {
            fn(data);
          } catch (...) {
            Logger::instance().warn("DiagnoseRegistry: guided fix threw");
          }
        };
      }
    }
  }
  return out;
}

void DiagnoseRegistry::clear_plugin(const std::string &plugin_path) {
  if (plugin_path.empty())
    return;
  std::lock_guard lock(mutex_);
  auto it = std::remove_if(entries_.begin(), entries_.end(), [&](const auto &e) {
    return e->plugin_path == plugin_path;
  });
  entries_.erase(it, entries_.end());
}

void DiagnoseRegistry::clear() {
  std::lock_guard lock(mutex_);
  entries_.clear();
}

}  // namespace engine
