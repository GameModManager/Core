#include "engine/mod/meta/categories.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDebug>
#include <QFile>
#include <QLockFile>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>
#include <charconv>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace engine {

namespace category_io {

  // Comments are ignored by legacy readers. Only decode escapes in marked
  // files, so existing names containing literal escape sequences stay intact.
  constexpr std::string_view header = "# GMM escaped names v1 ";
  constexpr auto footer = "# GMM end";

  std::string escape_name(const std::string &name) {
    std::string result;
    for (char c : name) {
      switch (c) {
      case '%': result += "%25"; break;
      case '|': result += "%7C"; break;
      case '\r': result += "%0D"; break;
      case '\n': result += "%0A"; break;
      default: result += c;
      }
    }
    return result;
  }

  std::string_view trim(std::string_view cell) {
    const auto first = cell.find_first_not_of(" \t\r");
    if (first == cell.npos)
      return {};
    return cell.substr(first, cell.find_last_not_of(" \t\r") - first + 1);
  }

  bool parse_id(std::string_view cell, int &id) {
    cell = trim(cell);
    if (cell.empty())
      return false;
    const auto end = cell.data() + cell.size();
    const auto result = std::from_chars(cell.data(), end, id);
    return result.ec == std::errc{} && result.ptr == end && id >= 0;
  }

