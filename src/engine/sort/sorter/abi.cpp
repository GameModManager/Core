#include "engine/sort/sorter/abi.h"

#include "engine/plugin_host/plugin_loader.h"

namespace engine {
namespace Sorter {

  Abi::Abi(const char *game_id, SortFn sort_fn, void *user_data)
      : game_id_(game_id ? game_id : ""), sort_fn_(sort_fn), user_data_(user_data) {}

  Result Abi::sort(const std::vector<ModInfo> &mods) const {
    Result result;

    if (!sort_fn_)
      return result;

    // Build input array of mod folder names
    std::vector<const char *> mod_folders;
    for (const auto &mod : mods) {
      mod_folders.push_back(mod.folder_name.c_str());
    }

    // Providers may reuse their buffers as soon as the next call begins.
    PluginCallbackScope call;
    auto result_lock = PluginCallbackScope::lock_results();
    const char *const *sorted =
        sort_fn_(mod_folders.data(), mod_folders.size(), user_data_);

    // A permutation cannot exceed the input count. Accept an earlier sentinel.
    if (sorted) {
      for (size_t i = 0; i < mods.size() && sorted[i] != nullptr; ++i) {
        result.sorted_folders.push_back(sorted[i]);
      }
    }

    return result;
  }

}  // namespace Sorter
}  // namespace engine
