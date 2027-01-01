#include "engine/plugin_host/plugin_loader.h"
#include "engine/events/event_bus.h"
#include "engine/log/logger.h"
#include "engine/instance/instance.h"
#include "engine/util/fs_utils.h"
#include "engine/vfs/path_resolver.h"
#include "engine/game/esp/plugin_database.h"
#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_registration_sink.h"
#include "engine/game/registry/capability_manifest.h"
#include "engine/game/saves/save_reader.h"
#include "engine/mod/meta/category_set_registry.h"
#include "engine/mod/model/mod.h"
#include "engine/pipeline/fomod_stage.h"
#include "engine/pipeline/pipeline.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/plugin_host/deploy_strategy_registry.h"
#include "engine/plugin_host/diagnose_registry.h"
#include "engine/plugin_host/diagnostics_registry.h"
#include "engine/plugin_host/file_mapper_registry.h"
#include "engine/plugin_host/hook_registry.h"
#include "engine/plugin_host/order_encoding_registry.h"
#include "engine/plugin_host/plugin_settings_registry.h"
#include "engine/plugin_host/python_loader.h"
#include "engine/plugin_host/requirements_registry.h"
#include "engine/plugin_host/save_parser_registry.h"
#include "engine/plugin_host/tool_registry.h"
#include "engine/sort/sorter/abi.h"
#include "engine/sort/sorter/registry.h"

#include "gmm_abi_v1.h"
#include "gmm_abi_v2.h"
#include "gmm_abi_v3.h"
#if __has_include("gmm_abi_extensions.h")
#include "gmm_abi_extensions.h"
#endif

#include "platform/platform.h"

// v2 IPluginPreview backing store. Header-only + Qt-free so the engine can
// populate it without linking the UI library (keeps gmm_engine Qt-free and
// avoids an engine->ui link cycle). The UI casts the returned void* to
// QWidget*.
#include "ui/preview/preview_registry.h"

#include <fstream>
#include <algorithm>
#include <atomic>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>

namespace engine {

using Outcome = DiscoveryResult::Kind;

// Bridging context passed as user_data to plugin registration callbacks
struct RegistrationBridge {
  PluginLoader *loader       = nullptr;
  PluginInfo *current_plugin = nullptr;
  // The per-load RegistrationSink every cb_* effect routes through. Set by
  // load_plugin right before the plugin's register function runs; the sink
  // wraps the same loader + current_plugin.
  RegistrationSink *sink = nullptr;

  // A plugin can declare its game after its hooks. Bind runtime callbacks
  // only once the primary identity is final, never to a provisional stem.
  struct PendingHook {
    std::string tag;
    GmmHookFnV2 fn;
    int priority;
    void *user_data;
  };
  std::vector<PendingHook> pending_hooks;

  void register_hook(const char *tag, const char *data, GmmHookFnV2 fn, int priority,
                     void *user_data) {
    const std::string key = tag ? tag : "";
    const std::string value = data ? data : "";
    sink->knowledge_set(current_plugin->game_id, key, value);
    sink->hook_register(key, value, reinterpret_cast<void *>(fn), priority, user_data);
    if (fn)
      pending_hooks.push_back({key, fn, priority, user_data});
  }

  void publish_hooks() const {
    for (const auto &hook : pending_hooks)
      sink->hook_register_v2(hook.tag.c_str(), reinterpret_cast<void *>(hook.fn),
                             hook.priority, hook.user_data, current_plugin->path.c_str());
  }
};

namespace {

  // Reserve four distinct opaque values per invocation across all threads.
  // Never reuse a value, even when the same engine object is passed again.
  uintptr_t reserve_stage_tokens() {
    static std::atomic<uintptr_t> next{1};
    auto base = next.load(std::memory_order_relaxed);
    while (base <= std::numeric_limits<uintptr_t>::max() - 4) {
      if (next.compare_exchange_weak(base, base + 4, std::memory_order_relaxed))
        return base;
    }
    return 0;
  }

  struct ActiveStage {
    inline static thread_local ActiveStage *current = nullptr;
    ActiveStage *previous = current;
    Mod &mod;
    PipelineContext &ctx;
    GmmModHandle mod_h;
    GmmInstanceHandle instance_h;
    GmmConflictIndexHandle conflict_h;
    GmmProfileHandle profile_h;

    ActiveStage(Mod &m, PipelineContext &c, uintptr_t base)
        : mod(m), ctx(c), mod_h(reinterpret_cast<GmmModHandle>(base)),
          instance_h(c.instance ? reinterpret_cast<GmmInstanceHandle>(base + 1)
                                : nullptr),
          conflict_h(c.conflict_index
                         ? reinterpret_cast<GmmConflictIndexHandle>(base + 2)
                         : nullptr),
          profile_h(c.profile ? reinterpret_cast<GmmProfileHandle>(base + 3)
                              : nullptr) {
      current = this;
    }
    ActiveStage(const ActiveStage &) = delete;
    ActiveStage &operator=(const ActiveStage &) = delete;
    ~ActiveStage() { current = previous; }
  };

  // Check identity on the entry thread before touching a borrowed context.
  thread_local const void *g_registration = nullptr;

  template <typename Context>
  RegistrationBridge *active_bridge(Context *ctx) {
    if (!ctx || ctx != g_registration)
      return nullptr;
    return static_cast<RegistrationBridge *>(ctx->user_data);
  }

  template <typename Context, typename Entry>
  void invoke_registration(Context &ctx, Entry entry) {
    struct Restore {
      const void *previous = g_registration;
      ~Restore() { g_registration = previous; }
    } restore;
    g_registration = &ctx;
    entry(&ctx);
  }

  // Minimal JSON string escaping for the host->plugin result payloads.
  std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
      switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned int>(c));
          out += buf;
        } else {
          out += c;
        }
      }
    }
    return out;
  }

  // Preserve the registered v1 or v2 function type at the call site.
  template <typename Fn>
  StageFn make_stage_fn(Fn fn) {
    return [fn](Mod &mod, PipelineContext &ctx) -> bool {
      const auto base = reserve_stage_tokens();
      if (!base)
        return false;
      ActiveStage stage(mod, ctx, base);
      return fn(stage.mod_h, stage.instance_h, stage.conflict_h, stage.profile_h,
                nullptr) != 0;
    };
  }

}  // namespace

Mod *stage_handles::mod(const void *token) {
  auto *stage = ActiveStage::current;
  return stage && token == stage->mod_h ? &stage->mod : nullptr;
}

Instance *stage_handles::instance(const void *token) {
  auto *stage = ActiveStage::current;
  return stage && token && token == stage->instance_h ? stage->ctx.instance : nullptr;
}

ConflictIndex *stage_handles::conflict(const void *token) {
  auto *stage = ActiveStage::current;
  return stage && token && token == stage->conflict_h ? stage->ctx.conflict_index
                                                      : nullptr;
}

ProfileModel *stage_handles::profile(const void *token) {
  auto *stage = ActiveStage::current;
  return stage && token && token == stage->profile_h ? stage->ctx.profile : nullptr;
}


// Only InstallStage knows the final folder after sanitization and Rename.
extern "C" const char *gmm_stage_mod_dir(GmmModHandle mod) {
  if (!stage_handles::mod(mod))
    return nullptr;
  auto *ctx = &ActiveStage::current->ctx;
  if (ctx->installed_mod_folder.empty())
    return nullptr;
  auto root = ctx->mods_dir;
  if (root.empty() && ctx->instance)
    root = ctx->instance->path_for(InstanceKind::Mods);
  if (root.empty())
    return nullptr;
  static thread_local std::string path;
  path = (root / ctx->installed_mod_folder).string();
  return path.c_str();
}

// Mirror DeployStage's target selection without creating directories.
extern "C" const char *gmm_stage_deploy_target(GmmModHandle mod) {
  auto *m = stage_handles::mod(mod);
  if (!m)
    return nullptr;
  auto *ctx = &ActiveStage::current->ctx;
  if (ctx->game_dir.empty())
    return nullptr;
  const auto &root = ctx->staging_dir.empty() ? ctx->game_dir : ctx->staging_dir;
  auto target = root / ctx->deploy_prefix;
  const auto resolved = vfs::PathResolver(root).resolve(ctx->deploy_prefix);
  std::error_code ec;
  if (resolved && resolved->exists() &&
      std::filesystem::is_directory(resolved->absolute(), ec))
    target = resolved->absolute();
  if (ctx->deploy_include_mod_id)
    target /= m->id;
  static thread_local std::string path;
  path = target.string();
  return path.c_str();
}

// ABI callback implementations
static void cb_register_identity(GmmRegistrationCtx *ctx, uint32_t steam_appid,
                                 const char *gog_id, const char *epic_namespace,
                                 const char *nexus_domain, const char *display_name,
                                 const char *exe_windows, const char *exe_linux,
                                 const char *exe_macos) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  GameDescriptor desc;
  desc.provenance  = DescriptorProvenance::CompiledV1;
  desc.plugin_path = bridge->current_plugin->path;
  desc.steam_appid = steam_appid;
  if (gog_id)
    desc.gog_id = gog_id;
  if (epic_namespace)
    desc.epic_namespace = epic_namespace;
  if (nexus_domain)
    desc.nexus_domain = nexus_domain;
  if (display_name)
    desc.display_name = display_name;
  if (exe_windows)
    desc.exe_windows = exe_windows;
  if (exe_linux)
    desc.exe_linux = exe_linux;
  if (exe_macos)
    desc.exe_macos = exe_macos;

  // The v1 ABI has no game_id argument: the duplicate check keys on the
  // plugin's game_id (the .so stem).
  bridge->sink->add_entity(desc, bridge->current_plugin->game_id);

  Logger::instance().debug(
      "Plugin registered identity: appid=" + std::to_string(steam_appid) +
      " name=" + (display_name ? display_name : bridge->current_plugin->game_id) +
      " nexus=" + (nexus_domain ? std::string(nexus_domain) : "none"));
}

static void cb_register_meta(GmmRegistrationCtx *ctx, const char *author,
                             const char *version, const char *description) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->plugin_meta(nullptr, author, version, description);
}

static void cb_register_category(GmmRegistrationCtx *ctx, const char *category) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->category_register(category);
}