  template <typename Add>
  bool read_rows(const std::string &bytes, bool mappings,
                 std::string &generation, Add add) {
    std::istringstream in(bytes);
    if (bytes.find('\0') != bytes.npos)
      return false;
    std::string line;
    bool escaped = false, complete = false, have_rows = false;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      if (line.empty())
        continue;
      if (complete)
        return false;
      if (line.starts_with(header)) {
        if (have_rows || escaped || line.size() != header.size() + 36)
          return false;
        generation = line.substr(header.size());
        const QUuid uuid(QString::fromStdString(generation));
        if (uuid.isNull() ||
            uuid.toString(QUuid::WithoutBraces).toStdString() != generation)
          return false;
        escaped = true;
        continue;
      }
      if (escaped && line == footer) {
        complete = true;
        continue;
      }
      if (line.starts_with("# GMM escaped names") || line == footer ||
          (escaped && line.front() == '#'))
        return false;
      if (line.front() == '#')
        continue;

      std::string_view row(line);
      const auto first = row.find('|'), last = row.rfind('|');
      int left, right;
      if (first == last || !parse_id(row.substr(0, first), left) ||
          !parse_id(row.substr(last + 1), right))
        return false;
      auto name = row.substr(first + 1, last - first - 1);
      std::vector<int> inline_ids;
      const auto extra = name.find('|');
      if (extra != name.npos) {
        // Legacy id|name|nexusIds|parentId.
        if (mappings || name.find('|', extra + 1) != name.npos)
          return false;
        auto ids = trim(name.substr(extra + 1));
        while (!ids.empty()) {
          const auto comma = ids.find(',');
          int nexus;
          if (!parse_id(ids.substr(0, comma), nexus) || nexus == 0)
            return false;
          inline_ids.push_back(nexus);
          if (comma == ids.npos)
            break;
          ids.remove_prefix(comma + 1);
          if (escaped && ids.empty())
            return false;
        }
        name = name.substr(0, extra);
      }
      std::string decoded;
      if (escaped) {
        decoded = QByteArray::fromPercentEncoding(QByteArray(name.data(), name.size()))
                      .toStdString();
        if (decoded.find('\0') != decoded.npos || escape_name(decoded) != name)
          return false;
      } else {
        decoded = trim(name);
      }
      if (!add(left, decoded, right, std::move(inline_ids)))
        return false;
      have_rows = true;
    }
    return in.eof() && !in.bad() && (escaped ? complete : mappings || have_rows);
  }

  // Walk each chain iteratively so deeply nested input cannot exhaust the stack.
  bool valid_tree(const std::map<int, int> &entries) {
    std::map<int, bool> finished;
    for (const auto &entry : entries) {
      const int id = entry.first;
      if (id <= 0)
        return false;
      int current = id;
      while (current != 0) {
        const auto it = entries.find(current);
        if (it == entries.end())
          return false;
        auto [state, inserted] = finished.emplace(current, false);
        if (!inserted) {
          if (!state->second)
            return false;
          break;
        }
        current = it->second;
      }
      current = id;
      while (current && !finished.at(current)) {
        finished.at(current) = true;
        current = entries.at(current);
      }
    }
    return true;
  }

  bool stage(QSaveFile &file, const std::string &rows) {
    const auto size = static_cast<qint64>(rows.size());
    return file.open(QIODevice::WriteOnly) && file.write(rows.data(), size) == size &&
           file.flush();
  }

  struct Files {
    std::string rows;
    std::string mappings;
  };

  bool parse(const Files &files, Pair &out, std::string &generation,
             std::string &mapping_generation) {
    Pair data;
    std::map<int, int> parents;
    const auto category = [&](int id, const std::string &name, int parent,
                              std::vector<int> ids) {
      if (!parents.emplace(id, parent).second)
        return false;
      data.categories.push_back({id, name, std::move(ids), parent, false});
      return true;
    };
    const auto mapping = [&](int local, const std::string &name, int nexus,
                             std::vector<int>) {
      return nexus > 0 &&
             data.mappings.emplace(nexus, Categories::NexusCat{name, nexus, local}).second;
    };
    if (!read_rows(files.rows, false, generation, category) || !valid_tree(parents) ||
        !read_rows(files.mappings, true, mapping_generation, mapping))
      return false;
    out = std::move(data);
    return true;
  }

  QString filename(const std::filesystem::path &path) {
    return QString::fromStdU16String(path.u16string());
  }

  bool read_file(const std::filesystem::path &path, std::string &bytes, bool &present) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    present = status.type() != std::filesystem::file_type::not_found;
    if (!present)
      return ec == std::errc::no_such_file_or_directory || !ec;
    if (ec || !std::filesystem::is_regular_file(status))
      return false;

    QFile file(filename(path));
    if (!file.open(QIODevice::ReadOnly))
      return false;
    const auto contents = file.readAll();
    if (file.error() != QFileDevice::NoError || contents.size() != file.size())
      return false;
    bytes = contents.toStdString();
    return true;
  }

  // Bind the recovery copy to the exact intermediate state. No file name
  // supplied by the database is ever opened. NUL is forbidden in both files.
  std::string digest(const std::string &bytes) {
    return QCryptographicHash::hash(QByteArray::fromStdString(bytes),
                                    QCryptographicHash::Sha256).toHex().toStdString();
  }

  std::string recovery_name(const Files &intermediate) {
    return ".gmm-categories-" +
           digest(intermediate.rows + '\0' + intermediate.mappings) + ".bak";
  }

  bool current(const std::filesystem::path &path, Files &files, Pair &out,
               std::string *live_mappings = nullptr) {
    bool categories_present, mappings_present;
    if (!read_file(path, files.rows, categories_present) ||
        !read_file(path.parent_path() / "nexuscatmap.dat", files.mappings,
                   mappings_present))
      return false;
    if (live_mappings)
      *live_mappings = files.mappings;
    if (!categories_present)
      return !mappings_present;

    std::string generation, mapping_generation;
    if (!parse(files, out, generation, mapping_generation))
      return false;
    if (generation == mapping_generation)
      return true;
    if (generation.empty())
      return false;

    std::string backup;
    bool present;
    const auto name = recovery_name(files);
    if (!read_file(path.parent_path() / name, backup, present) || !present ||
        backup.size() < 65 || backup.substr(0, 64) != digest(name + backup.substr(64)))
      return false;
    const auto split = backup.find('\0', 64);
    if (split == backup.npos)
      return false;
    files = {backup.substr(64, split - 64), backup.substr(split + 1)};
    generation.clear();
    mapping_generation.clear();
    return parse(files, out, generation, mapping_generation) &&
           generation == mapping_generation;
  }

  bool load(const std::filesystem::path &path, Pair &out) {
    Files files;
    Pair data;
    if (!current(path, files, data) || files.rows.empty())
      return false;
    out = std::move(data);
    return true;
  }

  bool write_pair(const std::filesystem::path &path, const Files &next) {
    std::error_code ec;
    if (!path.parent_path().empty())
      std::filesystem::create_directories(path.parent_path(), ec);
    const auto sibling = path.parent_path() / "nexuscatmap.dat";
    if (ec || filename(path).compare(filename(sibling), Qt::CaseInsensitive) == 0)
      return false;

    QLockFile lock(filename(path.parent_path() / ".gmm-categories.lock"));
    Files previous;
    Pair checked;
    // A retry can recover a different mapping than the one still on disk.
    Files intermediate{next.rows, {}};
    if (!lock.tryLock() || !current(path, previous, checked, &intermediate.mappings))
      return false;
    QSaveFile rows(filename(path)), mappings(filename(sibling));
    if (!stage(rows, next.rows) || !stage(mappings, next.mappings))
      return false;

    // First save has no previous pair, so allow it to roll forward instead.
    const auto &safe = previous.rows.empty() ? next : previous;
    const auto payload = safe.rows + '\0' + safe.mappings;
    const auto name = recovery_name(intermediate);
    const auto bytes = digest(name + payload) + payload;
    QFile backup(filename(path.parent_path() / name));
    if (!backup.open(QIODevice::WriteOnly | QIODevice::NewOnly))
      return false;
    const auto size = static_cast<qint64>(bytes.size());
    if (backup.write(bytes.data(), size) != size || !backup.flush())
      return false;
    backup.close();
    if (backup.error() != QFileDevice::NoError || !rows.commit() ||
        !mappings.commit())
      return false;
    backup.remove();
    return true;
  }

  void save(const std::filesystem::path &path, const Pair &data) {
    std::string marker(header);
    marker += QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString() + '\n';
    Files next{marker, marker};
    for (const auto &cat : data.categories) {
      if (cat.id == 0)
        continue;
      next.rows += std::to_string(cat.id) + '|' + escape_name(cat.name) + '|';
      for (size_t i = 0; i < cat.nexus_ids.size(); ++i) {
        next.rows += std::to_string(cat.nexus_ids[i]);
        next.rows += i + 1 == cat.nexus_ids.size() ? '|' : ',';
      }
      next.rows += std::to_string(cat.parent_id) + '\n';
    }
    for (const auto &[id, map] : data.mappings)
      next.mappings += std::to_string(map.category_id) + '|' + escape_name(map.name) +
                       '|' + std::to_string(id) + '\n';
    next.rows += footer;
    next.mappings += footer;

    Pair checked;
    std::string generation, mapping_generation;
    if (!parse(next, checked, generation, mapping_generation) ||
        generation != mapping_generation || !write_pair(path, next))
      qWarning() << "Failed to save categories or Nexus mappings" << filename(path);
  }
}  // namespace category_io

