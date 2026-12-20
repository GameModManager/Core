#!/usr/bin/env python3
"""Guard: mods are only added to / removed from the mod list model by ModStore.

ModList::remove_mod (and the mod folder removal that precedes it) must be
called from ui/controllers/mod_store.cpp only. Any other caller reintroduces
the drift ModStore exists to prevent (download not marked uninstalled, no
kModRemoved event, different protected-row rules).
"""
import argparse, pathlib, re, sys

ALLOWED = {"ui/controllers/mod_store.cpp", "ui/widgets/mod_list_model.cpp",
           "ui/widgets/mod_list_model.h"}
PAT = re.compile(r"(->|\.)remove_mod\s*\(")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    root = pathlib.Path(ap.parse_args().src)
    src = root  # paths below are relative to src; only src/ui is scanned
    bad = []
    for f in (root / "ui").rglob("*"):
        if f.suffix not in (".cpp", ".h", ".hpp", ".mm"):
            continue
        rel = f.relative_to(src).as_posix()
        if rel in ALLOWED:
            continue
        for n, line in enumerate(f.read_text(errors="replace").splitlines(), 1):
            if PAT.search(line) and not line.lstrip().startswith("//"):
                bad.append(f"{rel}:{n}: {line.strip()}")
    if bad:
        print("remove_mod() called outside ModStore:\n  " + "\n  ".join(bad))
        return 1
    return 0

sys.exit(main())
