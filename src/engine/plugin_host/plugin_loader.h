#pragma once

#include "engine/game/registry/game_capabilities.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/pipeline/registry/hook_registry.h"
#include "engine/pipeline/registry/stage_registry.h"
#include "engine/tools/external_tool.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <filesystem>
#include <string>
#include <vector>

// Forward declare ABI image diff callback type
typedef void (*GmmImageDiffFn)(const char *const *, size_t, const char *, void *);

// v2 ABI callback types - forward declared so plugin_loader.h can reference
// them in PluginInfo without dragging the v2 header into every translation
// unit. The real definitions live in gmm_abi_v2.h (included by
// plugin_loader.cpp). Function pointers are valid across translation units
// as long as the call site (plugin_loader.cpp) sees the actual type.
typedef int (*GmmOrderEncodingFnV2)(const char *const *, size_t, const char *, void *);
typedef int (*GmmDeployFnV2)(const char *, const char *, void *);
typedef int (*GmmRemoveFnV2)(const char *, void *);
typedef void (*GmmHookFnV2)(const char *, void *, void *);

// A provider registered by a tool plugin for merging conflicting files
struct ImageDiffProvider {
  GmmImageDiffFn fn = nullptr;
  void *user_data   = nullptr;
};

// ABI version from the header
#define GMM_ABI_VERSION 1

namespace engine {

class Instance;
class ConflictIndex;
class ProfileModel;

// Only the innermost native stage on the calling thread can resolve tokens.
namespace stage_handles {
  Mod *mod(const void *token);
  Instance *instance(const void *token);
  ConflictIndex *conflict(const void *token);
  ProfileModel *profile(const void *token);
}

// Enter before taking a registry snapshot. Unload removes registrations first,
// then waits for snapshots (including ABI result copying) to leave scope.
// Registry clears themselves never wait, so a callback may unregister itself.
class PluginCallbackScope {
public:
  PluginCallbackScope() {
    std::lock_guard lock(mutex_);
    ++active_;
  }
  PluginCallbackScope(const PluginCallbackScope &) = delete;
  PluginCallbackScope &operator=(const PluginCallbackScope &) = delete;

  ~PluginCallbackScope() {
    std::lock_guard lock(mutex_);
    if (--active_ == 0)
      idle_.notify_all();
  }

  // Serialize callbacks returning reusable ABI buffers through the last copy.
  static std::unique_lock<std::recursive_mutex> lock_results();
  static void wait_until_idle();

private:
  inline static std::mutex mutex_;
  inline static std::condition_variable idle_;
  inline static size_t active_ = 0;
};

namespace PluginDb {
  class Database;
}

// v2 ABI registration storage. These concepts have no v1-equivalent registry;
// the loader captures them on the PluginInfo so the engine can consume them
// once the corresponding subsystems land. Function pointers are stored as
// void* (the real v2 types live in gmm_abi_v2.h, which is only included by
// plugin_loader.cpp) and are safe for the plugin's loaded lifetime.
struct PluginRequirement {
  std::string type;     // "plugin", "game", "diagnose"
  std::string name;     // required plugin/game name
  std::string message;  // error message if not met
};

struct PluginPreview {
  std::string file_extension;
  void *preview_data = nullptr;
  void *fn           = nullptr;
  void *user_data    = nullptr;
};

struct PluginModPage {
  std::string url;
  void *fn        = nullptr;
  void *user_data = nullptr;
};

struct PluginFileMapper {
  std::string game_id;
  void *fn        = nullptr;
  void *user_data = nullptr;
};

struct PluginDiagnostics {
  std::string game_id;
  void *fn        = nullptr;
  void *user_data = nullptr;
};

struct PluginInfo {
  std::string path;
  std::string provenance = "plugin";  // "plugin" (compiled) or "file" (TOML descriptor)
  std::string game_id;
  std::string game_display_name;  // e.g. "Skyrim Special Edition"
  std::string author;             // optional, via register_meta
  std::string version;            // optional, via register_meta
  std::string description;        // optional, via register_meta
  std::string category;           // optional, primary category (via register_category)
  // Optional list of additional categories declared via
  // register_categories(categories). The first entry is mirrored into
  // `category` for legacy consumers; the full list lives here so
  // batched registrations are not lossy. Empty when the plugin only
  // called register_category once or not at all.
  std::vector<std::string> categories;
  uint32_t steam_appid = 0;
  std::string nexus_domain;
  // v2-only identity fields (populated by register_game / register_plugin).
  std::string plugin_name;  // the plugin's own name (v2 register_plugin)
  std::string gog_id;
  std::string epic_namespace;
  std::string exe_windows;
  std::string exe_linux;
  std::string exe_macos;

