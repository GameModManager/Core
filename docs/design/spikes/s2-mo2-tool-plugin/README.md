# S2: MO2 C++ plugins against the ported `uibase`

**Result (2026-12-26): passes, with a caveat.** Run on Linux, offscreen, in a
test host (not GMM).

| Plugin (from ModOrganizer2) | Source changes | Result |
|---|---|---|
| `modorganizer-preview_base` (`IPluginPreview`) | none | loads, previews a text file |
| `modorganizer-tool_inieditor` (`IPluginTool`) | one call | loads, opens its window with both INI tabs |

    ./run.sh <S1 work dir> <plugin checkout> [file to preview]

## The caveat

The INI editor's "external editor" path calls `::ShellExecuteW`. Replacing that
call with `shell::Open(fileName)`, which upstream `uibase` also declares, is
enough to build it on Linux. Not checked on Windows.

So "recompile and it works" holds for plugins that stay within Qt and
`uibase`, not for ones that call Win32. We should not imitate Win32 to close
that gap; the portable call exists, and such fixes can go upstream.

A quick text search of MO2's `installer_manual`, `diagnose_basic` and
`check_fnis` also found Windows-specific code. They were not built.

## What the host had to provide

`gen_stubs.py` makes every `IOrganizer`, `IProfile` and `IPluginGame` method
abort with its name, so this list is complete for the INI editor:
`managedGame`, `profile`, `pluginSetting`, `iniFiles`, `localSettingsEnabled`,
`absoluteIniFilePath`.
