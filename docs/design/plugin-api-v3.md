# Plugin API v3

**Status: direction agreed 2026-12-26, spikes in progress.** This replaces every
earlier v3 document and prototype.

## 1. What v3 must have

| # | Requirement |
|---|---|
| R1 | Everything MO2 offers plugin authors, and more |
| R2 | MO2's names: `IPlugin*`, `IOrganizer`, `IModList`, ... |
| R3 | As clean and easy to write as MO2, and able to grow without ever getting messy |
| R4 | Everything v2 can do, including custom preview per file extension |
| R5 | Enough to add support for a game, or extend GMM |
| R6 | MO2 Python plugins run |
| R7 | Plugins open their own Qt windows and modify the main window |
| R8 | A plugin built on an older Qt keeps working when GMM moves on |
| R9 | Linux first; Windows and macOS follow |
| R10 | Stretch: [mo2-separator-overhaul](https://github.com/wowvain-dev/mo2-separator-overhaul) runs |

## 2. The central choice: adopt MO2's library, don't imitate it

MO2's plugin API is one library, `uibase`. Plugins link it; MO2 implements it.

**Decided: v3 *is* `uibase`, ported to Linux and implemented by GMM, plus a
small set of `IPlugin*` interfaces for what only GMM has.** We fork it and
evolve it ourselves. Upstream is slow (about 10 commits in the year to
2026-12-26, several of them automated), so merging its changes is cheap.

The fork is **`gmmbase`** (the C++ library, and the Python module that
replaces `mobase`). So that MO2 plugins still work, these keep their upstream
names: `namespace MOBase`, the `<uibase/...>` include paths, and
`import mobase` as an alias of `gmmbase`.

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
* Cost: plugins must be built with a compatible toolchain (GCC or Clang with
  libstdc++ on Linux, MSVC on Windows, Apple Clang on macOS), and we must
  follow binary-compatibility discipline (section 5).

## 3. Shape

```
 C++ plugins (.so)        Python plugins (mobase)
        \                        /
         \                  Python proxy plugin (IPluginProxy)
          \                    /
           libgmmbase  <- the API: interfaces, value types, helpers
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

| Interface | From v2 | App today |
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

## 5. Rules that keep it clean

1. Every extension point is an `IPlugin*` interface. No registration calls.
2. A published plugin-implemented interface **never changes**. New abilities
   go in a new interface (`IPluginPreview2 : IPluginPreview`) that GMM probes
   with `qobject_cast`.
3. Host-implemented interfaces only gain methods at the end.
4. Qt floor **6.7** (GMM's current minimum). Same Qt major only; no Qt private
   headers. Plugins that use Qt rebuild for Qt 7.
5. A method ships only when GMM calls or implements it and a test proves it.

## 6. v2 and the old v3

* **v2** keeps loading unchanged and is frozen, so the ANM2 preview and the
  current game plugins keep working. It gets no new features.
* **Old v3** (the C descriptor API) has no users and is deleted.

## 7. Licence

**Decided: GMM is relicensed GPL-3.0-or-later, and plugins for GMM must be
open source.**

* `gmmbase` is distributed as GPL-3.0-or-later (`uibase` is LGPL-3.0, which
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
| S2 | an unmodified MO2 C++ tool plugin compiles against it and opens its window in a test host |
| S3 | an unmodified Python game plugin from `basic_games` loads |
| S4 | separator-overhaul starts; every missing name, role or call is listed |

## 9. Build order, if the spikes pass

1. `uibase` in the GMM tree; plugin loading with `QPluginLoader`.
2. Read side of `IOrganizer`, `IProfile`, `IModList`, `IModInterface`,
   `IPluginList`.
3. `IPluginTool`, `IPluginPreview`, `IPluginDiagnose`.
4. Writes and events.
5. Python.
6. Installers and file trees.
7. `IPluginGame` and game features; move one real game over as the test.
8. GMM additions; fix the ignored paths.

## 10. Decisions

| Question | Decision (2026-12-26) |
|---|---|
| `uibase` or own interfaces | adopt, as `gmmbase` |
| Track upstream or fork | fork and evolve; section 5 rules still apply |
| Python loader licence | relicense GMM to GPL-3 |
| R10, separator-overhaul | stretch goal, and the litmus test for MO2 interop |
