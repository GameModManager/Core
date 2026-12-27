# Plugin repositories

**Status: concept. Nothing is built.** How users find, install and update
plugins, modelled on Dalamud's custom repositories for FFXIV: paste a link to a
repository and its plugins appear in the app.

## Idea

A **repository** is one JSON file at an HTTPS URL. GMM ships with the official
one (the `Plugins` repo) and users can add others, for example a raw GitHub
link.

## The repository file (`repo.json`)

```json
{
  "schema": 1,
  "name": "GMM official plugins",
  "plugins": [
    {
      "id": "io.github.example.separator-tools",
      "name": "Separator Tools",
      "summary": "Extra actions for mod list separators",
      "authors": ["example"],
      "source": "https://github.com/example/separator-tools",
      "license": "GPL-3.0-or-later",
      "kind": "native",
      "games": [],
      "versions": [
        {
          "version": "1.2.0",
          "commit": "3f9c1b2",
          "released": "2026-12-26",
          "changelog": "Fix nested separators",
          "requires": { "api": 1, "qt": "6.7", "plugins": [] },
          "files": [
            {
              "platform": "linux-x86_64",
              "url": "https://.../separator-tools-1.2.0-linux-x86_64.zip",
              "sha256": "...",
              "size": 183204
            }
          ]
        }
      ]
    }
  ]
}
```

| Field | Meaning |
|---|---|
| `id` | permanent, unique, reverse-DNS. Also the install folder name |
| `source` | public source repository. Required |
| `license` | SPDX identifier, GPL-compatible |
| `kind` | `native` (`.so`) or `python` |
| `games` | game ids it applies to; empty means all |
| `requires.api` | plugin API version built against |
| `platform` | `linux-x86_64`, or `any` for Python |

Unknown fields are ignored, so the format can grow. `schema` changes only if an
existing field changes meaning.

## The official repository

Users never compile anything. As with Dalamud's official list
([DalamudPluginsD17](https://github.com/pwilkowski/DalamudPluginsD17/blob/main/README.md)),
authors do not upload binaries: they open a pull request adding one small file:

```json
{ "id": "io.github.example.separator-tools",
  "source": "https://github.com/example/separator-tools",
  "commit": "3f9c1b2" }
```

CI builds that commit in a fixed Linux image (GCC 14, Qt 6.7), publishes the zip
and regenerates `repo.json`. That gives three things:

* the binary is what the public source says it is,
* the open-source rule is enforced rather than asked for,
* after an API or Qt change, everything listed can be rebuilt at once.

Third-party repositories publish their own `repo.json` however they like.

## In the app

* **Browse** merges all added repositories, filtered to the current game and to
  what this GMM can load. Each entry shows which repository it came from.
* **Install** downloads, checks `sha256`, rejects zip entries that escape the
  target folder, and unpacks to the user plugin folder. Loads on restart.
* **Update** is offered, never applied silently.
* If two repositories use one `id`, the official one wins and a third-party one
  cannot replace an installed plugin from another repository.

## Plugins that cannot run here

A plugin that needs Windows stays listed. On Linux and macOS it is **disabled
with the reason** ("Windows only: no Linux build"), and on Windows it works.

* A repository entry with no `files` for this platform is shown that way and
  cannot be installed. A Python plugin that needs Windows lists
  `windows-x86_64` instead of `any`.
* A plugin copied into the plugin folder by hand that cannot load is listed as
  disabled with the loader's reason, never dropped silently.

## Trust

A plugin runs with the user's full permissions. A checksum proves the download
matches the repository file, not that the code is safe. Adding a third-party
repository shows that warning once, plainly.

## GMM's store page

A page in GMM lists the plugins of every added repository and installs, updates
and removes them. The official repository is added by default:
`https://github.com/GameModManager/Plugins/releases/download/repository/repo.json`.
**Not built yet.**

## Needed first

Today's plugins in the `Plugins` repo compile against Core's engine sources
(its `CMakeLists.txt` locates `Core/src/engine`). A plugin outside this
organisation cannot be built that way. Repositories open to others depend on v3
and a standalone SDK package.

## Decisions

| Question | Decision (2026-12-26) |
|---|---|
| Who builds | as Dalamud: CI builds official plugins from source; third-party repositories host their own builds; users never compile |
| Windows-only plugins | listed, disabled with a reason elsewhere |

## Open questions

1. Should a later `kind` cover data-only items, such as game definitions?
