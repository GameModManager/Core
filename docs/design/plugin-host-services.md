# Plugin host services (the "organizer" for GMM plugins)

Status: proposal for review, no code. Companion to
[`mo2-plugin-api-parity.md`](mo2-plugin-api-parity.md), which explains why this
is the missing foundation: v2 plugins register callbacks but cannot call back
into the host.

## Goals

1. Everything MO2's `IOrganizer`, `IModList`, `IModInterface`, `IPluginList`,
   `IProfile`, `IDownloadManager` offer is reachable by a plugin.
2. One C ABI underneath; native C/C++ plugins, the `gmm` Python module and a
   `mobase` compatibility module all sit on the same table.
3. Evolvable forever without breaking a compiled plugin.
4. Safe by construction: a plugin cannot corrupt engine state or hang the UI.

## Delivery and versioning

v2 is frozen (additive only). Add ONE slot at the tail of
`GmmRegistrationCtxV2`:

```c
const struct GmmHostV2 *host;   /* NULL on hosts that predate host services */
```

`GmmHostV2` is a separate table that can grow independently of the context:

```c
typedef struct GmmHostV2 {
    uint32_t size;               /* sizeof the table the HOST was built with */
    void    *host_data;          /* passed back as first argument of every call */
    /* ... function pointers, append-only ... */
} GmmHostV2;
```

A plugin calls a slot only if `host && host->size > offsetof(GmmHostV2, slot)`
(SDK macro `GMM_HOST_HAS(host, slot)`). Old plugin on new host: never sees new
slots. New plugin on old host: detects the missing slot and degrades. This is
the one place a `size` field is right even though v3 rejected `struct_size` for
plugin blobs: that was about the plugin-to-host direction.

CI gate: `static_assert(offsetof(...))` snapshot of every slot of every frozen
struct, so an accidental reorder fails the build instead of corrupting a
plugin.

## Conventions (decide once, apply everywhere)

* **Identity by name, not pointer.** Mods are addressed by their folder name
  (what MO2 does), profiles by name, plugins by file name. No opaque handle
  has a lifetime the plugin must manage.
* **Strings and lists** returned by the host are valid until the next host call
  on the same thread (thread-local arena). Plugins copy what they keep.
  Python and C++ wrappers copy automatically.
* **Errors**: every call returns `int` (0 ok, negative `GMM_E_*`) and
  `host->last_error(host_data)` gives a UTF-8 message. No exceptions cross.
* **Threading**: every call may be made from any thread; mutating calls are
  marshalled to the engine/UI thread by the host. Plugins never need a lock.
* **Mutations go through the same engine entry points the UI uses**
  (`mod_actions` and friends), so the ledger, ModStore, deploy state and
  signals stay consistent. No back door.
* **Capability query**: `host->has(host_data, "modlist.set_priority")` lets a
  plugin test features by name instead of version numbers.

## Slots (v1 of the table), grouped like MO2

| Group | Calls | MO2 equivalent |
|---|---|---|
| Paths | `base_path`, `mods_path`, `downloads_path`, `overwrite_path`, `profile_path`, `plugin_data_path`, `game_dir`, `data_dir` | `IOrganizer::*Path` |
| Mods | `mod_list(out)`, `mod_info(name, GmmModInfo*)`, `mod_get(name,key)`, `mod_set(name,key,val)`, `mod_priority`/`mod_set_priority`, `mod_set_active`, `mod_create`, `mod_remove`, `mod_rename`, `mod_file_tree(name)` | `IModList`, `IModInterface` |
| Plugins (esp/esm) | `plugin_list`, `plugin_info`, `plugin_set_state`, `plugin_set_priority`, `plugin_load_order`, `plugin_masters` | `IPluginList` |
| Profile | `profile_name`, `profile_path`, `profile_names`, `profile_flags` (local saves/settings/invalidation), `profile_ini` | `IProfile` |
| Settings | `setting_get/set` (plugin-scoped), `persistent_get/set` (shared, per-instance) | `pluginSetting`, `persistent` |
| VFS queries | `resolve_path`, `find_files`, `list_dirs`, `file_origins`, `virtual_tree` | same names |
| Run | `start_application`, `wait_application`, `refresh` | same names |
| Downloads | `download_url`, `download_nexus_file`, `download_path` | `IDownloadManager` |
| Install | `install_mod(archive)`, `extract_file`, `create_file` (for installer plugins) | `IInstallationManager` |
| File tree | opaque tree handle: `ft_children`, `ft_name`, `ft_is_dir`, `ft_find`, `ft_insert`, `ft_remove`, `ft_move` | `IFileTree` |
| Events | `event_subscribe`, `event_unsubscribe` | all `on*` |

