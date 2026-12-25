# Plugin API parity: GMM v2 ABI vs MO2 (uibase / mobase)

Status: analysis of v2, kept for background. The design is [`api-v3.md`](api-v3.md).
No code changed. Sources: `external/abi/include/gmm_abi_v2.h`,
`src/engine/plugin_host/` (loader, `python_loader.cpp`, `gmm.pyi`),
MO2 `modorganizer-uibase` (headers) and `modorganizer-plugin_python`
(pybind11 bindings), and `wowvain-dev/mo2-separator-overhaul`.

**Naming rule (decided):** the new layer uses MO2's interface and method names
exactly (`IOrganizer`, `IModList`, `IPluginTool`, `allMods`, `onModInstalled`, ...).
See [`api-v3.md`](api-v3.md). The snake_case names
in the v2 column below are the frozen legacy surface.

## 1. The structural difference

**v2 is registration-only.** A plugin receives a `GmmRegistrationCtxV2`, hands
the host callbacks (`register_*`), and is never given anything to call back
into. The only host services are `resolve_file`, `subscribe` (events) and
`host_ui.fomod_wizard`.

**MO2 plugins are organizer clients.** `IPlugin::init(IOrganizer*)` gives every
plugin a live handle to the mod list, plugin list, profile, download manager,
executables, virtual file tree, settings storage and ~15 `on*` callbacks.
Most MO2 plugin code is "query the organizer, react to its events, mutate it".

Everything below follows from that. The v2 registration surface is a decent
match for MO2's *declarative* half (game, installer, preview, diagnose, file
mapper, tool, mod page). It has **no equivalent of IOrganizer at all**.

## 2. Matrix

Legend: OK = equivalent exists, PART = exists but narrower, MISS = absent.
"Verify" = I did not audit the host-side behaviour, only the header.

### 2.1 Plugin types

| MO2 | GMM v2 | State | Note |
|---|---|---|---|
| `IPlugin` (init/name/author/version/settings/requirements/enabledByDefault) | `register_plugin`, `register_settings`, `register_settings_tab`, `register_requirements` | PART | No `init(organizer)` handle, no `isActive`, no `onPluginSettingChanged` delivery. |
| `IPluginGame` (39 virtuals) | `register_game`, `register_game_feature(_data)`, `register_game_validator`, `register_game_variant` | PART | Most getters are data keys, not callbacks: no `initializeProfile`, `savesDirectory`/`documentsDirectory`/`iniFiles`/`executables`/`executableForcedLoads` as callbacks, `loadOrderMechanism`, `sortMechanism`, `primaryPlugins/DLC/CC plugins`, `getModMappings`. Verify which exist as feature-data keys (registry knows: ini_file, saves_subpath, game_plugins, script_extender, mod_data_checker, unmanaged_mods, ...). |
| `IPluginGameFeatures` (BSAInvalidation, DataArchives, GamePlugins, LocalSavegames, ModDataChecker, ModDataContent, SaveGameInfo, ScriptExtender, UnmanagedMods) | `register_game_feature_data` with string key/values | PART | Data-only. MO2 features are *objects with methods* (e.g. `ModDataChecker::dataLooksValid(IFileTree)`, `ModDataContent::getContentsFor`). Core has `mod_data_checker` natively, but a plugin cannot supply logic over a file tree. |
| `IPluginInstaller` / `Simple` / `Custom` | `register_stage_claim`, `register_wildcard_stage_claim`, `host_ui.fomod_wizard` | PART | Stage claims take opaque `void*` mod/instance/profile. No `IFileTree` handle, no `IInstallationManager` (extractFile/createFile/install). |
| `IPluginPreview` | `register_preview` | OK | |
| `IPluginDiagnose` | `register_diagnostics` | OK | `GmmDiagnosticProblem` has guided fix; MO2 also has per-problem `hasGuidedFix`, `activeProblems`, `invalidate` signalling. Verify refresh semantics. |
| `IPluginFileMapper` | `register_file_mapper` | OK | |
| `IPluginTool` | `register_tool(tool_id, kind, fn)` | PART | `fn(user_data)` only, no `display(parent)` widget, no icon/tooltip, no organizer. |
| `IPluginModPage` | `register_modpage(url, download_fn)` | PART | MO2's version adds page UI + `handlesDownload`; here a download hook. |
| `IPluginProxy` (loads other plugin types, incl. Python) | native + Python loader | OK | GMM loads `.py` natively through `python_loader.cpp`. |
| `ISaveGame` / `ISaveGameInfoWidget` | `register_save_parser`, `register_save_overlay` | OK | Data-driven instead of QWidget, arguably better. |
| (none) | animation parser, sort provider, order encoding, deploy strategy, hooks, tabs, categories | extra | v2 already offers things MO2 has no type for. |

