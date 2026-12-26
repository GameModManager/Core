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
* `linux_shims/`: `gmm_winpaths.py` routes `QStandardPaths`, `%VAR%` and Windows
  environment lookups into the prefix; `winreg.py` reads the prefix's registry
  files. `basic_games` imports `winreg` as it loads, so it must exist.
* `mobase.gmm` exposes the prefix setting.

The C++ runner and proxy (`src/runner`, `src/proxy`) were **not** ported; the
host embeds Python itself.

## Tests

`./test.sh <S3 work dir> <basic_games>`: 9 tests. With a prefix set, none of the
76 games looks for documents or saves in the Linux home folder (without the
routing, 65 paths do). The registry reader is tested on lines written by
Wine 9.0, and the folder table was checked by hand against a fresh Wine prefix.
Not yet checked against a Proton prefix from a real game.

## Gaps before this is usable

* **GMM does not set the prefix yet**; this runs only in the test host.
* **Store detection** runs when `basic_games` loads, before any prefix, so it
  finds nothing. GMM has its own.
* GMM must ship a Python that matches its PyQt6, plus the packages plugins
  declare (`psutil`, `vdf`, `lzokay`, `pyyaml`).
