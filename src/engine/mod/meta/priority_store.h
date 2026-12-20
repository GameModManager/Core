#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace engine {

// Load order of a mods directory, kept in ONE file (<mods_dir>/.gmm_priorities)
// instead of a "priority" key in every mod's meta.ini.
//
// Why: priority is the row index, so moving one mod from the bottom of a large
// list to the top changes the priority of every row in between. Persisting that
// per mod meant N read+write+rename cycles; persisting it here is one atomic
// write of N short lines, whatever the distance moved.
//
// Authority: when the store has an entry for a mod it wins; a mod it does not
// list (older instance, freshly installed, hand-copied folder) falls back to its
// meta.ini priority, so instances written by older versions load unchanged and
// are migrated by the first save.
class PriorityStore {
public:
  [[nodiscard]] static std::filesystem::path file_for(const std::filesystem::path &mods_dir);

  // Missing/unreadable file -> empty store.
  [[nodiscard]] static PriorityStore load(const std::filesystem::path &mods_dir);

  // Atomically replace the file with exactly these (mod id, priority) pairs.
  [[nodiscard]] static bool save(const std::filesystem::path &mods_dir,
                                 const std::vector<std::pair<std::string, int>> &entries);

  // Stored priority, or `fallback` (typically the meta.ini value) when unlisted.
  [[nodiscard]] int get(const std::string &id, int fallback) const {
    const auto it = map_.find(id);
    return it == map_.end() ? fallback : it->second;
  }
  [[nodiscard]] bool contains(const std::string &id) const { return map_.count(id) > 0; }
  [[nodiscard]] bool empty() const { return map_.empty(); }

private:
  std::unordered_map<std::string, int> map_;
};

}  // namespace engine
