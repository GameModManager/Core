#include "engine/instance/instance_lock.h"
#include "engine/instance/instance_utils.h"

#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/modpack/gmmpack/uuid.h"
#include <functional>
#include <set>
#include <sstream>

#include "engine/instance/ini_edit.h"
#include "engine/profile/profile_ini_mounts.h"
#include "engine/profile/safe_write_file.h"
#include "engine/util/fs_utils.h"
#include "engine/deploy/core.h"
#include "engine/deploy/deploy_ledger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/direct.h"
#include "engine/deploy/launch/executable_kind.h"
#include "engine/deploy/launch/launcher.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/game/saves/local_saves.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/profile/profile.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace engine {

namespace {
  fs::path instances_dir_override_;
  constexpr size_t kMaxFolderBytes = 255;

  std::string numbered_folder(const std::string &base, size_t number) {
    const auto suffix = " " + std::to_string(number);
    auto end = kMaxFolderBytes - suffix.size();
    while (end && end < base.size() &&
           (static_cast<unsigned char>(base[end]) & 0xc0) == 0x80)
      --end;
    return base.substr(0, end) + suffix;
  }
}  // namespace

std::string instance_folder_name(const std::string &display_name) {
  return Instance::to_instance_name(sanitize_directory_name(display_name));
}

fs::path default_instances_dir() {
  if (!instances_dir_override_.empty())
    return instances_dir_override_;
  return application_data_dir() / "instances";
}

void set_instances_dir_override(const fs::path &dir) {
  instances_dir_override_ = dir;
}

fs::path last_instance_file_path() {
  return application_data_dir() / "last_instance";
}

std::string read_last_instance() {
  std::ifstream f(last_instance_file_path());
  std::string name;
  if (f)
    std::getline(f, name);
  return name;
}

void write_last_instance(const std::string &name) {
  const auto file = last_instance_file_path();
  std::error_code ec;
  const auto status = fs::symlink_status(file, ec);
  if ((status.type() != fs::file_type::not_found &&
       (ec || !fs::is_regular_file(status))) ||
      name.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
      !profile::safe_write_file(file, name + "\n"))
    Logger::instance().warn("Failed to save last instance");
}

std::vector<std::string> scan_instances() {
  std::vector<std::string> result;
  std::unordered_set<std::string> seen;
  std::error_code ec;
  for (const auto &root : instance_roots()) {
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
      if (!it->is_directory(ec) ||
          !fs::is_regular_file(it->path() / "instance.toml", ec))
        continue;
      const std::string name = it->path().filename().string();
      if (seen.insert(name).second)
        result.push_back(name);
    }
  }
  return result;
}

namespace {
  std::string trimmed_text(const std::string &text) {
    auto notspace = [](unsigned char c) { return !std::isspace(c); };
    auto first = std::find_if(text.begin(), text.end(), notspace);
    auto last  = std::find_if(text.rbegin(), text.rend(), notspace).base();
    return first < last ? std::string(first, last) : std::string{};
  }

  fs::path root_key(const fs::path &path) {
    std::error_code ec;
    auto key = fs::weakly_canonical(path, ec);
    return ec ? path : key;
  }

  fs::path roots_file() {
    return default_instances_dir().parent_path() / "instance_roots.txt";
  }

  // Keep the original lines for updates, including temporarily offline roots.
  // Never publish a partial read as the new registry.
  bool load_roots(std::vector<fs::path> &roots, std::string *original = nullptr) {
    std::unordered_set<fs::path> seen;
    auto add = [&](const fs::path &path) {
      if (!path.empty() && seen.insert(root_key(path)).second)
        roots.push_back(path);
    };
    add(default_instances_dir());

    const auto file = roots_file();
    std::error_code ec;
    const auto status = fs::symlink_status(file, ec);
    if (status.type() == fs::file_type::not_found)
      return true;
    if (ec || (original && fs::is_symlink(status)) || !fs::is_regular_file(file, ec))
      return false;
    const auto size = fs::file_size(file, ec);
    if (ec)
      return false;
    std::ifstream in(file, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
      if (original) {
        original->append(line);
        if (!in.eof())
          original->push_back('\n');
      }
      if (line.find('\0') == std::string::npos)
        add(trimmed_text(line));
    }
    return in.eof() && !in.bad() && (!original || original->size() == size);
  }
}  // namespace

std::vector<fs::path> instance_roots() {
  std::vector<fs::path> roots;
  load_roots(roots);
  return roots;
}

void register_instance_root(const fs::path &root) {
  const auto line = root.string();
  if (line.empty() || line.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
      trimmed_text(line) != line)
    return;
  const auto key = root_key(root);
  if (key == root_key(default_instances_dir()))
    return;

  static std::mutex registry_mutex;
  std::lock_guard lock(registry_mutex);
  std::vector<fs::path> roots;
  std::string contents;
  if (!load_roots(roots, &contents)) {
    Logger::instance().warn("Cannot safely update instance roots");
    return;
  }
  for (const auto &existing : roots)
    if (root_key(existing) == key)
      return;
  if (!contents.empty() && contents.back() != '\n')
    contents.push_back('\n');
  if (!profile::safe_write_file(roots_file(), contents + line + "\n"))
    Logger::instance().warn("Failed to register instance root");
}

bool is_allowed_instance_root(const fs::path &root) {
  if (root.empty())
    return false;
  std::error_code ec;
  const auto key = fs::weakly_canonical(root, ec);
  if (ec)
    return false;
  for (const auto &registered : instance_roots()) {
    const auto allowed = fs::weakly_canonical(registered, ec);
    if (!ec && (key == allowed || key.parent_path() == allowed))
      return true;
  }
  return false;
}

fs::path resolve_instance_path(const std::string &name_or_path) {
  if (name_or_path.empty() || name_or_path.find('\0') != std::string::npos)
    return {};

  std::error_code ec;
  fs::path p(name_or_path);
  if (p.is_absolute()) {
    if (fs::is_regular_file(p / "instance.toml", ec))
      return p;
    return {};
  }

  // Relative lookups are folder names, never paths through another root.
  if (p.has_parent_path() || p.has_root_name() || p == "." || p == "..")
    return {};
  // Search all instance roots.
  for (const auto &root : instance_roots()) {
    auto resolved = root / name_or_path;
    if (fs::is_regular_file(resolved / "instance.toml", ec))
      return resolved;
  }
  return {};
}

std::string unique_instance_name(const std::string &display_name,
                                 const fs::path &instances_root) {
  std::string base = Instance::to_instance_name(display_name);
  if (base.empty())
    base = "New Instance";
  const auto taken = [&](const std::string &name) {
    std::error_code ec;
    // Stop suggesting suffixes on lookup errors. Creation separately
    // requires a confirmed missing entry.
    return fs::exists(fs::symlink_status(instances_root / name, ec));
  };
  if (!taken(base))
    return base;
  for (size_t i = 2;; ++i) {
    const auto candidate = numbered_folder(base, i);
    if (!taken(candidate))
      return candidate;
  }
}

std::string instance_display_name(const fs::path &instance_root) {
  if (!instance_root.empty()) {
    Instance inst = Instance::from_root(instance_root);
    if (inst.read_toml() && !inst.info().display_name.empty())
      return inst.info().display_name;
  }
  return instance_root.filename().string();
}

namespace {
  bool is_bare_instance_name(const std::string &name) {
    if (name.empty() || name == "." || name == "..")
      return false;
    fs::path p(name);
    if (p.is_absolute())
      return false;
    if (p.filename().string() != name)
      return false;
    // no separators
    for (char c : name)
      if (c == '/' || c == '\\')
        return false;
    return true;
  }
}  // namespace

bool delete_instance(const std::string &name, bool permanent) {
  if (!is_bare_instance_name(name))
    return false;
  const fs::path root = resolve_instance_path(name);
  if (root.empty())
    return false;
  // Guard: must live under an allowed root.
  if (!is_allowed_instance_root(root))
    return false;
  std::error_code ec;
  if (!fs::is_directory(fs::symlink_status(root, ec)) ||
      !fs::is_regular_file(root / "instance.toml", ec))
    return false;
  return remove_path(root, permanent);
}