void Categories::seed_default() {
  categories_.clear();
  nexus_map_.clear();

  // Default category set - universal, game-agnostic categories merged from
  // Bethesda/MO2 and Isaac sets, with additional categories drawn from real
  // modding load orders. IDs 1000+ avoid collisions with legacy per-game sets.
  struct Def {
    int id;
    const char *name;
    int parent;
  };
  static constexpr Def kDefaults[] = {
      // --- Gameplay (1000) ---
      {1000, "Gameplay", 0},
      {1001, "Combat", 1000},
      {1002, "Skills & Leveling", 1000},
      {1003, "Quests", 1000},
      {1004, "Magic & Abilities", 1000},
      {1005, "Stealth", 1000},
      {1006, "Crafting", 1000},
      {1007, "AI & Behavior", 1000},
      {1008, "Difficulty & Balance", 1000},
      {1009, "Overhauls", 1000},
      {1010, "Immersion", 1000},
      {1011, "Quality of Life", 1000},
      {1012, "New Mechanics", 1000},

      // --- Animation & Physics (1050) ---
      {1050, "Animation & Physics", 0},
      {1051, "Animation Replacers", 1050},
      {1052, "Animation Frameworks", 1050},
      {1053, "Movement", 1050},
      {1054, "Physics", 1050},
      {1055, "Paired Animations", 1050},

      // --- Items & Equipment (1100) ---
      {1100, "Items & Equipment", 0},
      {1101, "Weapons", 1100},
      {1102, "Armour & Shields", 1100},
      {1103, "Clothing & Accessories", 1100},
      {1104, "Consumables", 1100},
      {1105, "Items & Collectibles", 1100},
      {1106, "Furniture & Structures", 1100},
      {1107, "Weapon & Armour Sets", 1100},
      {1108, "Equipment Overhaul", 1100},

      // --- Body & Character Systems (1150) ---
      {1150, "Body & Character Systems", 0},
      {1151, "Body Models", 1150},
      {1152, "Character Creation", 1150},
      {1153, "Body Sliders & Presets", 1150},
      {1154, "Tattoos & Marks", 1150},
      {1155, "Skeleton & Rig", 1150},

      // --- Characters & NPCs (1200) ---
      {1200, "Characters & NPCs", 0},
      {1201, "Companions & Followers", 1200},
      {1202, "Enemies & Creatures", 1200},
      {1203, "NPCs", 1200},
      {1204, "Factions", 1200},

      // --- World & Environment (1300) ---
      {1300, "World & Environment", 0},
      {1301, "Locations", 1300},
      {1302, "Cities & Towns", 1300},
      {1303, "Landscape & Terrain", 1300},
      {1304, "Flora & Vegetation", 1300},
      {1305, "Water & Ice", 1300},
      {1306, "Weather & Lighting", 1300},
      {1307, "Environment", 1300},
      {1308, "Player Homes", 1300},
      {1309, "World Maps", 1300},
      {1310, "Shrines & Statues", 1300},
      {1311, "Interiors", 1300},

      // --- Visuals (1400) ---
      {1400, "Visuals", 0},
      {1401, "Models & Textures", 1400},
      {1402, "Food & Ingredients", 1400},
      {1403, "Potions & Consumables", 1400},
      {1404, "Clutter & Miscellaneous", 1400},
      {1405, "Shaders & Presets", 1400},
      {1406, "Visual Effects", 1400},
      {1407, "LOD", 1400},

      // --- Audio (1500) ---
      {1500, "Audio", 0},
      {1501, "Music", 1500},
      {1502, "Sound Effects", 1500},
      {1503, "Voice & Dialogue", 1500},

      // --- Interface (1600) ---
      {1600, "Interface", 0},
      {1601, "UI Overhaul", 1600},
      {1602, "HUD", 1600},
      {1603, "Menus", 1600},
      {1604, "Controls", 1600},
      {1605, "Camera", 1600},
      {1606, "Tooltips & Info", 1600},

      // --- Technical (1700) ---
      {1700, "Technical", 0},
      {1701, "Bug Fixes", 1700},
      {1702, "Patches & Compatibility", 1700},
      {1703, "Performance", 1700},
      {1704, "Utilities", 1700},
      {1705, "Cheats & Console", 1700},

      // --- Modding (1800) - sub of Technical ---
      {1800, "Modding", 1700},
      {1801, "Modders Resources", 1800},
      {1802, "Frameworks & Libraries", 1800},
      {1803, "Tutorials & Docs", 1800},
      {1804, "Modding Utilities", 1800},

      // --- File Support (1900) - file-format parsers & helpers ---
      {1900, "File Support", 0},
  };
  for (const auto &d : kDefaults)
    categories_.push_back({d.id, d.name, {}, d.parent, false});

  rebuild_tree();
}

