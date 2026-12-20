#include "engine/modpack/gmmpack/executable_pipeline.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>

#include "engine/modpack/gmmpack/uuid.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"

namespace engine::gmmpack {
namespace {

  namespace fs = std::filesystem;

  const ExecPlatformOverride *platform_override_for(const ExecutableEntry &entry,
                                                    const std::string &os) {
    if (os == "linux" && entry.platform.linux_plat.has_value())
      return &entry.platform.linux_plat.value();
    if (os == "macos" && entry.platform.macos.has_value())
      return &entry.platform.macos.value();
    if (os == "windows" && entry.platform.windows.has_value())
      return &entry.platform.windows.value();
    return nullptr;
  }

  bool valid_id(const std::string &id) {
    return !id.empty() && id.front() != '-' && id.back() != '-' &&
           id.find("--") == std::string::npos &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos &&
           sanitize_directory_name(id) == id;
  }

  // Mod, executable and generated IDs must never shadow one another.
  bool valid_selections(const Gmmpack &pack) {
    std::set<std::string> mods;
    for (const auto &mod : pack.mods)
      if (!valid_id(mod.id) || !mods.insert(mod.id).second)
        return false;
    auto ids = mods;
    for (const auto &e : pack.executables) {
      if (!mods.contains(e.source_mod_id) || !valid_id(e.id) || !ids.insert(e.id).second ||
          (e.role != "setup" && e.role != "launcher"))
        return false;
      if (e.output && e.output->capture == "syntheticMod") {
        const auto &id = e.output->synthetic_mod_id;
        if (!valid_id(id) || !ids.insert(id).second)
          return false;
      }
    }
    return true;
  }

  bool verified_root(const fs::path &root) {
    return root.is_absolute() && root != root.root_path() &&
           root.native().find(fs::path::value_type{}) == fs::path::string_type::npos &&
           fs::is_directory(fs::symlink_status(root)) && fs::canonical(root) == root;
  }

  enum class Kind { directory, file, output, argument };

  // Require exact spelling even on case-insensitive volumes. Only output
  // and argument paths may have a not-yet-created suffix.
  fs::path checked_path(fs::path base, const std::string &relative, Kind kind) {
    if (relative.empty() || relative.find("//") != std::string::npos ||
        relative.find_first_of("\\:") != std::string::npos)
      return {};
    const auto path = path_from_utf8(relative);
    if (path.has_root_path())
      return {};
    bool missing = false;
    for (auto part = path.begin(); part != path.end(); ++part) {
      const auto name = path_to_utf8(*part);
      if (name.empty() || sanitize_directory_name(name) != name)
        return {};
      base /= *part;
      if (missing)
        continue;
      const auto status = fs::symlink_status(base);
      if (status.type() == fs::file_type::not_found &&
          (kind == Kind::output || kind == Kind::argument)) {
        missing = true;
        continue;
      }
      if (fs::is_symlink(status) || !fs::exists(status) || fs::canonical(base) != base)
        return {};
      bool exact = false;
      for (const auto &child : fs::directory_iterator(base.parent_path())) {
        if (child.path().filename() == *part) {
          exact = true;
          break;
        }
      }
      if (!exact)
        return {};
      const bool last = std::next(part) == path.end();
      if (last && (kind == Kind::file || (kind == Kind::argument && !fs::is_directory(status)))) {
        if (!fs::is_regular_file(status) || fs::hard_link_count(base) != 1)
          return {};
      } else if (!fs::is_directory(status)) {
        return {};
      }
    }
    return base;
  }

  bool option_name(const std::string &name) {
    return name.starts_with('-') && name.find_first_not_of('-') != std::string::npos &&
           name.find_first_not_of("-_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") ==
               std::string::npos;
  }