std::vector<fs::path> instance_external_paths(const std::string &name) {
  std::vector<fs::path> out;
  if (!is_bare_instance_name(name))
    return out;
  const fs::path root = resolve_instance_path(name);
  if (root.empty())
    return out;
  std::error_code ec;
  if (!fs::is_regular_file(root / "instance.toml", ec))
    return out;
  Instance inst = Instance::from_root(root);
  if (!inst.read_toml())
    return out;
  const auto check = [&](InstanceKind kind) {
    fs::path p = inst.path_for(kind);
    std::error_code ec2;
    if (p.empty())
      return;
    // outside root?
    auto rel = fs::relative(p, root, ec2);
    if (ec2 || rel.empty())
      return;
    // if relative path starts with ".." it's outside
    auto it = rel.begin();
    if (it == rel.end() || it->string() != "..")
      return;  // inside or equal
    if (fs::exists(p, ec2) && !ec2)
      out.push_back(p);
  };
  check(InstanceKind::Mods);
  check(InstanceKind::Downloads);
  check(InstanceKind::Cache);
  check(InstanceKind::Profiles);
  check(InstanceKind::Overwrite);
  return out;
}

bool rename_instance_display_name(const std::string &name,
                                  const std::string &new_display_name) {
  if (!is_bare_instance_name(name))
    return false;
  const auto trimmed = trimmed_text(new_display_name);
  if (trimmed.empty())
    return false;
  const fs::path root = resolve_instance_path(name);
  if (root.empty())
    return false;
  std::error_code ec;
  if (!fs::is_regular_file(root / "instance.toml", ec))
    return false;
  Instance inst = Instance::from_root(root);
  if (!inst.read_toml())
    return false;
  inst.info().display_name = trimmed;
  return inst.write_toml();
}

Instance clone_instance(const std::string &source_name,
                        const std::string &new_display_name) {
  return clone_instance(source_name, new_display_name, {}, nullptr);
}

Instance clone_instance(const std::string &source_name,
                        const std::string &new_display_name,
                        const std::function<bool()> &cancelled, std::string *error) {
  if (error)
    error->clear();
  fs::path destination, scratch;
  std::vector<std::pair<fs::path, fs::perms>> directories;
  struct Cancelled {};
  const auto check_cancelled = [&] {
    if (cancelled && cancelled())
      throw Cancelled{};
  };
  try {
    if (!is_bare_instance_name(source_name))
      throw std::runtime_error("Invalid source instance.");
    const auto trimmed = trimmed_text(new_display_name);
    const auto folder = instance_folder_name(trimmed);
    if (!is_bare_instance_name(folder) || trimmed.find('\0') != std::string::npos)
      throw std::runtime_error("Invalid destination name.");
    const auto source = resolve_instance_path(source_name);
    if (source.empty())
      throw std::runtime_error("Cannot resolve source instance.");
    const auto root_status = fs::symlink_status(source);
    if (!fs::is_directory(root_status))
      throw std::runtime_error("Expected a regular instance directory.");
    const auto metadata_status = fs::symlink_status(source / "instance.toml");
    if (!fs::is_regular_file(metadata_status))
      throw std::runtime_error("Expected a regular instance directory and instance.toml.");
    destination = source.parent_path() / folder;
    auto table = parse_instance_toml(source / "instance.toml");
    if (!table)
      throw std::runtime_error("Cannot read source instance.toml.");
    table->insert_or_assign("name", trimmed);
    for (auto key : {"mods_dir", "downloads_dir", "cache_dir", "profiles_dir",
                     "overwrite_dir", "plugins_txt_path"})
      table->erase(key);

    // Nest the payload one level below discovery. An interrupted copy
    // leaves the requested name free until publication.
    if (!resolve_instance_path(folder).empty() ||
        fs::exists(fs::symlink_status(destination)))
      throw std::runtime_error("Destination already exists.");
    const auto wrapper =
        source.parent_path() / (".clone-" + std::to_string(std::random_device{}()));
    if (!create_private_directory(wrapper))
      throw std::runtime_error("Cannot reserve clone staging directory.");
    scratch = wrapper;
    const auto stage = scratch / "payload";
    if (!fs::create_directory(stage))
      throw std::runtime_error("Cannot create clone payload.");
    directories.emplace_back(stage, root_status.permissions());
    auto inst = Instance::from_root(stage);
    if (!profile::safe_write_file(stage / "instance.toml",
                                  serialize_instance_toml(*table)))
      throw std::runtime_error("Cannot write cloned instance.toml.");
    invalidate_instance_toml_cache(stage / "instance.toml");
    if (!inst.read_toml())
      throw std::runtime_error("Cannot read cloned instance.toml.");
    invalidate_instance_toml_cache(stage / "instance.toml");
    // Create defaults before copying links so directory creation can never
    // follow a link back into the original instance or an external folder.
    if (!inst.create_directories())
      throw std::runtime_error("Cannot create default instance directories.");

    // Copy access bits without granting setuid/setgid on newly owned files.
    constexpr auto access = fs::perms::owner_all | fs::perms::group_all |
                            fs::perms::others_all;
    fs::permissions(stage / "instance.toml", metadata_status.permissions() & access);
    std::error_code ec;
    auto available = fs::space(stage, ec).available;
    for (const auto &entry : fs::recursive_directory_iterator(source)) {
      check_cancelled();
      const auto relative = entry.path().lexically_relative(source);
      if (relative == "instance.toml")
        continue;
      const auto target = stage / relative;
      const auto status = entry.symlink_status();
      if (fs::is_symlink(status)) {
        fs::copy_symlink(entry.path(), target);
      } else if (fs::is_directory(status)) {
        fs::create_directory(target);
        directories.emplace_back(target, status.permissions());
      } else if (fs::is_regular_file(status)) {
        const auto size = entry.file_size();
        if (!ec && size > available)
          throw std::runtime_error("Insufficient space to duplicate instance.");
        if (!ec)
          available -= size;
        fs::copy_file(entry.path(), target);
        fs::permissions(target, status.permissions() & access);
      } else {
        throw std::runtime_error("Unsupported file in instance: " + relative.string());
      }
    }
    // Apply read-only modes after populating the tree, children first.
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
      check_cancelled();
      fs::permissions(it->first, it->second & (access | fs::perms::sticky_bit));
    }
    check_cancelled();

    // Publish the complete tree in one operation. A concurrent clone or
    // existing directory must never be replaced, even if it is empty.
    inst.info().root = destination;
    invalidate_instance_toml_cache(destination / "instance.toml");
    if (auto failure = rename_no_replace(stage, destination))
      throw std::system_error(failure, "Cannot publish the duplicate instance");
    fs::remove(scratch, ec);
    if (ec)
      Logger::instance().warn("Cannot remove clone staging directory: " +
                              scratch.string());
    return inst;
  } catch (const Cancelled &) {
    // Roll back silently unless cleanup itself fails.
  } catch (const std::exception &ex) {
    if (error)
      *error = ex.what();
  }

  std::error_code ec;
  const auto report_cleanup = [&](const fs::path &path) {
    if (ec && error)
      *error += " Could not clean up " + path.string() + ": " + ec.message();
  };
  if (!scratch.empty() && fs::is_directory(fs::symlink_status(scratch, ec))) {
    // A failed publication may leave read-only parents. Restore access only
    // inside our private payload, in traversal order, without following links.
    for (const auto &[path, mode] : directories) {
      if ((mode & fs::perms::owner_all) != fs::perms::owner_all &&
          fs::is_directory(fs::symlink_status(path, ec)))
        fs::permissions(path, fs::perms::owner_all,
                        fs::perm_options::add | fs::perm_options::nofollow, ec);
    }
    fs::remove_all(scratch, ec);
    report_cleanup(scratch);
  }
  return Instance::portable({});
}

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root,
                                  const std::string &display_name) {
  return create_instance_for_game(game, instances_root, display_name, {});
}

