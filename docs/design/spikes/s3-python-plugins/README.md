# S3: MO2 Python game plugins on Linux

**Result (2026-12-26): passes.** `modorganizer-basic_games`, unmodified, loads:
79 plugins, 76 of them games. A C++ host calls all 76 through
`MOBase::IPluginGame`, and one game's `looksValid` answers correctly for a
folder with and without its executable. One further game is skipped for a
missing package (`lzokay`). Qt 6.4.2, PyQt6 6.6.1, Python 3.12, pybind11 2.11.

    PYTHON=python3.12 ./build.sh <S1 work dir> <modorganizer-plugin_python checkout>

Then, with `PYTHONPATH` set to the build folder, `linux_shims/` and the parent
of `basic_games`, run `load.py` or `host <empty folder>`.

## What had to change

* `plugin_python` bindings: two spots (`path.native()` is not a wide string;
  the Windows known-folder table).
* `linux_shims/winreg.py`: `basic_games` imports `winreg` when the package
  loads, so without it every game fails. The stand-in reports every key as
  missing. It is not a registry emulation.

The C++ runner and proxy (`src/runner`, `src/proxy`) were **not** ported; the
host embeds Python itself.

## Gaps before this is usable

* **Game documents resolve to the Linux home folder.** `basic_games` expands
  `%DOCUMENTS%` with `QStandardPaths`; the game's real one is inside its Proton
  prefix. Saves and INIs would be looked for in the wrong place.
* **Store detection finds nothing** (registry based). GMM has its own.
* GMM must ship a Python that matches its PyQt6, plus the packages plugins
  declare (`psutil`, `vdf`, `lzokay`, `pyyaml`).
