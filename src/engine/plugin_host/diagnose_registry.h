#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// v2 ABI diagnostics callback signature + problem struct (gmm_abi_v2.h) -
// pure C, Qt-free.
#include "gmm_abi_v2.h"

namespace engine {

// Process-wide registry of v2 plugin diagnose providers (MO2 IPluginDiagnose
// parity). A v2 plugin registers a GmmDiagnoseFn via the ABI
// register_diagnostics callback; the engine stores it keyed by game_id and the
// registering plugin's path. collect_diagnostics(game_id) invokes every
// provider registered for that game and returns the aggregated
// problem snapshots for display (e.g. the Plugins-tab tooltip).
//
// Providers own their ABI arrays. Each result owns its strings, including
// the distinction between null and empty, across subsequent calls and unload.
class DiagnoseRegistry {
public:
  struct Problem {
    std::optional<std::string> short_description;
    std::optional<std::string> full_description;
    int has_guided_fix = 0;
    // The provider owns the opaque fix context until unregister. Calling a
    // retained fix after unload is a no-op.
    std::function<void()> start_guided_fix;
  };

  static DiagnoseRegistry &instance();

  // The registry copies descriptions and keeps a provider's result batch
  // alive with each guided fix, even when copied out of the collection.
  using LeasedFn = GmmDiagnosticProblem *(*)(size_t *, void *, std::shared_ptr<void> &);
  void register_leased(const std::string &game_id, LeasedFn fn, void *user_data,
                       const std::string &plugin_path);

  // Register a diagnose provider. game_id scopes the provider to one game
  // ("" = all games); plugin_path is the .so path, used to drop the
  // provider on unload. fn must be non-null.
  void register_diagnostics(const std::string &game_id, GmmDiagnoseFn fn,
                            void *user_data, const std::string &plugin_path);

  // Log and skip throwing providers.
  // Invoke every provider matching game_id and return the aggregated
  // problems. Providers whose game_id is non-empty and != game_id are
  // skipped. Returns an empty vector when nothing matches.
  std::vector<Problem>
  collect_diagnostics(const std::string &game_id) const;

  // Drop every provider registered by the given plugin path (called from
  // PluginLoader::unload_all before dlclose so no dangling fn pointer
  // survives).
  void clear_plugin(const std::string &plugin_path);

  // Drop all providers (process shutdown / full reload).
  void clear();

private:
  DiagnoseRegistry() = default;

  struct Entry {
    std::string game_id;
    GmmDiagnoseFn fn = nullptr;
    void *user_data  = nullptr;
    std::string plugin_path;
    LeasedFn leased = nullptr;
  };

  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<const Entry>> entries_;
};

}  // namespace engine
