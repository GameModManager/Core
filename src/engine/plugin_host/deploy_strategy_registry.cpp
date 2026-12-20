#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/deploy_strategy_registry.h"

#include "engine/log/logger.h"

#include <algorithm>

namespace engine {

DeployStrategyRegistry &DeployStrategyRegistry::instance() {
  static DeployStrategyRegistry inst;
  return inst;
}

void DeployStrategyRegistry::register_provider(const std::string &game_id,
                                               GmmDeployFnV2 deploy_fn,
                                               GmmRemoveFnV2 remove_fn, void *user_data,
                                               const std::string &plugin_path) {
  if (game_id.empty() || !deploy_fn) {
    Logger::instance().warn("DeployStrategyRegistry: empty game_id or null deploy_fn "
                            "(plugin=" + plugin_path + ")");
    return;
  }
  if (const auto *owner = get_provider(game_id)) {
    Logger::instance().warn("DeployStrategyRegistry: rejecting provider from " +
                            plugin_path + " for game=" + game_id +
                            " already owned by " + owner->plugin_path);
    return;
  }
  DeployStrategyProvider p;
  p.game_id     = game_id;
  p.deploy_fn   = deploy_fn;
  p.remove_fn   = remove_fn;
  p.user_data   = user_data;
  p.plugin_path = plugin_path;
  {
    std::lock_guard lock(mutex_);
    providers_.push_back(std::move(p));
  }
  Logger::instance().debug("DeployStrategyRegistry: registered provider for game=" +
                           game_id + " (plugin=" + plugin_path + ")");
}

const DeployStrategyProvider *
DeployStrategyRegistry::get_provider(const std::string &game_id) const {
  thread_local std::optional<DeployStrategyProvider> provider;
  provider = snapshot(game_id);
  return provider ? &*provider : nullptr;
}

std::optional<DeployStrategyProvider>
DeployStrategyRegistry::snapshot(const std::string &game_id) const {
  std::lock_guard lock(mutex_);
  auto it = std::find_if(providers_.begin(), providers_.end(),
                         [&game_id](const DeployStrategyProvider &p) {
                           return p.game_id == game_id;
                         });
  if (it == providers_.end())
    return std::nullopt;
  return *it;
}

bool DeployStrategyRegistry::deploy(const std::string &game_id,
                                    const std::filesystem::path &source,
                                    const std::filesystem::path &target) const {
  PluginCallbackScope call;
  const auto p = snapshot(game_id);
  if (!p || !p->deploy_fn)
    return false;
  try {
    const int ok =
        p->deploy_fn(source.string().c_str(), target.string().c_str(), p->user_data);
    return ok != 0;
  } catch (...) {
    Logger::instance().warn("DeployStrategyRegistry: deploy_fn threw (plugin=" +
                            p->plugin_path + ")");
    return false;
  }
}

bool DeployStrategyRegistry::remove(const std::string &game_id,
                                    const std::filesystem::path &target) const {
  PluginCallbackScope call;
  const auto p = snapshot(game_id);
  if (!p || !p->remove_fn)
    return false;
  try {
    const int ok = p->remove_fn(target.string().c_str(), p->user_data);
    return ok != 0;
  } catch (...) {
    Logger::instance().warn("DeployStrategyRegistry: remove_fn threw (plugin=" +
                            p->plugin_path + ")");
    return false;
  }
}

void DeployStrategyRegistry::clear_plugin(const std::string &plugin_path) {
  std::lock_guard lock(mutex_);
  providers_.erase(std::remove_if(providers_.begin(), providers_.end(),
                                  [&plugin_path](const DeployStrategyProvider &p) {
                                    return p.plugin_path == plugin_path;
                                  }),
                   providers_.end());
}

void DeployStrategyRegistry::clear() {
  std::lock_guard lock(mutex_);
  providers_.clear();
}

}  // namespace engine
