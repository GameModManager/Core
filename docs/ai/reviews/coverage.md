# Review coverage map

What has actually been read, so a later session can start where this one
stopped instead of re-checking or assuming. Be truthful when editing: mark a file
only for what was really read, and date it.

Depth: **R** = read closely (and usually changed), **P** = specific functions or
regions read, **G** = searched or statically analysed only, **-** = not visited.
"R1" = review round 1 (findings were kept in an external doc that is no longer
tracked; depth for those files was not re-verified in round 2).

Update this file whenever a file is read. Add the date.

## By area (`src/`)

| Area | Files | Status |
|------|------:|--------|
| `platform/` | 14 | `linux/linux_platform.cpp` R (R1; 2026-12-22: cgroup helpers and `supervise_launch` re-read); `macos/macos_platform.*` P (icon names, 2026-12-21); `windows/*` **-** |
| `runtime/` | 4 | R1 touched; cppcheck only in R2 (G) |
| `app/` | 2 | `core.cpp` P (startup, instance guard, update hook, plugin load); cppcheck G |
| `cli/` | 4 | `headless_launcher.cpp` P (launch path, profile apply); `command_line.cpp` G |
| `engine/update/` | 16 | **R** all of it (2026-12-21) |
| `engine/keyring/` | 4 | `keyring.cpp` P (storage and migration); QtKeychain default confirmed. `qtkeychain_keyring.cpp` **-** |
| `engine/network/` | 7 | `network_manager.cpp` P (redaction, redirects, cookie scoping); `nexus_v2/` **-** |
| `engine/source/` | 46 | `download/curl_download.cpp` P; `loverslab/auth.cpp` P (cookie storage), `loverslab/fetch.cpp` R (URL check, download call, 2026-12-22), `loverslab/provider.cpp` P; `nexus/provider.cpp` P (API URL construction, signed query, domain validation; no raw curl handles, all calls go through the network manager; 2026-12-22), rest of `nexus/*` **-**; `modpub/*` **-** |
| `engine/uri/` | 4 | `modl/provider.cpp` R (N4) |
| `engine/deploy/` | 30 | `deploy_utils.*`, `deploy_ledger.*`, `launch/*` R (R1+R2 fixes); `order_hook.cpp` P; `strategy_overlayfs_deploy.cpp` R, `launch/overlay_launcher.cpp` P (launch, escaping, clone child; probe not read), `pipeline/deploy_stage.cpp` R; `strategy_direct/symlink`, `launch/preload_interceptor.cpp` **-** |
| `engine/instance/` | 20 | `instance_utils.cpp` R around launch preparation and `OverlayStaging`; `instance_lock.*` R (new); `toml_utils.cpp` P (cache mutex); rest R1 |
| `engine/pipeline/` | 27 | `install_stage.cpp`, `staging_layout.*` R (R1); rest **-** |
| `engine/install/` | 10 | **-** in R2 |
| `engine/mod/` | 44 | `meta/priority_store.*` R (new); `meta/mod_meta.*` P (save path); `archive/archive_extractor.cpp` P (traversal, space check); `fomod/*` **-** |
| `engine/modpack/` | 51 | `gmmpack/unpacker.cpp` G (limits, duplicate keys, `valid_archive_path`), `ini_edits.cpp` P (`profile_target`) - defensive, nothing found, 2026-12-22; rest **-** (out of the maintainer's focus) |
| `engine/game/` | 41 | `esp/plugin_database.cpp` P (writers); `detect/mod_scanner.cpp` P (static cache lock); rest **-** |
| `engine/index/` | 4 | `conflict_engine.cpp` P (cache write); `conflict_index` R1 |
| `engine/profile/` | 10 | `safe_write_file.*` R; `profile.cpp` P |
| `engine/plugin_host/` | 27 | `plugin_loader.cpp` P (where plugins load from); `tool_registry.cpp` P (mutex); rest **-** |
| `engine/backup/` | 2 | `backup_service.cpp` P |
| `engine/sort/`, `proton/`, `theme/`, `tools/`, `trace/`, `util/`, `vfs/`, `events/`, `filter/`, `log/`, `parallel/` | ~35 | cppcheck G only; `proton/proton_tweaks.cpp` P (`run_sync` timeouts; callers are background tasks) |
| `ui/controllers/` | - | `launch_controller.cpp` watchdog (~1288-1395) and stop path re-read 2026-12-22; `mod_actions.cpp`, `mod_list_controller.*`, `launch_controller.cpp`, `downloads_controller.cpp` R (R1+R2); `settings_controller.cpp` P |
| `ui/main_window/` | - | `deploy_worker.cpp` P; `main_window.cpp` `closeEvent` P |
| `ui/instance_options/` | - | `instance_options_widget.cpp` R (deploy task, R1+R2) |
| `ui/nxm/` | - | `nxm_ipc.cpp` R |
| `ui/app/` | - | `multi_process.*` P (guard, scope) |
| `ui/update/` | 4 | R (new) |
| `ui/settings/` | - | `settings.*`, `settings_content_widget.cpp` P (update options) |
| `ui/theme/` | - | `icon_manager.*` R |
| `ui/widgets/` | - | `stats_content_widget.cpp` P (refresh) |
| `ui/panels/` | - | `downloads_tab.cpp` G (searched only; sidecar `.meta` goes through QSettings, which saves atomically); `plugin_view.cpp` G |
| rest of `ui/` | - | **-** |

## Not visited at all (start here)

Windows platform layer, Nexus update check, ModPub, FOMOD installer, symlink/direct strategies, `preload_interceptor`, overlay support probe, plugin host ABI
adapters, sorter (LOOT), modpack code, most UI panels, downloads persistence.

## Analysis done without reading

cppcheck (warning + performance) over `engine`, `platform`, `runtime`, `app`,
`cli` on 2026-12-21: 16 minor hits, nothing real. Scans: platform ratchet and
ModStore guard (see `../conventions.md`).