static void cb_register_categories(GmmRegistrationCtx *ctx, const int *ids,
                                   const char *const *names, const int *parent_ids,
                                   size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;
  RegistrationSink::categories_register(bridge->current_plugin, ids, names, parent_ids,
                                        count);
}

static void cb_register_settings(GmmRegistrationCtx *ctx, const char *const *keys,
                                 const char *const *values, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !keys || !values)
    return;

  bridge->sink->settings_register(keys, values, count, nullptr);
}

static void cb_register_settings_tab(GmmRegistrationCtx *ctx, const char *title,
                                     const char *const *keys, const char *const *types,
                                     const char *const *defaults,
                                     const char *const *options, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !title || !keys || !types)
    return;

  bridge->sink->settings_tab_register(title, keys, types, defaults, options, count,
                                      nullptr);
}

static void cb_register_diagnostics(GmmRegistrationCtx *ctx, GmmDiagnosticsFn fn,
                                    void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  DiagnosticsRegistry::instance().register_provider(
      bridge->current_plugin->game_id, fn, user_data, bridge->current_plugin->path);
}

static void cb_register_save_parser(GmmRegistrationCtx *ctx, const char *game_id,
                                    GmmSaveParserFn fn, int priority, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string gid = game_id ? game_id : bridge->current_plugin->game_id;
  if (gid.empty() || !fn) {
    Logger::instance().warn("Save parser registered with empty game_id or null fn");
    return;
  }

  bridge->sink->save_parser_register(
      gid,
      [fn, user_data](const std::filesystem::path &path,
                      const std::string &game_id) -> SaveGame {
        GmmSaveGameC c_out = {};
        if (!fn(path.string().c_str(), game_id.c_str(), &c_out, user_data)) {
          throw SaveParseError("plugin parser returned 0");
        }
        SaveGame out;
        out.file_path     = c_out.file_path ? c_out.file_path : "";
        out.game_id       = c_out.game_id ? c_out.game_id : game_id;
        out.creation_time = c_out.creation_time;
        out.pc_name       = c_out.pc_name ? c_out.pc_name : "";
        out.pc_level      = c_out.pc_level;
        out.pc_location   = c_out.pc_location ? c_out.pc_location : "";
        out.save_number   = c_out.save_number;
        for (uint32_t i = 0; i < c_out.plugin_count && i < GMM_SAVE_MAX_PLUGINS; ++i) {
          out.plugins.push_back(c_out.plugins[i] ? c_out.plugins[i] : "");
          free(c_out.plugins[i]);
        }
        for (uint32_t i = 0; i < c_out.light_plugin_count && i < GMM_SAVE_MAX_PLUGINS;
             ++i) {
          out.light_plugins.push_back(c_out.light_plugins[i] ? c_out.light_plugins[i]
                                                             : "");
          free(c_out.light_plugins[i]);
        }
        free(c_out.file_path);
        free(c_out.game_id);
        free(c_out.pc_name);
        free(c_out.pc_location);
        return out;
      },
      priority, user_data);
  Logger::instance().debug("Plugin registered save parser for game=" + gid);
}

static void cb_register_animation_parser(GmmRegistrationCtx *ctx, const char *game_id,
                                         const char *file_extension,
                                         GmmAnimationParserFn fn, int priority,
                                         void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  // A NULL game_id means the parser is non-game-specific (file-format based,
  // applies to every game) and is registered under the empty/global game_id.
  // This is what lets a generic plugin such as ANM2 serve any game
  // without being re-registered per game. An explicit game_id scopes the
  // parser to that one game (and overrides any global parser for it).
  std::string gid = game_id ? game_id : "";
  if (!fn) {
    Logger::instance().warn("Animation parser registered with null fn");
    return;
  }

  auto feature = std::make_shared<AnimationParserFeature>(
      [fn, user_data](const std::string &file_path, const std::string &base_dir)
          -> std::optional<AnimationParserFeature::AnimationData> {
        GmmAnimationDataC c_out = {};
        if (!fn(file_path.c_str(), base_dir.c_str(), &c_out, user_data)) {
          return std::nullopt;
        }
        AnimationParserFeature::AnimationData data;
        data.fps           = c_out.fps;
        data.canvas_width  = c_out.canvas_width;
        data.canvas_height = c_out.canvas_height;
        for (size_t fi = 0; fi < c_out.frame_count; ++fi) {
          auto &cf = c_out.frames[fi];
          AnimationParserFeature::Frame frame;
          frame.delay_ms = cf.delay_ms;
          for (size_t li = 0; li < cf.layer_count; ++li) {
            auto &cl = cf.layers[li];
            AnimationParserFeature::LayerItem layer;
            layer.x      = cl.x;
            layer.y      = cl.y;
            layer.width  = cl.width;
            layer.height = cl.height;
            if (cl.rgba_pixels && cl.pixel_count > 0) {
              layer.rgba_pixels.assign(cl.rgba_pixels, cl.rgba_pixels + cl.pixel_count);
              free(cl.rgba_pixels);
            }
            frame.layers.push_back(std::move(layer));
          }
          data.frames.push_back(std::move(frame));
          free(cf.layers);
        }
        free(c_out.frames);
        return data;
      });

  bridge->sink->animation_parser_register(gid, std::move(feature), priority,
                                          bridge->current_plugin->path);
  Logger::instance().debug("Plugin registered animation parser for game=" + gid);
}

static void cb_register_game_feature(GmmRegistrationCtx *ctx, const char *game_id,
                                     const char *feature_type, int priority,
                                     const char *const *folder_names,
                                     size_t folder_count,
                                     const char *const *file_extensions,
                                     size_t extension_count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->game_feature_register(game_id, feature_type, priority, folder_names,
                                      folder_count, file_extensions, extension_count);
}

static void cb_register_game_feature_data(GmmRegistrationCtx *ctx, const char *game_id,
                                          const char *feature_type, int priority,
                                          const char *const *keys,
                                          const char *const *values, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->game_feature_data_register(game_id, feature_type, priority, keys,
                                           values, count);
}

static void cb_subscribe_event(GmmRegistrationCtx *ctx, const char *event_id,
                               GmmEventFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;
  if (!event_id || !fn) {
    Logger::instance().warn("subscribe_event called with null event_id/fn");
    return;
  }

  // The bus owns the std::function, so the captured GmmEventFn+user_data
  // live for the subscription's lifetime; unload_all() drops every
  // subscription registered under this plugin's path before dlclose, so the
  // pointer never outlives the .so that owns fn.
  engine::EventBus::instance().subscribe(
      event_id,
      [fn, user_data](const std::string &eid, const std::string &payload) {
        fn(eid.c_str(), payload.c_str(), user_data);
      },
      bridge->current_plugin->path);

  Logger::instance().debug("Plugin subscribed to event: " + std::string(event_id) +
                           " (plugin=" + bridge->current_plugin->game_id + ")");
}

// P1.4 - GmmHostUi::fomod_wizard: the plugin's Fomod stage handler asks the
// host to run the FOMOD wizard + install for the mod it is processing. The
// engine's Qt-free FomodStage does all the work (detect fomod/, parse
// ModuleConfig.xml, apply the chosen options to the staging dir, flatten);
// the wizard itself is the host's fomod_query_cb (wired by the UI to the
// native dialog), invoked on the pipeline thread exactly as in the core
// FomodStage path. The outcome goes back to the plugin as JSON.
//
// No ctx is passed: the pipeline context of the plugin's running stage comes
// from the thread-local set around the handler invocation, so the plugin can
// call this from a handler it cached the function pointer of - never from a
// cached GmmRegistrationCtx (that is host storage, valid only for
// gmm_register_v1).
static int cb_fomod_wizard(GmmModHandle mod, char *out_json, size_t out_capacity) {
  auto *m = stage_handles::mod(mod);
  if (!m || !out_json || out_capacity == 0)
    return 0;
  out_json[0] = '\0';

  PipelineContext *pctx = &ActiveStage::current->ctx;
  FomodStage stage;
  const bool ok = stage.execute(*m, *pctx);

  // Serialize the outcome. fomod_detected separates "not a FOMOD"
  // (pass-through) from a real FOMOD install; canceled vs failed via the
  // stage's own context flag (FomodStage sets ctx.canceled on wizard
  // cancel). choices carries the persisted fomod.json object verbatim.
  std::string json;
  if (!pctx->fomod_detected) {
    json = "{\"outcome\":\"not_fomod\"}";
  } else if (pctx->canceled) {
    json = "{\"outcome\":\"canceled\"}";
  } else if (!ok) {
    json = "{\"outcome\":\"failed\"}";
  } else {
    json = "{\"outcome\":\"installed\",\"final_name\":\"" + json_escape(m->name) +
           "\",\"choices\":" +
           (pctx->fomod_choices_json.empty() ? "null" : pctx->fomod_choices_json) + "}";
  }
  if (json.size() >= out_capacity) {
    Logger::instance().warn(
        "host_ui.fomod_wizard: result does not fit the plugin buffer");
    return 0;
  }
  std::memcpy(out_json, json.c_str(), json.size() + 1);
  return 1;
}

/* v2 wrapper: casts void* back to GmmModHandle for the v1 cb_fomod_wizard */
static int cb_fomod_wizard_v2(void *mod, char *out_json, size_t out_capacity) {
  return cb_fomod_wizard(static_cast<GmmModHandle>(mod), out_json, out_capacity);
}

static void cb_register_stage_claim(GmmRegistrationCtx *ctx, const char *stage_name,
                                    GmmStageFn fn, int priority) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string stage = stage_name ? stage_name : "";
  if (stage.empty() || !fn)
    return;

  bridge->sink->stage_claim_register(bridge->current_plugin->game_id, stage,
                                     make_stage_fn(fn),
                                     priority);
}

static void cb_register_wildcard_stage_claim(GmmRegistrationCtx *ctx,
                                             const char *game_id,
                                             const char *stage_name, GmmStageFn fn,
                                             int priority) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  // NULL/empty game_id = wildcard (applies to all games)
  std::string gid   = game_id ? game_id : "";
  std::string stage = stage_name ? stage_name : "";
  if (stage.empty() || !fn)
    return;

  bridge->sink->stage_claim_register(
      gid, stage, make_stage_fn(fn), priority);
}