  // One game record per register_game / register_identity call (v3 P1),
  // in registration order. The flat identity fields above mirror
  // games[0] so every existing single-game reader keeps working; a
  // plugin that registered N games carries N records and game_plugins()
  // returns one row per record.
  struct GameRecord {
    std::string game_id;
    std::string game_display_name;
    uint32_t steam_appid = 0;
    std::string nexus_domain;
    std::string gog_id;
    std::string epic_namespace;
    std::string exe_windows;
    std::string exe_linux;
    std::string exe_macos;
    // True when this record owns its game_id (first registrant across
    // all plugins). A refused record keeps its identity but cannot back
    // an instance and is not emitted by game_plugins().
    bool game_support = false;
  };
  std::vector<GameRecord> games;

  // Game builds a v3 plugin declares it supports. Empty = not declared.
  struct Build {
    std::string platform;               // "windows", "linux", "macos"
    std::string variant;                // empty = any
    std::vector<std::string> versions;  // empty = any
    std::string executable;             // empty = the game's usual one
  };
  std::vector<Build> builds;

  // Point the flat identity fields at one record: the games[0] mirror
  // after registration, and the per-record row inside game_plugins().
  void apply_game_record(const GameRecord &rec) {
    game_id           = rec.game_id;
    game_display_name = rec.game_display_name;
    steam_appid       = rec.steam_appid;
    nexus_domain      = rec.nexus_domain;
    gog_id            = rec.gog_id;
    epic_namespace    = rec.epic_namespace;
    exe_windows       = rec.exe_windows;
    exe_linux         = rec.exe_linux;
    exe_macos         = rec.exe_macos;
    game_support      = rec.game_support;
  }

  // True only when the plugin called register_identity - i.e. it provides
  // game support (a game to create instances for). Tool/feature plugins
  // (ImageDiff, IsaacModSorter, ...) never do; their game_id is just the
  // module stem, so gate any "list of games" on this, never on game_id.
  bool game_support    = false;
  uint32_t abi_version = 0;
  // v3 (gmm_abi_v3.h) captured state. Stored as void* to keep this header
  // ABI-free; cast to const GmmPluginDesc* / const GmmCapabilityObject* in
  // the .cpp. P4 dispatches the capabilities through the registry.
  const void *v3_desc   = nullptr;
  uint32_t v3_cap_count = 0;
  const void *v3_caps   = nullptr;
  bool loaded           = false;
  bool registered       = false;
  void *handle          = nullptr;  // dlopen handle

  // User-facing options declared via register_settings as plain
  // key:value pairs (key = label, value = default). Source providers
  // do not use this - their settings live in the Sources tab.
  std::vector<std::pair<std::string, std::string>> settings;

  // Typed settings (P1.5) declared via register_settings_tab. When
  // non-empty, the host renders them inline in the Plugins-tab info pane
  // (not as a separate Settings-dialog tab) with a native widget per
  // setting (bool -> QCheckBox, int -> QSpinBox, string -> QLineEdit,
  // choice -> QComboBox) and persists edits through the same per-plugin
  // key:value store as `settings`. Keys declared here stop rendering as
  // raw rows in the Plugins-tab info pane.
  struct SettingTabEntry {
    std::string key;
    std::string type;  // "bool" | "int" | "string" | "choice"
    std::string default_value;
    std::vector<std::string> choices;  // "choice": candidate values
    std::string int_range;             // "int": "min:max", empty = default
  };
  struct SettingTab {
    std::string title;
    std::vector<SettingTabEntry> settings;
  };
  SettingTab settings_tab;