  bool resolve_entry(const ExecutableEntry &e, const fs::path &root, ResolvedExecutable &r) {
    // No pack-controlled environment or platform command line is approved.
    if (!e.env_vars.empty())
      return false;
    for (const auto *os : {"linux", "macos", "windows"}) {
      const auto *settings = platform_override_for(e, os);
      if (settings && (!settings->env_vars.empty() || !settings->launch_options.empty()))
        return false;
    }
    const auto mod = checked_path(root, e.source_mod_id, Kind::directory);
    if (mod.empty())
      return false;
    r.executable_path = checked_path(mod, e.relative_path, Kind::file);
    if (r.executable_path.empty())
      return false;
    r.working_dir = e.working_dir.empty() ? r.executable_path.parent_path()
                                         : checked_path(mod, e.working_dir, Kind::directory);
    if (r.working_dir.empty())
      return false;
    r.argv.push_back(path_to_utf8(r.executable_path));
    for (const auto &arg : e.arguments) {
      // Validate positional paths and --option=value without interpreting
      // tool-specific switches. This is metadata, never approval to run.
      const auto split = arg.find('=');
      if (split != std::string::npos && !option_name(arg.substr(0, split)))
        return false;
      const auto value = split == std::string::npos ? arg : arg.substr(split + 1);
      if (!value.empty() && checked_path(r.working_dir, value, Kind::argument).empty())
        return false;
      r.argv.push_back(arg);
    }
    if (e.output) {
      const auto &o = *e.output;
      if (o.capture != "syntheticMod" && o.capture != "inPlace")
        return false;
      r.output_dir = checked_path(r.working_dir, o.path, Kind::output);
      if (r.output_dir.empty())
        return false;
      if (!o.arg_name.empty()) {
        if (!option_name(o.arg_name))
          return false;
        r.argv.push_back(o.arg_name);
        r.argv.push_back(path_to_utf8(r.output_dir));
      }
    }
    r.entry = e;
    return true;
  }

}  // namespace

std::string host_os_name() {
  return engine::platform_id();
}

std::vector<std::string> merged_environment(const ExecutableEntry &entry,
                                            const std::string &os) {
  // std::map keeps keys sorted for deterministic output.
  std::map<std::string, std::string> merged(entry.env_vars.begin(),
                                            entry.env_vars.end());
  if (const auto *os_override = platform_override_for(entry, os)) {
    for (const auto &[key, value] : os_override->env_vars)
      merged[key] = value;  // additive: OS wins on conflict
  }
  std::vector<std::string> out;
  out.reserve(merged.size());
  for (const auto &[key, value] : merged)
    out.push_back(key + "=" + value);
  return out;
}

std::vector<ResolvedExecutable> resolve_executables(const Gmmpack &pack,
                                                    const fs::path &mods_root,
                                                    const std::string &os) {
  try {
    if ((os != "linux" && os != "macos" && os != "windows") ||
        !valid_selections(pack) || !verified_root(mods_root))
      return {};
    std::vector<ResolvedExecutable> out;
    out.reserve(pack.executables.size());
    for (const auto &entry : pack.executables) {
      if (!resolve_entry(entry, mods_root, out.emplace_back()))
        return {};
    }
    return out;
  } catch (const std::exception &) {
    return {};
  }
}

RunOrder order_for_run(const std::vector<std::string> &ids,
                       const std::vector<ManifestRule> &rules) {
  const std::set<std::string> known(ids.begin(), ids.end());
  std::map<std::string, std::set<std::string>> edges;  // before -> afters
  std::map<std::string, size_t> position;
  for (size_t i = 0; i < ids.size(); ++i)
    position[ids[i]] = i;

  for (const auto &rule : rules) {
    if (!known.contains(rule.from) || !known.contains(rule.to))
      continue;  // rules may reference plain mods - no edge here
    if (rule.from == rule.to)
      continue;
    if (rule.type == "before") {
      edges[rule.from].insert(rule.to);
    } else if (rule.type == "after" || rule.type == "requires") {
      edges[rule.to].insert(rule.from);
    }
    // "conflicts" and unknown types order nothing.
  }

  // Kahn's algorithm, pack-order tiebreak for determinism.
  std::map<std::string, size_t> indegree;
  for (const auto &id : ids)
    indegree[id] = 0;
  for (const auto &[from, tos] : edges)
    for (const auto &to : tos)
      indegree[to] += 1;

  RunOrder result;
  std::set<std::pair<size_t, std::string>> ready;  // (pack pos, id)
  for (const auto &id : ids)
    if (indegree[id] == 0)
      ready.emplace(position[id], id);
  while (!ready.empty()) {
    // Set ordered by (pack position, id): earliest unconstrained first.
    const std::string id = ready.begin()->second;
    ready.erase(ready.begin());
    result.ids.push_back(id);
    for (const auto &next : edges[id]) {
      if (--indegree[next] == 0)
        ready.emplace(position[next], next);
    }
  }
  result.has_cycle = result.ids.size() != ids.size();
  if (result.has_cycle) {
    // Append the cyclic remainder in pack order - deterministic fallback.
    const std::set<std::string> emitted(result.ids.begin(), result.ids.end());
    for (const auto &id : ids)
      if (!emitted.contains(id))
        result.ids.push_back(id);
  }
  return result;
}

std::vector<std::string> setup_auto_run_ids(const Gmmpack &pack,
                                            const RunOrder &order) {
  if (!valid_selections(pack) || order.has_cycle)
    return {};
  std::map<std::string, const ExecutableEntry *> by_id;
  for (const auto &e : pack.executables)
    by_id[e.id] = &e;
  std::vector<std::string> out;
  for (const auto &id : order.ids) {
    const auto it = by_id.find(id);
    if (it == by_id.end())
      continue;  // order may include plain mod ids
    const auto *e = it->second;
    if (e->role == "setup" && e->auto_run)
      out.push_back(id);
  }
  return out;
}

std::string modset_input_hash(const std::vector<std::string> &inputs) {
  // FNV-1a 64-bit: stable across runs/platforms, no crypto dependency.
  // Change detection only - never used for integrity or security.
  std::vector<std::string> sorted = inputs;
  std::sort(sorted.begin(), sorted.end());
  uint64_t hash = 14695981039346656037ULL;
  for (const auto &token : sorted) {
    for (const unsigned char c : token) {
      hash ^= c;
      hash *= 1099511628211ULL;
    }
    hash ^= 0xFF;  // token separator
    hash *= 1099511628211ULL;
  }
  static const char *hex = "0123456789abcdef";
  std::string out;
  out.reserve(16);
  for (int i = 0; i < 8; ++i) {
    const unsigned char byte = static_cast<unsigned char>((hash >> (i * 8)) & 0xFF);
    out.push_back(hex[byte >> 4]);
    out.push_back(hex[byte & 0x0F]);
  }
  return out;
}

bool exe_rerun_due(const ExecutableEntry &entry, const std::string &current_hash,
                   const std::string &last_hash) {
  return entry.rerun_on_modset_change && !last_hash.empty() &&
         current_hash != last_hash;
}

CapturedProcess run_executable(const ResolvedExecutable &) {
  return {false, -1, {}, "Pack tools are disabled pending command review and platform launch support"};
}

CaptureResult capture_exe_output(const ResolvedExecutable &resolved,
                                 const fs::path &mods_root) {
  const auto &e = resolved.entry;
  if (!e.output || e.output->capture == "inPlace")
    return {true, {}};
  const auto &id = e.output->synthetic_mod_id;
  if (e.output->capture != "syntheticMod" || !valid_id(id) || !valid_id(e.source_mod_id) ||
      !valid_id(e.id) || id == e.source_mod_id || id == e.id || e.id == e.source_mod_id)
    return {false, "Invalid synthetic output selection"};

  fs::path stage;
  DirectoryMatch staged;
  try {
    ResolvedExecutable checked;
    if (!verified_root(mods_root) || !resolve_entry(e, mods_root, checked) ||
        checked.output_dir != resolved.output_dir || checked.working_dir != resolved.working_dir ||
        checked.executable_path != resolved.executable_path ||
        !fs::is_directory(fs::symlink_status(checked.output_dir)))
      return {false, "Invalid or missing tool output"};
    const auto target = mods_root / id;
    if (fs::symlink_status(target).type() != fs::file_type::not_found)
      return {false, "Synthetic mod destination already exists"};
    const auto root = pin_directory(mods_root);
    const auto source = pin_directory(checked.output_dir);
    stage = mods_root / (".capture-" + generate_uuid_v4());
    if (!root || !source || !create_private_directory(stage))
      return {false, "Cannot stage tool output"};
    staged = pin_directory(stage);
    const auto unchanged = [&] {
      return staged && staged(stage) && root(mods_root) && source(checked.output_dir);
    };
    for (const auto &item : fs::recursive_directory_iterator(checked.output_dir)) {
      const auto &path = item.path();
      const auto name = path_to_utf8(path.filename());
      const auto status = item.symlink_status();
      if (!unchanged() || name.empty() || sanitize_directory_name(name) != name ||
          fs::is_symlink(status) || fs::canonical(path) != path)
        throw std::runtime_error("Unsafe tool output path");
      const auto dest = stage / path.lexically_relative(checked.output_dir);
      if (fs::is_directory(status)) {
        if (!fs::create_directory(dest))
          throw std::runtime_error("Duplicate output directory");
      } else if (!fs::is_regular_file(status) || fs::hard_link_count(path) != 1 ||
                 !fs::copy_file(path, dest)) {
        throw std::runtime_error("Cannot capture tool output file");
      }
    }
    if (!unchanged() || rename_no_replace(stage, target))
      throw std::runtime_error("Cannot publish synthetic output");
    return {true, {}};
  } catch (const std::exception &error) {
    std::error_code ec;
    if (staged && staged(stage))
      fs::remove_all(stage, ec);
    return {false, error.what()};
  }
}

LaunchParams to_launch_params(const ResolvedExecutable &) {
  // No consent or virtual filesystem contract exists for pack tools.
  return {};
}

}  // namespace engine::gmmpack
