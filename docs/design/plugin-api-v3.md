# Plugin API v3

**Status (2026-12-27): first slice is in the app behind `-DGMM_PLUGIN_API_V3=ON`
(Linux).** Game plugins load and feed the engine; Fallout 4 is the test bed
(`tests/plugin_v3_fallout4_test.cpp`). The SDK is `uibase/` in the ABI repo.
See *What works today*. This replaces every
earlier v3 document and prototype.

## 1. What v3 must have

| # | Requirement |
|---|---|
| R1 | Everything MO2 offers plugin authors, and more |
| R2 | MO2's names: `IPlugin*`, `IOrganizer`, `IModList`, ... Plugins move both ways by recompiling |
| R3 | As clean and easy to write as MO2, and able to grow without ever getting messy |
| R4 | Everything v2 can do, including custom preview per file extension |
| R5 | Enough to add support for a game, or extend GMM |
| R6 | MO2 Python plugins run |
| R7 | Plugins open their own Qt windows and modify the main window |
| R8 | A plugin built on an older Qt keeps working when GMM moves on |
| R9 | Linux is what we design and test for first; GMM is Linux-first software |
| R10 | Stretch: [mo2-separator-overhaul](https://github.com/wowvain-dev/mo2-separator-overhaul) runs |
| R11 | native Linux games are supported as fully as Proton games |

## 2. The central choice: adopt MO2's library, don't imitate it

MO2's plugin API is one library, `uibase`. Plugins link it; MO2 implements it.

**Decided: v3 *is* `uibase`, ported to Linux and implemented by GMM, plus a
small set of `IPlugin*` interfaces for what only GMM has.** We fork it and
evolve it ourselves. Upstream is slow (about 10 commits in the year to
2026-12-26, several of them automated), so merging its changes is cheap.

The names stay as upstream has them: `uibase`, `namespace MOBase`,
`<uibase/...>`, and `mobase` in Python. `uibase` is more than UI code: it is
MO2's whole shared library (the interfaces, value types and helpers).

**The goal is two-way:** a plugin written for GMM builds for MO2, and the
reverse, with nothing more than a recompile (`.so` on Linux, `.dll` for MO2).

| | Adopt `uibase` | Write our own look-alike |
|---|---|---|
| R1, R2 | by construction | checked by hand, forever |
| Porting an MO2 plugin | recompile (C++), copy (Python) | edit and hope |
| Definitions per method | one header | header, binding, translation layer |
| Design freedom | inherits MO2's warts | full |
| Upstream changes | merge | chase |

Evidence it can be done: [Fluorine Manager](https://github.com/SulfurNitride/Fluorine-Manager),
a Linux port of MO2, carries `uibase`, the Python plugin loader and the stock
plugins, with a few additions to the interfaces. It shows feasibility only:
that project is GPL-3, so we port from **upstream**, not from it. I have not
built either.

### This reverses my earlier C-boundary advice

v3 as adopted here is a **C++ ABI with Qt types**, as in MO2.

* R7 already forces plugins that touch the UI to share GMM's Qt and a
  compatible compiler. A C boundary only spares the plugins that have no UI,
  at the price of writing every method three times.
* Cost: plugins must be built with a C++23 toolchain that is compatible (GCC 14
  or newer, or Clang with its libstdc++, on Linux; MSVC on Windows, Apple Clang on macOS), and we must
  follow binary-compatibility discipline (section 5).

## 3. Shape

```
 C++ plugins (.so)        Python plugins (mobase)
        \                        /
         \                  Python proxy plugin (IPluginProxy)
          \                    /
             libuibase   <- the API: interfaces, value types, helpers
                |
        GMM adapter (app layer, Qt)   implements IOrganizer, IModList, ...
                |
        GMM engine (Qt-free)
```

The engine stays Qt-free. The adapter is the only code that knows both sides.
Writes go through the same entry points as the user's clicks.

A plugin looks exactly like an MO2 plugin:

```cpp
class MyTool : public QObject, public MOBase::IPluginTool {
  Q_OBJECT
  Q_INTERFACES(MOBase::IPlugin MOBase::IPluginTool)
  Q_PLUGIN_METADATA(IID "org.example.MyTool")
public:
  bool init(MOBase::IOrganizer *organizer) override;
  // name, author, description, version, settings, displayName, ...
  void display() const override;
};
```

## 4. What is in v3

### 4.1 From MO2: what GMM has to implement

Virtual methods per interface, counted from upstream headers.

| Interface | Methods | GMM today |
|---|---|---|
| `IOrganizer` | 55 | nothing plugin-facing |
| `IModList` / `IModInterface` | 15 / 42 | engine has the data |
| `IPluginList` | 24 | engine has the data |
| `IProfile`, `IInstance`, `IInstanceManager` | 6, 4, 3 | engine has the data |
| `IDownloadManager`, `IInstallationManager` | 8, 5 | engine has the features |
| `IExecutable`, `IExecutablesList` | 9, 4 | engine has the data |
| `IFileTree`, `FileTreeEntry` | 12, 3 | ships in `uibase`; needs a backing tree |
| `IModRepositoryBridge` | 5 | Nexus code exists |

### 4.2 From MO2: what plugins implement (GMM has to call it)

| Interface | Methods | GMM today |
|---|---|---|
| `IPlugin` | 10 | v2 equivalent |
| `IPluginTool` | 6 | v2 equivalent |
| Main window | MO2's widget names (`modList`, `groupCombo`, `modFilterEdit`) and mod index, priority and scroll mark roles |
| `IPluginPreview` | 4 | v2 equivalent, works |
| `IPluginDiagnose` | 5 | v2 equivalent |
| `IPluginInstaller`, `Simple`, `Custom` | 6, 1, 3 | partial (stage claims) |
| `IPluginGame` | 42 | v2 covers part, mostly as data |
| `IGameFeatures` and the feature classes | 6, plus 2 to 8 each | partial, data only |
| `IPluginFileMapper` | 1 | **accepted and ignored** |
| `IPluginModPage` | 6 | **accepted and ignored** |
| `IPluginProxy` | 3 | none |
| `ISaveGame`, `ISaveGameInfoWidget` | 5, 1 | v2 equivalent |

### 4.3 GMM additions, in MO2's style

Only what v2 can do that MO2 cannot express:

| Interface (in `<uibase/gmm/...>`) | From v2 | App today |
|---|---|---|
| `IPluginSortProvider` | `register_sort_provider` | works |
| `IPluginDeployStrategy` | `register_deploy_strategy` | **ignored** |
| `IPluginModInfoTab` | `register_tab(s)` | not checked |
| `IPluginSettingsTab` | `register_settings_tab` | works |
| `IPluginCategories` | `register_categor(y/ies)` | works |
| `IPluginAnimationParser` | `register_animation_parser` | works |

Game variants and directory validators become part of the game plugin.
Events become `IOrganizer::on*`. Order encoding belongs to `GamePlugins`
(today it is **ignored**).

Beyond MO2, proposed: batched mod-list changes (one refresh), a
`onAboutToRun` veto with a reason, plugin-to-plugin interfaces.

### 4.4 What adoption does not give for free

* **Behaviour.** A compiling plugin is not a working one. Each method needs a
  test against MO2's documented meaning.
* **Windows types** in signatures (`HANDLE`, `DWORD`, `HWND`) need portable
  definitions, and MO2 plugins that call Win32 still will not run on Linux.
* **R10:** separator-overhaul reaches into MO2's widgets by object name and
  assumes MO2's model roles. GMM's mod list has the same view/proxy/model
  chain, so matching those names and roles is possible, and they then become
  a compatibility promise.

## 5. Rules that keep it stable

**Names and source code follow MO2. Binary layout on Linux is ours, and only
grows.**

1. Every extension point is an `IPlugin*` interface. No registration calls.
2. **No upstream declaration is renamed, removed or re-signed.** A port change
   may only alter behaviour behind `#ifdef`, never a name or a signature.
3. **GMM additions live in their own headers, `<uibase/gmm/...>`.** Nothing is
   added to an upstream interface: GMM-only host features are a separate
   interface obtained from `IOrganizer` with a cast.
4. When upstream adds a virtual method in the middle of an interface, we move
   it to the **end** on merge. Source compatibility does not care about order;
   already-built plugins do.
5. A published plugin-implemented interface never changes. New abilities go in
   a new interface (`IPluginPreview2`) that GMM probes with `qobject_cast`.
6. Each native plugin is stamped with the API version it was built against (by
   the build helper, not by the author). GMM refuses one newer than itself and
   never calls a slot an older one does not have.
7. Qt floor **6.7**. Same Qt major only; no Qt private headers. Plugins that
   use Qt rebuild for Qt 7.
8. A method ships only when GMM calls or implements it and a test proves it.
9. CI builds the sample plugins against both our `uibase` and MO2's, and loads
   a plugin built against the previous release. Either failing blocks a release.

### What "both ways" does not cover

* A plugin calling Win32 will not build on Linux, and one calling POSIX will
  not build for MO2. Such a plugin is listed as **disabled with the reason** on
  the platforms it cannot run on, and works on the others.
* A plugin using a `<uibase/gmm/...>` interface must guard it with
  `#if __has_include(...)` to build for MO2.

## Game builds and platforms

A game plugin states which builds of the game it supports with
`MOBase::gmm::IGameBuilds`: platform (`Windows`, `Linux`, `MacOS`), store variant
(as in `gameVariants()`), game versions, and optionally the executable. This is
the platform of the **game build**, not of the computer:

* Nothing declared means one Windows build. On Windows it runs natively; on
  Linux it runs under Proton. MO2 plugins therefore need no change.
* A plugin with no build that can run here is refused with the reason.

Declared variants and versions are recorded but not yet checked against the
installed game (that needs the PE version reader).

`IPluginGame` itself describes a Windows game (`.exe`, Documents, INI files).
A native build gets its executable from its `GameBuild`; its data and save
folders are **not designed yet**.

## What works today

Built with `-DGMM_PLUGIN_API_V3=ON` (Linux only, off by default).

**In the app**

| | |
|---|---|
| Loading | Qt plugins in `plugins/`, API stamp checked, disabled list and load guard as for v2 |
| `IPluginGame` | identity, executables, data folder, primary plugins, variants, plugins.txt, LOOT |
| GMM additions | `IGameBuilds`, `IGameLayout`, `ISaveReader` / `ISaveDetails` |
| `IOrganizer`, `IModList`, `IPluginList`, `IProfile` | read and change the live mod list, plugins and profiles |
| Events | mods, plugins, profiles, downloads, refresh, before and after a launch, UI ready |
| Downloads and programs | `nxm://` and `modl://` links; start a program and wait for it |
| `IModRepositoryBridge` | Nexus description, files, file info, download links, endorsing; needs the API key |
| `IPluginTool`, `IPluginModPage` | Tools > Plugin Tools |
| Main window | MO2's widget names (`modList`, `groupCombo`, `modFilterEdit`) and mod index, priority and scroll mark roles |
| `IPluginPreview` | file previews, ahead of v2 ones |
| Settings, enabling, requirements | Tools > Plugin Tools > Manage Plugins |
| `ModDataChecker` | decides where an archive's data starts when no installer takes it |
| `IPluginDiagnose` | shown with the other diagnostics |
| `IPluginInstaller` | offered each extracted archive before GMM's layout detection and FOMOD |
| `IPluginFileMapper` | mapped files deploy over mods; outside the game folder they are linked for one run |
| `IAnimationParser`, `IModSorter`, `ICategorySource` | GMM additions: animation previews, mod sorting, categories |
| `LocalSavegames`, `UnmanagedMods` | per-profile saves and DLC rows, as for v2 |

**Registered but not acted on:** `ModDataContent`, `DataArchives`,
`BSAInvalidation`, `ScriptExtender`, `SaveGameInfo` and `GamePlugins` can be
registered and read by plugins; GMM itself does nothing with them.

v2's runtime deploy strategies and order encodings have no v3 form: GMM accepts
them from v2 plugins and never uses them.

An installer cannot start another install from inside `install()`, gets no
"reinstalling" flag, and `createFile()` content counts only if the entry is not
moved afterwards.

Mappings outside the game folder (Documents, AppData) are linked into the Proton
prefix, or the home folder for native games, when the game starts and undone when
it exits. What was there is set aside and put back; a file the game replaced is
copied back to the plugin's source.

**Missing:** most of section 4.3 has no v3 interface yet (sort provider, deploy
strategy, mod info tab, settings tab, categories, animation parser), nor do v2's
save overlay and order encoding. Also Python plugins, Nexus requests through `IModRepositoryBridge`,
the widget names mod-list plugins look for, `listDownloads`-style access to
archives during an install, plugin-provided Saves tab listing outside
`ISaveReader`, and load order mode and sort tool are read once at load.

`startDownload` takes only `nxm://` and `modl://` links. Mod list events are
raised when the change is applied, or on the next event loop turn for changes
made in the UI.

## Windows locations on Linux

GMM sets one value, the current game's Proton prefix
(`MOBase::gmm::setWinePrefix`, `mobase.gmm` in Python). Everything
Windows-specific resolves through it:

| Plugin asks for | Gets |
|---|---|
| a known folder (`getKnownFolder`, `FOLDERID_Documents`, ...) | the folder under `drive_c`, matched whatever its case |
| `QStandardPaths` documents, home, app data (Python) | the same |
| `%VAR%`, `os.getenv("LOCALAPPDATA")` (Python) | the same; the process environment is not changed |
| `winreg` (Python) | the prefix's `system.reg` / `user.reg`, read only; drive paths become host paths |

A native game has no prefix (see above). **Not covered:**
a C++ plugin calling `QStandardPaths` itself gets the Linux folder; it has to use
`getKnownFolder`.

## 6. v2 and the old v3

* **v2** keeps loading unchanged and is frozen, so the ANM2 preview and the
  current game plugins keep working. It gets no new features.
* **Old v3** (the C descriptor API) has no users and is deleted.

## 7. Licence

**Decided: GMM is relicensed GPL-3.0-or-later, and plugins for GMM must be
open source.**

* Our `uibase` is distributed as GPL-3.0-or-later (`uibase` is LGPL-3.0, which
  allows this) with **no linking exception**. On the usual (FSF) reading, a
  plugin that links or imports it is a derived work, so anyone distributing
  one must do so under a GPL-compatible licence, with source.
* The licence cannot force a private, undistributed plugin to be published,
  and "source for whoever receives it" is not the same as a public
  repository. So the official plugin index also lists only plugins with a
  public source repository.
* MO2 plugins under MIT, LGPL or GPL-3 are compatible.
* Upstream's Python loader (`plugin_python`, GPL-3.0) can then be used as is.
* Releases already published under MIT stay MIT. Existing code keeps its MIT
  notice.
* The change lands together with the first `uibase` code.

This is not legal advice.

## 8. Prove it before building it

Small throwaway experiments, each with a pass condition. Any failure reopens
section 2.

| Spike | Passes when |
|---|---|
| S1 | **passed**: upstream `uibase` builds on Linux ([changes](spikes/s1-uibase-linux/README.md)) |
| S2 | **passed, one caveat**: MO2's preview plugin runs unmodified; its INI editor needs one Win32 call replaced ([result](spikes/s2-mo2-tool-plugin/README.md)) |
| S3 | **passed**: `basic_games` loads unmodified and C++ calls its 76 games ([result](spikes/s3-python-plugins/README.md)) |
| S4 | **feasible**: the separator overhaul nests in a stand-in window; GMM lacks object names, `groupCombo` and MO2's role numbers ([list](spikes/s4-separator-overhaul/README.md)) |

## 9. Build order, if the spikes pass

1. `uibase` in the GMM tree; plugin loading with `QPluginLoader`.
2. Read side of `IOrganizer`, `IProfile`, `IModList`, `IModInterface`,
   `IPluginList`.
3. `IPluginTool`, `IPluginPreview`, `IPluginDiagnose`.
4. Writes and events.
5. Python.
6. Installers and file trees.
7. `IPluginGame` and game features; move one real game over as the test.
   (`IPluginGame` done early with Fallout 4; game features still to do.)
8. GMM additions; fix the ignored paths.

## 10. Decisions

| Question | Decision (2026-12-26) |
|---|---|
| `uibase` or own interfaces | adopt, names unchanged |
| Track upstream or fork | fork and evolve, within section 5 |
| C++ standard | C++23 |
| Python loader licence | relicense GMM to GPL-3 |
| R10, separator-overhaul | stretch goal, and the litmus test for MO2 interop |

Related: [plugin repositories](plugin-repository.md), how users find and install plugins.
