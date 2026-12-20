// ABI bridge - implements the opaque-handle accessor functions declared in
// gmm_abi_v1.h so plugin stage-claim callbacks can actually inspect and
// mutate the Mod / Instance / ConflictIndex / Profile they are given.
//
// Resolve only live tokens of the expected kind before accessing any object.
// Invalid tokens use the same defaults as missing optional context objects.

#include "engine/plugin_host/plugin_loader.h"
#include "gmm_abi_v1.h"

#include "engine/instance/instance.h"
#include "engine/index/conflict_index.h"
#include "engine/mod/model/mod.h"
#include "engine/mod/model/profile.h"

#include <optional>
#include <string>

namespace engine {

// Root, path_for and winner share this buffer. Copy before the next
// call to any of the three on this thread, even within a callback.
static thread_local std::string g_tls_str;

static GmmModState to_gmm_state(ModState state) {
  switch (state) {
  case ModState::Downloaded:
    return GMM_MOD_DOWNLOADED;
  case ModState::Extracted:
    return GMM_MOD_EXTRACTED;
  case ModState::Installed:
    return GMM_MOD_INSTALLED;
  case ModState::Staged:
    return GMM_MOD_STAGED;
  case ModState::Deployed:
    return GMM_MOD_DEPLOYED;
  }
  return GMM_MOD_DOWNLOADED;
}

static std::optional<InstanceKind> to_instance_kind(GmmInstanceKind kind) {
  switch (kind) {
  case GMM_INSTANCE_MODS:
    return InstanceKind::Mods;
  case GMM_INSTANCE_PROFILES:
    return InstanceKind::Profiles;
  case GMM_INSTANCE_DOWNLOADS:
    return InstanceKind::Downloads;
  case GMM_INSTANCE_CACHE:
    return InstanceKind::Cache;
  case GMM_INSTANCE_LOGS:
    return InstanceKind::Logs;
  case GMM_INSTANCE_CONFIG:
    return InstanceKind::Config;
  case GMM_INSTANCE_MASTERLISTS:
    return InstanceKind::Masterlists;
  }
  return std::nullopt;
}

}  // namespace engine

using namespace engine;

