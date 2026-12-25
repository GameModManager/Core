#!/usr/bin/env python3
"""Independent parity check: parse the draft v3 header with libclang and compare
with the MO2 surface. Needs `pip install libclang` and clang.

  python3 scripts/check_api_parity.py [--list]
"""
import collections, json, os, pathlib, re, sys
import clang.cindex as ci

ROOT = pathlib.Path(__file__).resolve().parent.parent
data = json.loads((ROOT / "api/v3/mo2_surface.json").read_text())
CONTRACT = re.compile(r"^(i[a-z]|game_features/|versioninfo|versioning|guessedvalue|executableinfo|"
                      r"pluginsetting|modrepositoryfileinfo|pluginrequirements|ipluginlist|isavegame)")
K = ci.CursorKind

rd = os.popen("clang -print-resource-dir").read().strip()
tu = ci.Index.create().parse(str(ROOT / "api/v3/draft/uibase.hpp"),
                             args=["-x", "c++", "-std=c++20", "-resource-dir", rd])
errors = [d.spelling for d in tu.diagnostics if d.severity >= 3]
if errors:
    sys.exit(f"draft header does not parse: {errors[:5]}")

declared = collections.Counter()
def walk(c, scope):
    for d in c.get_children():
        if d.location.file and not str(d.location.file.name).endswith("uibase.hpp"):
            continue
        if d.kind in (K.NAMESPACE, K.CLASS_DECL, K.STRUCT_DECL):
            walk(d, scope + [d.spelling])
        elif d.kind in (K.CXX_METHOD, K.FUNCTION_DECL, K.CONSTRUCTOR):
            declared["::".join(scope[1:] + [d.spelling])] += 1
walk(tu.cursor, [])

def hand_written(e, leaf, cls):
    text = e["ret"] + " " + " ".join(p[0] for p in e["params"])
    copy = leaf == cls and any(cls in p[0] and "&" in p[0] for p in e["params"])
    return (e.get("template") or leaf.startswith("operator") or "<" in leaf or copy
            or bool(re.search(r"\bT\b|\bU\b|iterator|MappingType|GuessedValue<T>", text)))

templates = {re.sub(r"\bMOBase::", "", e["name"]) for e in data["cpp"]
             if e["kind"] == "type" and e.get("template")}
present, sdk, outside, missing = 0, [], [], []
for e in data["cpp"]:
    if e["kind"] != "fn" or any(x in e["name"] for x in ("QMetaTypeId", "qt_metatype", "GameFeatureCRTP", "details")):
        continue
    name = re.sub(r"\bMOBase::", "", e["name"])
    cls, _, leaf = name.rpartition("::")
    if not CONTRACT.match(e["header"]):
        outside.append(name)
    elif name in declared:
        present += 1
    elif hand_written(e, leaf, cls.split("::")[-1]) or cls in templates:
        sdk.append(name)
    else:
        missing.append(name)

want = collections.defaultdict(set)
for e in data["cpp"]:
    name = re.sub(r"\bMOBase::", "", e["name"])
    cls, _, leaf = name.rpartition("::")
    if e["kind"] == "fn" and name in declared and CONTRACT.match(e["header"]) and not hand_written(e, leaf, cls.split("::")[-1]):
        want[name].add((tuple(p[0] for p in e["params"]), e["const"]))
missing += [f"{n} (overloads {declared[n]}/{len(v)})" for n, v in want.items() if declared[n] < len(v)]

total = present + len(sdk) + len(outside) + len(missing)
print(f"MO2 C++ functions: {total}\n  declared in draft header : {present}\n"
      f"  SDK hand-written (templates, operators, copy/move, iterators): {len(sdk)}\n"
      f"  helpers outside the contract (utility, log, Qt widgets)  : {len(outside)}\n"
      f"  MISSING: {len(missing)}")
if "--list" in sys.argv:
    print("sdk:", sorted(set(sdk)))
if missing:
    print(sorted(set(missing)))
    sys.exit(1)
