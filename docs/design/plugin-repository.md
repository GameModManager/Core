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

Authors do not upload binaries. They open a pull request adding one small file:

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

## Trust

A plugin runs with the user's full permissions. A checksum proves the download
matches the repository file, not that the code is safe. Adding a third-party
repository shows that warning once, plainly.

## Needed first

Today's plugins in the `Plugins` repo compile against Core's engine sources
(its `CMakeLists.txt` locates `Core/src/engine`). A plugin outside this
organisation cannot be built that way. Repositories open to others depend on v3
and a standalone SDK package.

## Open questions

1. Official builds from source (recommended), or accept author-built binaries?
2. Should a later `kind` cover data-only items, such as game definitions?