static void cb_register_hook(GmmRegistrationCtx *ctx, const char *tag, const char *data,
                             GmmHookFn fn, int priority, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (bridge && bridge->current_plugin)
    bridge->register_hook(tag, data, fn, priority, user_data);
}

static void cb_register_order_encoding(GmmRegistrationCtx *ctx, GmmOrderEncodingFn fn) {
  auto *bridge = active_bridge(ctx);
  if (!bridge)
    return;

  Logger::instance().warn("V1 order encoding is unsupported and ignored");
  (void)fn;
}

static void cb_register_deploy_strategy(GmmRegistrationCtx *ctx, GmmDeployFn deploy_fn,
                                        GmmRemoveFn remove_fn) {
  auto *bridge = active_bridge(ctx);
  if (!bridge)
    return;

  Logger::instance().warn("V1 deploy and removal callbacks are unsupported and ignored");
  (void)deploy_fn;
  (void)remove_fn;
}

// Convert snake_case tool id to Title Case for display (e.g. "event_bus_viewer"
// -> "Event Bus Viewer"). Lives in game_registration_sink.cpp; the sink owns
// the tool registration effect.

static void cb_register_tool(GmmRegistrationCtx *ctx, const char *tool_id,
                             const char *kind, void (*invoke_fn)(void *),
                             void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string kind_str    = kind ? kind : "advisory";
  const ExternalTool tool = bridge->sink->tool_register(
      tool_id, kind, reinterpret_cast<void *>(invoke_fn), user_data, false);

  Logger::instance().debug("Plugin registered tool: " + tool.tool_id + " (" + kind_str +
                           ") for game=" + tool.game_id);
}

static void cb_register_image_diff(GmmRegistrationCtx *ctx, GmmImageDiffFn fn,
                                   void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge)
    return;

  bridge->loader->register_image_diff(fn, user_data);

  Logger::instance().debug("Plugin registered image diff provider");
}

static void cb_register_sort_provider(GmmRegistrationCtx *ctx, const char *game_id,
                                      SortFn sort_fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge)
    return;

  std::string gid = game_id ? game_id : "";
  if (gid.empty()) {
    Logger::instance().warn("Sort provider registered with empty game_id");
    return;
  }

  bridge->sink->sort_provider_register(gid, reinterpret_cast<void *>(sort_fn),
                                       user_data);

  Logger::instance().debug("Plugin registered sort provider for game=" + gid);
}

static void cb_register_capability(GmmRegistrationCtx *ctx, const char *capability,
                                   const char *display_name, const char *data_path,
                                   const char *description,
                                   const char *protocol_handler,
                                   const char *website_domain,
                                   const char *supported_platforms) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->capability_register(capability, display_name, data_path, description,
                                    protocol_handler, website_domain,
                                    supported_platforms, nullptr, nullptr);
}

static void cb_register_tab(GmmRegistrationCtx *ctx, const char *capability,
                            const char *display_name, const char *data_path,
                            const char *description, const char *protocol_handler,
                            const char *website_domain, const char *supported_platforms,
                            const char *insert_before, const char *insert_after) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->capability_register(capability, display_name, data_path, description,
                                    protocol_handler, website_domain,
                                    supported_platforms, insert_before, insert_after);
}

// ---------------------------------------------------------------------------
// v2 ABI callbacks
//
// These mirror the v1 RegistrationBridge callbacks but operate on the v2
// GmmRegistrationCtxV2 and store into the same internal registries (or, for
// v2-only concepts with no v1 equivalent, onto PluginInfo). The v1 path is
// left untouched; the two sets of callbacks share only the RegistrationBridge
// plumbing (loader + current_plugin).
// ---------------------------------------------------------------------------

static void cb_v2_register_plugin(GmmRegistrationCtxV2 *ctx, GmmPluginInfo info) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->plugin_meta(info.name, info.author, info.version, info.description);
}

static void cb_v2_register_settings(GmmRegistrationCtxV2 *ctx, const char *const *keys,
                                    const char *const *values, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !keys || !values)
    return;

  bridge->sink->settings_register(keys, values, count,
                                  bridge->current_plugin->plugin_name.c_str());
}

static void cb_v2_register_settings_tab(GmmRegistrationCtxV2 *ctx, const char *title,
                                        const char *const *keys,
                                        const char *const *types,
                                        const char *const *defaults,
                                        const char *const *options, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !title || !keys || !types)
    return;

  bridge->sink->settings_tab_register(title, keys, types, defaults, options, count,
                                      bridge->current_plugin->plugin_name.c_str());
}

static void cb_v2_register_requirements(GmmRegistrationCtxV2 *ctx, GmmRequirementsFn fn,
                                        void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !fn)
    return;

  bridge->sink->requirements_register(reinterpret_cast<void *>(fn), user_data);
}

static void cb_v2_register_diagnostics(GmmRegistrationCtxV2 *ctx, const char *game_id,
                                       GmmDiagnoseFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !fn)
    return;

  bridge->sink->diagnostics_register(game_id, reinterpret_cast<void *>(fn), user_data);
}

static void cb_v2_register_game(GmmRegistrationCtxV2 *ctx, GmmGameInfo info) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  GameDescriptor desc;
  desc.provenance  = DescriptorProvenance::CompiledV2;
  desc.plugin_path = bridge->current_plugin->path;
  if (info.game_id)
    desc.id = info.game_id;
  if (info.display_name)
    desc.display_name = info.display_name;
  desc.steam_appid = info.steam_appid;
  if (info.nexus_domain)
    desc.nexus_domain = info.nexus_domain;
  if (info.gog_id)
    desc.gog_id = info.gog_id;
  if (info.epic_namespace)
    desc.epic_namespace = info.epic_namespace;
  if (info.exe_windows)
    desc.exe_windows = info.exe_windows;
  if (info.exe_linux)
    desc.exe_linux = info.exe_linux;
  if (info.exe_macos)
    desc.exe_macos = info.exe_macos;

  bridge->sink->add_entity(desc, info.game_id ? info.game_id : "");

  Logger::instance().debug(
      "Plugin registered game: id=" + bridge->current_plugin->game_id +
      " name=" + bridge->current_plugin->game_display_name +
      " nexus=" + (info.nexus_domain ? std::string(info.nexus_domain) : "none"));
}

static void cb_v2_register_game_feature(GmmRegistrationCtxV2 *ctx,
                                        const char *feature_type, int priority,
                                        const char *const *folder_names,
                                        size_t folder_count,
                                        const char *const *file_extensions,
                                        size_t extension_count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  // v2 has no explicit game_id on this call; scope to the plugin's own game.
  bridge->sink->game_feature_register(nullptr, feature_type, priority, folder_names,
                                      folder_count, file_extensions, extension_count);
}

static void cb_v2_register_game_feature_data(GmmRegistrationCtxV2 *ctx,
                                             const char *feature_type, int priority,
                                             const char *const *keys,
                                             const char *const *values, size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->game_feature_data_register(nullptr, feature_type, priority, keys,
                                           values, count);
}

static void cb_v2_register_hook(GmmRegistrationCtxV2 *ctx, const char *tag,
                                const char *data, GmmHookFnV2 fn, int priority,
                                void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (bridge && bridge->current_plugin)
    bridge->register_hook(tag, data, fn, priority, user_data);
}

static void cb_v2_register_order_encoding(GmmRegistrationCtxV2 *ctx,
                                          GmmOrderEncodingFnV2 fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->order_encoding_register(reinterpret_cast<void *>(fn), user_data);
}

static void cb_v2_register_deploy_strategy(GmmRegistrationCtxV2 *ctx,
                                           GmmDeployFnV2 deploy_fn,
                                           GmmRemoveFnV2 remove_fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->deploy_strategy_register(reinterpret_cast<void *>(deploy_fn),
                                         reinterpret_cast<void *>(remove_fn),
                                         user_data);
}

static void cb_v2_register_file_mapper(GmmRegistrationCtxV2 *ctx, const char *game_id,
                                       GmmFileMapperFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !fn)
    return;

  bridge->sink->file_mapper_register(game_id, reinterpret_cast<void *>(fn), user_data);
}

static void cb_v2_register_sort_provider(GmmRegistrationCtxV2 *ctx, GmmSortFn sort_fn,
                                         void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge)
    return;

  std::string gid = bridge->current_plugin ? bridge->current_plugin->game_id : "";
  if (gid.empty()) {
    Logger::instance().warn("Sort provider registered with empty game_id");
    return;
  }

  bridge->sink->sort_provider_register(gid, reinterpret_cast<void *>(sort_fn),
                                       user_data);

  Logger::instance().debug("Plugin registered v2 sort provider for game=" + gid);
}

static void cb_v2_register_stage_claim(GmmRegistrationCtxV2 *ctx,
                                       const char *stage_name, GmmStageFnV2 fn,
                                       int priority) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string stage = stage_name ? stage_name : "";
  if (stage.empty() || !fn)
    return;

  bridge->sink->stage_claim_register(bridge->current_plugin->game_id, stage,
                                     make_stage_fn(fn),
                                     priority);
}

static void cb_v2_register_wildcard_stage_claim(GmmRegistrationCtxV2 *ctx,
                                                const char *game_id,
                                                const char *stage_name, GmmStageFnV2 fn,
                                                int priority) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string gid   = game_id ? game_id : "";
  std::string stage = stage_name ? stage_name : "";
  if (stage.empty() || !fn)
    return;

  bridge->sink->stage_claim_register(
      gid, stage, make_stage_fn(fn), priority);
}

// Optional matching release for hosts exporting the Core extension symbols.
extern "C" void gmm_release_resolved_file(char *path) {
  std::free(path);
}

static char *cb_v2_resolve_file(const char *root, const char *relative_path,
                                void *user_data) {
  if (!root || !relative_path)
    return nullptr;
  const auto gf = engine::vfs::PathResolver(std::filesystem::path(root))
                      .resolve(std::string(relative_path));
  if (!gf)
    return nullptr;
  const std::string s = gf->absolute().string();
  char *out           = static_cast<char *>(std::malloc(s.size() + 1));
  if (out) {
    std::memcpy(out, s.c_str(), s.size() + 1);
  }
  return out;
}

