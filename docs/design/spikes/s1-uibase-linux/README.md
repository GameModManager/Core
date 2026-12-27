# S1: upstream `uibase` on Linux

**Result (2026-12-26): passes.** `libuibase.so` builds and links with
`--no-undefined` from upstream `edc09d3`, on Ubuntu 24.04, GCC 14, Qt 6.4.2,
distro spdlog 1.12. It has not been run yet, and Clang is untested.

The ported sources are now [`external/uibase`](../../../../external/uibase), with
their tests; this page records what the port took.

## What had to change

| Change | Why |
|---|---|
| `QDLLEXPORT` uses `Q_DECL_EXPORT` | `__declspec` |
| new `uibase/wintypes.h` | `HANDLE`, `DWORD`, `HWND`, ... are in public signatures |
| `-iquote` for `include/uibase` | `uibase/strings.h` shadows the system `<strings.h>` |
| `~GameFeature() = 0 {}` split | MSVC-only syntax |
| `convert_iterator` gains `operator-` | libstdc++ needs it |
| `forEachLineInFile` uses `QFile` | it was inline Win32 in a public header |
| `utility_unix.cpp` | shell file operations, process start, open URL, error text |
| `registry_unix.cpp` | `WritePrivateProfileString` |
| `taskprogressmanager_unix.cpp` | no taskbar progress on Linux |
| console log sink, message box fallback, short/long path names | Win32 |

## Open gaps this exposed

* **A process `HANDLE` carries a pid.** `IOrganizer::startApplication` and
  `waitForApplication` expose it, so GMM must keep that meaning.
* **`getFileVersion` / `getProductVersion` return empty.** Game plugins read
  the game's version from the PE file; this needs a PE resource reader.
* **Windows known folders** resolve inside the prefix set with
  `MOBase::gmm::setWinePrefix`, and are empty without one.
* **Three public headers do not compile alone:** `memoizedlock.h`,
  `moassert.h`, `widgetutility.h`.
* **Toolchain floor:** `ifiletree.h` uses `std::generator`, so GMM and every
  C++ plugin need C++23 and GCC 14 or newer (decided: Core moves to C++23).

