# Plugin API in MO2's shape (interfaces, names, behaviour)

Status: proposal for review, no code. Companion to
[`mo2-plugin-api-parity.md`](mo2-plugin-api-parity.md): v2 plugins register
callbacks but cannot call back into the host, and its names are GMM's own.

## Rule 0: MO2's names, exactly

Interfaces, classes, methods, enums and events keep **MO2's identifiers and
casing**. An MO2 plugin author should be able to read GMM plugin code and not
notice they are in a different host. No renaming "for consistency" with the
older `register_*` style.

| MO2 | GMM (this proposal) |
|---|---|
| `IPlugin`, `IPluginGame`, `IPluginTool`, `IPluginInstaller`, `IPluginInstallerSimple`, `IPluginInstallerCustom`, `IPluginPreview`, `IPluginDiagnose`, `IPluginFileMapper`, `IPluginModPage`, `IPluginProxy` | same names |
| `IOrganizer`, `IModList`, `IModInterface`, `IPluginList`, `IProfile`, `IDownloadManager`, `IInstallationManager`, `IExecutablesList`, `IExecutable`, `IFileTree`, `FileTreeEntry`, `IPluginGameFeatures`, `ISaveGame`, `ISaveGameInfoWidget` | same names |
| Game features: `BSAInvalidation`, `DataArchives`, `GamePlugins`, `LocalSavegames`, `ModDataChecker`, `ModDataContent`, `SaveGameInfo`, `ScriptExtender`, `UnmanagedMods` | same names |
| Methods: `allMods`, `getMod`, `modsPath`, `startApplication`, `onModInstalled`, `isSeparator`, `pluginSetting`, `persistent`, `looksValid`, ... | same names, same camelCase |
| Enums: `ModState`, `PluginState`, `ReleaseType`, `EInstallResult`, `LoadOrderMechanism`, `SortMechanism`, ... | same names, same values |
| Python: `mobase` | `mobase`, same module layout |
| Entry points (Python): `createPlugin()` / `createPlugins()` | same |
| Value types: `VersionInfo`, `GuessedString`, `Mapping`, `ExecutableInfo`, `PluginSetting`, `Problem` | same |

Namespace/module: C++ compat headers live under `uibase/` in namespace
`MOBase` so `#include <uibase/imodlist.h>` and `MOBase::IModList` read the
same; Python is `import mobase`. Native and Python plugins therefore port with
include/import changes, not rewrites.

What necessarily differs (Qt types cannot cross a C ABI):

| MO2 type | Over the ABI | In the C++/Python wrappers |
|---|---|---|
| `QString` | UTF-8 `const char*` | `QString`-free: `std::string` / `str` |
| `QStringList` | `GmmStringList{items,count}` | `std::vector<std::string>` / `list[str]` |
| `QVariant` | tagged `GmmVariant` | `std::variant` / Python object |
| `QDir`, `QFileInfo` | path string | `std::filesystem::path` / `pathlib.Path` |
| `QDateTime` | int64 ms since epoch | `std::chrono` / `datetime` |
| `QIcon`, `QWidget*`, `QMainWindow*` | not in the C ABI; see UI extension points | PyQt6 in Python only if the spike succeeds |
| `std::shared_ptr<const ISaveGame>` | host-owned handle | same |

The existing frozen v2 `register_*` calls stay (a v2 plugin keeps working
forever); the MO2-shaped layer is additive and is the documented way to write
new plugins. The old names are not removed, only no longer the primary docs.

## How interfaces cross the C ABI

Each interface is a **vtable struct with MO2's name**. First argument of every
member is the object (`self`). Host-implemented interfaces (`IOrganizer`,
`IModList`, ...) are handed to the plugin; plugin-implemented interfaces
(`IPluginTool`, `IPluginGame`, ...) are filled in by the plugin and registered.

```c
typedef struct IModList IModList;
struct IModList {
    uint32_t size;                         /* sizeof of the host's vtable */
    void (*addRef)(IModList *self);        /* only where MO2 uses shared ptrs */
    GmmStringList (*allMods)(IModList *self);
    GmmStringList (*allModsByProfilePriority)(IModList *self, IProfile *profile);
    IModInterface *(*getMod)(IModList *self, const char *name);
    int           (*priority)(IModList *self, const char *name);
    bool          (*setPriority)(IModList *self, const char *name, int newPriority);
    ModState      (*state)(IModList *self, const char *name);
    /* ... exactly MO2's list, in MO2's order, then GMM additions at the end */
    bool (*onModInstalled)(IModList *self, GmmModCallback fn, void *user);
};
```

* **Versioning:** the host's `size` field lets a plugin test
  `GMM_HAS(modList, onModMoved)` before calling a slot that a given host build
  predates. Append-only; MO2's slot order first, GMM-only additions after.
