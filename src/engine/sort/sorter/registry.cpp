#include "engine/sort/sorter/registry.h"

#include <algorithm>

namespace engine {
namespace Sorter {

  Registry &Registry::instance() {
    static Registry registry;
    return registry;
  }

  void Registry::register_provider(const std::string &game_id,
                                   std::unique_ptr<Interface> provider,
                                   const void *owner) {
    // Replace only this owner's previous registration.
    for (auto it = providers_.begin(); it != providers_.end(); ++it) {
      if (it->game_id == game_id && it->owner == owner) {
        providers_.erase(it);
        break;
      }
    }
    providers_.push_back({game_id, std::move(provider), owner});
  }

  void Registry::clear_owner(const void *owner) {
    if (owner)
      std::erase_if(providers_,
                    [owner](const auto &entry) { return entry.owner == owner; });
  }

  Interface *Registry::get_provider(const std::string &game_id) const {
    for (auto it = providers_.rbegin(); it != providers_.rend(); ++it) {
      if (it->game_id == game_id) {
        return it->provider.get();
      }
    }
    return nullptr;
  }

  void Registry::clear() {
    providers_.clear();
  }

}  // namespace Sorter
}  // namespace engine
