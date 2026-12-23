#pragma once

#include <filesystem>

namespace engine {

// One bind mount installed inside the launch mount namespace after the overlay
// is mounted. `source` is a host path, `target` is where the game sees it. Both
// are a directory or both a regular file. The host's real `target` is never
// written: the game just reads and writes `source` through it.
struct BindMount {
  std::filesystem::path source;
  std::filesystem::path target;
};

}  // namespace engine
