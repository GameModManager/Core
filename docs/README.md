# Core documentation

For people:

| Where | What |
|-------|------|
| [`ABI.md`](ABI.md) | Plugin callback contracts (V1/V2/V3 adapters, optional host symbols) |
| [`gmmpack-format-v1.md`](gmmpack-format-v1.md), [`MANIFEST_SCHEMA.md`](MANIFEST_SCHEMA.md) | The `.gmmpack` format |
| [`supported-games-schema.md`](supported-games-schema.md) | The `--list-games` JSON document |
| [`featuremap.md`](featuremap.md) | MO2 parity tracker (checked by `scripts/check_featuremap.py`, so it stays here) |
| [`CONTRIBUTING.md`](CONTRIBUTING.md) | Commit scopes |
| [`design/`](design/) | Design documents and plans: backup/restore, non-Bethesda engines, updater |

For AI agents and cross-session tracking: [`ai/`](ai/README.md). It holds
working state, conventions and review findings, kept on disk so a new session
can pick up without re-deriving them. Humans can read it, but it is not
user documentation.
