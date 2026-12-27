// The callback lists behind IOrganizer's and friends' on...() methods.
#pragma once

#include "engine/log/logger.h"

#include <exception>
#include <functional>
#include <string>
#include <vector>

namespace plugin_v3 {

template <class... Args> class Signal {
public:
  bool connect(std::function<void(Args...)> fn) {
    if (!fn)
      return false;
    fns_.push_back(std::move(fn));
    return true;
  }
  // A plugin's exception must not stop the others, or GMM.
  void operator()(Args... args) const {
    const auto fns = fns_;  // a callback may connect more
    for (const auto &fn : fns) {
      try {
        fn(args...);
      } catch (const std::exception &e) {
        engine::Logger::instance().warn(std::string("Plugin callback failed: ") +
                                        e.what());
      } catch (...) {
        engine::Logger::instance().warn("Plugin callback failed");
      }
    }
  }

private:
  std::vector<std::function<void(Args...)>> fns_;
};

}  // namespace plugin_v3