static void cb_v2_register_preview(GmmRegistrationCtxV2 *ctx,
                                   const char *file_extension, void *preview_data,
                                   GmmPreviewFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  Logger::instance().debug(
      "[PluginLoader] cb_v2_register_preview: ctx=" +
      std::to_string(reinterpret_cast<uintptr_t>(ctx)) +
      " file_extension=" + (file_extension ? std::string(file_extension) : "NULL") +
      " fn=" + std::to_string(reinterpret_cast<uintptr_t>(fn)) +
      " user_data=" + std::to_string(reinterpret_cast<uintptr_t>(user_data)));
  if (!bridge || !bridge->current_plugin || !fn) {
    Logger::instance().debug(
        "[PluginLoader] cb_v2_register_preview: ABORT bridge=" +
        std::to_string(reinterpret_cast<uintptr_t>(bridge)) +
        " plugin=" + (bridge && bridge->current_plugin ? "valid" : "NULL"));
    return;
  }
  Logger::instance().debug("[PluginLoader] cb_v2_register_preview: plugin=" +
                           bridge->current_plugin->plugin_name +
                           " path=" + bridge->current_plugin->path);

  bridge->sink->preview_register(file_extension, preview_data,
                                 reinterpret_cast<void *>(fn), user_data);
}

static void cb_v2_register_tool(GmmRegistrationCtxV2 *ctx, const char *tool_id,
                                const char *kind, GmmToolInvokeFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string kind_str    = kind ? kind : "advisory";
  const ExternalTool tool = bridge->sink->tool_register(
      tool_id, kind, reinterpret_cast<void *>(fn), user_data, true);

  Logger::instance().debug("Plugin registered v2 tool: " + tool.tool_id + " (" +
                           kind_str + ") for game=" + tool.game_id);
}

static void cb_v2_register_modpage(GmmRegistrationCtxV2 *ctx, const char *url,
                                   GmmModPageDownloadFn fn, void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin || !fn)
    return;

  bridge->sink->modpage_register(url, reinterpret_cast<void *>(fn), user_data);
}

namespace {
  // Reject implausible lengths before walking plugin memory or allocating
  // host storage. A rejected list is never presented as a partial save.
  constexpr size_t max_save_items = 1u << 20;

  void check_strings(const char *const *items, size_t count,
                     size_t capacity = max_save_items) {
    if (count > capacity || (count && !items))
      throw SaveParseError("Invalid save string array or count");
    for (size_t i = 0; i < count; ++i) {
      if (!items[i])
        throw SaveParseError("Null entry in save string array");
    }
  }

  void copy_strings(std::vector<std::string> &dest, const char *const *items,
                    size_t count) {
    check_strings(items, count);
    dest.reserve(count);
    for (size_t i = 0; i < count; ++i)
      dest.emplace_back(items[i]);
  }

  // Only for the original malloc/free convention. Counted output and
  // overlays with release slots never reach these helpers.
  void free_strings(char **items, size_t count) {
    if (items && count <= max_save_items) {
      for (size_t i = 0; i < count; ++i)
        free(items[i]);
    }
    free(items);
  }

  void free_legacy_save(GmmSaveDataV2 *save) {
    free(save->file_path);
    free(save->game_id);
    free(save->pc_name);
    free(save->pc_location);
    for (uint32_t i = 0; i < GMM_SAVE_MAX_PLUGINS; ++i) {
      if (i < save->plugin_count)
        free(save->plugins[i]);
      if (i < save->light_plugin_count)
        free(save->light_plugins[i]);
      if (i < save->medium_plugin_count)
        free(save->medium_plugins[i]);
    }
    free(save->screenshot_rgba);
    free_strings(save->all_files, save->all_files_count);
  }

  void free_legacy_overlay(GmmSaveOverlayV2 *overlay) {
    free_strings(overlay->kv_keys, overlay->kv_count);
    free_strings(overlay->kv_values, overlay->kv_count);
    free(overlay->title);
    free(overlay->subtitle);
    free(overlay);
  }

  void copy_overlay(SaveGame &out, const GmmSaveDataV2 &save,
                    const PluginLoader &loader, const std::string &game_id) {
    // Registration order is independent of parsing. Resolve the overlay
    // and its deallocator together while PluginCallbackScope pins both DSOs.
    const PluginInfo::SaveOverlay *best = nullptr;
    auto release = &free_legacy_overlay;
    for (const auto &plugin : loader.plugins()) {
      for (const auto &binding : plugin.save_overlays) {
        if (binding.game_id != game_id || (best && binding.priority <= best->priority))
          continue;
        best = &binding;
#ifdef GMM_EXTENSIONS_V1
        const auto *ext =
            static_cast<const GmmPluginExtensionsV1 *>(plugin.v2_extensions);
        release = ext && ext->release_overlay ? ext->release_overlay
                                              : &free_legacy_overlay;
#endif
      }
    }
    if (!best)
      return;
    const auto fn = reinterpret_cast<GmmSaveOverlayFnV2>(best->fn);
    std::unique_ptr<GmmSaveOverlayV2, decltype(release)> overlay(
        fn(&save, best->user_data), release);
    if (!overlay)
      return;
    check_strings(overlay->kv_keys, overlay->kv_count);
    check_strings(overlay->kv_values, overlay->kv_count);
    for (size_t i = 0; i < overlay->kv_count; ++i)
      out.overlay.push_back({overlay->kv_keys[i], overlay->kv_values[i]});
  }

  void copy_save_metadata(SaveGame &out, const GmmSaveDataV2 &save, uint64_t features,
                          const std::string &game_id) {
    // Validate the fixed view before an overlay can iterate it, even when
    // the authoritative plugin lists will come from the counted result.
    check_strings(save.plugins, save.plugin_count, GMM_SAVE_MAX_PLUGINS);
    check_strings(save.light_plugins, save.light_plugin_count, GMM_SAVE_MAX_PLUGINS);
    check_strings(save.medium_plugins, save.medium_plugin_count, GMM_SAVE_MAX_PLUGINS);
    out.file_path     = save.file_path ? save.file_path : "";
    out.game_id       = save.game_id ? save.game_id : game_id;
    out.creation_time = save.creation_time;
    out.pc_name       = save.pc_name ? save.pc_name : "";
    out.pc_level      = save.pc_level;
    out.pc_location   = save.pc_location ? save.pc_location : "";
    out.save_number   = save.save_number;
    if (features & GMM_FEATURE_SAVE_ALL_FILES)
      copy_strings(out.all_files, save.all_files, save.all_files_count);
    else
      check_strings(save.all_files, save.all_files_count);

    if (save.screenshot_rgba || save.screenshot_size || save.screenshot_width ||
        save.screenshot_height) {
      if (!save.screenshot_rgba || save.screenshot_width <= 0 ||
          save.screenshot_height <= 0)
        throw SaveParseError("Invalid save screenshot");
      const auto width = static_cast<size_t>(save.screenshot_width);
      const auto height = static_cast<size_t>(save.screenshot_height);
      if (width > out.screenshot.max_size() / 4 / height ||
          save.screenshot_size != width * height * 4)
        throw SaveParseError("Invalid save screenshot size");
      if (features & GMM_FEATURE_SAVE_SCREENSHOT) {
        out.screenshot.assign(save.screenshot_rgba,
                              save.screenshot_rgba + save.screenshot_size);
        out.screenshot_width  = save.screenshot_width;
        out.screenshot_height = save.screenshot_height;
      }
    }
  }
}  // namespace

static void cb_v2_register_save_parser(GmmRegistrationCtxV2 *ctx, const char *game_id,
                                       GmmSaveParserFnV2 fn, int priority,
                                       void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  std::string gid = game_id ? game_id : bridge->current_plugin->game_id;
  if (gid.empty() || !fn) {
    Logger::instance().warn("Save parser registered with empty game_id or null fn");
    return;
  }

  const auto features = bridge->current_plugin->features;
  PluginLoader *loader = bridge->loader;
#ifdef GMM_EXTENSIONS_V1
  const auto *ext =
      static_cast<const GmmPluginExtensionsV1 *>(bridge->current_plugin->v2_extensions);
#endif
  bridge->sink->save_parser_register(
      gid,
      [=](const std::filesystem::path &path, const std::string &game_id) -> SaveGame {
        SaveGame out;
#ifdef GMM_EXTENSIONS_V1
        if (ext) {
          const auto utf8 = path.u8string();
          GmmCountedSaveV1 result{};
          result.struct_size = sizeof(result);
          std::unique_ptr<GmmCountedSaveV1, decltype(ext->release_save)> guard(
              &result, ext->release_save);
          if (ext->parse_save(fn, user_data, reinterpret_cast<const char *>(utf8.c_str()),
                              game_id.c_str(), &result) != 1)
            throw SaveParseError("Counted save parser failed");
          if (result.struct_size != sizeof(result) ||
              (result.flags & GMM_SAVE_LIST_TRUNCATED))
            throw SaveParseError("Invalid or truncated counted save");
          copy_save_metadata(out, result.legacy, features, game_id);
          copy_strings(out.plugins, result.plugins.items, result.plugins.count);
          copy_strings(out.light_plugins, result.light_plugins.items,
                       result.light_plugins.count);
          copy_strings(out.medium_plugins, result.medium_plugins.items,
                       result.medium_plugins.count);
          if (loader)
            copy_overlay(out, result.legacy, *loader, gid);
          return out;
        }
#endif
        GmmSaveDataV2 save{};
        std::unique_ptr<GmmSaveDataV2, decltype(&free_legacy_save)> guard(
            &save, free_legacy_save);
        if (!fn(path.string().c_str(), game_id.c_str(), &save, user_data))
          throw SaveParseError("plugin v2 parser returned 0");
        copy_save_metadata(out, save, features, game_id);
        copy_strings(out.plugins, save.plugins, save.plugin_count);
        copy_strings(out.light_plugins, save.light_plugins, save.light_plugin_count);
        if (features & GMM_FEATURE_SAVE_MEDIUM)
          copy_strings(out.medium_plugins, save.medium_plugins, save.medium_plugin_count);
        if (loader)
          copy_overlay(out, save, *loader, gid);
        return out;
      },
      priority, user_data);
  Logger::instance().debug("Plugin registered v2 save parser for game=" + gid);
}

