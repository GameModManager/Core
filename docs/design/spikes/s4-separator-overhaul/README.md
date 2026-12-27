# S4: MO2 Separator Overhaul

**Result (2026-12-27): feasible.** The unmodified plugin (`7fddb80`, MIT) starts
in a stand-in window, adds its button and shows nested separators, using the
`mobase` from S3. This is not GMM's window.

    PYTHONPATH=<S3 build> python harness.py <plugin checkout> out.png

## What GMM has to provide

| It needs | GMM today |
|---|---|
| `onUserInterfaceInitialized` passing the `QMainWindow` | no v3 host |
| `QTreeView` named `modList` | the view exists, unnamed |
| `QComboBox` named `groupCombo`, "no grouping" at index 0 | the filter dropdown ("All" at index 0) can take the name |
| `QLineEdit` named `modFilterEdit` (optional) | filter bar exists, unnamed |
| view -> proxy -> model chain with a "Priority" column | yes |
| MO2's roles: index `UserRole+1`, priority `+4`, scroll mark `+5` | **collide**: GMM uses `+1`, `+4`, `+5` for scroll mark, last child, is separator |
| separators named `..._separator` | GMM does not use that suffix |
| `IOrganizer`: `modList`, `profile`, `persistent`, `onPluginDisabled`, `onProfileChanged` | no v3 host |
| `IModList`: `allMods`, `allModsByProfilePriority`, `getMod`, four `on...` events | no v3 host |
| `IModInterface`: `isSeparator`, `isOverwrite`, `isBackup`; `IProfile.absolutePath` | no v3 host |

The list of calls is what start-up and nesting used. **Not exercised:** drag and
drop, its menus (`createMod`, `refresh`, `onNextRefresh`), gradient colours,
conflict markers (`espList`), and its hooks into the mod info dialog.

## GMM's own nesting

It is experimental and off by default. The plugin swaps in its own model under
the same view, so GMM turns its nesting off while this plugin is enabled.
