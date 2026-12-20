#include "engine/instance/instance_registry.h"

#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"
#include "engine/profile/safe_write_file.h"
#include "platform/platform.h"

#include <QLockFile>
#include <QString>
#include <set>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <toml++/toml.hpp>

namespace fs = std::filesystem;

namespace engine {

namespace {
  constexpr int kRegistryVersion = 1;

  // Lock a stable sibling because atomic replacement changes the registry inode.
  class RegistryLock {
    QLockFile lock_;

  public:
    explicit RegistryLock(const fs::path &path)
        : lock_(QString::fromStdU16String(path.u16string()) + ".lock") {
      std::error_code ec;
      fs::create_directories(path.parent_path(), ec);
      if (!ec && fs::is_directory(fs::symlink_status(path.parent_path(), ec))) {
        lock_.setStaleLockTime(0);
        lock_.tryLock(5000);
      }
    }

    bool acquired() const { return lock_.isLocked(); }
  };

  bool valid_entries(const std::vector<InstanceRegistry::Entry> &entries) {
    std::set<std::string> names;
    std::set<fs::path> roots;
    bool active = false;
    for (const auto &entry : entries) {
      if (entry.name.empty() || entry.name.find('\0') != std::string::npos ||
          !names.insert(entry.name).second || (active && entry.is_active) ||
          entry.root.find('\0') != std::string::npos || !fs::path(entry.root).is_absolute())
        return false;
      active |= entry.is_active;
      // Retain disconnected portable instances, but reject aliases.
      std::error_code ec;
      auto root = fs::weakly_canonical(entry.root, ec);
      if (ec)
        return false;
      if (!root.has_filename() && root != root.root_path())
        root = root.parent_path();
      for (const auto &other : roots) {
        if (fs::equivalent(root, other, ec))
          return false;
      }
      if (!roots.insert(root).second)
        return false;
    }
    return true;
  }

  // A missing file is a successful read with no previous bytes.
  bool read_registry(const fs::path &path, std::optional<std::string> &bytes) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory)) {
      bytes.reset();
      return true;
    }
    if (ec || !fs::is_regular_file(status))
      return false;
    std::ifstream in(path, std::ios::binary);
    auto &content = bytes.emplace();
    char buffer[8192];
    while (in.read(buffer, sizeof buffer))
      content.append(buffer, sizeof buffer);
    if (in.bad() || !in.eof())
      return false;
    content.append(buffer, in.gcount());
    return true;
  }
}  // namespace

// --- Entry ---

bool InstanceRegistry::Entry::exists() const {
  std::error_code ec;
  fs::path root_path(root);
  if (!fs::is_directory(root_path, ec))
    return false;
  return fs::exists(root_path / "instance.toml", ec);
}

// --- Construction / Destruction ---

InstanceRegistry::InstanceRegistry() : path_(registry_path()) {
  (void)load();
}

InstanceRegistry::~InstanceRegistry() = default;

// --- Persistence ---

fs::path InstanceRegistry::registry_path() {
  const char *xdg = std::getenv("XDG_CONFIG_HOME");
  fs::path config_root =
      (xdg && xdg[0] != '\0') ? fs::path(xdg) : safe_home_dir() / ".config";
  return config_root / "GameModManager" / "instance_registry.toml";
}

bool InstanceRegistry::load() {
  load_failed_ = true;
  std::optional<std::string> content;
  if (!read_registry(path_, content)) {
    Logger::instance().warn("InstanceRegistry: cannot read " + path_.string());
    return false;
  }
  if (!content) {
    entries_.clear();
    loaded_bytes_ = std::move(content);
    load_failed_ = false;
    return true;
  }

  toml::table tbl;
  try {
    tbl = toml::parse(*content);
  } catch (const toml::parse_error &err) {
    Logger::instance().error("InstanceRegistry: parse error: " +
                             std::string(err.what()));
    // Leave the original in place. A later automatic reload must not
    // mistake a quarantined registry for a clean first launch.
    return false;
  }

  // Check version
  auto version = tbl["version"].value<int>();
  if (!version) {
    Logger::instance().warn("InstanceRegistry: missing version field");
    return false;
  }
  if (*version > kRegistryVersion) {
    Logger::instance().warn("InstanceRegistry: unsupported version " +
                            std::to_string(*version));
    return false;
  }

  std::vector<Entry> loaded;
  auto instances = tbl["instances"].as_array();
  if (!instances && tbl.contains("instances"))
    return false;
  if (!instances) {
    entries_.clear();
    loaded_bytes_ = std::move(content);
    load_failed_ = false;
    return true;
  }

  for (const auto &item : *instances) {
    auto *tbl_item = item.as_table();
    if (!tbl_item)
      return false;

    Entry entry;
    if (auto v = (*tbl_item)["name"].value<std::string>())
      entry.name = *v;
    if (auto v = (*tbl_item)["root"].value<std::string>())
      entry.root = *v;
    if (auto v = (*tbl_item)["type"].value<std::string>())
      entry.type = *v;
    if (auto v = (*tbl_item)["game_id"].value<std::string>())
      entry.game_id = *v;
    if (auto v = (*tbl_item)["display_name"].value<std::string>())
      entry.display_name = *v;
    if (auto v = (*tbl_item)["created_at"].value<std::string>())
      entry.created_at = *v;
    if (auto v = (*tbl_item)["last_used_at"].value<std::string>())
      entry.last_used_at = *v;
    if (auto v = (*tbl_item)["is_active"].value<bool>())
      entry.is_active = *v;

    loaded.push_back(std::move(entry));
  }
  if (!valid_entries(loaded))
    return false;
  entries_.swap(loaded);
  loaded_bytes_ = std::move(content);
  load_failed_ = false;

  Logger::instance().debug("InstanceRegistry: loaded " +
                           std::to_string(entries_.size()) + " entries");
  return true;
}