namespace {
  Instance create_reserved_instance(const DetectedGame &game,
                                    const fs::path &instances_root,
                                    const std::string &display_name,
                                    const InstanceCreationOptions &options,
                                    bool auto_number, std::string *error) {
    if (error)
      error->clear();
    auto fail = [error](const std::string &reason) {
      Logger::instance().error(reason);
      if (error)
        *error = reason;
      return Instance::portable({});
    };

    fs::path effective_root = instances_root;
    if (!options.instance_root.empty())
      effective_root = options.instance_root;
    else if (!options.parent_dir.empty())
      effective_root = options.parent_dir;

    const auto trimmed = trimmed_text(display_name);
    const auto base    = instance_folder_name(trimmed);
    if (effective_root.empty() || base.empty() || base.size() > kMaxFolderBytes ||
        trimmed.find('\0') != std::string::npos)
      return fail("Cannot create instance: invalid instance name '" + trimmed + "'");

    std::string sanitized = base;
    Instance inst = Instance::installed(sanitized, effective_root);

    inst.info().game_id      = game.game_id;
    inst.info().display_name = trimmed;
    inst.info().game_dir     = game.install_path;
    inst.info().steam_appid  = game.steam_appid;
    inst.info().game_variant = options.game_variant;
    inst.info().steam_appid  = instance_steam_appid(inst.info(), nullptr);

    // Per-folder overrides (empty = default).
    if (!options.mods_dir.empty())
      inst.set_path_override(InstanceKind::Mods, options.mods_dir);
    if (!options.downloads_dir.empty())
      inst.set_path_override(InstanceKind::Downloads, options.downloads_dir);
    if (!options.cache_dir.empty())
      inst.set_path_override(InstanceKind::Cache, options.cache_dir);
    if (!options.profiles_dir.empty())
      inst.set_path_override(InstanceKind::Profiles, options.profiles_dir);
    if (!options.overwrite_dir.empty())
      inst.set_path_override(InstanceKind::Overwrite, options.overwrite_dir);

    // Validate overrides before reserving any part of the destination.
    if (!inst.resolved_paths())
      return fail("Cannot resolve instance paths for '" + sanitized +
                  "' (check path overrides)");
    if (!auto_number && !resolve_instance_path(base).empty())
      return fail("An instance named '" + base + "' already exists");

    std::error_code ec;
    fs::create_directories(effective_root, ec);
    if (ec)
      return fail("Cannot create instances directory '" + effective_root.string() +
                  "': " + ec.message());

    // Only the creator of the leaf may initialize it. Never reuse or clean up
    // an existing directory, even when it has no instance.toml yet.
    for (size_t suffix = 2; !fs::create_directory(effective_root / sanitized, ec);
         ++suffix) {
      if (!auto_number || (ec && ec != std::errc::file_exists)) {
        const auto target = effective_root / sanitized;
        if (!ec || ec == std::errc::file_exists)
          return fail("Instance folder already exists at " + target.string());
        return fail("Cannot create instance folder " + target.string() + ": " +
                    ec.message());
      }
      sanitized = numbered_folder(base, suffix);
      inst.info().root = effective_root / sanitized;
    }

    if (!inst.create_directories())
      return fail("Cannot create instance directories under " +
                  inst.info().root.string() + " (check path overrides)");
    if (!inst.write_toml())
      return fail("Failed to write instance.toml for " + inst.toml_path().string());

    register_instance_root(effective_root);
    Logger::instance().debug("Instance created: " + sanitized + " (game=" + game.game_id +
                             ") at " + inst.info().root.string());
    return inst;
  }
}  // namespace

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root,
                                  const std::string &display_name,
                                  const InstanceCreationOptions &options,
                                  std::string *error) {
  return create_reserved_instance(game, instances_root, display_name, options, false,
                                  error);
}

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root) {
  const auto name =
      Instance::to_instance_name(game.name.empty() ? game.game_id : game.name);
  return create_reserved_instance(game, instances_root, name, {}, true, nullptr);
}

namespace {
  // A missing file permits defaults. A dangling link, inaccessible path or
  // damaged file must never silently select different deploy directories.
  std::string instance_read_error(const Instance &inst) {
    std::error_code ec;
    const auto status = fs::symlink_status(inst.toml_path(), ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory))
      return {};
    return "instance.toml could not be read (" + inst.toml_path().string() +
           "). Fix or restore the file, then launch again.";
  }
}  // namespace

DeployConfig deploy_config_for(const fs::path &instance_root, const fs::path &game_dir,
                               const GameKnowledge &knowledge,
                               const std::string &game_id) {
  DeployConfig cfg;
  cfg.game_id = game_id;
  // One instance, read once: path_for() is the instance's own resolution of
  // the per-folder overrides (including a path variable), so deploy reads
  // the same directory the mod list, installer and profile code do. The
  // previous instance_root/"mods" ignored a configured override entirely,
  // which broke any instance whose mods directory is not the default.
  Instance inst = Instance::from_root(instance_root);
  cfg.ledger_file = instance_root / ".gmm_deploy_ledger";
  if (!instance_root.empty() && !inst.read_toml()) {
    cfg.error = instance_read_error(inst);
    if (!cfg.error.empty()) {
      Logger::instance().error(cfg.error);
      return cfg;
    }
  }
  cfg.mods_dir = inst.path_for(InstanceKind::Mods);
  cfg.game_dir = game_dir;
  // Deploy-target override (Workspace-6up): instance.toml "game_mods_dir"
  // points at the game's actual mods folder when it lives outside the
  // install dir. When set it replaces both game_dir and deploy_prefix as
  // the deploy root (mod files land directly in it). When empty the
  // classic layout applies unchanged: game_dir + deploy_prefix, which is
  // also how the plugin-declared mods_subpath (Skyrim "Data", Isaac
  // "mods") is honored - deploy_prefix carries it, so no separate
  // resolution here (folding mods_subpath into the root would misplace
  // root-override mods that must land in the game root).
  cfg.game_mods_dir = inst.info().game_mods_dir;
  // Plugin-declared target (Workspace-otx): honored when the user did not
  // override. Absolute values (Isaac on macOS:
  // ~/Library/Application Support/...) and relative values (Isaac on
  // Linux/Windows "mods") both resolve through
  // resolve_plugin_game_mods_dir so a relative "mods" becomes
  // game_dir/mods - the SAME target the previous game_dir + deploy_prefix
  // "mods" layout produced, now via the explicit hook. Classic layout
  // otherwise - game_dir + deploy_prefix, which is also how the
  // plugin-declared mods_subpath (Skyrim "Data") is honored. Deliberately
  // NOT folding mods_subpath into the root here: that would misplace
  // root-override mods that must land in the game root.
  if (cfg.game_mods_dir.empty())
    cfg.game_mods_dir = resolve_plugin_game_mods_dir(game_id, game_dir, knowledge);
  cfg.deploy_prefix = knowledge.get(game_id, "deploy_prefix", "Data");
  cfg.deploy_include_mod_id =
      knowledge.get(game_id, "deploy_include_mod_id", "false") == "true";
  // Hybrid games (Isaac-style): the mods folder IS the deploy root, so
  // root_override mods must deploy into it (not one level higher into the
  // game root). When game_mods_dir is empty (plugin hook missing or
  // instance override cleared), fold deploy_prefix into game_mods_dir so
  // the deploy root is the mods folder, not the game root. This fixes the
  // "one folder too high" bug for internally managed mods.
  if (cfg.deploy_include_mod_id && cfg.game_mods_dir.empty() &&
      !cfg.deploy_prefix.empty()) {
    cfg.game_mods_dir = game_dir / cfg.deploy_prefix;
    cfg.deploy_prefix.clear();
  }
  if (!cfg.game_mods_dir.empty() && cfg.game_mods_dir == cfg.mods_dir)
    cfg.game_mods_dir.clear();  // self-referential deploy guard
  // game_mods_dir IS the mods folder - appending deploy_prefix would
  // double-nest (game_mods_dir/"mods"). Enforce what the DeployConfig
  // comment promises instead of relying on every consumer remembering.
  if (!cfg.game_mods_dir.empty())
    cfg.deploy_prefix.clear();
  cfg.disable_mechanism = disable_mechanism_for(knowledge, game_id);
  cfg.case_sensitive    = knowledge.get(game_id, "case_sensitive", "true") != "false";
  cfg.conflict_reversed = knowledge.get(game_id, "conflict_order_reversed", "") == "true";
  if (const char *cs = std::getenv("GMM_CASE_SENSITIVE"); cs)
    cfg.case_sensitive = (std::string(cs) == "1");
  // Empty game_dir -> empty backup_root (documented "caller opts out"):
  // "" / kOriginalFilesDirName would be a CWD-relative path that engine
  // file ops would happily create (Workspace-wk8).
  if (!game_dir.empty())
    cfg.backup_root = game_dir / kOriginalFilesDirName;
  return cfg;
}