// v2.1+ additive tail-append slots. See gmm_abi_v2.h 3a1484c + Workspace-vc69.
// Each callback mirrors the MO2 IPluginGame / IPluginSaveParser registration
// shape (no Qt types across the ABI, plain data + function pointers only).
// The engine stores the captured data on PluginInfo; consumers (game
// detection, instance/game model, Saves tab) reach in there. We deliberately
// do NOT invoke these callbacks at registration time beyond capturing them -
// they're cheap to keep and the rest of the engine consults them lazily.
static void cb_v2_register_game_validator(GmmRegistrationCtxV2 *ctx,
                                          const char *game_id, GmmLooksValidFn fn,
                                          void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->game_validator_register(game_id, reinterpret_cast<void *>(fn),
                                        user_data);
}

static void cb_v2_register_game_variant(GmmRegistrationCtxV2 *ctx, const char *game_id,
                                        const char *variant_id,
                                        const char *display_name) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->game_variant_register(game_id, variant_id, display_name);
}

static void cb_v2_register_save_overlay(GmmRegistrationCtxV2 *ctx, const char *game_id,
                                        GmmSaveOverlayFnV2 fn, int priority,
                                        void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->save_overlay_register(game_id, reinterpret_cast<void *>(fn), priority,
                                      user_data);
}

static void cb_v2_register_animation_parser(GmmRegistrationCtxV2 *ctx,
                                            const char *game_id,
                                            const char *file_extension,
                                            GmmAnimationParserFnV2 fn, int priority,
                                            void *user_data) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  // A NULL game_id means the parser is non-game-specific (file-format based,
  // applies to every game) and is registered under the empty/global game_id.
  std::string gid = game_id ? game_id : "";
  if (!fn) {
    Logger::instance().warn("Animation parser registered with null fn");
    return;
  }

  auto feature = std::make_shared<AnimationParserFeature>(
      [fn, user_data](const std::string &file_path, const std::string &base_dir)
          -> std::optional<AnimationParserFeature::AnimationData> {
        GmmAnimationDataV2 c_out = {};
        if (!fn(file_path.c_str(), base_dir.c_str(), &c_out, user_data)) {
          return std::nullopt;
        }
        AnimationParserFeature::AnimationData data;
        data.fps           = c_out.fps;
        data.canvas_width  = c_out.canvas_width;
        data.canvas_height = c_out.canvas_height;

        // Pass through the raw animation pointer from the plugin for
        // on-demand rendering. The plugin owns this memory.
        data.raw_animation           = c_out.raw_animation;
        data.on_demand_canvas_width  = c_out.canvas_width;
        data.on_demand_canvas_height = c_out.canvas_height;
        data.on_demand_fps           = static_cast<int>(c_out.fps);
        data.on_demand_frame_count   = static_cast<int>(c_out.frame_count);

        // Wrap the plugin's render callback for on-demand frame generation.
        if (c_out.render_frame && c_out.raw_animation) {
          auto *raw       = c_out.raw_animation;
          auto *render_fn = c_out.render_frame;
          data.render_frame =
              [raw, render_fn](float time_ms) -> AnimationParserFeature::RenderResult {
            AnimationParserFeature::RenderResult result;
            int32_t w = 0, h = 0;
            uint8_t *pixels = render_fn(raw, time_ms, &w, &h);
            if (pixels && w > 0 && h > 0) {
              result.pixels.assign(pixels, pixels + (static_cast<size_t>(w) *
                                                     static_cast<size_t>(h) * 4));
              result.width  = w;
              result.height = h;
              free(pixels);
            }
            return result;
          };
        }

        for (size_t fi = 0; fi < c_out.frame_count; ++fi) {
          auto &cf = c_out.frames[fi];
          AnimationParserFeature::Frame frame;
          frame.delay_ms = cf.delay_ms;
          for (size_t li = 0; li < cf.layer_count; ++li) {
            auto &cl = cf.layers[li];
            AnimationParserFeature::LayerItem layer;
            layer.x      = cl.x;
            layer.y      = cl.y;
            layer.width  = cl.width;
            layer.height = cl.height;
            if (cl.rgba_pixels && cl.pixel_count > 0) {
              layer.rgba_pixels.assign(cl.rgba_pixels, cl.rgba_pixels + cl.pixel_count);
              free(cl.rgba_pixels);
            }
            frame.layers.push_back(std::move(layer));
          }
          data.frames.push_back(std::move(frame));
          free(cf.layers);
        }
        free(c_out.frames);

        /* Convert named animation states (new in ABI v2.1) */
        for (size_t si = 0; si < c_out.state_count; ++si) {
          auto &cs = c_out.states[si];
          AnimationParserFeature::AnimationState state;
          if (cs.name) {
            state.name = std::string(cs.name);
            free(cs.name);
          }
          state.canvas_width  = cs.canvas_width;
          state.canvas_height = cs.canvas_height;
          state.raw_animation = cs.raw_animation;
          // Create per-state render callback that captures this state's own
          // raw_animation pointer (not the top-level one which is the first state).
          if (cs.render_frame && cs.raw_animation) {
            auto *raw       = cs.raw_animation;
            auto *render_fn = cs.render_frame;
            state.render_frame =
                [raw,
                 render_fn](float time_ms) -> AnimationParserFeature::RenderResult {
              AnimationParserFeature::RenderResult result;
              int32_t w = 0, h = 0;
              uint8_t *pixels = render_fn(raw, time_ms, &w, &h);
              if (pixels && w > 0 && h > 0) {
                result.pixels.assign(pixels, pixels + (static_cast<size_t>(w) *
                                                       static_cast<size_t>(h) * 4));
                result.width  = w;
                result.height = h;
                free(pixels);
              }
              return result;
            };
            state.on_demand_canvas_width  = cs.canvas_width;
            state.on_demand_canvas_height = cs.canvas_height;
            state.on_demand_fps           = static_cast<int>(c_out.fps);
            state.on_demand_frame_count   = static_cast<int>(cs.frame_count);
          }
          for (size_t fi = 0; fi < cs.frame_count; ++fi) {
            auto &cf = cs.frames[fi];
            AnimationParserFeature::Frame frame;
            frame.delay_ms = cf.delay_ms;
            for (size_t li = 0; li < cf.layer_count; ++li) {
              auto &cl = cf.layers[li];
              AnimationParserFeature::LayerItem layer;
              layer.x      = cl.x;
              layer.y      = cl.y;
              layer.width  = cl.width;
              layer.height = cl.height;
              if (cl.rgba_pixels && cl.pixel_count > 0) {
                layer.rgba_pixels.assign(cl.rgba_pixels,
                                         cl.rgba_pixels + cl.pixel_count);
                free(cl.rgba_pixels);
              }
              frame.layers.push_back(std::move(layer));
            }
            state.frames.push_back(std::move(frame));
            free(cf.layers);
          }
          free(cs.frames);
          data.states.push_back(std::move(state));
        }
        free(c_out.states);

        return data;
      });

  bridge->sink->animation_parser_register(gid, std::move(feature), priority,
                                          bridge->current_plugin->path);
  Logger::instance().debug("Plugin registered v2 animation parser for game=" + gid);
}

static void cb_v2_register_category(GmmRegistrationCtxV2 *ctx, const char *category) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->category_register(category);
}

static void cb_v2_register_categories(GmmRegistrationCtxV2 *ctx, const int *ids,
                                      const char *const *names, const int *parent_ids,
                                      size_t count) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;
  RegistrationSink::categories_register(bridge->current_plugin, ids, names, parent_ids,
                                        count);
}

static void cb_v2_register_tab(GmmRegistrationCtxV2 *ctx, const char *capability,
                               const char *display_name, const char *data_path,
                               const char *description, const char *protocol_handler,
                               const char *website_domain,
                               const char *supported_platforms,
                               const char *insert_before, const char *insert_after) {
  auto *bridge = active_bridge(ctx);
  if (!bridge || !bridge->current_plugin)
    return;

  bridge->sink->capability_register(capability, display_name, data_path, description,
                                    protocol_handler, website_domain,
                                    supported_platforms, insert_before, insert_after);
}

// v3 host services callbacks (gmm_abi_v3.h GmmHostServices).
static void v3_host_log(void *host_ctx, int level, const char *msg) {
  (void)host_ctx;
  if (!msg)
    return;
  switch (level) {
  case GMM_LOG_DEBUG:
    Logger::instance().debug(msg);
    break;
  case GMM_LOG_INFO:
    Logger::instance().info(msg);
    break;
  case GMM_LOG_WARN:
    Logger::instance().warn(msg);
    break;
  case GMM_LOG_ERROR:
    Logger::instance().error(msg);
    break;
  default:
    Logger::instance().info(msg);
    break;
  }
}

static const char *v3_host_resolve_path(void *host_ctx, const char *root,
                                        const char *rel) {
  (void)host_ctx;
  if (!root || !rel)
    return nullptr;
  const auto gf =
      engine::vfs::PathResolver(std::filesystem::path(root)).resolve(std::string(rel));
  if (!gf)
    return nullptr;
  const std::string s = gf->absolute().string();
  char *out           = static_cast<char *>(std::malloc(s.size() + 1));
  if (out)
    std::memcpy(out, s.c_str(), s.size() + 1);
  return out;
}

PluginLoader::~PluginLoader() {
  unload_all();
}