bool InstanceRegistry::save() const {
  RegistryLock lock(path_);
  return lock.acquired() && save_locked();
}

bool InstanceRegistry::save_locked() const {
  if (load_failed_) {
    Logger::instance().error("InstanceRegistry: refusing to write because the existing "
                             "registry could not be loaded");
    return false;
  }
  if (!valid_entries(entries_))
    return false;
  toml::table tbl;
  tbl.emplace("version", kRegistryVersion);

  toml::array instances_arr;
  for (const auto &e : entries_) {
    toml::table entry_tbl;
    entry_tbl.emplace("name", e.name);
    entry_tbl.emplace("root", e.root);
    entry_tbl.emplace("type", e.type);
    entry_tbl.emplace("game_id", e.game_id);
    entry_tbl.emplace("display_name", e.display_name);
    entry_tbl.emplace("created_at", e.created_at);
    entry_tbl.emplace("last_used_at", e.last_used_at);
    entry_tbl.emplace("is_active", e.is_active);
    instances_arr.push_back(std::move(entry_tbl));
  }
  tbl.emplace("instances", std::move(instances_arr));

  auto content = serialize_instance_toml(tbl);
  std::optional<std::string> previous;
  if (content.empty() || !read_registry(path_, previous) || previous != loaded_bytes_)
    return false;
  const auto result = profile::safe_write_file_result(path_, content);
  if (result == profile::SafeWriteResult::ReplacedSyncFailed) {
    // Replacement was visible. Only undo it if our bytes are still there.
    std::optional<std::string> current;
    std::error_code ec;
    if (!read_registry(path_, current) || current != content ||
        !(previous ? profile::safe_write_file(path_, *previous) : fs::remove(path_, ec)))
      Logger::instance().error("InstanceRegistry: rollback failed for " + path_.string());
  }
  if (result != profile::SafeWriteResult::Replaced) {
    Logger::instance().error("InstanceRegistry: atomic save failed for " +
                             path_.string());
    return false;
  }

  loaded_bytes_ = std::move(content);
  return true;
}

// --- Query ---

std::vector<InstanceRegistry::Entry> InstanceRegistry::all_entries() const {
  return entries_;
}

std::vector<InstanceRegistry::ValidatedEntry> InstanceRegistry::all_validated() const {
  std::vector<ValidatedEntry> result;
  result.reserve(entries_.size());
  for (const auto &e : entries_) {
    result.push_back({e, validate(e)});
  }
  return result;
}

std::optional<InstanceRegistry::Entry>
InstanceRegistry::find_by_name(const std::string &name) const {
  for (const auto &e : entries_) {
    if (e.name == name)
      return e;
  }
  return std::nullopt;
}

std::optional<InstanceRegistry::Entry>
InstanceRegistry::find_by_root(const fs::path &root) const {
  std::error_code ec;
  const fs::path canonical = fs::weakly_canonical(root, ec);
  const fs::path key       = ec ? root.lexically_normal() : canonical;
  for (const auto &e : entries_) {
    std::error_code e_ec;
    fs::path entry_root = fs::weakly_canonical(fs::path(e.root), e_ec);
    if (e_ec)
      entry_root = fs::path(e.root).lexically_normal();
    if (entry_root == key)
      return e;
  }
  return std::nullopt;
}

std::string InstanceRegistry::active_name() const {
  for (const auto &e : entries_) {
    if (e.is_active)
      return e.name;
  }
  return {};
}

