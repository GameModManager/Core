#pragma once

#include "engine/plugin_host/diagnose_registry.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace engine {

struct DiagnosticPluginEntry {
  std::string name;
  bool enabled           = false;
  bool is_light_flagged  = false;
  bool is_medium_flagged = false;
  uint32_t form_version  = 0;
  std::vector<std::string> missing_masters;
};

struct DiagnosticFailedPlugin {
  std::string path;
  std::string detail;
};

struct DiagnosticSnapshot {
  std::string game_id;
  std::filesystem::path overwrite_dir;
  std::string mods_subpath;
  bool check_form_43 = false;
  std::vector<DiagnosticPluginEntry> plugins;
  std::vector<DiagnosticFailedPlugin> failed_plugins;
};

struct DiagnosticActions {
  std::function<void()> open_overwrite;
};

// Returns true when the game uses Skyrim SE/AE form version 44 where form
// version < 44 plugins should be flagged as Form 43.
[[nodiscard]] bool game_checks_form_43(const std::string &game_id);

// Evaluates built-in diagnostics against a thread-safe snapshot of instance
// and plugin state. Safe to run on a worker thread.
[[nodiscard]] std::vector<DiagnoseRegistry::Problem>
collect_builtin_diagnostics(const DiagnosticSnapshot &snapshot,
                            const DiagnosticActions &actions = {});

}  // namespace engine