bool retarget_deployed_mod(const DeployConfig &config, const fs::path &old_path,
                           const fs::path &new_path) {
  std::error_code ec;
  const auto status = fs::symlink_status(config.ledger_file, ec);
  if (status.type() == fs::file_type::not_found)
    return true;
  if (ec || !fs::is_regular_file(status))
    return false;
  auto ledger = DeployLedger::load(config.ledger_file);
  // The ledger reader tolerates partial input. Never save a truncated map
  // over records skipped because of an I/O error or an invalid line.
  std::ifstream input(config.ledger_file);
  std::string line;
  std::size_t records = 0;
  bool first = true;
  while (std::getline(input, line)) {
    if (!line.empty() && !(first && line == "#gmm-ledger\t2"))
      ++records;
    first = false;
  }
  if (input.bad() || !input.eof() || records != ledger.entries.size())
    return false;
  input.close();

  bool changed = false, complete = true;
  for (auto &[target, entry] : ledger.entries) {
    const auto relative = entry.source.lexically_normal().lexically_relative(old_path);
    if (relative.empty() || *relative.begin() == "..")
      continue;
    // Targets containing the old mod id are moved by the next full deploy.
    // Keep existing links usable in the meantime, without touching winners
    // belonging to other mods or replacing files changed outside the manager.
    if (config.deploy_include_mod_id)
      complete = false;
    const auto source = new_path / relative;
    if (config.deploy_target().empty() || !fs::is_regular_file(source, ec) ||
        DeployLedger::state_of(target, entry) != TargetState::Ours) {
      complete = false;
      continue;
    }
    const auto root = fs::canonical(config.deploy_target(), ec);
    if (ec) {
      complete = false;
      continue;
    }
    const auto parent = fs::canonical(target.parent_path(), ec);
    const auto within = parent.lexically_relative(root);
    if (ec || within.empty() || *within.begin() == "..") {
      complete = false;
      continue;
    }
    const auto type = fs::symlink_status(target, ec);
    if (ec || (!fs::is_symlink(type) && entry.kind != LedgerEntry::Kind::Copy)) {
      complete = false;
      continue;
    }
    if (fs::is_symlink(type)) {
      const auto parked = target.parent_path() / (target.filename().string() + ".gmm-rename");
      if (rename_no_replace(target, parked)) {
        complete = false;
        continue;
      }
      if (DeployLedger::state_of(parked, entry) == TargetState::Ours)
        fs::create_symlink(source, target, ec);
      else
        ec = std::make_error_code(std::errc::state_not_recoverable);
      if (ec) {
        if (rename_no_replace(parked, target))
          Logger::instance().error("Recover deployed link from " + parked.string());
        complete = false;
        continue;
      }
      if (DeployLedger::state_of(parked, entry) != TargetState::Ours ||
          !fs::remove(parked, ec))
        complete = false;
    }
    entry.source = source;
    // Legacy ledgers have no owner and rely on the original backup lookup.
    // Retarget recorded owners together with the verified source.
    if (!entry.owner.empty())
      entry.owner = new_path.filename().string();
    changed = true;
  }
  return (!changed || ledger.save(config.ledger_file)) && complete;
}

std::string effective_deploy_strategy(const fs::path &instance_root,
                                      const GameKnowledge &knowledge,
                                      const std::string &game_id) {
  if (!instance_root.empty()) {
    Instance inst = Instance::from_root(instance_root);
    if (inst.read_toml() && !inst.info().deploy_strategy.empty())
      return inst.info().deploy_strategy;
  }
  return deploy_strategy_for(knowledge, game_id);
}

std::shared_ptr<OverlayStaging> OverlayStaging::reserve(const fs::path &instance,
                                                        std::string &error) {
  std::error_code ec;
  const auto parent = fs::canonical(instance, ec) / ".gmm_staging";
  if (ec) {
    error = "Cannot resolve instance " + instance.string() + ": " + ec.message();
    return {};
  }
  const auto status = fs::symlink_status(parent, ec);
  if (status.type() == fs::file_type::not_found)
    fs::create_directory(parent, ec);
  if (ec || !fs::is_directory(fs::symlink_status(parent, ec))) {
    error = "Unsafe or inaccessible staging directory: " + parent.string();
    return {};
  }

  const auto root = parent / ("session-" + generate_uuid_v4());
  const auto marker = root / (".gmm-owner-" + generate_uuid_v4());
  if (!fs::create_directory(root, ec)) {
    error = "Cannot reserve " + root.string() +
            (ec ? ": " + ec.message() : ": already exists");
    return {};
  }
  // An empty marker lets cleanup reject a replacement directory at the same path.
  if (!fs::create_directory(marker, ec)) {
    error = "Cannot mark staging ownership. Retained " + root.string();
    return {};
  }
  auto session = std::shared_ptr<OverlayStaging>(new OverlayStaging);
  session->root_ = root;
  session->marker_ = marker;
  return session;
}

OverlayStaging::~OverlayStaging() {
  if (!retained_)
    cleanup();
  else if (!root_.empty())
    Logger::instance().warn("Game exit unconfirmed. Staging retained at " + root_.string());
}

bool OverlayStaging::cleanup() {
  if (root_.empty())
    return true;
  const auto root = std::exchange(root_, {});
  std::error_code ec;
  // Check each component before descending. remove_all unlinks staged
  // symlinks themselves and never descends into their source trees.
  if (!fs::is_directory(fs::symlink_status(root.parent_path(), ec)) ||
      !fs::is_directory(fs::symlink_status(root, ec)) ||
      !fs::is_directory(fs::symlink_status(marker_, ec))) {
    Logger::instance().error("Cannot verify ownership, retaining staging: " +
                             root.string());
    return false;
  }
  fs::remove_all(root, ec);
  if (ec)
    Logger::instance().error("Could not clean staging " + root.string() + ": " +
                             ec.message());
  return !ec;
}

LaunchParams prepare_launch_params(const std::filesystem::path &instance_root,
                                   const std::filesystem::path &game_dir,
                                   const std::filesystem::path &executable,
                                   const GameKnowledge &knowledge,
                                   const std::string &game_id, uint32_t steam_appid,
                                   bool is_windows_exe) {
  LaunchPrepRequest req;
  req.instance_root  = instance_root;
  req.game_dir       = game_dir;
  req.executable     = executable;
  req.knowledge      = knowledge;
  req.game_id        = game_id;
  req.steam_appid    = steam_appid;
  req.is_windows_exe = is_windows_exe;
  return prepare_launch_params(req);
}

LaunchArguments parse_launch_arguments(const std::string &args) {
  // POSIX shell word rules, minus expansion: whitespace separates words;
  // '...' is literal; inside "..." only \" and \\ are escapes and every other
  // backslash is kept, so Windows paths ("C:\Games\Mods\x") survive intact;
  // outside quotes a backslash escapes the next character only when that is a
  // space or quote (a bare C:\Games\x stays as written). Quoted segments can
  // abut plain text (--dir="a b"), and an explicit "" is an empty argument.
  std::vector<std::string> out;
  std::string token;
  bool in_token = false;
  const size_t n = args.size();
  for (size_t i = 0; i < n;) {
    const char c = args[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (in_token) {
        out.push_back(std::move(token));
        token.clear();
        in_token = false;
      }
      ++i;
    } else if (c == '\'') {
      in_token = true;
      ++i;
      while (i < n && args[i] != '\'')
        token += args[i++];
      if (i == n)
        return {{}, "Unmatched single quote in launch arguments."};
      ++i;
    } else if (c == '"') {
      in_token = true;
      ++i;
      while (i < n && args[i] != '"') {
        if (args[i] == '\\' && i + 1 < n && (args[i + 1] == '"' || args[i + 1] == '\\'))
          ++i;
        token += args[i++];
      }
      if (i == n)
        return {{}, "Unmatched double quote in launch arguments."};
      ++i;
    } else if (c == '\\' && i + 1 < n &&
               (std::isspace(static_cast<unsigned char>(args[i + 1])) ||
                args[i + 1] == '"' || args[i + 1] == '\'')) {
      in_token = true;
      token += args[i + 1];
      i += 2;
    } else {
      in_token = true;
      token += c;
      ++i;
    }
  }
  if (in_token)
    out.push_back(std::move(token));
  return {std::move(out), {}};
}