// --- Mutations ---

bool InstanceRegistry::commit(std::vector<Entry> previous) {
  if (save_locked())
    return true;
  entries_.swap(previous);
  return false;
}

bool InstanceRegistry::register_instance(const std::string &name, const fs::path &root,
                                         const std::string &type,
                                         const std::string &game_id,
                                         const std::string &display_name) {
  RegistryLock lock(path_);
  if (!lock.acquired() || !load())
    return false;
  auto previous = entries_;
  // Check if already registered - update if so
  for (auto &e : entries_) {
    if (e.name == name) {
      e.root         = root.string();
      e.type         = type;
      e.game_id      = game_id;
      e.display_name = display_name.empty() ? name : display_name;
      e.last_used_at = now_iso8601();
      return commit(std::move(previous));
    }
  }

  // New entry
  Entry entry;
  entry.name         = name;
  entry.root         = root.string();
  entry.type         = type;
  entry.game_id      = game_id;
  entry.display_name = display_name.empty() ? name : display_name;
  entry.created_at   = now_iso8601();
  entry.last_used_at = entry.created_at;
  entry.is_active    = false;

  entries_.push_back(std::move(entry));
  return commit(std::move(previous));
}

bool InstanceRegistry::unregister_instance(const std::string &name) {
  RegistryLock lock(path_);
  if (!lock.acquired() || !load())
    return false;
  auto previous = entries_;
  auto it = std::remove_if(entries_.begin(), entries_.end(), [&name](const Entry &e) {
    return e.name == name;
  });
  if (it != entries_.end()) {
    entries_.erase(it, entries_.end());
    return commit(std::move(previous));
  }
  return true;
}

bool InstanceRegistry::set_active(const std::string &name) {
  RegistryLock lock(path_);
  if (!lock.acquired() || !load())
    return false;
  if (!name.empty() && !find_by_name(name))
    return false;
  auto previous = entries_;
  for (auto &e : entries_) {
    e.is_active = (e.name == name);
  }
  return commit(std::move(previous));
}

bool InstanceRegistry::update_last_used(const std::string &name) {
  RegistryLock lock(path_);
  if (!lock.acquired() || !load())
    return false;
  auto previous = entries_;
  for (auto &e : entries_) {
    if (e.name == name) {
      e.last_used_at = now_iso8601();
      return commit(std::move(previous));
    }
  }
  return true;
}

bool InstanceRegistry::update_root(const std::string &name, const fs::path &new_root) {
  RegistryLock lock(path_);
  if (!lock.acquired() || !load())
    return false;
  auto previous = entries_;
  for (auto &e : entries_) {
    if (e.name == name) {
      e.root = new_root.string();
      return commit(std::move(previous));
    }
  }
  return true;
}

// --- Validation ---

std::vector<InstanceRegistry::ValidatedEntry> InstanceRegistry::validate_all() const {
  std::vector<ValidatedEntry> problems;
  for (const auto &e : entries_) {
    auto status = validate(e);
    if (status != ValidationStatus::Valid) {
      problems.push_back({e, status});
    }
  }
  return problems;
}

InstanceRegistry::ValidationStatus
InstanceRegistry::validate(const Entry &entry) const {
  std::error_code ec;

  // 1. Check if root directory exists
  if (!fs::is_directory(entry.root, ec))
    return ValidationStatus::MissingRoot;

  // 2. Check if instance.toml exists in root
  auto toml_path = fs::path(entry.root) / "instance.toml";
  if (!fs::exists(toml_path, ec))
    return ValidationStatus::MissingToml;

  // 3. Try to parse instance.toml
  auto tbl = parse_instance_toml(toml_path);
  if (!tbl)
    return ValidationStatus::CorruptedToml;

  return ValidationStatus::Valid;
}

InstanceRegistry::RepairResult
InstanceRegistry::repair_missing(const std::string &name) {
  // A portable root may have reappeared or been relocated by another writer.
  // Never remove a disconnected instance without an explicit user choice.
  if (!load())
    return {};
  const auto entry = find_by_name(name);
  if (!entry || validate(*entry) != ValidationStatus::Valid)
    return {};
  return {true, false, entry->root};
}

// --- Helpers ---

std::string InstanceRegistry::now_iso8601() const {
  auto now          = std::chrono::system_clock::now();
  auto time         = std::chrono::system_clock::to_time_t(now);
  const std::tm utc = engine::utc_time(time);

  std::ostringstream ss;
  ss << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
  return ss.str();
}

std::string InstanceRegistry::sanitize_name(const std::string &name) const {
  return sanitize_directory_name(name);
}

}  // namespace engine
