#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/order_encoding_registry.h"

#include "engine/log/logger.h"

#include <algorithm>

namespace engine {

OrderEncodingRegistry &OrderEncodingRegistry::instance() {
  static OrderEncodingRegistry inst;
  return inst;
}

void OrderEncodingRegistry::register_provider(const std::string &game_id,
                                              GmmOrderEncodingFnV2 fn, void *user_data,
                                              const std::string &plugin_path) {
  if (game_id.empty() || !fn) {
    Logger::instance().warn("OrderEncodingRegistry: empty game_id or null fn "
                            "(plugin=" + plugin_path + ")");
    return;
  }
  if (const auto *owner = get_provider(game_id)) {
    Logger::instance().warn("OrderEncodingRegistry: rejecting provider from " +
                            plugin_path + " for game=" + game_id +
                            " already owned by " + owner->plugin_path);
    return;
  }
  OrderEncodingProvider p;
  p.game_id     = game_id;
  p.fn          = fn;
  p.user_data   = user_data;
  p.plugin_path = plugin_path;
  {
    std::lock_guard lock(mutex_);
    providers_.push_back(std::move(p));
  }
  Logger::instance().debug("OrderEncodingRegistry: registered provider for game=" +
                           game_id + " (plugin=" + plugin_path + ")");
}

const OrderEncodingProvider *
OrderEncodingRegistry::get_provider(const std::string &game_id) const {
  thread_local std::optional<OrderEncodingProvider> provider;
  provider = snapshot(game_id);
  return provider ? &*provider : nullptr;
}

std::optional<OrderEncodingProvider>
OrderEncodingRegistry::snapshot(const std::string &game_id) const {
  std::lock_guard lock(mutex_);
  auto it = std::find_if(providers_.begin(), providers_.end(),
                         [&game_id](const OrderEncodingProvider &p) {
                           return p.game_id == game_id;
                         });
  if (it == providers_.end())
    return std::nullopt;
  return *it;
}

bool OrderEncodingRegistry::encode(const std::string &game_id,
                                   const std::vector<std::string> &ordered_mod_ids,
                                   const std::filesystem::path &output_path) const {
  PluginCallbackScope call;
  const auto p = snapshot(game_id);
  if (!p || !p->fn)
    return false;

  std::vector<const char *> ids;
  ids.reserve(ordered_mod_ids.size());
  for (const auto &s : ordered_mod_ids)
    ids.push_back(s.c_str());

  try {
    const int ok = p->fn(ids.empty() ? nullptr : ids.data(), ids.size(),
                         output_path.string().c_str(), p->user_data);
    return ok != 0;
  } catch (...) {
    Logger::instance().warn("OrderEncodingRegistry: encoder threw (plugin=" +
                            p->plugin_path + ")");
    return false;
  }
}

void OrderEncodingRegistry::clear_plugin(const std::string &plugin_path) {
  std::lock_guard lock(mutex_);
  providers_.erase(std::remove_if(providers_.begin(), providers_.end(),
                                  [&plugin_path](const OrderEncodingProvider &p) {
                                    return p.plugin_path == plugin_path;
                                  }),
                   providers_.end());
}

void OrderEncodingRegistry::clear() {
  std::lock_guard lock(mutex_);
  providers_.clear();
}

}  // namespace engine