`GmmModInfo` is a snapshot POD (name, path, version, nexus id, categories,
color, flags `separator|backup|overwrite|foreign`), so one call replaces the
MO2 pattern of 20 getter calls per mod.

### Going beyond MO2

* **Batching**: `batch_begin` / `batch_end`. MO2 refreshes per call; a plugin
  re-prioritising 500 mods causes 500 refreshes. A batch applies atomically
  and refreshes once.
* **Veto and ordering on events** (see below), MO2 only has fire-and-forget
  plus `onAboutToRun`.
* **Structured errors** and `has()` capability queries (MO2: exceptions and
  guessing from the version number).
* **Permissions**: a plugin declares needed groups in its metadata
  (`mods.write`, `network`, `run`); the host refuses a call outside the
  declared set and the UI can show it at install time.

## Events

Existing bus (`engine/events/event_bus.h`): string ids with JSON payloads.
Keep it, document each payload, and close the gaps.

| Event | Today | Needed |
|---|---|---|
| `mod_installed`, `mod_removed`, `mod_state_changed`, `mod_moved` | dispatched | document payload |
| `profile_changed` | dispatched | |
| `profile_created`, `profile_renamed`, `profile_removed` | **declared, never dispatched** (0 call sites) | dispatch (bug, independent of this proposal) |
| `plugin_list_refreshed`, `plugin_state_changed`, `plugin_moved` | dispatched | |
| `download_*` (4) | dispatched | |
| `game_launched`, `game_finished` | dispatched | |
| `about_to_run` / `finished_run` | missing | add; `about_to_run` is a **vetoable** call (handler returns 0 to block, with reason) |
| `ui_initialized` | missing | add (MO2 `onUserInterfaceInitialized`) |
| `modlist_refreshed` | missing | add (MO2 `onNextRefresh` + `onRefreshed`) |
| `plugin_setting_changed`, `plugin_enabled`, `plugin_disabled` | missing | add |

## Python

* New native module `gmm_host` (pybind11, in `python_loader.cpp`'s embedding)
  that wraps the table 1:1.
* `mobase` is a **pure-Python package shipped in the repo** that implements
  MO2's classes (`IOrganizer`, `IModList`, `IModInterface`, `IPluginList`,
  `IProfile`, `IPlugin*` bases, `VersionInfo`, `GuessedString`, `ModState`,
  `ReleaseType`, `FileTreeEntry`, ...) over `gmm_host`. Pure Python keeps it
  cheap to evolve and testable without Qt.
* MO2 layout discovery (`plugins/<name>/__init__.py`, `createPlugin()` /
  `createPlugins()`), alongside the existing `gmm.Plugin` model.
* The Qt side (`QMainWindow`, widgets, `QDir`) is a separate decision: it needs
  PyQt6 bound to our Qt. See the parity doc, section 3.

## UI extension points (separate table, designed after this one)

Tool `display()` pages, settings pages, mod-list columns / decorations /
tooltips / hierarchy provider. Designed as data + callbacks (no Qt types over
the C ABI), which is also what lets nested separators be one native feature
plugins can extend instead of a widget hijack.

## Work breakdown (proposed issues, unfiled)

1. ABI: `GmmHostV2`, `host` slot, SDK `GMM_HOST_HAS`, struct-layout CI gate.
2. Host impl: paths + mods + profile + settings + VFS queries (read side).
3. Host impl: mod/plugin mutations through engine entry points, batching.
4. Events: dispatch missing events, document payloads, add vetoable
   `about_to_run`.
5. `gmm_host` pybind module + `mobase` package (pure Python).
6. File-tree handle + installer-plugin surface.
7. Object-style game features (callbacks, not only key/values).
8. UI extension points design.
9. Spike: PyQt6 against bundled Qt + `sip.wrapinstance(main_window)`.
10. Bug: profile_created/renamed/removed never dispatched.