  // v2-only registration captures (no v1-equivalent registry yet).
  std::vector<PluginRequirement> requirements;
  std::vector<PluginPreview> previews;
  std::vector<PluginModPage> modpages;
  std::vector<PluginFileMapper> file_mappers;
  std::vector<PluginDiagnostics> diagnostics_v2;

  // v2 order encoding callback + user data (registered via
  // register_order_encoding). The pipeline invokes this when writing
  // load-order files (plugins.txt, metadata.xml, etc.).
  GmmOrderEncodingFnV2 order_encoding_fn = nullptr;
  void *order_encoding_user_data         = nullptr;

  // v2 deploy strategy callbacks + user data (registered via
  // register_deploy_strategy). The deploy pipeline uses these instead
  // of the default copy/symlink strategy.
  GmmDeployFnV2 deploy_fn = nullptr;
  GmmRemoveFnV2 remove_fn = nullptr;
  void *deploy_user_data  = nullptr;

  // -- v2.1+ additive tail-append (GmmSaveDataV2 features) --
  //
  // Feature bitmask discovered at load time by dlsym'ing the optional
  // gmm_abi_features symbol on the plugin's .so. Plugins built before
  // v2.1 omit it. Only copy advertised optional legacy fields.
  // See GMM_FEATURE_* constants below.
  uint64_t features = 0;

  // Borrowed GmmPluginExtensionsV1, valid until this module unloads.
  const void *v2_extensions = nullptr;

  // A module may register multiple games or aliases. Keep each binding
  // with the module that owns its callback and overlay release function.
  struct SaveOverlay {
    std::string game_id;
    void *fn;  // GmmSaveOverlayFnV2
    int priority;
    void *user_data;
  };
  std::vector<SaveOverlay> save_overlays;

  // Per-game validator (GmmLooksValidFn) and named variants
  // (Steam/GOG/Epic), both set by the matching v2.1 register_* slots.
  // The validator is stored as void* for the same forward-decl reason
  // as SaveOverlay::fn; cast to GmmLooksValidFn in the .cpp. variants
  // is plain data (no callbacks) and lives here.
  void *game_validator_fn        = nullptr;
  void *game_validator_user_data = nullptr;
  struct GameVariant {
    std::string variant_id;    // "Steam", "GOG", "Epic"
    std::string display_name;  // "Steam", "GOG Galaxy", "Epic Games Store"
  };
  std::vector<GameVariant> variants;
};

// ---- v2.1 feature bits (probe via dlsym "gmm_abi_features") ----
//
// Core checks these stable values against gmm_abi_extensions.h when available.
static constexpr uint64_t GMM_FEATURE_SAVE_SCREENSHOT =
    1ull << 0;  // GmmSaveDataV2.screenshot_rgba
static constexpr uint64_t GMM_FEATURE_SAVE_ALL_FILES = 1ull
                                                       << 1;  // GmmSaveDataV2.all_files
static constexpr uint64_t GMM_FEATURE_SAVE_MEDIUM =
    1ull << 2;  // GmmSaveDataV2.medium_plugins
static constexpr uint64_t GMM_FEATURE_SAVE_OVERLAY  = 1ull
                                                      << 3;  // register_save_overlay
static constexpr uint64_t GMM_FEATURE_GAME_VARIANTS = 1ull
                                                      << 4;  // register_game_variant

struct DiscoveryResult {
  enum class Kind {
    Loaded, Disabled, Interrupted, Unavailable, Failed, AbiMismatch,
    DuplicateGame, UnmetRequirement
  };
  Kind kind;
  std::string path;
  std::string detail;
  std::function<bool()> retry = {};
};

class PluginLoader {
public:
  PluginLoader() = default;
  ~PluginLoader();

  PluginLoader(const PluginLoader &)            = delete;
  PluginLoader &operator=(const PluginLoader &) = delete;

  using LoadGuard = std::function<bool(const std::string &, const std::function<bool()> &)>;
  void set_load_guard(LoadGuard guard) { load_guard_ = std::move(guard); }
  void report(DiscoveryResult result) { discovery_.push_back(std::move(result)); }
  const std::vector<DiscoveryResult> &discovery() const { return discovery_; }