std::vector<std::string> split_launch_arguments(const std::string &args) {
  auto parsed = parse_launch_arguments(args);
  if (!parsed.error.empty())
    Logger::instance().error(parsed.error);
  return std::move(parsed.values);
}

fs::path resolve_launch_cwd(const fs::path &game_dir, const std::string &start_in) {
  if (start_in.empty())
    return {};
  fs::path p(start_in);
  if (!p.is_absolute())
    p = game_dir / p;
  return p;
}

namespace {
  // Single code-point lowercase fold. ASCII and Latin-1 (covers the umlaut-dir
  // case) fold via range arithmetic independent of the process locale;
  // anything else goes through towlower (locale-dependent, best effort).
  char32_t fold_code_point(char32_t cp) {
    if (cp >= U'A' && cp <= U'Z')
      return cp + (U'a' - U'A');
    if (cp >= U'\u00c0' && cp <= U'\u00de' && cp != U'\u00d7')
      return cp + 32;
    const wint_t lowered = std::towlower(static_cast<wint_t>(cp));
    return (lowered == WEOF) ? cp : static_cast<char32_t>(lowered);
  }

  // UTF-8-aware lowercase fold matching the GUI QString::toLower matching
  // semantics for lookup purposes: decodes to code points, folds each, and
  // re-encodes. Invalid UTF-8 bytes pass through unchanged so lookups never
  // fail to compare.
  std::string utf8_lower(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      char32_t cp           = 0;
      size_t len            = 0;
      if (c < 0x80) {
        cp  = c;
        len = 1;
      } else if ((c & 0xE0) == 0xC0) {
        cp  = c & 0x1F;
        len = 2;
      } else if ((c & 0xF0) == 0xE0) {
        cp  = c & 0x0F;
        len = 3;
      } else if ((c & 0xF8) == 0xF0) {
        cp  = c & 0x07;
        len = 4;
      } else {
        out += s[i++];
        continue;
      }
      if (i + len > s.size()) {
        out.append(s.substr(i));
        break;
      }
      bool ok = true;
      for (size_t k = 1; k < len; ++k) {
        const unsigned char d = static_cast<unsigned char>(s[i + k]);
        if ((d & 0xC0) != 0x80) {
          ok = false;
          break;
        }
        cp = (cp << 6) | (d & 0x3F);
      }
      if (!ok) {
        out += s[i++];
        continue;
      }
      cp = fold_code_point(cp);
      if (cp < 0x80) {
        out += static_cast<char>(cp);
      } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
      } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
      } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
      }
      i += len;
    }
    return out;
  }
}  // namespace

uint32_t instance_steam_appid(const Instance::Info &info,
                              const GameKnowledge *knowledge) {
  const auto variant = utf8_lower(info.game_variant);
  if (variant == "epic" || variant == "gog")
    return 0;
  if (info.steam_appid || !knowledge || (!variant.empty() && variant != "steam"))
    return info.steam_appid;
  const auto id = knowledge->get(info.game_id, "steam_appid", "");
  if (id.empty())
    return 0;
  try {
    return static_cast<uint32_t>(std::stoul(id));
  } catch (...) {
    return 0;
  }
}

ExecutableLaunchConfig lookup_executable_launch_config(const fs::path &instance_root,
                                                       const fs::path &game_dir,
                                                       const fs::path &executable) {
  ExecutableLaunchConfig none;
  if (instance_root.empty() || game_dir.empty() || executable.empty())
    return none;

  // The CLI joins --exe to the canonical game directory. A deployed
  // executable can itself be a link into a mod outside that directory.
  std::error_code ec;
  const auto base = fs::weakly_canonical(game_dir, ec);
  if (ec || base.empty() || !executable.has_filename())
    return none;
  const auto parent = fs::weakly_canonical(executable.parent_path(), ec);
  if (ec || executable.filename() == "." || executable.filename() == "..")
    return none;
  const auto rel = (parent / executable.filename()).lexically_relative(base);
  if (rel.empty() || *rel.begin() == "..")
    return none;
  const auto logical = rel.generic_string();
  const auto folded = utf8_lower(logical);

  auto tbl = parse_instance_toml(instance_root / "instance.toml");
  if (!tbl)
    return none;
  auto arr = (*tbl)["executables"].as_array();
  if (!arr)
    return none;
  const toml::table *entry = nullptr;
  size_t matches = 0;
  for (const auto &elem : *arr) {
    const auto *candidate = elem.as_table();
    const auto path = candidate ? (*candidate)["path"].value<std::string>()
                                : elem.value<std::string>();
    if (!path)
      continue;
    if (*path == logical) {
      entry = candidate;
      matches = 1;
      break;
    }
    if (utf8_lower(*path) == folded) {
      entry = candidate;
      ++matches;
    }
  }
  if (!entry || matches != 1)
    return none;

  ExecutableLaunchConfig found;
  found.found = true;
  if (auto args = (*entry)["args"].value<std::string>()) {
    auto parsed = parse_launch_arguments(*args);
    found.args = std::move(parsed.values);
    found.argument_error = std::move(parsed.error);
  }
  if (auto *env = (*entry)["env"].as_array()) {
    for (const auto &v : *env) {
      if (auto value = v.value<std::string>())
        found.environment.push_back(*value);
    }
  }
  if (auto cwd = (*entry)["cwd"].value<std::string>())
    found.cwd = resolve_launch_cwd(game_dir, *cwd);
  return found;
}

namespace {
// "\n\n<target>: <reason>" for the first failures of the deploy that just
// ran (the full list is in the log), so the launch-blocked dialog names the
// files instead of leaving the user to guess.
std::string deploy_failure_details() {
  const auto failures = last_deploy_failures();
  if (failures.empty())
    return {};
  constexpr size_t kShown = 20;
  std::string out = "\n\n";
  size_t n        = 0;
  for (const auto &f : failures) {
    if (n++ == kShown) {
      out += "... and " + std::to_string(failures.size() - kShown) +
             " more (see the log).";
      break;
    }
    out += f.target.string() + ": " + f.reason + "\n";
  }
  return out;
}
}  // namespace

namespace {
bool safe_ini_subpath(const std::string &name) {
  if (name.empty() || name.find_first_of("\\:", 0) != std::string::npos ||
      name.find('\0') != std::string::npos)
    return false;
  const auto path = path_from_utf8(name);
  if (path.has_root_path())
    return false;
  for (const auto &part : path)
    if (part.empty() || part == "." || part == "..")
      return false;
  return true;
}

ArchiveInvalidationResult edit_archive_flag(std::string &bytes, bool active) {
  const auto result = edit_ini_value(
      bytes, "Archive", "bInvalidateOlderFiles",
      [&](std::string_view v) -> std::optional<std::string> {
        if (v != "0" && v != "1")
          return std::nullopt;
        return std::string(active ? "1" : "0");
      });
  return {result.supported, result.error};
}
}  // namespace

static fs::path launch_mygames_dir(const std::string &game_id, const GameKnowledge &knowledge,
                                   const Platform *platform, bool is_windows_exe,
                                   const std::optional<fs::path> &compat_data) {
  if (!compat_data)
    return resolve_mygames_dir(game_id, knowledge, platform, is_windows_exe);
  if (!platform || !compat_data->is_absolute())
    return {};
  const auto documents = platform->documents_for_prefix(*compat_data);
  const auto parent = mygames_parent_for(knowledge, game_id);
  const auto leaf = mygames_leaf_for(knowledge, game_id, "");
  if (documents.empty() || !safe_ini_subpath(parent) || !safe_ini_subpath(leaf))
    return {};
  return documents / parent / leaf;
}