extern "C" {

/* -- Mod API -- */

const char *gmm_mod_id(GmmModHandle h) {
  auto *mod = stage_handles::mod(h);
  if (!mod)
    return "";
  return mod->id.c_str();
}

const char *gmm_mod_name(GmmModHandle h) {
  auto *mod = stage_handles::mod(h);
  if (!mod)
    return "";
  return mod->name.c_str();
}

const char *gmm_mod_version(GmmModHandle h) {
  auto *mod = stage_handles::mod(h);
  if (!mod)
    return "";
  return mod->version.c_str();
}

GmmModState gmm_mod_state(GmmModHandle h) {
  auto *mod = stage_handles::mod(h);
  if (!mod)
    return GMM_MOD_DOWNLOADED;
  return to_gmm_state(mod->state);
}

void gmm_mod_set_state(GmmModHandle h, GmmModState state) {
  auto *mod = stage_handles::mod(h);
  if (!mod)
    return;
  // Stage callbacks may advance one pipeline step. Repeating the
  // current state, skipping a step and moving backwards are all no-ops.
  switch (mod->state) {
  case ModState::Downloaded:
    if (state == GMM_MOD_EXTRACTED)
      mod->state = ModState::Extracted;
    break;
  case ModState::Extracted:
    if (state == GMM_MOD_INSTALLED)
      mod->state = ModState::Installed;
    break;
  case ModState::Installed:
    if (state == GMM_MOD_STAGED)
      mod->state = ModState::Staged;
    break;
  case ModState::Staged:
    if (state == GMM_MOD_DEPLOYED)
      mod->state = ModState::Deployed;
    break;
  case ModState::Deployed:
    break;
  }
}

GmmModFile gmm_mod_file_at(GmmModHandle h, size_t index) {
  auto *mod = stage_handles::mod(h);
  if (!mod || index >= mod->files.size())
    return {nullptr, 0};
  return {mod->files[index].relative_path.c_str(), mod->files[index].size};
}

size_t gmm_mod_file_count(GmmModHandle h) {
  auto *mod = stage_handles::mod(h);
  return mod ? mod->files.size() : 0;
}

/* -- Instance API -- */

const char *gmm_instance_game_id(GmmInstanceHandle h) {
  auto *inst = stage_handles::instance(h);
  if (!inst)
    return "";
  return inst->info().game_id.c_str();
}

const char *gmm_instance_root(GmmInstanceHandle h) {
  auto *inst = stage_handles::instance(h);
  if (!inst)
    return "";
  g_tls_str = inst->info().root.string();
  return g_tls_str.c_str();
}

const char *gmm_instance_path_for(GmmInstanceHandle h, GmmInstanceKind kind) {
  auto *inst = stage_handles::instance(h);
  if (!inst)
    return "";
  const auto resolved = to_instance_kind(kind);
  if (!resolved)
    return "";
  g_tls_str = inst->path_for(*resolved).string();
  return g_tls_str.c_str();
}

// Optional Core symbols. Keep the published V1 enum and table layouts intact.
const char *gmm_instance_active_profile(GmmInstanceHandle h) {
  auto *inst = stage_handles::instance(h);
  return inst && !inst->info().active_profile.empty()
             ? inst->info().active_profile.c_str()
             : nullptr;
}

const char *gmm_instance_game_dir(GmmInstanceHandle h) {
  auto *inst = stage_handles::instance(h);
  if (!inst || inst->info().game_dir.empty())
    return nullptr;
  g_tls_str = inst->info().game_dir.string();
  return g_tls_str.c_str();
}

const char *gmm_instance_extra_path(GmmInstanceHandle h, const char *key) {
  auto *inst = stage_handles::instance(h);
  if (!inst || !key)
    return nullptr;
  const std::string name(key);
  InstanceKind kind;
  if (name == "overwrite")
    kind = InstanceKind::Overwrite;
  else if (name == "plugins")
    kind = InstanceKind::Plugins;
  else if (name == "cache_archives")
    kind = InstanceKind::CacheArchives;
  else if (name == "cache_thumbnails")
    kind = InstanceKind::CacheThumbnails;
  else
    return nullptr;
  g_tls_str = inst->path_for(kind).string();
  return g_tls_str.empty() ? nullptr : g_tls_str.c_str();
}

/* -- ConflictIndex API -- */

void gmm_conflict_add_file(GmmConflictIndexHandle h, const char *relative_path,
                           const char *mod_id, uint32_t priority) {
  auto *index = stage_handles::conflict(h);
  if (!index || !relative_path || !mod_id || !*mod_id)
    return;
  index->add_file(relative_path, mod_id, priority);
}

void gmm_conflict_remove_mod(GmmConflictIndexHandle h, const char *mod_id) {
  auto *index = stage_handles::conflict(h);
  if (!index || !mod_id)
    return;
  index->remove_mod(mod_id);
}

const char *gmm_conflict_winner(GmmConflictIndexHandle h, const char *relative_path) {
  auto *index = stage_handles::conflict(h);
  if (!index || !relative_path)
    return "";
  g_tls_str = index->winner(relative_path);
  return g_tls_str.c_str();
}

/* -- Profile API -- */

void gmm_profile_add_mod(GmmProfileHandle h, const char *mod_id, int enabled) {
  auto *profile = stage_handles::profile(h);
  if (!profile || !mod_id)
    return;
  profile->add_mod(mod_id, enabled != 0);
}

void gmm_profile_remove_mod(GmmProfileHandle h, const char *mod_id) {
  auto *profile = stage_handles::profile(h);
  if (!profile || !mod_id)
    return;
  profile->remove_mod(mod_id);
}

void gmm_profile_set_enabled(GmmProfileHandle h, const char *mod_id, int enabled) {
  auto *profile = stage_handles::profile(h);
  if (!profile || !mod_id)
    return;
  profile->set_enabled(mod_id, enabled != 0);
}

void gmm_profile_move_mod(GmmProfileHandle h, const char *mod_id,
                          uint32_t new_position) {
  auto *profile = stage_handles::profile(h);
  if (!profile || !mod_id)
    return;
  profile->move_mod(mod_id, new_position);
}

uint32_t gmm_profile_priority_of(GmmProfileHandle h, const char *mod_id) {
  auto *profile = stage_handles::profile(h);
  if (!profile || !mod_id)
    return 0;
  return profile->priority_of(mod_id);
}

}  // extern "C"