### 2.2 The organizer (the big gap)

| MO2 `IOrganizer` / interfaces | GMM v2 |
|---|---|
| `modList()` (`allMods`, `allModsByProfilePriority`, `getMod`, `state`, `setActive`, `priority`, `setPriority`, `removeMod`, `renameMod`, `displayName`, `onModInstalled/Removed/StateChanged`) | MISS |
| `IModInterface` (41 virtuals: name, absolutePath, nexusId, version, categories, color, `isSeparator`/`isBackup`/`isOverwrite`/`isForeign`, `fileTree`, per-mod `pluginSetting`, setters) | MISS |
| `pluginList()` (23: state, priority, loadOrder, masters, flag queries, `onRefreshed`) | MISS |
| `profile()` / `IProfile` (name, absolutePath, local saves/settings flags, ini path) | MISS |
| `basePath/modsPath/downloadsPath/overwritePath/profilePath/pluginDataPath` | MISS |
| `persistent`/`setPersistent`, `pluginSetting`/`setPluginSetting` | MISS (settings are registered, not read/written back) |
| `createMod`, `installMod`, `refresh`, `onNextRefresh`, `modDataChanged` | MISS |
| `startApplication`/`waitForApplication`, `executablesList`, `onAboutToRun`/`onFinishedRun` | MISS (hooks exist for deploy/launch tags; verify coverage of "about to run" veto) |
| `resolvePath`, `listDirectories`, `findFiles`, `getFileOrigins`, `virtualFileTree` | PART (`resolve_file` only) |
| `downloadManager()` (+ `onDownloadComplete/...`) | MISS |
| `onProfileChanged/Created/Renamed/Removed`, `onPluginEnabled/Disabled`, `onPluginSettingChanged`, `onUserInterfaceInitialized` | PART (`subscribe` + named events; need to enumerate which events exist and carry data) |
| `IFileTree` (13 virtuals + utils) | MISS |
| `gameFeatures()` | MISS |

### 2.3 Python layer

| | MO2 | GMM today |
|---|---|---|
| Embedded interpreter | yes (pybind11) | yes (pybind11, `python_loader.cpp`, 2,740 lines) |
| Module exposed | `mobase` (about 2,200 lines of wrappers + ~65 headers of pybind11-qt/utils) | `gmm` only (`gmm.pyi`) |
| Qt from Python | PyQt6 via `pybind11-qt` (sip interop; `QMainWindow`, `QWidget`, `QDir`, ... cross the boundary) | none |
| Plugin class model | Python classes deriving `mobase.IPlugin*` | `gmm.Plugin` subclass or flat `register(ctx)` |

## 3. The acceptance plugin: mo2-separator-overhaul

Findings from reading its 5,300 lines:

* **`mobase` usage is small**: `IPluginTool`, `VersionInfo`, `ReleaseType`,
  `GuessedString`, `ModState`. Organizer calls: `modList()` (`allMods`,
  `allModsByProfilePriority`, `getMod`, `priority`, `setPriority`, `state`),
  `IModInterface` (`isSeparator`, `isOverwrite`, `isBackup`, `isForeign`,
  `absolutePath`, `color`), `profile().absolutePath()`, `persistent` /
  `setPersistent`, `basePath`, `modsPath`, `createMod`, `refresh`,
  `onNextRefresh`, `onUserInterfaceInitialized`, `onProfileChanged`,
  `onPluginDisabled`, `onModInstalled`.
  All of that is in section 2.2 and is straightforward to provide.