// ---- v3 adapter: legacy v1 (body moved verbatim from the old if-branch) ----
static bool load_legacy_v1(void *handle, const std::string &path, PluginLoader &loader,
                           PluginInfo &info, uint64_t /*features*/) {
  auto register_fn = reinterpret_cast<void (*)(GmmRegistrationCtx *)>(
      engine::shared_library_symbol(handle, "gmm_register_v1"));
  if (!register_fn) {
    Logger::instance().error("Plugin missing gmm_register_v1: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

  GmmRegistrationCtx ctx            = {};
  ctx.register_identity             = cb_register_identity;
  ctx.register_stage_claim          = cb_register_stage_claim;
  ctx.register_hook                 = cb_register_hook;
  ctx.register_order_encoding       = cb_register_order_encoding;
  ctx.register_deploy_strategy      = cb_register_deploy_strategy;
  ctx.register_tool                 = cb_register_tool;
  ctx.register_sort_provider        = cb_register_sort_provider;
  ctx.register_image_diff           = cb_register_image_diff;
  ctx.register_capability           = cb_register_capability;
  ctx.register_tab                  = cb_register_tab;
  ctx.register_meta                 = cb_register_meta;
  ctx.register_category             = cb_register_category;
  ctx.register_categories           = cb_register_categories;
  ctx.register_settings             = cb_register_settings;
  ctx.register_settings_tab         = cb_register_settings_tab;
  ctx.register_diagnostics          = cb_register_diagnostics;
  ctx.register_game_feature         = cb_register_game_feature;
  ctx.register_game_feature_data    = cb_register_game_feature_data;
  ctx.register_save_parser          = cb_register_save_parser;
  ctx.register_animation_parser     = cb_register_animation_parser;
  ctx.subscribe_event               = cb_subscribe_event;
  ctx.host_ui.fomod_wizard          = cb_fomod_wizard;
  ctx.register_wildcard_stage_claim = cb_register_wildcard_stage_claim;

  RegistrationBridge bridge;
  bridge.loader         = &loader;
  bridge.current_plugin = &info;

  RegistrationSink sink(loader, info);
  bridge.sink = &sink;

  ctx.user_data = &bridge;

  invoke_registration(ctx, register_fn);

  info.registered = true;
  loader.add_loaded_plugin(info);
  bridge.publish_hooks();

  Logger::instance().debug("Plugin registered: " + info.game_display_name + " (" +
                           path + ", game=" + info.game_id +
                           ", appid=" + std::to_string(info.steam_appid) + ")");
  return true;
}

// ---- v3 adapter: legacy v2 (body moved verbatim from the old else-if branch) ----
static bool load_legacy_v2(void *handle, const std::string &path, PluginLoader &loader,
                           PluginInfo &info, uint64_t /*features*/) {
  auto register_fn = reinterpret_cast<void (*)(GmmRegistrationCtxV2 *)>(
      engine::shared_library_symbol(handle, "gmm_register_v2"));
  if (!register_fn) {
    Logger::instance().error("Plugin missing gmm_register_v2: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

#ifdef GMM_EXTENSIONS_V1
  static_assert(GMM_FEATURE_SAVE_SCREENSHOT == GMM_V2_FEATURE_SAVE_SCREENSHOT);
  static_assert(GMM_FEATURE_SAVE_ALL_FILES == GMM_V2_FEATURE_SAVE_ALL_FILES);
  static_assert(GMM_FEATURE_SAVE_MEDIUM == GMM_V2_FEATURE_SAVE_MEDIUM);
  static_assert(GMM_FEATURE_SAVE_OVERLAY == GMM_V2_FEATURE_SAVE_OVERLAY);
  static_assert(GMM_FEATURE_GAME_VARIANTS == GMM_V2_FEATURE_GAME_VARIANTS);

  if (auto query = reinterpret_cast<GmmQueryExtensionsV1Fn>(
          engine::shared_library_symbol(handle, "gmm_query_extensions_v1"))) {
    const auto *ext = query(GMM_EXTENSIONS_V1, sizeof(GmmRegistrationCtxV2),
                            sizeof(GmmSaveDataV2));
    // A null response declines negotiation. Never register against a malformed
    // table, since falling back could free module-owned output on the host.
    if (ext && (ext->struct_size < sizeof(GmmPluginExtensionsV1) ||
                ext->version != GMM_EXTENSIONS_V1 || !ext->parse_save ||
                !ext->release_save)) {
      Logger::instance().error("Invalid v2 plugin extension table: " + path);
      engine::unload_shared_library(handle);
      return false;
    }
    info.v2_extensions = ext;
  }
#endif

  RegistrationBridge bridge;
  bridge.loader         = &loader;
  bridge.current_plugin = &info;

  RegistrationSink sink(loader, info);
  bridge.sink = &sink;

  GmmRegistrationCtxV2 ctx          = {};
  ctx.user_data                     = &bridge;
  ctx.register_plugin               = cb_v2_register_plugin;
  ctx.register_settings             = cb_v2_register_settings;
  ctx.register_settings_tab         = cb_v2_register_settings_tab;
  ctx.register_requirements         = cb_v2_register_requirements;
  ctx.register_diagnostics          = cb_v2_register_diagnostics;
  ctx.register_game                 = cb_v2_register_game;
  ctx.register_game_feature         = cb_v2_register_game_feature;
  ctx.register_game_feature_data    = cb_v2_register_game_feature_data;
  ctx.register_hook                 = cb_v2_register_hook;
  ctx.register_order_encoding       = cb_v2_register_order_encoding;
  ctx.register_deploy_strategy      = cb_v2_register_deploy_strategy;
  ctx.register_file_mapper          = cb_v2_register_file_mapper;
  ctx.register_sort_provider        = cb_v2_register_sort_provider;
  ctx.register_stage_claim          = cb_v2_register_stage_claim;
  ctx.register_wildcard_stage_claim = cb_v2_register_wildcard_stage_claim;
  ctx.register_preview              = cb_v2_register_preview;
  ctx.register_tool                 = cb_v2_register_tool;
  ctx.register_modpage              = cb_v2_register_modpage;
  ctx.register_save_parser          = cb_v2_register_save_parser;
  ctx.register_animation_parser     = cb_v2_register_animation_parser;
  ctx.register_category             = cb_v2_register_category;
  ctx.register_categories           = cb_v2_register_categories;
  ctx.register_tab                  = cb_v2_register_tab;
  ctx.resolve_file                  = cb_v2_resolve_file;
  ctx.resolve_file_user_data        = nullptr;
  ctx.host_ui.fomod_wizard          = cb_fomod_wizard_v2;
  ctx.register_game_validator       = cb_v2_register_game_validator;
  ctx.register_game_variant         = cb_v2_register_game_variant;
  ctx.register_save_overlay         = cb_v2_register_save_overlay;

  invoke_registration(ctx, register_fn);

  info.registered = true;
  loader.add_loaded_plugin(info);
  bridge.publish_hooks();

  Logger::instance().debug("Plugin (v2) registered: " + info.game_display_name + " (" +
                           path + ", game=" + info.game_id + ")");
  return true;
}

// The descriptor and its capability objects remain plugin-owned until unload.
static void invoke_v3_tool(void *data) {
  const auto &cap = *static_cast<const GmmCapabilityObject *>(data);
  const auto status = cap.invoke(cap.self, GMM_TOOL_INVOKE, nullptr, nullptr);
  if (status != GMM_OK)
    Logger::instance().warn("V3 tool invocation returned " + std::to_string(status));
}

// ---- v3 adapter: OOP/ECS desc blob (gmm_entry) ----
static bool load_v3(void *handle, const std::string &path, PluginLoader &loader,
                    PluginInfo &info, uint64_t /*features*/) {
  auto entry_fn = reinterpret_cast<const GmmPluginDesc *(*)(const GmmHostServices *)>(
      engine::shared_library_symbol(handle, "gmm_entry"));
  if (!entry_fn) {
    Logger::instance().error("Plugin missing gmm_entry: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

  GmmHostServices host = {};
  host.version         = GMM_API_VERSION;
  host.host_ctx        = nullptr;
  host.log             = v3_host_log;
  host.resolve_path    = v3_host_resolve_path;

  const GmmPluginDesc *desc = entry_fn(&host);
  if (!desc) {
    Logger::instance().error("Plugin gmm_entry returned null: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

  // The dispatcher already checked the exported ABI. Check the descriptor too.
  if (desc->version != info.abi_version) {
    auto reason = "Descriptor ABI " + std::to_string(desc->version) +
                  " differs from exported ABI " + std::to_string(info.abi_version);
    Logger::instance().error(path + ": " + reason);
    loader.report({Outcome::AbiMismatch, path, reason});
    engine::unload_shared_library(handle);
    return false;
  }

  if (desc->name)
    info.plugin_name = desc->name;
  if (desc->author)
    info.author = desc->author;
  if (desc->version_string)
    info.version = desc->version_string;
  if (desc->description)
    info.description = desc->description;

  if ((desc->cap_count && !desc->caps) || (desc->game_count && !desc->games)) {
    Logger::instance().error("Missing v3 descriptor array: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

  info.v3_desc      = desc;
  info.v3_cap_count = desc->cap_count;
  info.v3_caps      = desc->caps;

  RegistrationSink sink(loader, info);
  // Validate and select tool winners before publishing any callbacks.
  std::map<std::string, const GmmCapabilityObject *> tools;
  for (uint32_t i = 0; i < desc->cap_count; ++i) {
    const GmmCapabilityObject &c      = desc->caps[i];
    const char *cid                   = c.id ? c.id : "";
    const CapabilityManifestEntry *me = find_capability(cid);
    if (!me) {
      Logger::instance().warn("v3 plugin " + path + ": unknown capability id '" +
                              std::string(cid) + "' - dropped");
      continue;
    }
    if (me->kind == CapabilityKind::Functional && c.invoke == nullptr) {
      Logger::instance().error("v3 plugin " + path + ": functional capability '" +
                               std::string(cid) + "' has NULL invoke - refusing desc");
      engine::unload_shared_library(handle);
      return false;
    }
    if (c.version != me->payload_version) {
      Logger::instance().warn("V3 plugin " + path + ": unsupported version " +
                              std::to_string(c.version) + " for " + cid);
      continue;
    }
    // Keep validators in v3_caps. Their trampoline is incompatible with V2.
    if (std::strcmp(cid, GMM_CAPID_TOOL) == 0) {
      auto &winner = tools[c.game_id ? c.game_id : ""];
      if (!winner || c.priority > winner->priority)
        winner = &c;
    } else if (std::strcmp(cid, GMM_CAPID_DETECTION_VALIDATOR) != 0) {
      Logger::instance().warn("V3 plugin " + path + ": unsupported capability " + cid);
    }
  }

  // Preserve descriptor order for distinct bindings.
  for (uint32_t i = 0; i < desc->cap_count; ++i) {
    const auto &cap = desc->caps[i];
    if (!cap.id || std::strcmp(cap.id, GMM_CAPID_TOOL) != 0 || cap.version != 1)
      continue;

    ExternalTool tool;
    tool.game_id = cap.game_id ? cap.game_id : "";
    if (tools.at(tool.game_id) != &cap)
      continue;
    tool.tool_id = tool.game_id.empty() ? GMM_CAPID_TOOL : tool.game_id;
    tool.display_name = tool.tool_id;
    // The registry has a mutable userdata slot. The adapter only reads the cap.
    if (!PluginToolRegistry::instance().try_register_tool(
            tool.tool_id, "tool", invoke_v3_tool,
            const_cast<GmmCapabilityObject *>(&cap), path, true,
            PluginToolRegistry::V3Binding{&loader, tool.game_id, cap.priority}))
      continue;
    // Menu entries may outlive the library. Resolve the live owner on each click.
    tool.invoke_fn = [id = tool.tool_id, path](void *) {
      const auto entry = PluginToolRegistry::instance().find(id);
      if (entry && entry->plugin_path == path && entry->fn == invoke_v3_tool)
        entry->fn(entry->user_data);
    };
    loader.tool_registry().register_tool(tool);
  }

  // Games: one record per GmmGameEntity, via the sink (same registries).
  for (uint32_t i = 0; i < desc->game_count; ++i) {
    const GmmGameEntity &g = desc->games[i];
    GameDescriptor gd;
    gd.provenance  = DescriptorProvenance::CompiledV3;
    gd.plugin_path = path;
    if (g.game_id)
      gd.id = g.game_id;
    if (g.display_name)
      gd.display_name = g.display_name;
    if (g.mods_subpath)
      gd.mods_subpath = g.mods_subpath;
    if (g.steam_appid_count > 0 && g.steam_appids)
      gd.steam_appid = g.steam_appids[0];
    if (g.gog_id)
      gd.gog_id = g.gog_id;
    if (g.epic_namespace)
      gd.epic_namespace = g.epic_namespace;
    if (g.nexus_domain)
      gd.nexus_domain = g.nexus_domain;
    const std::string dup_key = g.game_id ? g.game_id : "";
    sink.add_entity(gd, dup_key);
  }

  info.registered = true;
  loader.add_loaded_plugin(info);

  Logger::instance().debug("Plugin (v3) registered: " + info.game_display_name + " (" +
                           path + ", game=" + info.game_id +
                           ", games=" + std::to_string(desc->game_count) +
                           ", caps=" + std::to_string(desc->cap_count) + ")");
  return true;
}

namespace {
  bool is_mo2_python_plugin(const std::filesystem::path &path) {
    std::ifstream file(path);
    const std::string source(std::istreambuf_iterator<char>(file), {});
    return source.find("def createPlugin") != std::string::npos;
  }
}  // namespace

namespace {
  struct ApiSurface {
    uint32_t version;
    const char *entry_symbol;
    bool (*load)(void *handle, const std::string &path, PluginLoader &loader,
                 PluginInfo &info, uint64_t features);
  };
  static const ApiSurface kSurfaces[] = {
      {1, "gmm_register_v1", load_legacy_v1},
      {2, "gmm_register_v2", load_legacy_v2},
      {3, "gmm_entry", load_v3},
  };
  static const ApiSurface *surface_for(uint32_t v) {
    for (const auto &s : kSurfaces)
      if (s.version == v)
        return &s;
    return nullptr;
  }
}  // namespace

bool PluginLoader::load_plugin(const std::string &path) {
  if (is_loaded(path)) {
    Logger::instance().warn("Plugin already loaded: " + path);
    return true;
  }

  if (is_disabled(std::filesystem::path(path).filename().string())) {
    report({Outcome::Disabled, path, "Disabled in settings"});
    Logger::instance().debug("Plugin disabled in settings, skipping: " + path);
    return false;
  }

  auto load = [&] { return load_native(path); };
  return load_guard_ ? load_guard_(path, load) : load();
}

bool PluginLoader::load_native(const std::string &path) {
  if (foreign_loader_) {
    if (const auto result = foreign_loader_(*this, path)) {
      report({result->loaded ? Outcome::Loaded : Outcome::Failed, path, result->detail});
      if (!result->loaded)
        Logger::instance().warn("Plugin not loaded: " + path + " - " + result->detail);
      return result->loaded;
    }
  }

  void *handle = engine::load_shared_library(path);
  if (!handle) {
    const std::string reason = engine::dlerror_message();
    report({Outcome::Failed, path, reason});
    Logger::instance().error("Failed to load plugin: " + path + " - " + reason);
    return false;
  }

  // Check ABI version first (authoritative).
  auto version_fn = reinterpret_cast<uint32_t (*)()>(
      engine::shared_library_symbol(handle, "gmm_abi_version"));
  if (!version_fn) {
    report({Outcome::Failed, path, "Missing gmm_abi_version"});
    Logger::instance().error("Plugin missing gmm_abi_version: " + path);
    engine::unload_shared_library(handle);
    return false;
  }

  uint32_t plugin_abi = version_fn();

  const ApiSurface *surf = surface_for(plugin_abi);
  if (!surf) {
    std::string versions;
    for (const auto &surface : kSurfaces) {
      if (!versions.empty())
        versions += ", ";
      versions += std::to_string(surface.version);
    }
    auto reason = "Plugin ABI " + std::to_string(plugin_abi) +
                  ". Host supports " + versions + ". Install a compatible version.";
    report({Outcome::AbiMismatch, path, reason});
    Logger::instance().error("ABI version mismatch: " + path + " - " + reason);
    engine::unload_shared_library(handle);
    return false;
  }

  // Probe for the optional gmm_abi_features symbol.
  uint64_t plugin_features = 0;
  if (auto features_fn = reinterpret_cast<uint64_t (*)()>(
          engine::shared_library_symbol(handle, "gmm_abi_features"))) {
    plugin_features = features_fn();
  }

  PluginInfo info;
  info.path              = path;
  info.game_id           = std::filesystem::path(path).stem().string();
  info.game_display_name = info.game_id;
  info.abi_version       = plugin_abi;
  info.features          = plugin_features;
  info.loaded            = true;
  info.handle            = handle;

  const auto before = discovery_.size();
  if (!surf->load(handle, path, *this, info, plugin_features)) {
    if (discovery_.size() == before)
      report({Outcome::Failed, path, std::string("Registration failed at ") +
                                         surf->entry_symbol + ". See the application log."});
    return false;
  }
  report({Outcome::Loaded, path, "Loaded ABI " + std::to_string(plugin_abi)});
  return true;
}

bool PluginLoader::load_directory(const std::string &dir_path) {
  namespace fs = std::filesystem;

  std::error_code ec;
  fs::directory_iterator it(dir_path, ec);
  if (ec) {
    report({Outcome::Unavailable, dir_path, ec.message()});
    Logger::instance().warn("Cannot open plugin directory " + dir_path + ": " +
                            ec.message());
    return false;
  }

  int loaded = 0;

  // Deterministic load order (v3 P1): directory_iterator order is
  // filesystem-dependent, so colliding game_ids would resolve differently
  // across machines. Sort by filename; "first registrant wins" becomes
  // first in filename order and the whole registry state is reproducible.
  std::vector<fs::path> entries;
  while (it != fs::directory_iterator{}) {
    if (it->is_regular_file(ec)) {
      entries.push_back(it->path());
    } else if (ec) {
      report({Outcome::Unavailable, it->path().string(), ec.message()});
      Logger::instance().warn("Cannot inspect plugin entry " + it->path().string() +
                              ": " + ec.message());
    }

    it.increment(ec);
    if (ec) {
      report({Outcome::Unavailable, dir_path, ec.message()});
      Logger::instance().warn("Incomplete scan of plugin directory " + dir_path +
                              ": " + ec.message());
      break;
    }
  }
  std::sort(entries.begin(), entries.end());

  for (const auto &path : entries) {
    auto ext = path.extension().string();

    // Platform-appropriate shared library extensions. CMake MODULE
    // libraries keep the ".so" suffix even on macOS, so Apple accepts
    // both spellings (dlopen loads either).
#if defined(_WIN32)
    if (ext == ".dll") {
      if (load_plugin(path.string()))
        loaded++;
    }
#else
    if (ext == ".so" || ext == ".dylib") {
      if (load_plugin(path.string()))
        loaded++;
    }
#endif

    // The Python loader checks for a registration entry before execution.
    // MO2's Python plugins belong to the proxy plugin, which comes with the
    // foreign loader.
    if (ext == ".py" && !(foreign_loader_ && is_mo2_python_plugin(path))) {
      if (is_disabled(path.filename().string())) {
        report({Outcome::Disabled, path.string(), "Disabled in settings"});
        Logger::instance().debug("Plugin disabled in settings, skipping: " +
                                 path.string());
        continue;
      }
      auto load = [&] {
        bool ok = python_load_plugin(this, path.string());
        report({ok ? Outcome::Loaded : Outcome::Failed, path.string(),
                ok ? "Loaded Python plugin" : "Python load failed. See the application log."});
        return ok;
      };
      if (load_guard_ ? load_guard_(path.string(), load) : load())
        loaded++;
    }
  }

  Logger::instance().debug("Loaded " + std::to_string(loaded) + " plugins from " +
                           dir_path);

  std::string list_str;
  for (size_t i = 0; i < plugins_.size(); ++i) {
    if (i > 0)
      list_str += ", ";
    list_str += plugins_[i].game_display_name;
  }
  Logger::instance().debug("Loaded plugins: [" + list_str + "]");

  // Evaluate plugin dependency requirements now that every plugin is loaded.
  // check_requirements() calls each registered provider and returns the
  // requirements that are not satisfied by the loaded plugin/game set.
  // A later search directory may satisfy an earlier dependency.
  discovery_.erase(std::remove_if(discovery_.begin(), discovery_.end(),
                                  [](const DiscoveryResult &result) {
                                    return result.kind == Outcome::UnmetRequirement;
                                  }),
                   discovery_.end());
  auto unmet = RequirementsRegistry::instance().check_requirements(plugins_);
  for (const auto &u : unmet) {
    std::string msg = u.message.empty()
                          ? ("requires " + (u.type.empty() ? "dependency" : u.type) +
                             (u.name.empty() ? "" : " '" + u.name + "'"))
                          : u.message;
    report({Outcome::UnmetRequirement, u.plugin_path, msg});
    Logger::instance().warn("Plugin requirement unmet (" + u.plugin_path + "): " + msg);
  }
  if (!unmet.empty()) {
    Logger::instance().warn(std::to_string(unmet.size()) +
                            " plugin requirement(s) unmet across loaded plugins");
  }

  // Nothing to finalise here: every game plugin is loaded into this process
  // regardless of which game is on screen, so picking a category set now
  // would mean picking it for a game nobody is looking at. Plugin-declared
  // categories are already recorded per game (cb_register_categories), and
  // the set for the game actually in front of the user is applied when that
  // game's instance is activated (Category::Factory::activate_game).

  return loaded > 0;
}

bool PluginLoader::is_loaded(const std::string &path) const {
  for (const auto &p : plugins_) {
    std::error_code ec;
    if (p.path == path || std::filesystem::equivalent(p.path, path, ec))
      return true;
  }
  return false;
}

bool PluginLoader::is_disabled(const std::string &filename) const {
  for (const auto &name : disabled_plugins_) {
    if (name == filename)
      return true;
  }
  return false;
}

void PluginLoader::add_loaded_plugin(PluginInfo info) {
  plugins_.push_back(std::move(info));
}

void PluginLoader::collect_diagnostics(const std::string &game_id,
                                       PluginDb::Database &db) {
  DiagnosticsRegistry::instance().collect(game_id, db);
}

std::vector<std::string>
PluginLoader::game_diagnostics(const std::string &game_id) const {
  std::vector<std::string> messages;
  for (const auto &problem : DiagnoseRegistry::instance().collect_diagnostics(game_id)) {
    const auto &summary = problem.short_description;
    if (summary && !summary->empty())
      messages.push_back(*summary);
    else if (problem.full_description && !problem.full_description->empty())
      messages.push_back(*problem.full_description);
  }
  return messages;
}

void PluginLoader::unload_all() {
  // Removing Python claims copies surviving native handlers. Keep their
  // libraries loaded until all such registry updates have finished.
  std::erase_if(plugins_, [this](const PluginInfo &p) {
    return !p.handle && python_release_plugin(*this, p.path);
  });
  for (auto &p : plugins_) {
    // Drop this plugin's event subscriptions BEFORE dlclose so no bus
    // callback can ever run against unloaded .so code.
    EventBus::instance().clear_source(p.path);
    // Clear hooks registered by this plugin.
    hook_registry_.clear_plugin_hooks(p.path);
    // Clear v2 behavior-injection hooks registered by this plugin so the
    // v2 HookRegistry singleton never holds a dangling function pointer.
    ::HookRegistry::instance().clear_plugin(p.path.c_str());
    // Clear v2 order-encoding / deploy-strategy callbacks registered by
    // this plugin (dangling after dlclose).
    OrderEncodingRegistry::instance().clear_plugin(p.path);
    DeployStrategyRegistry::instance().clear_plugin(p.path);
    // Clear v2 preview generators registered by this plugin so the
    // Registry never holds a dangling function pointer.
    ui::preview::Registry::instance().clear_plugin(p.path);
    // Drop both diagnostic callback versions before unloading native code.
    DiagnosticsRegistry::instance().clear_plugin(p.path);
    DiagnoseRegistry::instance().clear_plugin(p.path);
    // Clear v2 file mappers registered by this plugin so the
    // FileMapperRegistry never holds a dangling function pointer.
    FileMapperRegistry::instance().clear_plugin(p.path);
    // Clear v2 requirement providers registered by this plugin so the
    // RequirementsRegistry never holds a dangling function pointer.
    RequirementsRegistry::instance().clear_plugin(p.path);
    // Clear save parsers registered by this plugin so the
    // SaveParserRegistry never holds a dangling ABI function pointer.
    SaveParserRegistry::instance().clear_plugin(p.path);
    // Clear v2 IPluginTool callbacks registered by this plugin so the
    // ToolRegistry never holds a dangling function pointer.
    PluginToolRegistry::instance().clear_plugin(p.path);
  }

  // A parser can resolve an overlay from another plugin in this batch.
  // Keep the entire plugin list and all its libraries alive until it returns.
  if (!plugins_.empty())
    PluginCallbackScope::wait_until_idle();
  for (auto &p : plugins_) {
    if (p.handle) {
      engine::unload_shared_library(p.handle);
      p.handle = nullptr;
    }
  }
  plugins_.clear();
}

PluginLoader::GameLists PluginLoader::game_lists(const std::string &game_id) const {
  GameLists lists;
  for (const auto &plugin : plugins_) {
    const auto *desc = static_cast<const GmmPluginDesc *>(plugin.v3_desc);
    if (!desc || !std::any_of(plugin.games.begin(), plugin.games.end(),
                              [&](const auto &game) {
                                return game.game_support && game.game_id == game_id;
                              }))
      continue;
    for (uint32_t i = 0; i < desc->game_count; ++i) {
      const auto &game = desc->games[i];
      if (!game.game_id || game_id != game.game_id)
        continue;
      if (game.steam_appids)
        lists.steam_appids.assign(game.steam_appids,
                                  game.steam_appids + game.steam_appid_count);
      for (uint32_t j = 0; game.aliases && j < game.alias_count; ++j)
        if (game.aliases[j])
          lists.aliases.emplace_back(game.aliases[j]);
      for (uint32_t j = 0; game.executables && j < game.executable_count; ++j)
        if (game.executables[j])
          lists.executables.emplace_back(game.executables[j]);
      return lists;
    }
  }
  return lists;
}

std::string PluginLoader::display_name_for(const std::string &game_id) const {
  for (const auto &p : plugins_) {
    if (p.game_id == game_id)
      return p.game_display_name;
    for (const auto &game : p.games)
      if (game.game_support && game.game_id == game_id)
        return game.game_display_name;
  }
  // Fallback: resolve via fuzzy match
  auto resolved = resolve_game_id(game_id);
  if (resolved != game_id)
    return display_name_for(resolved);
  return game_id;
}

std::string PluginLoader::resolve_game_id(const std::string &game_id) const {
  // Exact match - fast path
  for (const auto &p : plugins_)
    if (p.game_id == game_id)
      return game_id;

  // Explicit identities take precedence over legacy aliases and fuzzy matches.
  for (const auto &p : plugins_)
    for (const auto &game : p.games)
      if (game.game_support && game.game_id == game_id)
        return game_id;
  if (!game_id.empty()) {
    for (const auto &p : plugins_) {
      if (!p.v3_desc)
        continue;
      for (const auto &game : p.games) {
        if (!game.game_support)
          continue;
        const auto lists = game_lists(game.game_id);
        if (std::find(lists.aliases.begin(), lists.aliases.end(), game_id) !=
            lists.aliases.end())
          return game.game_id;
      }
    }
  }

  // Fuzzy: check if any plugin's game_id contains the query or vice versa
  // (handles shortname→fullname renames like "isaac" ↔
  // "TheBindingOfIsaacRebirth")
  std::string q_lower;
  for (char c : game_id)
    q_lower += static_cast<char>(std::tolower(c));

  for (const auto &p : plugins_) {
    std::string p_lower;
    for (char c : p.game_id)
      p_lower += static_cast<char>(std::tolower(c));

    if (p_lower.find(q_lower) != std::string::npos ||
        q_lower.find(p_lower) != std::string::npos)
      return p.game_id;
  }

  // Fuzzy: try normalizing display name to instance-name format
  // (spaces → underscores, remove illgal chars)
  for (const auto &p : plugins_) {
    std::string norm;
    for (char c : p.game_display_name) {
      if (c == ' ')
        norm += '_';
      else
        norm += c;
    }
    if (norm == game_id)
      return p.game_id;
  }

  return game_id;  // no match - return as-is
}

static bool validate_v3_directory(const GmmCapabilityObject &cap,
                                  const std::filesystem::path &dir,
                                  const std::string &plugin_path) {
#ifdef GMM_EXTENSIONS_V1
  const auto utf8 = dir.u8string();
  GmmValidateDirArgs args{reinterpret_cast<const char *>(utf8.c_str())};
  uint8_t verdict = 0;
  const auto status = cap.invoke(cap.self, GMM_VALIDATE_DIR_UTF8, &args, &verdict);
  if (status != GMM_UNSUPPORTED) {
    if (status != GMM_OK)
      Logger::instance().warn("V3 directory validation failed for " + plugin_path);
    return status == GMM_OK && verdict == 1;
  }
#endif
  // Historical SDK method 1 takes a live C++ path and a char output.
  std::filesystem::path input = dir;
  char valid = 0;
  const auto legacy = cap.invoke(cap.self, GMM_VALIDATE_DIR, &input, &valid);
  if (legacy != GMM_OK && legacy != GMM_UNSUPPORTED)
    Logger::instance().warn("V3 directory validation failed for " + plugin_path);
  return legacy == GMM_UNSUPPORTED || (legacy == GMM_OK && valid == 1);
}

bool PluginLoader::validate_game_dir_impl(const std::string &game_id,
                                          const std::filesystem::path &dir) const {
  bool ok = true;
  for (const auto &p : plugins_) {
    if (!p.v3_desc && !p.v3_caps) {
      if (p.game_validator_fn && (p.game_id == game_id || p.game_id.empty())) {
        auto fn = reinterpret_cast<GmmLooksValidFn>(p.game_validator_fn);
        if (!fn(dir.string().c_str(), p.game_validator_user_data))
          ok = false;
      }
      continue;
    }

    if (!p.v3_caps)
      continue;
    const auto *caps = static_cast<const GmmCapabilityObject *>(p.v3_caps);
    for (uint32_t i = 0; i < p.v3_cap_count; ++i) {
      const auto &cap = caps[i];
      if (!cap.id || std::strcmp(cap.id, GMM_CAPID_DETECTION_VALIDATOR) != 0 ||
          cap.version != 1 || !cap.invoke ||
          (cap.game_id && *cap.game_id && game_id != cap.game_id))
        continue;
      if (!validate_v3_directory(cap, dir, p.path))
        ok = false;
    }
  }
  return ok;
}

}  // namespace engine