  bool retry_on_restart(size_t index) {
    auto &result = discovery_.at(index);
    if (!result.retry || !result.retry())
      return false;
    result.retry = {};
    result.detail = "Retry requested. Restart GameModManager to load this plugin.";
    return true;
  }

  // Loader for plugin formats the engine does not know (the v3 Qt plugins).
  // Returns nullopt when the file is not that format.
  struct ForeignResult {
    bool loaded;
    std::string detail;  // reason when not loaded
  };
  using ForeignLoader =
      std::function<std::optional<ForeignResult>(PluginLoader &, const std::string &)>;
  void set_foreign_loader(ForeignLoader loader) {
    foreign_loader_ = std::move(loader);
  }

  // Called when an instance is opened. prefix is the Proton/Wine folder, empty
  // for a native game.
  using GameActivation =
      std::function<void(const std::string &game_id, const std::filesystem::path &dir,
                         const std::filesystem::path &prefix)>;
  void set_game_activation(GameActivation fn) { game_activation_ = std::move(fn); }
  void activate_game(const std::string &game_id, const std::filesystem::path &dir,
                     const std::filesystem::path &prefix) const {
    if (game_activation_)
      game_activation_(game_id, dir, prefix);
  }

  bool load_plugin(const std::string &path);
  bool load_directory(const std::string &dir_path);

  // Plugin basenames (e.g. "SkyrimSpecialEdition.so") skipped on load.
  void set_disabled_plugins(const std::vector<std::string> &names) {
    disabled_plugins_ = names;
  }
  [[nodiscard]] bool is_disabled(const std::string &filename) const;

  // Register a plugin that was loaded externally (e.g. by Python loader)
  void add_loaded_plugin(PluginInfo info);

  const std::vector<PluginInfo> &plugins() const { return plugins_; }
  std::vector<PluginInfo> &plugins_mutable() { return plugins_; }

  // One row per game record (v3 P1): a plugin that registered N games
  // appears N times, each row's flat identity fields pointing at its own
  // record. Feature/tool plugins and records that lost the game_id
  // ownership check are excluded - only records that can back an
  // instance are listed.
  [[nodiscard]] std::vector<PluginInfo> game_plugins() const {
    std::vector<PluginInfo> games;
    for (const auto &p : plugins_) {
      if (p.games.empty()) {
        // Paths that never went through the sink (hand-built PluginInfo,
        // the python game_info() dict path) keep the flat identity.
        if (p.game_support)
          games.push_back(p);
        continue;
      }
      for (const auto &rec : p.games) {
        if (!rec.game_support)
          continue;
        PluginInfo row = p;
        row.apply_game_record(rec);
        games.push_back(std::move(row));
      }
    }
    return games;
  }

  // Owned copies of the v3 lists that have no scalar legacy equivalent.
  struct GameLists {
    std::vector<uint32_t> steam_appids;
    std::vector<std::string> aliases;
    std::vector<std::string> executables;
  };
  [[nodiscard]] GameLists game_lists(const std::string &game_id) const;

  // Variants a registered game has named (e.g. "Steam" / "GOG" / "Epic"
  // for SkyrimSE). Returns the first plugin's list for the given
  // game_id; empty when no plugin declared variants. Used by the
  // instance/game model to show a "storefront" sub-picker when more
  // than one variant is on offer.
  [[nodiscard]] std::vector<PluginInfo::GameVariant>
  game_variants(const std::string &game_id) const {
    for (const auto &p : game_plugins()) {
      if (p.game_id != game_id || p.variants.empty())
        continue;
      // Dedup by variant_id: a single plugin may register the same
      // variant under several game_id aliases (e.g. "SkyrimSpecialEdition"
      // and "skyrimse"), which would otherwise surface duplicate entries.
      std::vector<PluginInfo::GameVariant> out;
      for (const auto &v : p.variants) {
        bool dup = false;
        for (const auto &o : out) {
          if (o.variant_id == v.variant_id) {
            dup = true;
            break;
          }
        }
        if (!dup)
          out.push_back(v);
      }
      return out;
    }
    return {};
  }

