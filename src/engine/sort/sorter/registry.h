#pragma once

#include "engine/sort/sorter/interface.h"

#include <memory>
#include <string>
#include <vector>

namespace engine {
namespace Sorter {

  class Registry {
  public:
    static Registry &instance();

    // The latest owner wins. Keep displaced owners for selective unload.
    void register_provider(const std::string &game_id,
                           std::unique_ptr<Interface> provider,
                           const void *owner = nullptr);
    void clear_owner(const void *owner);

    // Get the sort provider for a game (or nullptr if none)
    [[nodiscard]] Interface *get_provider(const std::string &game_id) const;

    // Drop every registered provider (process shutdown / full reload).
    void clear();

  private:
    Registry() = default;
    struct Entry {
      std::string game_id;
      std::unique_ptr<Interface> provider;
      const void *owner;
    };
    std::vector<Entry> providers_;
  };

}  // namespace Sorter
}  // namespace engine
