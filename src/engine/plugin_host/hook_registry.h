#pragma once

#include "gmm_abi_v2.h"

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

struct HookRegistration {
  std::string tag;
  GmmHookFnV2 fn  = nullptr;
  int priority    = 0;
  void *user_data = nullptr;
  std::string plugin_path;
  std::string game_id;
};

class HookRegistry {
public:
  static HookRegistry &instance();
  static bool supports_event(const std::string &tag);
  // Unscoped registrations are available only to explicit dispatch callers.
  void register_hook(const char *tag, GmmHookFnV2 fn, int priority, void *user_data,
                     const char *plugin_path, const std::string &game_id = {});
  void dispatch(const char *tag, void *data);
  void dispatch_event(const std::string &tag, const std::string &game_id,
                      std::size_t count);
  void clear_plugin(const char *plugin_path);

private:
  std::vector<HookRegistration> snapshot(const std::string &tag,
                                         const std::string *game_id);
  std::mutex mutex_;
  std::vector<HookRegistration> hooks_;
};
