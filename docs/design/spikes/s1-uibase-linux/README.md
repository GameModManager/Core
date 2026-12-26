# S1: upstream `uibase` on Linux

**Result (2026-12-26): passes.** `libuibase.so` builds and links with
`--no-undefined` from upstream `edc09d3`, on Ubuntu 24.04, GCC 14, Qt 6.4.2,
distro spdlog 1.12. It has not been run yet, and Clang is untested.

    UIBASE=~/src/uibase ./fresh.sh

`port/apply.py` edits the upstream sources; `port/*.cpp` are Linux
replacements. They derive from `uibase` (LGPL-3.0-or-later).

## Tests

`tests/port_test.cpp` covers the replacements that touch the user's files
(21 tests, built by `fresh.sh`; run `port_test` in the work folder). They
caught a move or copy onto itself deleting the file, `removeDir` following
symlinked folders, and the INI writer re-encoding non-UTF-8 text.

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
  `moassert.h`, `widgetutility.h` (`./headers.sh`).
* **Toolchain floor:** `ifiletree.h` uses `std::generator`, so GMM and every
  C++ plugin need C++23 and GCC 14 or newer (decided: Core moves to C++23).

`apply.py` also drops `NonPathWildcardConversion` for the Qt 6.4 test machine;
set `SPIKE_QT64=0` on Qt 6.6+.
