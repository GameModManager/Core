# Plugin API v3: MO2's API, without Qt and without breaking

Status: design proposal. Nothing here is implemented in the engine yet.

| Artifact | What it is |
|---|---|
| [`api-v3-reference.md`](api-v3-reference.md) | every MO2 function, its v3 signature, who implements it, what GMM has today (generated) |
| `api/v3/draft/uibase.hpp` | the v3 C++ interfaces; compiles with g++ and clang, no Qt (generated) |
| `api/v3/draft/support.hpp` | stand-ins for Qt types (hand-written) |
| `api/v3/mo2_surface.json` | the extracted MO2 surface everything is generated from |
| `scripts/extract_mo2_api.py` | rebuilds the surface from MO2's sources |
| `scripts/gen_api_v3.py` | rebuilds header and reference (`--check` fails if stale) |
| `scripts/check_api_parity.py` | parses the header and fails on any missing MO2 function |

## 1. What is proven, and what is not

Source: MO2 `uibase` headers (C++) and the official `mobase` 2.5.3 stubs
(Python). The extractor fails if a `virtual` or exported function found in the
raw header text is absent from the parsed result.

**C++: 859 functions.**

| | count | state |
|---|---|---|
| Plugin contract, declared in the draft header with MO2's names | 479 | shape proven by the checker |
| Templates, operators, copy/move, iterators | 59 | listed; to be written by hand in the SDK |
| Helpers uibase ships outside the contract (strings, files, log, Qt widgets) | 321 | listed; not declared yet |

**Python: 719 functions.** All listed. 380 match a C++ function on the same
class, 70 match by name on another class, 208 are Python protocol methods
(`__eq__`, ...), 61 exist only in `mobase` and are written in the package.

Not proven: **behaviour**. A matching signature says nothing about semantics
(when `onModInstalled` fires, what `priority()` counts from). Each interface
needs behaviour tests against MO2's documented semantics when implemented.
The draft also loses some shape: default arguments that are not literals
become `{}`, `std::generator` becomes `std::vector`, and `QFlags`/`QVariant`
are stand-ins.

## 2. C++ for authors, C between the binaries

**Recommendation: plugin authors write ordinary C++; the `.so`/`.dll` boundary
stays C.** The SDK is header-only source compiled into the plugin, so it
converts between the two inside the plugin's own compiler.

A C++ ABI (virtual classes and `std::string` passed across the boundary) is
what MO2 does, and it ties every plugin to the host's compiler, standard
library, build type and Qt version. On Linux that means distro toolchains,
libstdc++ versus libc++, and Flatpak runtimes; one added virtual function
silently corrupts old plugins. The author's code looks the same either way,
so the C++ ABI buys no convenience.

v3 already works like this (`gmm_abi_version` + `gmm_entry`, C++ SDK on top).
The Plugins repo has no v3 plugins, so v3 can still be reshaped.

## 3. Writing a plugin

C++ (proposed SDK; class and method names are MO2's):

```cpp
#include <uibase/iplugintool.h>
using namespace MOBase;

class EnableAll : public IPluginTool {
public:
  bool init(IOrganizer *organizer) override { m = organizer; return true; }
  std::string name() const override { return "Enable All"; }
  std::string author() const override { return "you"; }
  std::string description() const override { return "Enables every mod"; }
  VersionInfo version() const override { return {1, 0, 0}; }
  std::vector<PluginSetting> settings() const override { return {}; }
  std::string displayName() const override { return "Enable all mods"; }
  std::string tooltip() const override { return description(); }
  Icon icon() const override { return {}; }
  void display() const override {
    IModList *mods = m->modList();
    mods->setActive(mods->allMods(), true);
  }
private:
  IOrganizer *m = nullptr;
};

MOBASE_PLUGIN(EnableAll)
```

Python (same as MO2):

```python
import mobase

class EnableAll(mobase.IPluginTool):
    def init(self, organizer):
        self._organizer = organizer
        return True
    def display(self):
        mods = self._organizer.modList()
        mods.setActive(mods.allMods(), True)
    # name, author, description, version, settings, displayName, tooltip, icon

def createPlugin():
    return EnableAll()
```

## 4. ABI mechanics

One definition per interface (the manifest) produces three things, so they
cannot drift: a C vtable struct, the C++ SDK class and its thunks, and the
`mobase` binding.

```c
typedef struct IModList_v1 {
  uint32_t size;            /* host's sizeof: newer slots are testable */
  void *self;
  GmmStringList (*allMods)(void *self);
  int32_t (*priority)(void *self, const char *name);
  int32_t (*setPriority)(void *self, const char *name, int32_t newPriority);
  /* append only */
} IModList_v1;
```

* **Getting host interfaces:** one function appended to `GmmHostServices`,
  `const void *query_interface(void *ctx, const char *id, uint32_t version)`,
  e.g. `"mobase.IOrganizer", 1`. NULL means "this host does not have it".
* **Providing plugin interfaces:** registered through the existing
  `GmmCapabilityObject` table with ids `mobase.IPluginTool`, ...; `self`
  points to `{vtable, object}`.
* **Ownership:** returned strings and lists are valid until the next call on
  the same thread; the SDK copies. Mods, profiles and games are host-owned
  handles with a generation count, so a stale handle returns an error.
* **Errors:** int status plus `lastError()`; the SDK throws
  `MOBase::Exception`, Python raises. Nothing unwinds across the boundary.
* **Threads:** callable from any thread; mutations are marshalled to the
  engine thread and use the same engine entry points as the UI.

The C vtables and thunks are not written yet; the draft header is the C++ face
they have to produce.

## 5. Extensibility

* New host slot: append to the struct, `size` tells plugins whether it exists.
* Breaking change: new interface version (`IModList`, 2); version 1 stays.
* **Plugin-provided interfaces** (MO2 has no general form of this): a plugin
  may publish `"author.thing", 1`, and others get it with `query_interface`.
* New extension point for plugins: a new capability id; old hosts ignore it
  with a warning.

## 6. Beyond MO2

| Addition | Why |
|---|---|
| `beginBatch()` / `endBatch()` | reordering 500 mods refreshes once, atomically |
| vetoable `onAboutToRun` with a reason | the user learns why a launch was blocked |
| stable ABI | plugins survive GMM updates and compiler changes |
| plugin-provided interfaces | plugins build on each other |
| declared permissions (`mods.write`, `network`, `run`) | shown at install, enforced |
| cancellable async installs and downloads | no frozen UI |
| deploy strategies, sort providers, order encoding, save overlays, animation preview | already in GMM, no MO2 equivalent |

## 7. Build order

1. C vtable generator + SDK thunks + `query_interface`; layout test in CI.
2. Read side: `IOrganizer` paths and settings, `IProfile`, `IModList`,
   `IModInterface`, `IPluginList`.
3. Writes, batching, events (including the three `profile_*` events that are
   declared but never dispatched).
4. `mobase` package and MO2 plugin discovery.
5. `IFileTree`, installers.
6. `IPluginGame` and game features.
7. Downloads, executables, helpers.
8. Qt module and UI extension points.

Each step flips rows in the reference from unavailable to tested.

## 8. Open decisions

1. **Boundary:** C with a C++ SDK (recommended, section 2) or a C++ ABI.
2. **Qt:** 131 functions are Qt widget helpers, and plugins that draw their
   own windows need PyQt6 built against our Qt. Ship that optional module, or
   declare it out of scope for parity.
3. **Licence:** uibase is LGPL-3.0, GMM is MIT. The draft reuses MO2's names
   and signatures, not its code. Check this is acceptable before publishing an
   SDK.