namespace {
// Locate the game's registered INI for the selected profile (the profile's own
// copy with local settings, else the one in My Games), read it safely, apply
// `edit`, and write it back atomically when `apply` is set. Shared by archive
// invalidation and the archive list so both go through the same checks.
ArchiveInvalidationResult edit_registered_ini(
    const profile::ProfileManager &selected, const std::string &game_id,
    const std::string &registered_ini_file, const GameKnowledge &knowledge,
    const Platform *platform, bool is_windows_exe, bool apply,
    const std::optional<fs::path> &compat_data,
    const std::function<ArchiveInvalidationResult(std::string &)> &edit) {
  std::error_code ec;
  const auto name = toLower(registered_ini_file);
  if (!safe_ini_subpath(name) || name.find('/') != std::string::npos ||
      !name.ends_with(".ini") || name == "settings.ini" || name == "initweaks.ini" ||
      name == "savepath.ini" || name.ends_with(".gmm-savepath.ini"))
    return {false, "Unsafe registered archive INI name."};

  auto dir = selected.directory();
  if (!selected.local_settings()) {
    if (!platform)
      return {};
    const bool proton = is_windows_exe && platform->platform_name() != "windows";
    const auto leaf = mygames_leaf_for(knowledge, game_id,
                                       proton ? "" : platform->platform_name());
    if (leaf.empty())
      return {};
    if (!safe_ini_subpath(leaf) ||
        (proton && !safe_ini_subpath(mygames_parent_for(knowledge, game_id))))
      return {false, "Unsafe registered game directory."};
    dir = launch_mygames_dir(game_id, knowledge, platform, is_windows_exe, compat_data);
  }
  if (dir.empty())
    return {};
  fs::path parent = dir.root_path();
  if (!dir.is_absolute())
    return {false, "Archive INI requires an absolute directory."};
  for (const auto &part : dir.relative_path()) {
    if (part == "..")
      return {false, "Unsafe archive INI directory."};
    parent /= part;
    const auto status = fs::symlink_status(parent, ec);
    if (ec == std::errc::no_such_file_or_directory)
      return {};
    if (ec || !fs::is_directory(status))
      return {false, "Cannot safely access archive INI directory " + parent.string()};
  }
  fs::path target;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (toLower(path_to_utf8(it->path().filename())) != name)
      continue;
    if (!target.empty())
      return {false, "Ambiguous registered archive INI in " + dir.string()};
    target = it->path();
  }
  if (ec)
    return {false, "Cannot inspect archive INI directory " + dir.string()};
  if (target.empty())
    return {};
  const auto regular = [&]() {
    return fs::canonical(dir, ec) == dir.lexically_normal() && !ec &&
           fs::is_regular_file(fs::symlink_status(target, ec)) && !ec &&
           fs::hard_link_count(target, ec) == 1 && !ec;
  };
  const auto read = [&](std::string &bytes) {
    if (!regular())
      return false;
    std::ifstream in(target, std::ios::binary);
    char buffer[8192];
    while (in) {
      in.read(buffer, sizeof(buffer));
      bytes.append(buffer, static_cast<size_t>(in.gcount()));
      if (bytes.size() > 16 * 1024 * 1024)
        return false;
    }
    return in.eof() && !in.bad();
  };
  std::string original;
  if (!read(original))
    return {false, "Cannot safely read archive INI " + target.string()};
  auto updated = original;
  auto result = edit(updated);
  if (apply && result.supported && updated != original) {
    std::string current;
    if (!read(current) || current != original || !regular() ||
        !profile::safe_write_file(target, updated))
      return {true, "Cannot update archive invalidation in " + target.string()};
  }
  return result;
}
}  // namespace

ArchiveInvalidationResult archive_invalidation(
    const profile::ProfileManager &selected, const std::string &game_id,
    const GameKnowledge &knowledge, const Platform *platform, bool is_windows_exe,
    bool apply, const std::optional<fs::path> &compat_data) {
  if (game_id.empty())
    return {};
  const auto feature = std::dynamic_pointer_cast<const LocalSavegamesFeature>(
      Game::Features::Registry::instance().resolve(game_id, LocalSavegamesFeature::type_key()));
  if (!feature || feature->ini_file().empty())
    return {};
  if (!selected.settings_readable())
    return {false, "Cannot read archive invalidation preference."};
  const auto preference = selected.archive_invalidation_preference();
  if (!preference)
    return {};
  std::error_code ec;
  const auto settings = fs::symlink_status(selected.settings_path(), ec);
  if (ec == std::errc::no_such_file_or_directory || settings.type() == fs::file_type::not_found)
    return {};
  if (ec || !fs::is_regular_file(settings))
    return {false, "Cannot verify profile settings for archive invalidation."};
  return edit_registered_ini(selected, game_id, feature->ini_file(), knowledge, platform,
                             is_windows_exe, apply, compat_data,
                             [&](std::string &bytes) { return edit_archive_flag(bytes, *preference); });
}

ArchiveInvalidationResult apply_archive_list(
    const profile::ProfileManager &selected, const std::string &game_id,
    const GameKnowledge &knowledge, const Platform *platform, bool is_windows_exe,
    bool apply, const std::optional<fs::path> &compat_data) {
  if (game_id.empty())
    return {};
  const auto &registry = Game::Features::Registry::instance();
  const auto ini = std::dynamic_pointer_cast<const LocalSavegamesFeature>(
      registry.resolve(game_id, LocalSavegamesFeature::type_key()));
  const auto archives = std::dynamic_pointer_cast<const DataArchivesFeature>(
      registry.resolve(game_id, DataArchivesFeature::type_key()));
  if (!archives || archives->list_key().empty())
    return {};
  const std::string ini_file = !archives->ini_file().empty() ? archives->ini_file()
                               : ini                         ? ini->ini_file()
                                                             : std::string();
  if (ini_file.empty())
    return {};
  const auto listed = selected.read_archives();
  if (listed.empty())
    return {};
  return edit_registered_ini(
      selected, game_id, ini_file, knowledge, platform, is_windows_exe, apply,
      compat_data, [&](std::string &bytes) {
        // Keep what the game's INI already lists (the vanilla archives) and add
        // the profile's archives after it, once each, in profile order.
        const auto result = edit_ini_value(
            bytes, archives->list_section(), archives->list_key(),
            [&](std::string_view current) -> std::optional<std::string> {
              std::string value(current);
              std::set<std::string> seen;
              std::stringstream existing{std::string(current)};
              for (std::string item; std::getline(existing, item, ',');) {
                const auto first = item.find_first_not_of(" \t");
                if (first != std::string::npos)
                  seen.insert(toLower(item.substr(first, item.find_last_not_of(" \t") - first + 1)));
              }
              for (const auto &name : listed) {
                if (name.empty() || name.find_first_of(",\r\n") != std::string::npos ||
                    !seen.insert(toLower(name)).second)
                  continue;
                value += (value.empty() ? "" : ", ") + name;
              }
              return value;
            });
        return ArchiveInvalidationResult{result.supported, result.error};
      });
}