Categories Categories::load(const std::filesystem::path &instance_root) {
  Categories cats;
  category_io::Pair data;
  if (category_io::load(instance_root / "categories.dat", data)) {
    cats.categories_.swap(data.categories);
    cats.nexus_map_.swap(data.mappings);
    cats.update_has_children();
  }
  return cats;
}

void Categories::save(const std::filesystem::path &instance_root) const {
  category_io::save(instance_root / "categories.dat", {categories_, nexus_map_});
}

bool Categories::contains(int id) const {
  return find(id) != nullptr;
}

const Categories::Category *Categories::find(int id) const {
  const Category *found = nullptr;
  for (const auto &c : categories_)
    if (c.id == id)
      found = &c;  // last wins, like MO2's ID map
  return found;
}

std::vector<const Categories::Category *> Categories::children_of(int parent_id) const {
  std::vector<const Category *> out;
  for (const auto &c : categories_)
    if (c.parent_id == parent_id && c.id != parent_id)
      out.push_back(&c);
  return out;
}

bool Categories::has_nexus(int nexus_id) const {
  return nexus_map_.find(nexus_id) != nexus_map_.end();
}

const Categories::NexusCat *Categories::nexus(int nexus_id) const {
  const auto it = nexus_map_.find(nexus_id);
  return it == nexus_map_.end() ? nullptr : &it->second;
}

const Categories::Category *Categories::category_for_nexus(int nexus_id) const {
  const auto *nc = nexus(nexus_id);
  if (!nc)
    return nullptr;
  return find(nc->category_id);
}

void Categories::add_category(int id, const std::string &name, int parent_id) {
  categories_.push_back({id, name, {}, parent_id, false});
  rebuild_tree();
}

void Categories::add_nexus_mapping(int internal_id, const std::string &name,
                                   int nexus_id) {
  // nexus_map_ is the single source of truth for Nexus -> internal mapping
  // (MO2 keeps it in nexuscatmap.dat, separate from the category list).
  NexusCat cat;
  cat.name             = name;
  cat.nexus_id         = nexus_id;
  cat.category_id      = internal_id;
  nexus_map_[nexus_id] = std::move(cat);
}

void Categories::remove_category(int id) {
  categories_.erase(std::remove_if(categories_.begin(), categories_.end(),
                                   [id](const Category &c) {
                                     return c.id == id;
                                   }),
                    categories_.end());
  rebuild_tree();
}

void Categories::set_parent(int id, int parent_id) {
  for (auto &c : categories_)
    if (c.id == id)
      c.parent_id = parent_id;
  rebuild_tree();
}

void Categories::rebuild_tree() {
  // Drop categories whose parent doesn't exist (parent 0 is always valid).
  std::unordered_map<int, bool> known;
  known[0] = true;
  for (const auto &c : categories_)
    known[c.id] = true;
  categories_.erase(std::remove_if(categories_.begin(), categories_.end(),
                                   [&](const Category &c) {
                                     return c.id != 0 && !known.count(c.parent_id);
                                   }),
                    categories_.end());

  update_has_children();
}

void Categories::update_has_children() {
  std::unordered_map<int, Category *> by_id;
  for (auto &c : categories_) {
    c.has_children = false;
    by_id.emplace(c.id, &c);
  }
  for (const auto &c : categories_) {
    const auto parent = by_id.find(c.parent_id);
    if (parent != by_id.end() && c.id != c.parent_id)
      parent->second->has_children = true;
  }
}

}  // namespace engine
