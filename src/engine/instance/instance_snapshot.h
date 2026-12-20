#pragma once

// Comprehensive per-instance state snapshot. Aggregates ALL tracked state
// into a single serializable object. This IS what modpacks export and
// what modpack install restores to.
//
// Captures:
//   - Instance config (game_id, display_name, deploy_strategy, etc.)
//   - All mod/separator tracking entries (ModTrackingEntry)
//   - All profile state (modlist, plugins, load order, archives, settings, ini tweaks)
//   - Executables (from instance.toml [[executables]])
//
// Engine layer, Qt-free, JSON serializable (nlohmann/json).

#include "engine/instance/instance.h"
#include "engine/instance/mod_state.h"
#include "engine/profile/profile.h"

#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace engine {

// Executable entry matching instance.toml [[executables]].
struct ExecutableEntry {
  std::string path;
  std::string title;
  std::string args;
  std::string cwd;
  std::string mod;
  std::string icon;
  std::vector<std::string> env;
};

// One deployed-file manifest entry: game-relative target -> absolute source.
// Paths alone do not prove ownership of a deployed file.
struct DeployedFile {
  std::string target;
  std::string source;
  std::string record;  // optional, compared only with local evidence
};

// Snapshot of one profile's state.
struct ProfileSnapshot {
  std::string name;
  std::vector<profile::ModListEntry> mods;  // priority-sorted ascending
  std::vector<std::string> plugins;
  std::vector<std::string> load_order;
  std::vector<profile::LockedPlugin> locked_order;
  std::vector<std::string> archives;
  bool local_saves               = false;
  bool local_settings            = false;
  bool auto_archive_invalidation = false;
  std::string tweaked_ini;
};

// Comprehensive instance state snapshot.
struct InstanceSnapshot {
  // Instance config (non-path fields from instance.toml).
  std::string game_id;
  std::string display_name;
  bool portable = true;
  std::string deploy_strategy;
  std::string proton_runner;
  uint32_t steam_appid = 0;
  // Stable modpack identity (UUID v4) carried from instance.toml. Empty =
  // not yet assigned. The packer reuses this for every export from the
  // instance instead of generating a fresh id.
  std::string modpack_id;
  // Last exported revision counter. The packer emits
  // modpack_revision + 1 as the new pack's revision.
  int64_t modpack_revision = 0;

  // All mod/separator tracking entries.
  std::unordered_map<std::string, ModTrackingEntry> mod_entries;
  uint32_t next_install_order = 0;

  // Profile state (one per profile directory).
  std::vector<ProfileSnapshot> profiles;

  // Executables from instance.toml [[executables]].
  std::vector<ExecutableEntry> executables;

  // Deployment manifest. Imported records never grant ownership.
  std::vector<DeployedFile> deployed_files;

  // Capture all tracked state from an instance on disk. Throws on read,
  // enumeration or locked priority errors so callers cannot export partial state.
  [[nodiscard]] static InstanceSnapshot capture(const Instance &instance);

  // Apply snapshot state to an instance on disk.
  // A nonempty manifest must match local entries with known deployment kinds
  // or apply fails before writing. The local ledger is always preserved.
  // Writes instance.toml, mod_state.json, and all profile files.
  // Requires exclusive access. Only named files are replaced. On failure,
  // attempt to restore previous bytes and remove newly created files and
  // empty directories. Rollback errors are logged. No crash recovery.
  [[nodiscard]] bool apply(const Instance &instance) const;

  // Decoding and loading return nullopt on failure, never an applicable default.
  [[nodiscard]] nlohmann::json to_json() const;
  [[nodiscard]] static std::optional<InstanceSnapshot> from_json(const nlohmann::json &j);

  // File I/O (convenience wrappers).
  [[nodiscard]] bool save(const std::filesystem::path &path) const;
  [[nodiscard]] static std::optional<InstanceSnapshot> load(const std::filesystem::path &path);
};

}  // namespace engine
