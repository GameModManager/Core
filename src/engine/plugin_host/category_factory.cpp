#include "engine/plugin_host/category_factory.h"
#include "engine/mod/meta/categories.h"
#include "engine/mod/meta/category_set_registry.h"

#include <utility>

namespace engine {

namespace {
  using Entries = std::map<int, Category::Factory::Entry>;

  bool valid_tree(const Entries &entries) {
    std::map<int, int> parents;
    for (const auto &[id, entry] : entries)
      parents.emplace(id, entry.parent_id);
    return category_io::valid_tree(parents);
  }
}  // namespace

void Category::Factory::load(const std::filesystem::path &path) {
  category_io::Pair data;
  if (!category_io::load(path, data))
    return;

  Entries loaded;
  std::map<int, NexusMapping> mappings;
  for (auto &cat : data.categories)
    loaded.emplace(cat.id, Entry{cat.id, std::move(cat.name), cat.parent_id,
                                 false, std::move(cat.nexus_ids)});
  for (auto &[id, map] : data.mappings)
    mappings.emplace(id, NexusMapping{id, std::move(map.name), map.category_id});
  categories_.swap(loaded);
  nexus_map_.swap(mappings);
  rebuildTree();
}

void Category::Factory::save(const std::filesystem::path &path) const {
  category_io::Pair data;
  for (const auto &[id, cat] : categories_)
    data.categories.push_back({id, cat.name, cat.nexus_ids, cat.parent_id, false});
  for (const auto &[id, map] : nexus_map_)
    data.mappings.emplace(id, Categories::NexusCat{map.name, id, map.category_id});
  category_io::save(path, data);
}

void Category::Factory::merge(const std::string &game_id, const int *ids,
                              const char *const *names, const int *parent_ids,
                              size_t count) {
  if (!ids || !names || count == 0)
    return;

  Entries declared;
  const auto it = plugin_categories_by_game_.find(game_id);
  if (it != plugin_categories_by_game_.end())
    declared = it->second;
  for (size_t i = 0; i < count; ++i) {
    Entry cat;
    cat.id        = ids[i];
    cat.name      = names[i] ? names[i] : "";
    cat.parent_id = (parent_ids && parent_ids[i]) ? parent_ids[i] : 0;
    // insert, not assign: a repeated id keeps the name it was first declared
    // with, which is the contract merge() has always had.
    declared.insert({cat.id, cat});
  }
  if (valid_tree(declared))
    plugin_categories_by_game_[game_id] = std::move(declared);
}

void Category::Factory::activate_game(const std::string &game_id,
                                      const std::string &core_set_name) {
  categories_.clear();
  plugin_categories_.clear();
  // The Nexus mappings go with the set they point into: a Nexus category id is
  // per game (engine/source/nexus/categories.h:14-18), so carrying one game's
  // mappings across a switch would resolve it into another game's categories.
  nexus_map_.clear();

  // find(), never begin(): the map holds every game's registrations, and
  // begin() would hand back whichever game happens to sort first - which is
  // exactly the cross-game leak activate_game() exists to stop.
  const auto it = plugin_categories_by_game_.find(game_id);
  if (it != plugin_categories_by_game_.end())
    plugin_categories_ = it->second;

  // Plugin-declared categories first, so a core set cannot overwrite a game
  // plugin's own naming for an id the two happen to share.
  for (const auto &[id, cat] : plugin_categories_) {
    if (!categories_.count(id))
      categories_.emplace(id, cat);
  }

  applyCoreSet(core_set_name.empty() ? "Default" : core_set_name);
}

int Category::Factory::import_external(const std::vector<Entry> &cats,
                                       Factory::ImportMode mode, bool assign,
                                       bool remap) {
  for (const auto &cat : cats)
    if (cat.id < 0 || cat.parent_id < 0)
      return 0;

  // Replace clears the active set only. The per-game plugin registrations are
  // input to activate_game(), not part of the active set, so an import cannot
  // touch them and a later activate_game() still finds the game's own
  // categories intact.
  if (mode == Factory::ImportMode::Replace) {
    categories_.clear();
    nexus_map_.clear();
  }

  int added = 0;
  for (const auto &cat : cats) {
    if (cat.id == 0)
      continue;
    // MO2 matches on NAME, not on id: `table->findItems(name, ...)` over the
    // category table (references/modorganizer/src/categoriesdialog.cpp:330).
    // So a category the user already has under a different local id is NOT
    // duplicated - the Nexus id is attached to their row instead, which is
    // what makes "Remap existing mappings" worth anything.
    const Entry *existing = nullptr;
    for (const auto &entry : categories_) {
      if (entry.second.name == cat.name) {
        existing = &entry.second;
        break;
      }
    }

    if (!existing) {
      Entry entry;
      entry.id   = cat.id;
      entry.name = cat.name;
      // A parent that is not itself in the set would render as a dangling row
      // in every tree that walks the map, so it degrades to a root rather than
      // importing a link to nothing.
      entry.parent_id = categories_.count(cat.parent_id) ? cat.parent_id : 0;
      if (!categories_.emplace(cat.id, std::move(entry)).second)
        continue;
      ++added;
      if (assign)
        assign_nexus_mapping(cat.id, cat.name, cat.id);
      continue;
    }
    // MO2's else branch (:341-354). Without remap the row is left exactly as it
    // is: an existing category is never rewritten by an import.
    if (remap)
      assign_nexus_mapping(cat.id, cat.name, existing->id);
  }
  if (added)
    rebuildTree();
  return added;
}

void Category::Factory::assign_nexus_mapping(int nexus_id, const std::string &name,
                                             int category_id) {
  if (nexus_id <= 0 || category_id < 0)
    return;
  NexusMapping map;
  map.id               = nexus_id;
  map.name             = name;
  map.category_id      = category_id;
  nexus_map_[nexus_id] = std::move(map);
}

int Category::Factory::resolve_nexus_id(int nexus_id) const {
  const auto it = nexus_map_.find(nexus_id);
  if (it == nexus_map_.end())
    return 0;  // unmapped: MO2 logs and returns 0 (categories.cpp:523-524)
  // The category the mapping named can be gone - removed in the dialog, or
  // dropped by an activate_game() that laid down a different game's set. MO2
  // checks m_IDMap for exactly this and returns 0 rather than a dangling
  // index (categories.cpp:517-521).
  return categories_.count(it->second.category_id) ? it->second.category_id : 0;
}

void Category::Factory::clear_nexus_mappings() {
  nexus_map_.clear();
}

bool Category::Factory::applyCoreSet(const std::string &set_name) {
  const auto *set = CategorySetRegistry::instance().find(set_name);
  if (!set)
    return false;

  auto merged = categories_;
  for (const auto &entry : set->categories) {
    if (entry.id == 0)
      continue;
    if (!merged.count(entry.id)) {
      Entry cat;
      cat.id        = entry.id;
      cat.name      = entry.name;
      cat.parent_id = entry.parent_id;
      merged.emplace(entry.id, std::move(cat));
    }
  }
  if (!valid_tree(merged))
    return false;
  categories_.swap(merged);
  rebuildTree();
  return true;
}

bool Category::Factory::categoryExists(int id) const {
  return categories_.count(id) > 0;
}

const Category::Factory::Entry *Category::Factory::categoryById(int id) const {
  auto it = categories_.find(id);
  return it != categories_.end() ? &it->second : nullptr;
}

void Category::Factory::addCategory(int id, const std::string &name, int parent_id) {
  if (id <= 0 || categories_.count(id) || (parent_id && !categories_.count(parent_id)))
    return;  // "None" is implicit; duplicates are skipped
  Entry cat;
  cat.id        = id;
  cat.name      = name;
  cat.parent_id = parent_id;
  categories_.emplace(id, std::move(cat));
  rebuildTree();
}

void Category::Factory::removeCategory(int id) {
  if (!categories_.erase(id))
    return;
  // Re-parent direct children to root so the tree stays valid.
  for (auto &entry : categories_)
    if (entry.second.parent_id == id)
      entry.second.parent_id = 0;
  rebuildTree();
}

void Category::Factory::updateCategory(int id, const std::string &name, int parent_id) {
  auto it = categories_.find(id);
  if (it == categories_.end())
    return;
  for (int ancestor = parent_id; ancestor != 0;) {
    const auto parent = categories_.find(ancestor);
    if (ancestor == id || parent == categories_.end())
      return;
    ancestor = parent->second.parent_id;
  }
  it->second.name      = name;
  it->second.parent_id = parent_id;
  rebuildTree();
}

void Category::Factory::rebuildTree() {
  updateHasChildren();
}

void Category::Factory::clear() {
  categories_.clear();
  plugin_categories_.clear();
  nexus_map_.clear();
}

void Category::Factory::updateHasChildren() {
  for (auto &entry : categories_)
    entry.second.hasChildren = false;
  for (const auto &entry : categories_)
    if (entry.second.parent_id != 0) {
      auto it = categories_.find(entry.second.parent_id);
      if (it != categories_.end())
        it->second.hasChildren = true;
    }
}

}  // namespace engine
