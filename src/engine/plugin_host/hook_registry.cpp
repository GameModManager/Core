#include "engine/plugin_host/hook_registry.h"

#include "engine/log/logger.h"
#include "engine/plugin_host/plugin_loader.h"

#include <algorithm>
#include <nlohmann/json.hpp>

HookRegistry &HookRegistry::instance() {
  static HookRegistry inst;
  return inst;
}

bool HookRegistry::supports_event(const std::string &tag) {
  return tag == "after_scan" || tag == "before_deploy" || tag == "conflict_resolution";
}

void HookRegistry::register_hook(const char *tag, GmmHookFnV2 fn, int priority,
                                 void *user_data, const char *plugin_path,
                                 const std::string &game_id) {
  if (!fn)
    return;
  std::lock_guard lock(mutex_);
  hooks_.push_back({tag ? tag : "", fn, priority, user_data,
                    plugin_path ? plugin_path : "", game_id});
}

std::vector<HookRegistration> HookRegistry::snapshot(const std::string &tag,
                                                      const std::string *game_id) {
  std::vector<HookRegistration> matching;
  {
    std::lock_guard lock(mutex_);
    for (const auto &h : hooks_) {
      if (h.tag == tag && (!game_id || h.game_id == *game_id))
        matching.push_back(h);
    }
  }
  std::stable_sort(matching.begin(), matching.end(), [](const auto &a, const auto &b) {
    return a.priority > b.priority;
  });
  return matching;
}

static void invoke_hook(const HookRegistration &hook, void *data) {
  try {
    hook.fn(hook.tag.c_str(), data, hook.user_data);
  } catch (...) {
    engine::Logger::instance().warn("Hook " + hook.tag + " threw in " + hook.plugin_path);
  }
}

void HookRegistry::dispatch(const char *tag, void *data) {
  if (!tag)
    return;
  engine::PluginCallbackScope call;
  for (const auto &hook : snapshot(tag, nullptr))
    invoke_hook(hook, data);
}

void HookRegistry::dispatch_event(const std::string &tag, const std::string &game_id,
                                  std::size_t count) {
  if (!supports_event(tag) || game_id.empty())
    return;
  engine::PluginCallbackScope call;
  const auto matching = snapshot(tag, &game_id);
  if (matching.empty())
    return;
  const nlohmann::json event{{"event", tag}, {"game_id", game_id}, {"count", count}};
  const auto payload = event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  for (const auto &hook : matching) {
    // The ABI accepts mutable data. Never expose a previous handler's edits.
    auto data = payload;
    invoke_hook(hook, data.data());
  }
}

void HookRegistry::clear_plugin(const char *plugin_path) {
  if (!plugin_path)
    return;
  std::lock_guard lock(mutex_);
  std::erase_if(hooks_, [plugin_path](const auto &h) {
    return h.plugin_path == plugin_path;
  });
}
