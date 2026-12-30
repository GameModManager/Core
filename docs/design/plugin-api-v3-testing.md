# Testing plugin API v3 with Fallout 4

Linux only. Extra packages: spdlog and the Qt Declarative development files
(Debian/Ubuntu: `libspdlog-dev qt6-declarative-dev`; Arch: `spdlog
qt6-declarative`).

    git clone -b plugin-api-v3 https://github.com/GameModManager/Core
    cd Core
    ./build.sh --plugin-api-v3
    ./build/gamemodmanager

Do not use `--update-submodules`: the branch pins the matching ABI and Plugins
commits.

With the option on, `build/plugins/` holds the v3 Fallout 4 plugin in place of
the v2 one. Every other plugin is still v2 and loads as before. Tools > Plugin
Tools > Manage Plugins lists the v3 ones.

## What to check

- Fallout 4 is detected and an instance can be created for it
- Mods install, enable, reorder and remove
- The plugin list shows and reorders `.esp` / `.esm` / `.esl` files
- The game launches and sees the mods
- A save shows its character details and missing plugins
- Per-profile local saves

Attach the log with any report.
