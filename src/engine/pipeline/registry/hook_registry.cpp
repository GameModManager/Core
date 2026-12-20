#include "engine/pipeline/registry/hook_registry.h"
#include "engine/log/logger.h"
#include "engine/plugin_host/plugin_loader.h"

#include <algorithm>

namespace engine {

void HookRegistry::register_hook(const std::string &tag, HookFn handler, int priority,
                                 const std::string &plugin_id) {
  HookEntry entry;
  entry.tag       = tag;
  entry.handler   = std::move(handler);
  entry.priority  = priority;
  entry.plugin_id = plugin_id;

  auto hook = std::make_shared<HookEntry>(std::move(entry));
  std::lock_guard lock(mutex_);
  hooks_.push_back(std::move(hook));
}

HookRegistry::Entries HookRegistry::snapshot(const std::string &tag) const {
  Entries matching;
  std::lock_guard lock(mutex_);
  for (const auto &hook : hooks_) {
    if (hook->tag == tag)
      matching.push_back(hook);
  }
  return matching;
}

void HookRegistry::fire(const std::string &tag, Mod &mod, PipelineContext &ctx) const {
  PluginCallbackScope call;
  auto matching = snapshot(tag);
  std::stable_sort(matching.begin(), matching.end(), [](const auto &a, const auto &b) {
    return a->priority > b->priority;
  });
  for (const auto &hook : matching) {
    try {
      hook->handler(mod, ctx);
    } catch (...) {
      Logger::instance().warn("Hook " + hook->tag + " threw in " + hook->plugin_id);
    }
  }
}

std::vector<HookEntry> HookRegistry::hooks_for(const std::string &tag) const {
  PluginCallbackScope call;
  std::vector<HookEntry> result;
  for (const auto &hook : snapshot(tag)) {
    // A caller can retain this debugging view past plugin unload.
    auto handler = [weak = std::weak_ptr(hook)](Mod &mod, PipelineContext &ctx) {
      PluginCallbackScope invocation;
      if (auto entry = weak.lock())
        entry->handler(mod, ctx);
    };
    result.push_back({hook->tag, std::move(handler), hook->priority, hook->plugin_id});
  }
  return result;
}

bool HookRegistry::has_hooks(const std::string &tag) const {
  std::lock_guard lock(mutex_);
  return std::any_of(hooks_.begin(), hooks_.end(),
                     [&](const auto &hook) { return hook->tag == tag; });
}

void HookRegistry::clear_plugin_hooks(const std::string &plugin_id) {
  // Destroy captured objects after unlocking, even if they reenter the registry.
  Entries removed;
  std::lock_guard lock(mutex_);
  std::erase_if(hooks_, [&](const auto &hook) {
    if (hook->plugin_id != plugin_id)
      return false;
    removed.push_back(hook);
    return true;
  });
}

void HookRegistry::clear() {
  Entries removed;
  std::lock_guard lock(mutex_);
  removed.swap(hooks_);
}

}  // namespace engine
