#include "engine/instance/instance_utils.h"

#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/util/fs_utils.h"
#include "engine/deploy/core.h"
#include "engine/deploy/deploy_ledger.h"
#include "engine/deploy/deploy_utils.h"
#include "engine/deploy/direct.h"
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
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace engine {

namespace {
  fs::path instances_dir_override_;
}  // namespace

fs::path default_instances_dir() {
  if (!instances_dir_override_.empty())
    return instances_dir_override_;
  return safe_home_dir() / ".local/share/GameModManager/instances";
}

void set_instances_dir_override(const fs::path &dir) {
  instances_dir_override_ = dir;
}

fs::path last_instance_file_path() {
  return safe_home_dir() / ".local/share/GameModManager/last_instance";
}

std::string read_last_instance() {
  std::ifstream f(last_instance_file_path());
  std::string name;
  if (f)
    std::getline(f, name);
  return name;
}

void write_last_instance(const std::string &name) {
  std::ofstream f(last_instance_file_path());
  if (f)
    f << name << "\n";
}

std::vector<std::string> scan_instances() {
  std::vector<std::string> result;
  std::unordered_set<std::string> seen;
  std::error_code ec;
  for (const auto &root : instance_roots()) {
    if (!fs::is_directory(root, ec))
      continue;
    for (const auto &entry : fs::directory_iterator(root, ec)) {
      if (!entry.is_directory())
        continue;
      auto toml = entry.path() / "instance.toml";
      if (fs::exists(toml)) {
        const std::string name = entry.path().filename().string();
        if (seen.insert(name).second)
          result.push_back(name);
      }
    }
  }
  return result;
}

std::vector<fs::path> instance_roots() {
  std::vector<fs::path> roots;
  std::unordered_set<std::string> seen;
  auto add = [&](const fs::path &p) {
    if (p.empty())
      return;
    std::error_code ec;
    const std::string key = fs::weakly_canonical(p, ec).string();
    const std::string k   = ec ? p.string() : key;
    if (seen.insert(k).second)
      roots.push_back(p);
  };
  add(default_instances_dir());

  // Persisted extra roots.
  const fs::path file = default_instances_dir().parent_path() / "instance_roots.txt";
  std::ifstream in(file);
  std::string line;
  while (std::getline(in, line)) {
    // trim
    auto notspace = [](unsigned char c) {
      return !std::isspace(c);
    };
    line.erase(line.begin(), std::find_if(line.begin(), line.end(), notspace));
    line.erase(std::find_if(line.rbegin(), line.rend(), notspace).base(), line.end());
    if (!line.empty())
      add(fs::path(line));
  }
  return roots;
}

void register_instance_root(const fs::path &root) {
  if (root.empty())
    return;
  if (root == default_instances_dir())
    return;
  // check existing
  for (const auto &r : instance_roots())
    if (r == root)
      return;
  const fs::path dir = default_instances_dir().parent_path();
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path file = dir / "instance_roots.txt";
  std::ofstream out(file, std::ios::app);
  if (out)
    out << root.string() << "\n";
}

bool is_allowed_instance_root(const fs::path &root) {
  if (root.empty())
    return false;
  for (const auto &r : instance_roots())
    if (r == root || root == r / root.filename())  // instance root's parent
      return true;
  // root is an instance root (parent/name); check its parent
  for (const auto &r : instance_roots())
    if (root.parent_path() == r)
      return true;
  return false;
}

fs::path resolve_instance_path(const std::string &name_or_path) {
  if (name_or_path.empty())
    return {};

  fs::path p(name_or_path);
  if (p.is_absolute()) {
    if (fs::exists(p / "instance.toml"))
      return p;
    return {};
  }

  // Search all instance roots.
  for (const auto &root : instance_roots()) {
    auto resolved = root / name_or_path;
    if (fs::exists(resolved / "instance.toml"))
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
    return fs::exists(instances_root / name, ec);
  };
  if (!taken(base))
    return base;
  for (int i = 2;; ++i) {
    const std::string candidate = base + " " + std::to_string(i);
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
  if (!fs::is_regular_file(root / "instance.toml", ec))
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
  std::string trimmed = new_display_name;
  // trim
  auto notspace = [](unsigned char c) {
    return !std::isspace(c);
  };
  trimmed.erase(trimmed.begin(),
                std::find_if(trimmed.begin(), trimmed.end(), notspace));
  trimmed.erase(std::find_if(trimmed.rbegin(), trimmed.rend(), notspace).base(),
                trimmed.end());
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
  if (!is_bare_instance_name(source_name))
    return Instance::portable({});
  std::string trimmed = new_display_name;
  auto notspace       = [](unsigned char c) {
    return !std::isspace(c);
  };
  trimmed.erase(trimmed.begin(),
                std::find_if(trimmed.begin(), trimmed.end(), notspace));
  trimmed.erase(std::find_if(trimmed.rbegin(), trimmed.rend(), notspace).base(),
                trimmed.end());
  if (trimmed.empty())
    return Instance::portable({});
  const std::string folder = sanitize_directory_name(trimmed);
  if (folder.empty())
    return Instance::portable({});
  const fs::path src_root = resolve_instance_path(source_name);
  if (src_root.empty())
    return Instance::portable({});
  const fs::path instances_root = src_root.parent_path();
  const fs::path dst_root       = instances_root / folder;
  std::error_code ec;
  if (!fs::is_regular_file(src_root / "instance.toml", ec))
    return Instance::portable({});
  if (fs::exists(dst_root, ec))
    return Instance::portable({});
  // copy recursively
  fs::copy(src_root, dst_root,
           fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
  if (ec)
    return Instance::portable({});
  // rewrite display name + clear external overrides
  Instance inst = Instance::from_root(dst_root);
  if (!inst.read_toml())
    return Instance::portable({});
  inst.info().display_name = trimmed;
  inst.set_path_override(InstanceKind::Mods, {});
  inst.set_path_override(InstanceKind::Downloads, {});
  inst.set_path_override(InstanceKind::Cache, {});
  inst.set_path_override(InstanceKind::Profiles, {});
  inst.set_path_override(InstanceKind::Overwrite, {});
  // Clear stored override keys (write_toml erases empty fields).
  // Ensure fields empty:
  inst.info().mods_dir.clear();
  inst.info().downloads_dir.clear();
  inst.info().cache_dir.clear();
  inst.info().profiles_dir.clear();
  inst.info().overwrite_dir.clear();
  if (!inst.create_directories())
    return Instance::portable({});
  if (!inst.write_toml())
    return Instance::portable({});
  return inst;
}

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root,
                                  const std::string &display_name) {
  // Workspace-4fu: user-chosen names are sanitized with spaces preserved;
  // empty or dot-only custom names are refused.
  // Workspace-l6w: explicit names are refused when an instance.toml already
  // exists at the target path (no auto-disambiguation for user-chosen names).
  const std::string sanitized = sanitize_directory_name(display_name);
  if (sanitized.empty()) {
    Logger::instance().error("create_instance_for_game: empty instance name for game=" +
                             game.game_id);
    return Instance::portable({});
  }
  // Refuse if an instance already exists at this exact path.
  if (fs::exists(instances_root / sanitized / "instance.toml")) {
    Logger::instance().warn("create_instance_for_game: instance already exists: " +
                            sanitized);
    return Instance::portable({});
  }
  Instance inst = Instance::installed(sanitized, instances_root);

  inst.info().game_id      = game.game_id;
  inst.info().display_name = display_name;
  inst.info().game_dir     = game.install_path;
  inst.info().steam_appid  = game.steam_appid;

  if (!inst.create_directories()) {
    Logger::instance().error("Failed to create instance directories for " + sanitized);
    return Instance::portable({});
  }
  if (!inst.write_toml()) {
    Logger::instance().error("Failed to write instance.toml for " + sanitized);
    return Instance::portable({});
  }

  register_instance_root(instances_root);
  Logger::instance().debug("Instance created: " + sanitized + " (game=" + game.game_id +
                           ") at " + inst.info().root.string());
  return inst;
}

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root,
                                  const std::string &display_name,
                                  const InstanceCreationOptions &options) {
  fs::path effective_root = instances_root;
  if (!options.instance_root.empty())
    effective_root = options.instance_root;
  else if (!options.parent_dir.empty())
    effective_root = options.parent_dir;

  const std::string sanitized = sanitize_directory_name(display_name);
  if (sanitized.empty()) {
    Logger::instance().error("create_instance_for_game: empty instance name for game=" +
                             game.game_id);
    return Instance::portable({});
  }
  if (fs::exists(effective_root / sanitized / "instance.toml")) {
    Logger::instance().warn("create_instance_for_game: instance already exists: " +
                            sanitized);
    return Instance::portable({});
  }
  Instance inst = Instance::installed(sanitized, effective_root);

  inst.info().game_id      = game.game_id;
  inst.info().display_name = display_name;
  inst.info().game_dir     = game.install_path;
  inst.info().steam_appid  = game.steam_appid;
  inst.info().game_variant = options.game_variant;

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

  if (!inst.create_directories()) {
    Logger::instance().error("Failed to create instance directories for " + sanitized);
    return Instance::portable({});
  }
  if (!inst.write_toml()) {
    Logger::instance().error("Failed to write instance.toml for " + sanitized);
    return Instance::portable({});
  }

  register_instance_root(effective_root);
  Logger::instance().debug("Instance created: " + sanitized + " (game=" + game.game_id +
                           ") at " + inst.info().root.string());
  return inst;
}

Instance create_instance_for_game(const DetectedGame &game,
                                  const fs::path &instances_root) {
  // Legacy path: derive the folder name from the game name, keeping
  // to_instance_name's space->underscore folding. Auto-disambiguates with
  // " 2", " 3", etc. when the name is taken (unlike the explicit-name
  // overload which refuses duplicates).
  const std::string display_name =
      Instance::to_instance_name(game.name.empty() ? game.game_id : game.name);
  const std::string sanitized = sanitize_directory_name(display_name);
  if (sanitized.empty()) {
    Logger::instance().error("create_instance_for_game: empty instance name for game=" +
                             game.game_id);
    return Instance::portable({});
  }
  const std::string inst_name = unique_instance_name(sanitized, instances_root);
  Instance inst               = Instance::installed(inst_name, instances_root);

  inst.info().game_id      = game.game_id;
  inst.info().display_name = display_name;
  inst.info().game_dir     = game.install_path;
  inst.info().steam_appid  = game.steam_appid;

  if (!inst.create_directories()) {
    Logger::instance().error("Failed to create instance directories for " + inst_name);
    return Instance::portable({});
  }
  if (!inst.write_toml()) {
    Logger::instance().error("Failed to write instance.toml for " + inst_name);
    return Instance::portable({});
  }

  register_instance_root(instances_root);
  Logger::instance().debug("Instance created: " + inst_name + " (game=" + game.game_id +
                           ") at " + inst.info().root.string());
  return inst;
}

DeployConfig deploy_config_for(const fs::path &instance_root, const fs::path &game_dir,
                               const GameKnowledge &knowledge,
                               const std::string &game_id) {
  DeployConfig cfg;
  // One instance, read once: path_for() is the instance's own resolution of
  // the per-folder overrides (including a path variable), so deploy reads
  // the same directory the mod list, installer and profile code do. The
  // previous instance_root/"mods" ignored a configured override entirely,
  // which broke any instance whose mods directory is not the default.
  Instance inst = Instance::from_root(instance_root);
  if (!instance_root.empty())
    inst.read_toml();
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
  if (const char *cs = std::getenv("GMM_CASE_SENSITIVE"); cs)
    cfg.case_sensitive = (std::string(cs) == "1");
  cfg.ledger_file = instance_root / ".gmm_deploy_ledger";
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

std::vector<std::string> split_launch_arguments(const std::string &args) {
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
      if (i < n)
        ++i;
    } else if (c == '"') {
      in_token = true;
      ++i;
      while (i < n && args[i] != '"') {
        if (args[i] == '\\' && i + 1 < n && (args[i + 1] == '"' || args[i + 1] == '\\'))
          ++i;
        token += args[i++];
      }
      if (i < n)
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
  return out;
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

ExecutableLaunchConfig lookup_executable_launch_config(const fs::path &instance_root,
                                                       const fs::path &game_dir,
                                                       const fs::path &executable) {
  ExecutableLaunchConfig none;
  if (instance_root.empty() || game_dir.empty() || executable.empty())
    return none;

  // Canonicalize both spellings first (game_dir commonly goes through the
  // ~/.steam symlink, so a raw comparison would dead-end), then match as a
  // game-relative path. Paths escaping the game dir ("..") never match.
  std::error_code ec;
  auto canon_base     = fs::weakly_canonical(game_dir, ec);
  const fs::path base = (ec || canon_base.empty()) ? game_dir : canon_base;
  auto canon_full     = fs::weakly_canonical(executable, ec);
  if (ec || canon_full.empty())
    canon_full = executable;
  auto rel = fs::relative(canon_full, base, ec);
  if (ec || rel.empty())
    return none;
  if (rel.begin() != rel.end() && rel.begin()->string() == "..")
    return none;
  const std::string rel_lower = utf8_lower(rel.generic_string());

  auto tbl = parse_instance_toml(instance_root / "instance.toml");
  if (!tbl)
    return none;
  auto arr = (*tbl)["executables"].as_array();
  if (!arr)
    return none;
  for (const auto &elem : *arr) {
    auto entry = elem.as_table();
    if (!entry)
      continue;  // legacy plain-string entries carry no config
    auto path_value = (*entry)["path"].value<std::string>();
    if (!path_value || utf8_lower(*path_value) != rel_lower)
      continue;
    ExecutableLaunchConfig found;
    found.found = true;
    if (auto args_value = (*entry)["args"].value<std::string>())
      found.args = split_launch_arguments(*args_value);
    if (auto *env_arr = (*entry)["env"].as_array()) {
      for (const auto &v : *env_arr) {
        if (auto s = v.value<std::string>())
          found.environment.push_back(*s);
      }
    }
    if (auto cwd_value = (*entry)["cwd"].value<std::string>())
      found.cwd = resolve_launch_cwd(game_dir, *cwd_value);
    return found;
  }
  return none;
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

LaunchParams prepare_launch_params(const LaunchPrepRequest &req,
                                   const DeployProgressFn &progress) {
  LaunchParams params;
  params.executable     = req.executable;
  params.game_dir       = req.game_dir;
  params.overwrite_dir  = req.instance_root / "overwrite";
  params.steam_appid    = req.steam_appid;
  params.is_windows_exe = req.is_windows_exe;
  params.environment    = req.environment;
  params.args           = req.args;
  params.cwd            = req.cwd;
  params.elevation      = req.elevation;

  // Per-instance Proton runner override (empty = automatic). Read from
  // instance.toml so every launch path (GUI + CLI) honors the selection.
  Instance inst = Instance::from_root(req.instance_root);
  const bool toml_read = inst.read_toml();
  std::error_code toml_ec;
  if (!toml_read && fs::exists(inst.toml_path(), toml_ec)) {
    // The file is there but unreadable/damaged. Launching anyway silently drops
    // the instance's Proton runner and environment, i.e. runs a different
    // configuration than the one the user chose.
    params.launch_blocked      = true;
    params.launch_block_reason = "instance.toml could not be read (" +
                                 inst.toml_path().string() +
                                 "). Fix or restore the file, then launch again.";
    Logger::instance().error("prepare_launch_params: " + params.launch_block_reason);
    return params;
  }
  if (toml_read) {
    params.proton_runner = inst.info().proton_runner;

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
  if (!fs::is_directory(req.game_dir)) {
    params.launch_blocked      = true;
    params.launch_block_reason = "The game directory does not exist: " +
                                 req.game_dir.string();
    Logger::instance().error("prepare_launch_params: " + params.launch_block_reason);
    return params;
  }

  // Ensure overwrite dir exists (belt-and-suspenders - instance setup should
  // have created it)
  std::error_code ec;
  fs::create_directories(params.overwrite_dir, ec);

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
  const bool overlay_supported = Deploy::Core::overlay_supported(params.overwrite_dir);
  if (use_overlay && !overlay_supported) {
    Logger::instance().warn("OverlayFS not supported, launching without overlay");
    params.launch_blocked      = true;
    params.launch_block_reason = "OverlayFS is unavailable. Enable direct deploy or "
                                 "choose a supported launch strategy.";
    return params;
  }

  const auto &override_path = inst.info().plugins_txt_path;
  if (override_path.empty() &&
      !req.knowledge.get(req.game_id, "localappdata_folder", "").empty() &&
      PluginDb::Database::resolve_plugins_txt_target(
          req.knowledge, req.game_id, req.steam_appid, req.platform, {}).empty()) {
    params.launch_blocked = true;
    params.launch_block_reason =
        "Cannot locate Plugins.txt. Check the Steam AppID and initialize the Proton "
        "prefix by running the game once through Steam, then retry launch to sync "
        "plugins. Alternatively, configure an explicit Plugins.txt path.";
    return params;
  }

  LocalSavesConfig saves;
  if (req.is_windows_exe) {
    auto dir = req.profile_dir;
    bool enabled = req.local_saves_enabled;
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
      const profile::ProfileManager selected(dir);
      if (!selected.settings_readable()) {
        params.launch_blocked = true;
        params.launch_block_reason = "Cannot read profile settings: " + dir.string();
        return params;
      }
      enabled = enabled || selected.local_saves();
    }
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
          resolve_mygames_dir(req.game_id, req.knowledge, req.platform, true);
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

  // The engine deploy is synchronous: it returns only once the deploy tree
  // is fully populated, so every launch path chains launch on this return
  // (the GUI via a worker thread's completion signal, the CLI by plain
  // blocking).
  bool deployed = false;
  if (use_overlay) {
    // Ensure staging dir exists (fixes ENOENT when no mods have been
    // deployed yet)
    auto staging_dir = req.instance_root / ".gmm_staging";
    fs::create_directories(staging_dir, ec);
    if (ec) {
      params.launch_blocked      = true;
      params.launch_block_reason = "Could not create the staging directory " +
                                   staging_dir.string() + ": " + ec.message();
      Logger::instance().error(params.launch_block_reason);
      return params;
    }
    deployed = deploy_all_enabled_mods_parallel(
        deploy_cfg.mods_dir, staging_dir, deploy_cfg.deploy_prefix,
        deploy_cfg.deploy_include_mod_id, deploy_cfg.disable_mechanism,
        deploy_cfg.case_sensitive, 0, progress);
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
        progress);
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

  if (!params.launch_blocked && !saves.ini_path.empty()) {
    std::string recovery;
    if (prepare_local_saves(saves, req.instance_root, recovery) == LocalSavesResult::Error) {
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
    params.bind_mount_source = mount.first;
    params.bind_mount_target = mount.second;
  }

  return params;
}

}  // namespace engine
