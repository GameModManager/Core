#include "engine/plugin_host/tool_registry.h"
#include "engine/log/logger.h"

#include <algorithm>
#include <unordered_map>

namespace engine {

PluginToolRegistry &PluginToolRegistry::instance() {
  static PluginToolRegistry inst;
  return inst;
}

void PluginToolRegistry::register_tool(const std::string &tool_id,
                                       const std::string &kind, ToolInvokeFn fn,
                                       void *user_data,
                                       const std::string &plugin_path) {
  (void)try_register_tool(tool_id, kind, fn, user_data, plugin_path, true);
}

// Protected by the singleton registry's mutex. Also tracks menu-only IDs.
static std::unordered_map<std::string, std::string> tool_owners;

bool PluginToolRegistry::try_register_tool(const std::string &tool_id,
                                           const std::string &kind, ToolInvokeFn fn,
                                           void *user_data,
                                           const std::string &plugin_path,
                                           bool callback_registry) {
  if (tool_id.empty())
    return false;
  std::lock_guard<std::mutex> lock(mutex_);
  auto [owner, inserted] = tool_owners.try_emplace(tool_id, plugin_path);
  if (!inserted && owner->second != plugin_path)
    return false;
  if (!callback_registry)
    return true;

  for (auto &t : tools_) {
    if (t.tool_id == tool_id) {
      t.kind      = kind;
      t.fn        = fn;
      t.user_data = user_data;
      return true;
    }
  }
  tools_.push_back({tool_id, kind, fn, user_data, plugin_path});
  Logger::instance().debug("ToolRegistry: registered v2 tool '" + tool_id + "' from " +
                           plugin_path);
  return true;
}

bool PluginToolRegistry::invoke(const std::string &tool_id) const {
  ToolInvokeFn fn = nullptr;
  void *ud        = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &t : tools_) {
      if (t.tool_id == tool_id) {
        fn = t.fn;
        ud = t.user_data;
        break;
      }
    }
  }
  if (!fn)
    return false;
  fn(ud);
  return true;
}

std::optional<ToolEntry> PluginToolRegistry::find(const std::string &tool_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &t : tools_)
    if (t.tool_id == tool_id)
      return t;
  return std::nullopt;
}

std::vector<ToolEntry> PluginToolRegistry::all() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return tools_;
}

bool PluginToolRegistry::contains(const std::string &tool_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto &t : tools_)
    if (t.tool_id == tool_id)
      return true;
  return false;
}

void PluginToolRegistry::clear_plugin(const std::string &plugin_path) {
  if (plugin_path.empty())
    return;
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = tool_owners.begin(); it != tool_owners.end();) {
    if (it->second == plugin_path)
      it = tool_owners.erase(it);
    else
      ++it;
  }
  tools_.erase(std::remove_if(tools_.begin(), tools_.end(),
                              [&](const ToolEntry &t) {
                                return t.plugin_path == plugin_path;
                              }),
               tools_.end());
}

void PluginToolRegistry::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  tool_owners.clear();
  tools_.clear();
}

}  // namespace engine
