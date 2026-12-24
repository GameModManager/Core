# Windows CI: problems and fixes

Log of every failure of `.github/workflows/build-windows.yml` and what fixed
it, so none is made twice. Add a row for every new one before fixing it.

Reading failures: job logs cannot be downloaded from agent sessions. The
workflow turns configure/build errors into annotations (`Fail-WithLog`), which
`gh api repos/GameModManager/Core/check-runs/<job id>/annotations` returns. The
maintainer can also paste the job log.

| # | Symptom | Cause | Fix |
|---|---------|-------|-----|
| 1 | `vcpkg install` step failed | The repo's `vcpkg.json` put vcpkg in manifest mode, which rejects package names | Run the classic install from `runner.temp`, outside the checkout |
| 2 | Configure: git registry "must have a baseline" | vcpkg's toolchain file still ran manifest mode on the repo's `vcpkg.json`, which also wants a vcpkg-built Qt | Configure with `-DVCPKG_MANIFEST_MODE=OFF`; Qt comes from `install-qt-action`, libraries from the classic install |
| 3 | Configure: `Could NOT find PkgConfig` at `external/plugins/CMakeLists.txt:41` | The Plugins repo finds zlib, lz4 and yaml-cpp through pkg-config on every platform | Install `pkgconf` with vcpkg, pass `-DPKG_CONFIG_EXECUTABLE` and set `PKG_CONFIG_PATH` to the vcpkg `lib/pkgconfig` |
| 4 | Annotation showed only `CMake Error in src/engine/CMakeLists.txt:` with no detail | The error filter kept only the first line of each message | `Fail-WithLog` now keeps 6 lines of context after each match |
| 5 | Every run spent ~25 min building vcpkg libraries | No cache | `actions/cache` on `C:/vcpkg/installed` (bump the key when packages change) |
| 6 | The vcpkg cache was never saved after a failed run | `actions/cache` saves only when the whole job succeeds | Split into `cache/restore` and `cache/save` with `if: always()` |

## Rules

- Anything pulled in by `external/plugins` or other submodules may assume
  pkg-config. Check their `CMakeLists.txt` for `find_package(PkgConfig` before
  a Windows run, not after.
- Never add Qt to the vcpkg install (it builds Qt from source for hours).
- Change one thing per failure and record it here in the same commit.