* **Handles:** `IModInterface*`, `IPluginGame*` etc. are host-owned handles
  with generation counters. A handle to a removed mod returns an error instead
  of dangling (MO2's raw pointers are valid "until the next refresh"; ours
  are strictly safer and a superset).
* **Strings/lists** returned by the host: valid until the next host call on the
  same thread. The C++ and Python wrappers copy.
* **Threading:** callable from any thread; mutating calls are marshalled to the
  engine thread by the host.
* **Mutations use the engine entry points the UI uses**, so ledger, ModStore,
  deploy state and signals stay consistent.
* **Errors:** C++ wrapper throws `MOBase::MyException` (MO2's name), Python
  raises the same exception types; the C layer returns `int` + `lastError()`.

Delivery: one new tail slot on `GmmRegistrationCtxV2`,
`IOrganizer *organizer`, plus plugin entry through the existing
`gmm_register_v2(ctx)`, where the plugin calls
`ctx->registerPlugin(IPlugin*)` (MO2's `IPluginProxy::load` semantics).
`IPlugin::init(IOrganizer*)` is then called exactly as in MO2.

## Interfaces and what each needs

| Interface | Source of truth | Status in GMM |
|---|---|---|
| `IPlugin` | `init(IOrganizer*)`, `name`, `localizedName`, `master`, `author`, `description`, `version`, `requirements`, `settings`, `enabledByDefault`, `isActive` | partial (`register_plugin/settings/requirements`) |
| `IOrganizer` | `createNexusBridge`, `instanceName`, `profileName`, `profilePath`, `downloadsPath`, `overwritePath`, `basePath`, `modsPath`, `version`, `createMod`, `getGame`, `modDataChanged`, `isPluginEnabled`, `pluginSetting`, `setPluginSetting`, `persistent`, `setPersistent`, `pluginDataPath`, `installMod`, `resolvePath`, `listDirectories`, `findFiles`, `getFileOrigins`, `virtualFileTree`, `instanceManager`, `downloadManager`, `pluginList`, `modList`, `executablesList`, `profile`, `profileNames`, `getProfile`, `gameFeatures`, `startApplication`, `waitForApplication`, `refresh`, `managedGame`, `onAboutToRun`, `onFinishedRun`, `onNextRefresh`, `onUserInterfaceInitialized`, `onProfileCreated/Renamed/Removed/Changed`, `onPluginSettingChanged`, `onPluginEnabled/Disabled` | missing |
| `IModList` | `displayName`, `allMods`, `allModsByProfilePriority`, `getMod`, `removeMod`, `renameMod`, `state`, `setActive`, `priority`, `setPriority`, `onModInstalled/Removed/StateChanged/Moved`, `onRefreshed` | missing |
| `IModInterface` | `name`, `absolutePath`, `comments`, `notes`, `gameName`, `repository`, `nexusId`, `version`, `newestVersion`, `ignoredVersion`, `installationFile`, `installedFiles`, `converted`, `validated`, `color`, `url`, `primaryCategory`, `categories`, `author`, `uploader`, `uploaderUrl`, `trackedState`, `endorsedState`, `fileTree`, `isOverwrite`, `isBackup`, `isSeparator`, `isForeign`, setters, `pluginSetting`, `setPluginSetting`, `clearPluginSettings` | missing |
| `IPluginList` | `pluginNames`, `state`, `setState`, `priority`, `setPriority`, `loadOrder`, `setLoadOrder`, `masters`, `origin`, `onRefreshed`, `onPluginMoved`, `onPluginStateChanged`, `hasMasterExtension`, `hasLightExtension`, `isMasterFlagged`, `isMediumFlagged`, `isLightFlagged`, `isBlueprintFlagged`, `hasNoRecords`, `formVersion`, `headerVersion`, `author`, `description` | missing |
| `IProfile` | `name`, `absolutePath`, `localSavesEnabled`, `localSettingsEnabled`, `invalidationActive`, `absoluteIniFilePath` | missing |
| `IDownloadManager` | `startDownloadURLs`, `startDownloadNexusFile(ForGame)`, `downloadPath`, `onDownloadComplete/Paused/Failed/Removed` | missing (events exist) |
| `IInstallationManager` | `getSupportedExtensions`, `extractFile`, `extractFiles`, `createFile`, `installArchive` | missing |
| `IFileTree` / `FileTreeEntry` | full tree API incl. `insert`, `merge`, `move`, `remove`, `walk`, `find` | missing |
| `IExecutablesList` / `IExecutable` | `executables`, `getByTitle`, `getByBinary`, `contains`, `title`, `binaryInfo`, `arguments`, `steamAppID`, `workingDirectory`, `isShownOnToolbar`, `usesOwnIcon`, `minimizeToSystemTray`, `hide` | missing |
| `IPluginGame` | all 39 virtuals (see parity doc 2.1) | partial, data-keys instead of callbacks |
| `IPluginGameFeatures` + feature classes | object style: methods, not key/values | partial |
| `IPluginInstaller*`, `IPluginPreview`, `IPluginDiagnose`, `IPluginFileMapper`, `IPluginModPage`, `IPluginTool` | MO2 signatures (`isManualInstaller`, `install(...)`, `supportedExtensions`, `genFilePreview`, `activeProblems`/`shortDescription`/`fullDescription`/`hasGuidedFix`/`startGuidedFix`, `mappings`, `display`/`tooltip`/`icon`/`displayName`) | mostly present under other names; adapt |

Slot order inside each vtable is MO2's order. GMM-only additions are appended.

## Events

MO2 callback names are the API (`onModInstalled`, `onProfileChanged`,
`onAboutToRun`, ...). They are backed by the existing bus
(`engine/events/event_bus.h`, snake_case ids + JSON payload), which stays as the
internal mechanism and for the old `subscribe`.

| MO2 callback | Bus id today | State |
|---|---|---|
| `IModList::onModInstalled/onModRemoved/onModStateChanged` | `mod_installed`, `mod_removed`, `mod_state_changed` | dispatched |
| `IModList::onModMoved` | `mod_moved` | dispatched |
| `IPluginList::onRefreshed/onPluginStateChanged/onPluginMoved` | `plugin_list_refreshed`, `plugin_state_changed`, `plugin_moved` | dispatched |
| `IOrganizer::onProfileChanged` | `profile_changed` | dispatched |
| `IOrganizer::onProfileCreated/Renamed/Removed` | `profile_created/renamed/removed` | **declared, 0 dispatch sites: bug** |
| `IDownloadManager::onDownload*` | `download_*` | dispatched |
| `IOrganizer::onAboutToRun` / `onFinishedRun` | none (`game_launched/finished` are not vetoable) | add; `onAboutToRun` can veto |
| `IOrganizer::onUserInterfaceInitialized` | none | add |
| `IOrganizer::onNextRefresh` | none | add |
| `IOrganizer::onPluginSettingChanged/onPluginEnabled/onPluginDisabled` | none | add |

## Going beyond MO2 (additive, appended after MO2's slots)

* `IOrganizer::beginBatch()` / `endBatch()`: a plugin re-prioritising 500
  mods currently causes 500 refreshes in MO2; a batch applies atomically with
  one refresh.
* Structured errors, `hasFeature("name")` capability test.
* Declared permissions per plugin (`mods.write`, `network`, `run`), enforced by
  the host and shown at install time.
* Async variants of long calls (`installMod`, downloads) with cancellation.
* Plugin dependencies/ordering metadata in `IPlugin::requirements`.

## Python

* `gmm_host`: thin native pybind11 module over the C vtables.
* `mobase`: **pure-Python package in the repo** implementing MO2's classes by
  name (`IOrganizer`, `IModList`, `IModInterface`, `IPluginList`, `IProfile`,
  `IPlugin*`, `VersionInfo`, `GuessedString`, `ModState`, `ReleaseType`,
  `FileTreeEntry`, ...) on top of `gmm_host`. Existing `gmm.Plugin` stays.
* Discovery of MO2's layout (`plugins/<name>/__init__.py`, `createPlugin()` /
  `createPlugins()`).
* Qt (`QMainWindow`, widgets): decided by the PyQt6 spike, see the parity doc.

## UI extension points

Designed after the data interfaces: tool `display()`, settings pages, mod-list
columns/decorations/tooltips/hierarchy provider. Data + callbacks, no Qt types
over the C ABI; same names where MO2 has one.

## Work breakdown (proposed issues, unfiled)

1. ABI + SDK: vtable structs named as MO2's interfaces, `organizer` tail slot,
   `GMM_HAS`, struct-layout CI gate.
2. `IOrganizer`, `IProfile`, paths, settings, VFS queries (read side).
3. `IModList`, `IModInterface`, `IPluginList` (read side).
4. Mutations through engine entry points, `beginBatch/endBatch`.
5. Events: the MO2 callbacks, dispatch the missing ones, vetoable `onAboutToRun`.
6. `mobase` package + `gmm_host` + MO2 plugin discovery.
7. `IFileTree`, `IInstallationManager`, installer plugin interfaces.
8. `IPluginGame` full surface and object-style game features.
9. `IDownloadManager`, `IExecutablesList`.
10. UI extension points design.
11. Spike: PyQt6 against bundled Qt (`sip.wrapinstance(main_window)`).
12. Bug: `profile_created/renamed/removed` never dispatched.