LaunchParams prepare_launch_params(const LaunchPrepRequest &req,
                                   const DeployProgressFn &progress) {
  LaunchParams params;
  params.instance_root  = req.instance_root;
  params.executable     = req.executable;
  params.game_dir       = req.game_dir;
  params.steam_appid    = req.steam_appid;
  params.is_windows_exe = req.is_windows_exe;
  params.environment    = req.environment;
  params.args           = req.args;
  params.cwd            = req.cwd;
  params.elevation      = req.elevation;

  if (requires_windows_handler(req.executable)) {
    params.launch_blocked = true;
    params.launch_block_reason =
        "Windows installers (.msi) and shortcuts (.lnk) cannot be launched directly. "
        "Select the program executable instead.";
    return params;
  }

  // Per-instance Proton runner override (empty = automatic). Read from
  // instance.toml so every launch path (GUI + CLI) honors the selection.
  Instance inst = Instance::from_root(req.instance_root);
  const bool toml_read = inst.read_toml();
  if (!toml_read)
    params.launch_block_reason = instance_read_error(inst);
  if (!req.argument_error.empty())
    params.launch_block_reason = req.argument_error;
  if (!params.launch_block_reason.empty()) {
    params.launch_blocked = true;
    Logger::instance().error("prepare_launch_params: " + params.launch_block_reason);
    return params;
  }

  // Everything below deploys and stages into the instance. Hold the
  // per-instance lock until this function returns so a second process (the
  // GUI, a headless launch, --multiple) cannot rewrite the ledger meanwhile.
  // The wait covers a deploy that is just finishing; a longer one is refused
  // with a clear reason instead of interleaving.
  std::string busy_reason;
  auto instance_lock = InstanceLock::acquire(req.instance_root, 5000, &busy_reason);
  if (!instance_lock) {
    params.launch_blocked      = true;
    params.launch_block_reason = busy_reason;
    Logger::instance().error("prepare_launch_params: " + busy_reason);
    return params;
  }
  if (toml_read) {
    params.proton_runner = inst.info().proton_runner;
    Logger::instance().debug("prepare_launch_params: instance.toml proton_runner='" +
                             params.proton_runner + "'");

    // Instance-wide environment applies to every executable. Per-executable
    // entries win on a per-key basis: add the instance entries that were not
    // overridden first, then the executable's own list last so apply_launch_env
    // (which uses overwrite=1) ends with the user's choice.
    if (!inst.info().environment.empty()) {
      std::unordered_set<std::string> overridden;
      for (const auto &entry : req.environment) {
        const auto eq = entry.find('=');
        if (eq != std::string::npos && eq != 0)
          overridden.insert(entry.substr(0, eq));
      }
      std::vector<std::string> merged;
      merged.reserve(inst.info().environment.size() + req.environment.size());
      for (const auto &entry : inst.info().environment) {
        const auto eq = entry.find('=');
        if (eq == std::string::npos || eq == 0 || overridden.count(entry.substr(0, eq)))
          continue;
        merged.push_back(entry);
      }
      for (const auto &entry : req.environment)
        merged.push_back(entry);
      params.environment = std::move(merged);
    }
  }

  // Validate inputs
  std::error_code ec;
  if (!fs::is_directory(req.game_dir, ec)) {
    params.launch_blocked      = true;
    params.launch_block_reason = "The game directory does not exist: " +
                                 req.game_dir.string();
    Logger::instance().error("prepare_launch_params: " + params.launch_block_reason);
    return params;
  }

  // Freeze the effective launch prefix after merging overrides, before any
  // deploy, INI or plugin writes. Never probe a different prefix as fallback.
  if (req.is_windows_exe && req.platform)
    params.compat_data =
        req.platform->launch_proton_prefix(req.steam_appid, params.environment);
  if (params.compat_data &&
      (!params.compat_data->is_absolute() ||
       params.compat_data->native().find(fs::path::value_type{}) != fs::path::string_type::npos ||
       !fs::is_directory(*params.compat_data, ec))) {
    params.launch_blocked = true;
    params.launch_block_reason =
        "Cannot locate the Proton compatibility directory. Check STEAM_COMPAT_DATA_PATH "
        "or run the game once through Steam.";
    return params;
  }

  params.overwrite_dir = req.overwrite_dir.empty() ? inst.path_for(InstanceKind::Overwrite)
                                                   : req.overwrite_dir;
  fs::create_directories(params.overwrite_dir, ec);
  if (ec) {
    params.launch_blocked = true;
    params.launch_block_reason = "Cannot create Overwrite directory: " +
                                 params.overwrite_dir.string() + " (" + ec.message() + ")";
    return params;
  }

  // Per-game deploy strategy: symlink (default) deploys mods straight into
  // game_dir and launches plain; overlayfs (explicit opt-in per game) deploys
  // into the session-wiped staging dir and launches sandboxed. A per-instance
  // "deploy_strategy" override in instance.toml (set from the UI's Deploy
  // Management selector) wins over the knowledge default. "direct" is the
  // lifecycle-object form of the symlink default: same on-disk result, but
  // routed through Deploy::Direct so deploy_all/undeploy/sync are
  // first-class.
  const std::string deploy_strategy_name =
      effective_deploy_strategy(req.instance_root, req.knowledge, req.game_id);
  const bool use_overlay       = (deploy_strategy_name == kDeployStrategyOverlayFs);
  const bool use_direct        = (deploy_strategy_name == kDeployStrategyDirect);
  params.use_overlay           = use_overlay;
  if (req.local_saves_enabled && (!req.is_windows_exe || !use_overlay || !req.platform)) {
    params.launch_blocked = true;
    params.launch_block_reason =
        "Local saves require a Windows executable, OverlayFS and platform support. "
        "Check the launch settings or disable local saves for this profile.";
    return params;
  }
  if (use_overlay && ec) {
    params.launch_blocked = true;
    params.launch_block_reason = "Could not create the OverlayFS overwrite directory " +
                                  params.overwrite_dir.string() + ": " + ec.message();
    return params;
  }
  if (use_overlay && !Deploy::Core::overlay_supported(params.overwrite_dir)) {
    params.launch_blocked      = true;
    params.launch_block_reason = "OverlayFS is unavailable. Enable direct deploy or "
                                 "choose a supported launch strategy.";
    return params;
  }

  const auto folder = req.knowledge.get(req.game_id, "localappdata_folder", "");
  auto target = inst.info().plugins_txt_path;
  if (target.empty() && !folder.empty()) {
    if (params.compat_data) {
      const auto base = req.platform->local_appdata_for_prefix(*params.compat_data);
      if (!base.empty() && safe_ini_subpath(folder))
        target = base / folder / "Plugins.txt";
    } else {
      target = PluginDb::Database::resolve_plugins_txt_target(
          req.knowledge, req.game_id, req.steam_appid, req.platform, {});
    }
  }
  if (target.empty() && !folder.empty()) {
    params.launch_blocked = true;
    params.launch_block_reason =
        "Cannot locate Plugins.txt. Check the Steam AppID and initialize the Proton "
        "prefix by running the game once through Steam, then retry launch to sync "
        "plugins. Alternatively, configure an explicit Plugins.txt path.";
    return params;
  }

  LocalSavesConfig saves;
  auto dir = req.profile_dir;
  bool enabled = req.local_saves_enabled;
  const bool registered_ini = !req.game_id.empty() &&
      Game::Features::Registry::instance().resolve(req.game_id,
                                                   LocalSavegamesFeature::type_key());
  if (req.is_windows_exe || registered_ini) {
    if (dir.empty()) {
      auto name = req.profile_name.empty() ? inst.info().active_profile : req.profile_name;
      if (name.empty())
        name = PluginDb::Database::kDefaultProfile;
      if (!profile::is_valid_profile_name(name) || fs::path(name).has_root_path()) {
        params.launch_blocked = true;
        params.launch_block_reason = "Invalid launch profile name.";
        return params;
      }
      dir = inst.path_for(InstanceKind::Profiles) / name;
    }
    if (req.profile_dir.empty() && req.is_windows_exe) {
      const profile::ProfileManager selected(dir);
      if (!selected.settings_readable()) {
        params.launch_blocked = true;
        params.launch_block_reason = "Cannot read profile settings: " + dir.string();
        return params;
      }
      enabled = enabled || selected.local_saves();
    }
  }
  if (req.is_windows_exe) {
    const auto feature =
        Game::Features::Registry::instance().resolve_feature<LocalSavegamesFeature>(
            req.game_id);
    if (enabled && (!use_overlay || !feature || !req.platform)) {
      params.launch_blocked = true;
      params.launch_block_reason =
          "Local saves require OverlayFS and a supported game. Select OverlayFS "
          "or disable local saves for this profile.";
      return params;
    }
    if (feature && req.platform) {
      const auto mygames =
          launch_mygames_dir(req.game_id, req.knowledge, req.platform, true, params.compat_data);
      saves = resolve_profile_saves(mygames, dir, feature->ini_file(), enabled);
      if (enabled && (!saves.enabled || !fs::is_directory(dir, ec))) {
        params.launch_blocked = true;
        params.launch_block_reason =
            "Cannot locate the selected profile or game INI for local saves.";
        return params;
      }
    }
  }

  // Deploy parameters are gathered once via deploy_config_for so the
  // launch-time deploy and the UI's "Deploy management" actions use the exact
  // same values (knowledge keys + GMM_CASE_SENSITIVE override included).
  const DeployConfig deploy_cfg =
      deploy_config_for(req.instance_root, req.game_dir, req.knowledge, req.game_id);

  if (!deploy_cfg.error.empty()) {
    params.launch_blocked = true;
    params.launch_block_reason = deploy_cfg.error;
    return params;
  }

  // The engine deploy is synchronous: it returns only once the deploy tree
  // is fully populated, so every launch path chains launch on this return
  // (the GUI via a worker thread's completion signal, the CLI by plain
  // blocking).
  bool deployed = false;
  if (use_overlay) {
    // The lowerdir mirrors game_dir. Move the deploy root itself for an
    // explicit target: rootOverride mods bypass deploy_prefix.
    const fs::path prefix(deploy_cfg.deploy_prefix);
    if (prefix.has_root_path() ||
        std::find(prefix.begin(), prefix.end(), "..") != prefix.end()) {
      params.launch_blocked = true;
      params.launch_block_reason = "Unsafe overlay deployment prefix: " + prefix.string();
      Logger::instance().error(params.launch_block_reason);
      return params;
    }
    fs::path relative;
    if (!deploy_cfg.game_mods_dir.empty()) {
      relative = fs::relative(deploy_cfg.deploy_target(), req.game_dir, ec);
      if (ec || relative.empty() || relative.has_root_path() ||
          *relative.begin() == "..") {
        params.launch_blocked = true;
        params.launch_block_reason =
            "OverlayFS requires a deployment target inside the game directory. "
            "Use direct deploy for " + deploy_cfg.deploy_target().string();
        Logger::instance().error(params.launch_block_reason);
        return params;
      }
    }
    params.overlay_staging =
        OverlayStaging::reserve(req.instance_root, params.launch_block_reason);
    if (!params.overlay_staging) {
      params.launch_blocked = true;
      Logger::instance().error(params.launch_block_reason);
      return params;
    }
    const auto &staging_dir = params.overlay_staging->root();
    auto staging_target = staging_dir;
    for (const auto &part : relative) {
      if (part == ".")
        continue;
      staging_target /= part;
      if (!fs::create_directory(staging_target, ec)) {
        params.launch_blocked = true;
        params.launch_block_reason = "Cannot reserve staging target " +
                                     staging_target.string() +
                                     (ec ? ": " + ec.message() : ": already exists");
        Logger::instance().error(params.launch_block_reason);
        return params;
      }
    }
    deployed = deploy_all_enabled_mods_parallel(
        deploy_cfg.mods_dir, staging_target, deploy_cfg.deploy_prefix,
        deploy_cfg.deploy_include_mod_id, deploy_cfg.disable_mechanism,
        deploy_cfg.case_sensitive, 0, progress, deploy_cfg.conflict_reversed, req.game_id);
    if (!deployed) {
      Logger::instance().warn("Some mods failed to deploy to staging");
      params.launch_blocked = true;
      params.launch_block_reason =
          "One or more mods failed to deploy to the staging view." +
          deploy_failure_details();
    }
    params.extra_lowerdirs.push_back(staging_dir);
    Logger::instance().debug("Launch: OverlayFS staging at " + staging_dir.string());
  } else if (use_direct) {
    // "direct" strategy: the lifecycle-object form of the symlink
    // default. Deploy::Direct owns the same DeployConfig values and
    // wraps deploy_all_enabled_mods_direct, so the on-disk result is
    // identical to the symlink path below - but the strategy object is
    // what resolves the name, keeping the launch path and the UI's
    // deploy-management actions on the same class.
    Deploy::Direct::Config cfg;
    cfg.mods_dir              = deploy_cfg.mods_dir;
    cfg.game_dir              = deploy_cfg.deploy_target();
    cfg.deploy_prefix         = deploy_cfg.deploy_prefix;
    cfg.deploy_include_mod_id = deploy_cfg.deploy_include_mod_id;
    cfg.disable_mechanism     = deploy_cfg.disable_mechanism;
    cfg.case_sensitive        = deploy_cfg.case_sensitive;
    cfg.conflict_reversed     = deploy_cfg.conflict_reversed;
    cfg.game_id               = req.game_id;
    cfg.ledger_file           = deploy_cfg.ledger_file;
    cfg.backup_root           = deploy_cfg.backup_root;
    Deploy::Direct strategy(std::move(cfg));
    deployed = strategy.deploy_all(progress);
    if (!deployed) {
      Logger::instance().warn("Some mods failed to deploy into game_dir");
      params.launch_blocked = true;
      params.launch_block_reason =
          "One or more mods failed to deploy into the game directory." +
          deploy_failure_details();
    }
    Logger::instance().debug("Launch: direct deploy into " +
                             deploy_cfg.deploy_target().string());
  } else {
    // Direct-symlink mode: deploy into game_dir. The ledger persists at
    // the instance root (outside the session-wiped .gmm_staging), so a
    // conflict-resolution owner change across sessions is detected and
    // only the changed winners are touched (O(Δ) redeploy). Originals the
    // deploy displaces are parked in <game_dir>/Original_Files, never
    // deleted.
    deployed = deploy_all_enabled_mods_direct(
        deploy_cfg.mods_dir, deploy_cfg.deploy_target(), deploy_cfg.deploy_prefix,
        deploy_cfg.deploy_include_mod_id, deploy_cfg.disable_mechanism,
        deploy_cfg.case_sensitive, deploy_cfg.ledger_file, deploy_cfg.backup_root, 0,
        progress, deploy_cfg.conflict_reversed, req.game_id);
    if (!deployed) {
      Logger::instance().warn("Some mods failed to deploy into game_dir");
      params.launch_blocked = true;
      params.launch_block_reason =
          "One or more mods failed to deploy into the game directory." +
          deploy_failure_details();
    }
    Logger::instance().debug("Launch: direct-symlink deploy into " +
                             deploy_cfg.deploy_target().string());
  }

  // Profile-specific game INIs: the game reads the profile's copies, the real
  // My Games files stay as they are.
  if (use_overlay && req.platform && !dir.empty()) {
    const profile::ProfileManager selected(dir);
    if (selected.local_settings()) {
      const auto mygames = launch_mygames_dir(req.game_id, req.knowledge, req.platform,
                                              req.is_windows_exe, params.compat_data);
      std::string ini_error;
      if (!profile::profile_ini_mounts(dir, mygames, params.bind_mounts, ini_error)) {
        params.launch_blocked      = true;
        params.launch_block_reason = ini_error + params.rollback_local_saves();
        return params;
      }
    }
  }

  // Apply before local saves so that its read/modify/write sees the new flag.
  if (!params.launch_blocked && registered_ini) {
    const profile::ProfileManager selected(dir);
    const auto result = archive_invalidation(selected, req.game_id, req.knowledge,
                                             req.platform, req.is_windows_exe, true,
                                             params.compat_data);
    if (!result.error.empty()) {
      params.launch_blocked = true;
      params.launch_block_reason = result.error;
      return params;
    }
    if (!result.supported && selected.automatic_archive_invalidation())
      Logger::instance().warn("Archive invalidation unavailable for " + req.game_id);
    const auto list = apply_archive_list(selected, req.game_id, req.knowledge, req.platform,
                                         req.is_windows_exe, true, params.compat_data);
    if (!list.error.empty()) {
      params.launch_blocked = true;
      params.launch_block_reason = list.error;
      return params;
    }
  }

  if (!params.launch_blocked && !saves.ini_path.empty()) {
    std::string recovery;
    if (prepare_local_saves(saves, req.instance_root, recovery, &params.save_redirect) ==
        LocalSavesResult::Error) {
      params.launch_blocked = true;
      params.launch_block_reason = "Could not prepare save directories or update " +
                                   saves.ini_path.string() + " for profile " +
                                   saves.profile_saves_dir.parent_path().string();
      if (!recovery.empty())
        params.launch_block_reason = recovery;
      return params;
    }
    // Even an unchanged INI needs a fresh bind in this launch namespace.
    const auto mount = local_saves_mount(saves);
    if (!mount.first.empty() && !mount.second.empty())
      params.bind_mounts.push_back({mount.first, mount.second});
  }

  if (params.launch_blocked || !req.plugin_settings || target.empty())
    return params;

  auto order = std::make_shared<PluginDb::LaunchOrder>();
  order->target = target;
  order->game_id = req.game_id;
  order->profile = req.plugin_profile.empty() ? inst.info().active_profile
                                              : req.plugin_profile;
  if (order->profile.empty())
    order->profile = PluginDb::Database::kDefaultProfile;
  if (!order->prepare(inst, req.game_dir, *req.plugin_settings,
                      params.launch_block_reason)) {
    params.launch_blocked = true;
    params.launch_block_reason += params.rollback_local_saves();
  } else {
    // Overlay launches serve the profile's Plugins.txt through a bind mount
    // so the real prefix file is untouched.
    if (use_overlay) {
      order->bind_source = inst.path_for(InstanceKind::Profiles) / order->profile /
                           ".gmm_game_plugins.txt";
      params.bind_mounts.push_back({order->bind_source, target});
    }
    params.plugin_order = std::move(order);
  }
  return params;
}

}  // namespace engine
