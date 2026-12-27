# GameModManager

A cross-platform, plugin-driven game mod manager. Game-specific logic lives in
shared libraries loaded at runtime, so adding a new game never requires a core
rebuild.

> [!WARNING]
> This project is under active development and may break between releases.
> Linux is the primary platform. See [Project status](#project-status) for what
> is and is not proven.

![Main UI Preview](./assets/GMM2.png)

---

## Overview

GameModManager is a mod manager built around a stable C ABI and a Qt-free
engine core. Linux is the primary target; Windows and macOS builds are in
progress. The UI follows the familiar MO2-style layout, while the engine keeps
platform-specific logic behind a clean abstraction layer. On Linux the goal is
that deploying and launching behaves exactly like Mod Organizer 2 on Windows,
with the manager itself invisible to the game.

### Notable Features

- **Plugin-driven game support** - each game is a separate shared library
  loaded via a stable C ABI (`dlopen`/`LoadLibrary`). No core rebuild to add a
  game.
- **Deploy strategies** - OverlayFS (Linux default; mods are never copied into
  the game folder), symlink and direct deploy. Windows USVFS is planned
  ([#487](https://github.com/GameModManager/Core/issues/487)).
- **Per-profile game files** - plugin order, game INIs and (optionally) saves
  are presented to the game per profile on OverlayFS launches, without editing
  the real prefix files.
- **Proton launching** - games and tools run in the game's Proton prefix, with
  everything the game or a tool writes captured in Overwrite.
- **MO2-style mod list** - virtual mod list with drag-and-drop reordering, a
  fixed game-native band, separators, and conflict status icons.
- **Conflict detection** - priority-ordered file overwrites with resolution
  dialogs.
- **Downloads** - Nexus and Steam Workshop sources, per-file progress and
  pause, `nxm://` link routing via IPC.
- **`modl://` protocol** - Mod.Pub link handler: paste a `modl://` URL into the
  app or CLI to trigger a download. Source attribution distinguishes Mod.Pub
  from arbitrary direct URLs.
- **Headless CLI** - launch games and handle `nxm://` / `gmm://` links without
  the UI.
- **Themeable UI** - QSS token templates (Dark and Nord bundled).
- **Python scripting** - embedded via pybind11.
- **Multi-instance** - portable and global instances.
- **Signed self-update** - update assets are verified against an Ed25519 key
  before anything is installed; the app offers Download and Restart, Skip This
  Version or Cancel.

---

## Supported Games

| Game | Status | Plugin |
|------|--------|--------|
| The Binding of Isaac: Rebirth | Supported | `TheBindingOfIsaacRebirth.so` / `.dll` |
| Skyrim Special Edition | Supported | `SkyrimSpecialEdition.so` / `.dll` |
| Fallout 4 | In progress | `Fallout4.so` / `.dll` |

Other plugins (installers, file formats, tools) live in the
[Plugins](https://github.com/GameModManager/Plugins) repository.

Adding a new game requires only a new plugin file.

---

## Building from Source

### Dependencies

| Library | Version | Purpose |
|---------|---------|---------|
| Qt 6 | >= 6.7 | UI framework |
| Qt6Keychain | >= 0.14 | OS keyring backend |
| libarchive | - | Archive extraction (7-Zip is vendored and built from source) |
| sqlite3 | - | Mod cache |
| yaml-cpp | - | Config / masterlist parsing |
| libcurl | - | HTTP downloads |
| nlohmann/json | - | JSON parsing |
| toml++ | - | TOML parsing |
| zlib, lz4 | - | Compression |
| OpenSSL | - | Update signature verification |
| pybind11 | 2.13.6 (fetched) | Python embedding |
| Python 3 | >= 3.10 | Plugin scripting |
| Rust (cargo) | (optional) | Builds the LOOT sorter (`GMM_WITH_LOOT`) |

### Linux (Ubuntu/Debian)

```bash
# Install dependencies
sudo apt-get update
sudo apt-get install -y \
    qt6-base-dev cmake g++ \
    libarchive-dev libsqlite3-dev libyaml-cpp-dev \
    libcurl4-openssl-dev nlohmann-json3-dev libtomlplusplus-dev \
    zlib1g-dev liblz4-dev libssl-dev libpython3-dev \
    qtkeychain-qt6-dev \
    icoutils

# Clone with submodules
git clone --recurse-submodules https://github.com/GameModManager/Core.git
cd Core

# Configure (Release recommended - Debug bloats the binary ~12x)
cmake -B build -DCMAKE_BUILD_TYPE=Release

# Build
cmake --build build -j$(nproc)

# The binary is at build/gamemodmanager
# Plugins are at build/plugins/
```

### Windows

> [!NOTE]
> The Windows build is being brought up in CI and does not yet have a virtual
> filesystem (USVFS is planned). The exact working setup is
> `.github/workflows/build-windows.yml`; known pitfalls are in
> [`docs/ai/windows-ci.md`](docs/ai/windows-ci.md).

```bash
# Install the libraries with vcpkg in classic mode, from outside this checkout
# (the repo's vcpkg.json would switch vcpkg to manifest mode). Qt comes from the
# Qt installer, not from vcpkg.
vcpkg install libarchive sqlite3 yaml-cpp curl nlohmann-json tomlplusplus zlib lz4 7zip openssl pkgconf --triplet x64-windows-release

# Clone with submodules
git clone --recurse-submodules https://github.com/GameModManager/Core.git
cd Core

# Configure (see the workflow for the pkgconf and QtKeychain paths)
cmake -B build -DCMAKE_BUILD_TYPE=Release -DVCPKG_MANIFEST_MODE=OFF -DVCPKG_TARGET_TRIPLET=x64-windows-release -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"

# Build
cmake --build build --config Release
```

### macOS

> [!NOTE]
> macOS support is in progress. A CI build exists
> (`.github/workflows/build-macos.yml`) but has not produced a working app yet,
> and native launch is not implemented.

```bash
# Install dependencies via Homebrew
brew install qt@6 qtkeychain libarchive sqlite yaml-cpp curl nlohmann-json tomlplusplus lz4 openssl@3 python@3.12

# Clone with submodules
git clone --recurse-submodules https://github.com/GameModManager/Core.git
cd Core

# Configure
cmake -B build -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$(brew --prefix qt@6)"

# Build
cmake --build build -j$(sysctl -n hw.ncpu)
```

---

## Project status

- **Linux** is the primary platform. Installing, deploying and launching are
  implemented but have only been verified in pieces; treat it as a pre-release.
- **Windows** has no virtual filesystem yet and the CI build is being fixed.
- **macOS** builds in CI are not yet working.
- Open problems are tracked as
  [GitHub issues](https://github.com/GameModManager/Core/issues). MO2 parity gaps
  are listed in [`docs/featuremap.md`](docs/featuremap.md); other documentation is
  indexed in [`docs/README.md`](docs/README.md).
- Packaging (AppImage, Qt Installer Framework, portable builds) lives in the
  [Packaging](https://github.com/GameModManager/Packaging) repository and is
  built by the workflows in `.github/workflows/`. Flatpak is on hold.

---

## Thank You

GameModManager would not exist without the incredible work of the modding
community. We stand on the shoulders of giants, and we want to give credit where
it is due.

### ModOrganizer 2 Community

The single biggest inspiration for this project. MO2's architecture, plugin
system, virtual filesystem, and UX have shaped GameModManager at every level.

- [ModOrganizer2 / modorganizer](https://github.com/ModOrganizer2/modorganizer) - the core MO2 application
- [ModOrganizer2 / usvfs](https://github.com/ModOrganizer2/usvfs) - the USVFS virtual filesystem layer
- [ModOrganizer2 / modorganizer-archive](https://github.com/ModOrganizer2/modorganizer-archive) - archive handling
- [ModOrganizer2 / modorganizer-game_bethesda](https://github.com/ModOrganizer2/modorganizer-game_bethesda) - Bethesda game support
- [ModOrganizer2 / modorganizer-installer_fomod](https://github.com/ModOrganizer2/modorganizer-installer_fomod) - FOMOD installer
- [ModOrganizer2 / modorganizer-installer_fomod_csharp](https://github.com/ModOrganizer2/modorganizer-installer_fomod_csharp) - C# FOMOD installer
- [ModOrganizer2 / modorganizer-installer_quick](https://github.com/ModOrganizer2/modorganizer-installer_quick) - quick installer
- [ModOrganizer2 / modorganizer-lootcli](https://github.com/ModOrganizer2/modorganizer-lootcli) - LOOT CLI integration
- [ModOrganizer2 / modorganizer-nxmhandler](https://github.com/ModOrganizer2/modorganizer-nxmhandler) - NXM link handler
- [ModOrganizer2 / modorganizer-preview_dds](https://github.com/ModOrganizer2/modorganizer-preview_dds) - DDS preview

### Plugin & Tool Authors

- [gabriel-andreescu / modorganizer-preview_nif](https://github.com/gabriel-andreescu/modorganizer-preview_nif) - NIF 3D mesh preview (the basis for our NIF viewer)
- [Exit-9B / modorganizer-bsplugins](https://github.com/Exit-9B/modorganizer-bsplugins) - Bethesda plugin manager (BSPlugins)
- [aglowinthefield / mo2-fomod-plus](https://github.com/aglowinthefield/mo2-fomod-plus) - enhanced FOMOD installer

### NIFSkope

The NIF file format library and tools. Our shader lighting math is derivative of
NIFSkope's work and is used under its BSD license.

- [NIF File Format Library and Tools](https://github.com/niftools/nifskope) - NIFSkope

### Nexus Mods

- [Nexus-Mods / NexusMods.App](https://github.com/Nexus-Mods/NexusMods.App) - the Nexus Mods app, a source of inspiration for modern mod management UX

### Other Mod Managers

- [ChrisDKN / Amethyst-Mod-Manager](https://github.com/ChrisDKN/Amethyst-Mod-Manager) - an open-source mod manager we reference for ideas

### Game Studios

- **Bethesda Game Studios** - for creating the Elder Scrolls and Fallout series, and for the modding-friendly file formats (NIF, BSA/BA2, ESP/ESM) that this project supports
- **Valve** - for Steam, the Steamworks SDK, and for fostering a modding ecosystem
- **Edmund McMillen & Nicalis** - for The Binding of Isaac, and for the ANM2 animation format our viewer supports

### The Modding Community

To every mod author, every tool creator, every wiki contributor, and every
player who has ever installed a mod - thank you. This project exists because of
you.

## License

GMM is licensed under [GPL-3.0-or-later](LICENSE). Plugins that link or import
GMM's plugin library must be distributed under a GPL-compatible licence, with
their source. Code and releases published before this change remain available
under the [MIT license](LICENSE.MIT).
