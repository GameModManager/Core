#include "engine/instance/mod_state.h"

#include "engine/profile/safe_write_file.h"

#include <chrono>
#include <fstream>
#include <utility>

#include <nlohmann/json.hpp>

namespace engine {
namespace {

  bool valid_placement(const ModTrackingEntry &entry) {
    return entry.list_position >= -1 && entry.depth >= 0;
  }

  // JSON numeric conversions otherwise silently truncate or wrap.
  template <typename T>
  bool read_integer(const nlohmann::json &entry, const char *key, T &out) {
    auto it = entry.find(key);
    if (it == entry.end())
      return true;
    if (!it->is_number_integer())
      return false;
    if (it->is_number_unsigned()) {
      if (!std::in_range<T>(it->get<uint64_t>()))
        return false;
    } else if (!std::in_range<T>(it->get<int64_t>())) {
      return false;
    }
    out = it->get<T>();
    return true;
  }

}  // namespace

ModStateTracker::ModStateTracker(std::filesystem::path instance_root)
    : instance_root_(std::move(instance_root)) {}

bool ModStateTracker::load() {
  load_state_ = LoadState::Failed;
  const auto path = instance_root_ / "mod_state.json";
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory)) {
    entries_.clear();
    load_state_ = LoadState::Loaded;
    return true;
  }
  if (ec || !std::filesystem::is_regular_file(status))
    return false;

  std::ifstream in(path, std::ios::binary);
  std::string content;
  // Require a complete read. A raw NUL cannot occur in a JSON document.
  if (!std::getline(in, content, '\0') || !in.eof())
    return false;

  decltype(entries_) decoded;
  try {
    const auto j = nlohmann::json::parse(content);
    if (!j.is_object() || !j.contains("entries"))
      return false;
    if (auto v = j.find("version");
        v != j.end() && (!v->is_number_integer() || *v != 1))
      return false;

    const auto &entries = j.at("entries");
    // The existing writer serializes an empty map as null.
    if (!entries.is_object() && !entries.is_null())
      return false;
    for (const auto &[key, val] : entries.items()) {
      if (!val.is_object())
        return false;
      ModTrackingEntry e;
      if (!read_integer(val, "install_order", e.install_order) ||
          !read_integer(val, "installed_at", e.installed_at) ||
          !read_integer(val, "list_position", e.list_position) ||
          !read_integer(val, "depth", e.depth) || !valid_placement(e))
        return false;
      e.parent_separator = val.value("parent_separator", std::string());
      e.separator_color  = val.value("separator_color", std::string());
      e.collapsed        = val.value("collapsed", false);
      e.hidden           = val.value("hidden", false);
      e.disabled         = val.value("disabled", false);
      e.deploy_at_root   = val.value("deploy_at_root", false);
      if (auto hf = val.find("hidden_files"); hf != val.end()) {
        if (!hf->is_array())
          return false;
        hf->get_to(e.hidden_files);
      }
      decoded.emplace(key, std::move(e));
    }
  } catch (const nlohmann::json::exception &) {
    return false;
  }

  entries_.swap(decoded);
  load_state_ = LoadState::Loaded;
  return true;
}

bool ModStateTracker::save() const {
  // Snapshot imports may call save without loading the destination first.
  if (load_state_ == LoadState::Failed ||
      (load_state_ == LoadState::Unchecked && !ModStateTracker(instance_root_).load()))
    return false;

  nlohmann::json j;
  j["version"] = 1;

  nlohmann::json entries_obj;
  for (const auto &[key, e] : entries_) {
    if (!valid_placement(e))
      return false;
    nlohmann::json val;
    val["install_order"] = e.install_order;
    val["installed_at"]  = e.installed_at;
    val["list_position"] = e.list_position;
    if (!e.parent_separator.empty())
      val["parent_separator"] = e.parent_separator;
    val["depth"] = e.depth;
    if (!e.separator_color.empty())
      val["separator_color"] = e.separator_color;
    if (e.collapsed)
      val["collapsed"] = true;
    if (e.hidden)
      val["hidden"] = true;
    if (e.disabled)
      val["disabled"] = true;
    if (!e.hidden_files.empty())
      val["hidden_files"] = e.hidden_files;
    if (e.deploy_at_root)
      val["deploy_at_root"] = true;
    entries_obj[key] = std::move(val);
  }
  j["entries"] = std::move(entries_obj);

  try {
    return profile::safe_write_file(instance_root_ / "mod_state.json", j.dump(2) + "\n");
  } catch (const nlohmann::json::exception &) {
    return false;
  }
}

ModTrackingEntry &ModStateTracker::entry(const std::string &folder_name) {
  return entries_[folder_name];
}

const ModTrackingEntry *ModStateTracker::entry(const std::string &folder_name) const {
  auto it = entries_.find(folder_name);
  return it != entries_.end() ? &it->second : nullptr;
}

void ModStateTracker::remove(const std::string &folder_name) {
  entries_.erase(folder_name);
}

void ModStateTracker::record_install(const std::string &folder_name) {
  auto &e         = entries_[folder_name];
  e.install_order = next_install_order();
  e.installed_at  = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
}

void ModStateTracker::set_position(const std::string &folder_name, int32_t position) {
  entries_[folder_name].list_position = position;
}

void ModStateTracker::set_nesting(const std::string &folder_name,
                                  const std::string &parent_separator, int32_t depth) {
  auto &e            = entries_[folder_name];
  e.parent_separator = parent_separator;
  e.depth            = depth;
}

void ModStateTracker::set_separator_visual(const std::string &folder_name,
                                           const std::string &color, bool collapsed) {
  auto &e           = entries_[folder_name];
  e.separator_color = color;
  e.collapsed       = collapsed;
}

void ModStateTracker::set_hidden(const std::string &folder_name, bool hidden) {
  entries_[folder_name].hidden = hidden;
}

void ModStateTracker::set_disabled(const std::string &folder_name, bool disabled) {
  entries_[folder_name].disabled = disabled;
}

void ModStateTracker::set_hidden_files(const std::string &folder_name,
                                       std::vector<std::string> files) {
  entries_[folder_name].hidden_files = std::move(files);
}

void ModStateTracker::set_deploy_at_root(const std::string &folder_name, bool at_root) {
  entries_[folder_name].deploy_at_root = at_root;
}

uint32_t ModStateTracker::next_install_order() const {
  uint32_t max_order = 0;
  for (const auto &[_, e] : entries_) {
    if (e.install_order > max_order)
      max_order = e.install_order;
  }
  return max_order + 1;
}

const std::unordered_map<std::string, ModTrackingEntry> &
ModStateTracker::all_entries() const {
  return entries_;
}

void ModStateTracker::set_all_entries(
    std::unordered_map<std::string, ModTrackingEntry> entries) {
  entries_ = std::move(entries);
}

const std::filesystem::path &ModStateTracker::instance_root() const {
  return instance_root_;
}

}  // namespace engine
