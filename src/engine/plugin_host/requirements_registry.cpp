#include "engine/plugin_host/requirements_registry.h"

#include "engine/log/logger.h"

namespace engine {

RequirementsRegistry &RequirementsRegistry::instance() {
  static RequirementsRegistry inst;
  return inst;
}

void RequirementsRegistry::register_requirements(const std::string &plugin_path,
                                                 GmmRequirementsFn fn,
                                                 void *user_data) {
  if (!fn)
    return;
  {
    std::lock_guard lock(mutex_);
    entries_.push_back({fn, user_data, plugin_path});
  }
  Logger::instance().debug("Registered requirements provider (plugin=" + plugin_path +
                           ")");
}

std::vector<UnmetRequirement>
RequirementsRegistry::check_requirements(const std::vector<PluginInfo> &plugins) const {
  std::vector<UnmetRequirement> unmet;

  PluginCallbackScope call;
  std::vector<Entry> providers;
  {
    std::lock_guard lock(mutex_);
    providers = entries_;
  }
  for (const auto &entry : providers) {
    size_t count = 0;
    GmmPluginRequirement *reqs = nullptr;
    try {
      reqs = entry.fn(&count, entry.user_data);
    } catch (...) {
      Logger::instance().warn("RequirementsRegistry: provider threw (plugin=" +
                              entry.plugin_path + ")");
      continue;
    }
    if (!reqs) {
      if (count != 0)
        unmet.push_back({entry.plugin_path, "", "", "Missing requirement array"});
      continue;
    }

    for (size_t i = 0; i < count; ++i) {
      const GmmPluginRequirement &r = reqs[i];
      std::string type              = r.type ? r.type : "";
      std::string name              = r.name ? r.name : "";
      std::string message           = r.message ? r.message : "";

      if (type != "plugin" && type != "game" && type != "diagnose") {
        message = "Unknown requirement type '" + type + "'";
      } else if (name.empty()) {
        message = "Missing name for " + type + " requirement";
      } else if (is_requirement_met(type, name, plugins)) {
        continue;
      }
      unmet.push_back({entry.plugin_path, type, name, message});
    }
    // The plugin owns the returned array; the engine only copied the
    // strings into the UnmetRequirement structs above.
  }

  return unmet;
}

void RequirementsRegistry::clear_plugin(const std::string &plugin_path) {
  std::lock_guard lock(mutex_);
  for (size_t i = 0; i < entries_.size();) {
    if (entries_[i].plugin_path == plugin_path) {
      entries_.erase(entries_.begin() + i);
    } else {
      ++i;
    }
  }
}

void RequirementsRegistry::clear() {
  std::lock_guard lock(mutex_);
  entries_.clear();
}

bool RequirementsRegistry::is_requirement_met(const std::string &type,
                                              const std::string &name,
                                              const std::vector<PluginInfo> &plugins) {
  if (type == "plugin") {
    for (const auto &p : plugins) {
      if (p.plugin_name == name || p.game_id == name || p.game_display_name == name) {
        return true;
      }
    }
    return false;
  }

  if (type == "game") {
    for (const auto &p : plugins) {
      if (!p.game_support)
        continue;
      if (p.game_id == name || p.game_display_name == name) {
        return true;
      }
    }
    return false;
  }

  if (type == "diagnose") {
    for (const auto &p : plugins) {
      for (const auto &d : p.diagnostics_v2) {
        if (d.game_id == name || d.game_id.empty()) {
          return true;
        }
      }
    }
    return false;
  }

  return false;
}

}  // namespace engine
