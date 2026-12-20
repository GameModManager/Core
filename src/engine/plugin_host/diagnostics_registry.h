#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// ABI diagnostics callback signature (gmm_abi_v1.h) - pure C, Qt-free.
#include "gmm_abi_v1.h"

namespace engine {

namespace PluginDb {
  class Database;
}

// Per-game plugin diagnostics providers (MO2 addInformation parity). C
// plugins register a GmmDiagnosticsFn via the ABI register_diagnostics;
// the engine calls each provider once per plugin after the plugin database
// refreshes and appends the returned messages to GamePlugin::messages,
// which the Plugins tab tooltip renders below a <hr>.
class DiagnosticsRegistry {
public:
  static DiagnosticsRegistry &instance();

  // game_id: plugin game this provider serves ("" = all games).
  // fn: called with (plugin_name, buffer, capacity, user_data); the
  //     provider writes zero or more NUL-terminated messages.
  void register_provider(const std::string &game_id, GmmDiagnosticsFn fn,
                         void *user_data, const std::string &plugin_path = {},
                         bool background = false);
  size_t generation() const { return workers_->generation.load(); }
  void clear_plugin(const std::string &plugin_path);

  // Run thread-affine providers now. The optional job owns only copied
  // names and messages and callbacks explicitly registered for worker use.
  using Messages = std::vector<std::vector<std::string>>;
  using Job = std::function<Messages(const std::atomic_bool &cancelled)>;
  Job prepare(const std::string &game_id, PluginDb::Database &db) const;

  // Re-run every matching provider over all plugins in db, replacing each
  // plugin's messages. No-op when no provider matches game_id.
  void collect(const std::string &game_id, PluginDb::Database &db) const;

  // Drop all providers (Python shutdown path; drain workers before taking the GIL).
  void clear();

private:
  DiagnosticsRegistry() = default;
  ~DiagnosticsRegistry() { clear(); }

  struct Provider {
    std::string game_id;
    GmmDiagnosticsFn fn = nullptr;
    void *user_data     = nullptr;
    std::string plugin_path;
    bool background;
  };

  struct Workers {
    std::mutex mutex;
    std::atomic_size_t generation{0};
  };
  std::shared_ptr<Workers> workers_ = std::make_shared<Workers>();
  std::vector<Provider> providers_;
};

}  // namespace engine