  // v3 P4: run any registered game validator (v2 game_validator_fn or v3
  // detection.validator capability) for game_id against dir. Returns true when
  // no validator rejects or fails. Unsupported methods abstain.
  [[nodiscard]] bool validate_game_dir(const std::string &game_id,
                                       const std::filesystem::path &dir) const {
    return validate_game_dir_impl(game_id, dir);
  }
  [[nodiscard]] bool game_looks_valid(const std::string &game_id,
                                      const std::filesystem::path &dir) const {
    return validate_game_dir_impl(game_id, dir);
  }
  [[nodiscard]] bool is_valid_game_dir(const std::string &game_id,
                                       const std::filesystem::path &dir) const {
    return validate_game_dir_impl(game_id, dir);
  }

  bool is_loaded(const std::string &path) const;

  // The nxm:// domain a game plugin registered (e.g. "skyrimspecialedition"),
  // or empty when no plugin for this game_id declared one. Nexus is
  // per-game, so every Nexus lookup is keyed by this rather than by a
  // hardcoded domain in Core.
  [[nodiscard]] std::string nexus_domain_for(const std::string &game_id) const {
    for (const auto &p : game_plugins())
      if (p.game_id == game_id && !p.nexus_domain.empty())
        return p.nexus_domain;
    return {};
  }

  // Look up a game's display name by its game_id
  [[nodiscard]] std::string display_name_for(const std::string &game_id) const;

  // Resolve a possibly-legacy game_id to the canonical game_id registered
  // by a loaded plugin. Falls back to fuzzy matching (substring, instance-name
  // normalization) so old instances with shortnames survive plugin renames.
  [[nodiscard]] std::string resolve_game_id(const std::string &game_id) const;

  // Access registries populated by plugin registration
  StageRegistry &stage_registry() { return stage_registry_; }
  HookRegistry &hook_registry() { return hook_registry_; }
  GameCapabilities &capabilities() { return capabilities_; }
  ToolRegistry &tool_registry() { return tool_registry_; }
  GameKnowledge &knowledge() { return knowledge_; }

  const StageRegistry &stage_registry() const { return stage_registry_; }
  const HookRegistry &hook_registry() const { return hook_registry_; }
  const GameCapabilities &capabilities() const { return capabilities_; }
  const ToolRegistry &tool_registry() const { return tool_registry_; }
  const GameKnowledge &knowledge() const { return knowledge_; }

  // Image diff provider - tool plugin for merging conflicting sprite files
  void register_image_diff(GmmImageDiffFn fn, void *user_data) {
    image_diff_.fn        = fn;
    image_diff_.user_data = user_data;
  }
  [[nodiscard]] bool has_image_diff() const { return image_diff_.fn != nullptr; }
  [[nodiscard]] const ImageDiffProvider &image_diff_provider() const {
    return image_diff_;
  }

  // Run every registered v1 diagnostics provider for game_id over db, replacing
  // each plugin's GamePlugin::messages. Call after the plugin database
  // refreshes so the Plugins tab tooltip can render them.
  void collect_diagnostics(const std::string &game_id, PluginDb::Database &db);

  // V2 reports game-wide problems. Copy plugin-owned strings before returning.
  [[nodiscard]] std::vector<std::string>
  game_diagnostics(const std::string &game_id) const;

private:
  LoadGuard load_guard_;
  ForeignLoader foreign_loader_;
  GameActivation game_activation_;
  std::vector<DiscoveryResult> discovery_;
  bool load_native(const std::string &path);
  void *dlopen_handle(const std::string &path);
  bool validate_game_dir_impl(const std::string &game_id,
                              const std::filesystem::path &dir) const;
  void unload_all();

  std::vector<PluginInfo> plugins_;
  std::vector<std::string> disabled_plugins_;
  StageRegistry stage_registry_;
  HookRegistry hook_registry_;
  GameCapabilities capabilities_;
  ToolRegistry tool_registry_;
  GameKnowledge knowledge_;
  ImageDiffProvider image_diff_;
};

}  // namespace engine
