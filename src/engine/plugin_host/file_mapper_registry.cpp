#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/file_mapper_registry.h"

#include "engine/log/logger.h"

#include <algorithm>

namespace engine {

FileMapperRegistry &FileMapperRegistry::instance() {
  static FileMapperRegistry registry;
  return registry;
}

void FileMapperRegistry::register_mapper(const std::string &game_id, GmmFileMapperFn fn,
                                         void *user_data,
                                         const std::string &plugin_path) {
  if (!fn) {
    Logger::instance().warn("File mapper registered with null fn");
    return;
  }
  {
    std::lock_guard lock(mutex_);
    entries_.push_back(Entry{game_id, fn, user_data, plugin_path});
  }
  Logger::instance().debug("File mapper registered (game=" +
                           (game_id.empty() ? std::string("any") : game_id) +
                           ", plugin=" + plugin_path + ")");
}

std::vector<FileMapperRegistry::Mapping>
FileMapperRegistry::get_mappings(const std::string &game_id) const {
  std::vector<Mapping> out;
  PluginCallbackScope call;
  std::vector<Entry> providers;
  {
    std::lock_guard lock(mutex_);
    providers = entries_;
  }
  for (const auto &e : providers) {
    if (!e.fn)
      continue;
    if (!e.game_id.empty() && e.game_id != game_id)
      continue;

    auto result_lock = PluginCallbackScope::lock_results();
    size_t count = 0;
    GmmFileMapping *mappings = nullptr;
    try {
      mappings = e.fn(&count, e.user_data);
    } catch (...) {
      Logger::instance().warn("FileMapperRegistry: provider threw (plugin=" +
                              e.plugin_path + ")");
      continue;
    }
    if (!mappings)
      continue;

    for (size_t i = 0; i < count; ++i) {
      const auto &item = mappings[i];
      auto &snapshot = out.emplace_back();
      if (item.source)
        snapshot.source = item.source;
      if (item.target)
        snapshot.target = item.target;
    }
  }
  return out;
}

void FileMapperRegistry::clear_plugin(const std::string &plugin_path) {
  std::lock_guard lock(mutex_);
  auto it = std::remove_if(entries_.begin(), entries_.end(), [&](const Entry &e) {
    return e.plugin_path == plugin_path;
  });
  entries_.erase(it, entries_.end());
}

void FileMapperRegistry::clear() {
  std::lock_guard lock(mutex_);
  entries_.clear();
}

}  // namespace engine