* **The plugin is mostly not an API client; it is a UI hijack.** It uses
  PyQt6 directly on MO2's widget tree:
  * `main_window.findChild(QTreeView, "modList")`, `"groupCombo"`,
    `"modFilterEdit"` (object names from MO2's `.ui` file);
  * walks `view.model()` expecting a `QAbstractProxyModel` chain
    (MO2's `ModListSortProxy` over `ModList`), then inserts its own
    `NestedSeparatorProxy(QAbstractProxyModel)` between them;
  * depends on MO2 item-role numbering (`UserRole+1`, `+4`, `+5`) and MO2's
    drag-and-drop MIME encoding;
  * `QApplication.instance().installEventFilter(...)`, header/viewport paint
    hooks, tooltips, `sip.isdeleted`.
* **GMM's mod list is structurally close to MO2's**, which I first got wrong.
  `ModView : QTreeView` shows `ModListSortProxy : QSortFilterProxyModel` over
  `ModList : QAbstractTableModel`, the same chain MO2 has. What differs:
  no `modList` / `groupCombo` / `modFilterEdit` object names, item roles
  (`kScrollMarkRole = UserRole+1`, `kIndentDepthRole = +3`, `kIsLastChildRole = +4`,
  `kIsSeparatorRole = +5` vs MO2's index/priority/scroll-mark at +1/+4/+5), the
  drag-and-drop MIME payload, and nesting: GMM already nests separators natively
  (depth role + `IndentDelegate`), so the plugin's own nesting proxy would be a
  second implementation fighting the first.

### What it would take to run it unmodified

1. `mobase` module + organizer implementation (section 2.2). Moderate.
2. PyQt6 in the embedded interpreter **bound to the same Qt GMM runs on**
   (`sip.wrapinstance` on GMM's `QMainWindow`). Two Qt copies in one process
   crash, so PyQt6 must be built against GMM's bundled Qt. Not pip-installable
   in the portable/installer builds; we would have to build and ship PyQt6 and
   sip per platform and per Qt version. Large packaging cost.
3. Make GMM's main window answer to MO2's widget contract: object names,
   MO2 role numbers (a compat role map is cheap), MO2's MIME format, and a
   switch that turns off GMM's native nesting while a plugin owns it. Moderate,
   but it freezes parts of our UI internals as a public contract for plugins.

Items 1 and 2 are generally useful. The real blocker is item 2 (PyQt6 against
our Qt, shipped on three platforms). Item 3 is plugin-specific, see section 5.

## 4. What the v2 surface needs regardless of MO2

Additive only (the v2 header is frozen: append at struct tails):

1. **Host service table** handed to plugins (C ABI) exposing the section 2.2
   operations plus an event registration with typed payloads. It is the
   piece everything else is built on, for native and Python plugins alike.
2. **`mobase` compatibility module** in the embedded interpreter mapping
   onto that table (class names/enums/signatures per uibase).
3. **File-tree handle** (`IFileTree` equivalent) for installers, data checkers
   and content plugins.
4. **Object-style game features** (callbacks, not only key/values).
5. **UI extension points** that capture what plugins legitimately do with
   widgets: tool `display()`, mod-list columns/decorations/tooltips,
   hierarchy providers, settings pages. This replaces the need to hijack the
   host widget tree.
6. Python plugin discovery for the MO2 layout (`plugins/<name>/__init__.py`
   with `createPlugin()` / `createPlugins()`).

## 5. Recommendation (to be confirmed)

* Build 4.1 to 4.4 and 4.6, and the `mobase` shim, as the real
  MO2-compat goal. This runs the large majority of MO2 Python plugins that
  talk to the organizer and do not touch the widget tree (game plugins,
  installers, diagnose, file mappers, most tools).
* Keep separator-overhaul as the stretch goal, gated behind a spike: build
  PyQt6 against our bundled Qt on Linux and prove `sip.wrapinstance(main_window)`
  works before committing to items 3.2 and 3.3. If the spike fails, the plugin
  becomes the native feature you described. API-level plugins (a game plugin,
  an installer, a diagnose plugin, a tool that edits mod priorities) are the
  gate for "API complete", because separator-overhaul mostly tests our widget
  tree, not the API.
* Provide nested separators as a first-class native feature (as already
  started), and expose it through the UI extension points in 4.5 so the same
  capability is available to plugins.
