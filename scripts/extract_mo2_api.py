#!/usr/bin/env python3
"""Rebuild api/v3/mo2_surface.json from MO2's sources.

  python3 scripts/extract_mo2_api.py <modorganizer-uibase> <pystubs-generation>

Needs `pip install libclang`, clang and Qt6 headers. Takes about two minutes.
Fails if a virtual or exported function seen in the raw header text is not
in the parsed result, so parse errors cannot silently drop API.
"""
import ast, collections, glob, json, os, pathlib, re, subprocess, sys, tempfile
import clang.cindex as ci

uibase, stubs = sys.argv[1], sys.argv[2]
OUT = pathlib.Path(__file__).resolve().parent.parent / "api/v3/mo2_surface.json"

# Minimal stand-ins for Windows-only and newer headers uibase includes.
SHIMS = {"Windows.h": '#pragma once\ntypedef void *HANDLE,*HWND,*HINSTANCE,*HMODULE,*LPVOID; typedef unsigned long DWORD,ULONG; typedef int BOOL,HRESULT; typedef unsigned int UINT; typedef wchar_t WCHAR,*LPWSTR; typedef const wchar_t *LPCWSTR,*PCWSTR; typedef char CHAR; typedef const char *LPCSTR; typedef long LONG; typedef unsigned short WORD; typedef unsigned char BYTE; typedef long long LONGLONG; typedef unsigned long long ULONGLONG; typedef struct _FILETIME{DWORD a,b;} FILETIME;\n#define WINAPI\n#define MAX_PATH 260\n#define INVALID_HANDLE_VALUE ((HANDLE)-1)\nextern "C" int CloseHandle(HANDLE);\ntypedef unsigned long *LPDWORD; typedef struct _GUID { int a; } KNOWNFOLDERID;\n', "generator": '#pragma once\n#include <coroutine>\nnamespace std{template<class R,class V=void,class A=void>struct generator{struct promise_type;R*begin();R*end();};}\n', "QQuickWidget": '#pragma once\n#include <QWidget>\nclass QQuickWidget:public QWidget{};\n'}
SHIMS["ShlObj.h"] = SHIMS["Windows.h"]
SHIMS["windows.h"] = "#pragma once\n#include <Windows.h>\n"
tmp = tempfile.mkdtemp()
for name, text in SHIMS.items():
    pathlib.Path(tmp, name).write_text(text)

K = ci.CursorKind
root = uibase + "/include/uibase"
inc = glob.glob("/usr/include/*/qt6")[0]
rd = os.popen("clang -print-resource-dir").read().strip()
args = ["-x", "c++", "-std=c++20", "-resource-dir", rd, "-fPIC", "-I", inc, "-I", inc + "/QtCore",
        "-I", inc + "/QtGui", "-I", inc + "/QtWidgets", "-I", uibase + "/include", "-I", tmp,
        "-D_NODLL", "-D__declspec(x)=", "-fdeclspec", "-ferror-limit=0", "-fms-extensions", "-include", "typeinfo"]
heads = sorted(glob.glob(root + "/**/*.h", recursive=True))
idx = ci.Index.create(); out = {}; errs = collections.Counter()
FN = (K.CXX_METHOD, K.FUNCTION_DECL, K.FUNCTION_TEMPLATE, K.CONSTRUCTOR)
def toks(d):
    return [t.spelling for t in d.get_tokens() if t.kind.name!='COMMENT']
def params(d):
    r=[]
    for p in d.get_children():
        if p.kind!=K.PARM_DECL: continue
        t=toks(p); dflt=None
        if '=' in t: dflt=' '.join(t[t.index('=')+1:]).rstrip(' ,)')
        r.append([p.type.spelling,p.spelling,dflt])
    return r
def walk(c, scope, h):
    for d in c.get_children():
        f = d.location.file
        if not f or f.name != h: continue
        acc = d.access_specifier
        private = acc == ci.AccessSpecifier.PRIVATE
        if d.kind == K.NAMESPACE:
            walk(d, scope+[d.spelling], h); continue
        if d.kind in (K.CLASS_DECL, K.STRUCT_DECL, K.CLASS_TEMPLATE):
            if not private and d.is_definition():
                bases=[b.type.spelling for b in d.get_children() if b.kind==K.CXX_BASE_SPECIFIER]
                add('type', scope, d, h, struct=d.kind==K.STRUCT_DECL, template=d.kind==K.CLASS_TEMPLATE, bases=bases)
                walk(d, scope+[d.spelling], h)
            continue
        if d.kind == K.ENUM_DECL and not private:
            add('enum', scope, d, h, scoped=d.is_scoped_enum(), values=[[e.spelling,e.enum_value] for e in d.get_children() if e.kind==K.ENUM_CONSTANT_DECL]); continue
        if d.kind in (K.TYPEDEF_DECL, K.TYPE_ALIAS_DECL) and not private:
            add('alias', scope, d, h, type=d.underlying_typedef_type.spelling); continue
        if d.kind == K.FIELD_DECL and acc == ci.AccessSpecifier.PUBLIC:
            add('field', scope, d, h, type=d.type.spelling); continue
        if d.kind in (K.CXX_METHOD, K.FUNCTION_DECL, K.FUNCTION_TEMPLATE, K.CONSTRUCTOR):
            if private and not d.is_virtual_method(): continue
            if d.spelling in ('tr','qt_metacall','qt_metacast','qt_static_metacall','metaObject','qt_check_for_QGADGET_macro','') or d.spelling.startswith('~'): continue
            ps = params(d)
            add('fn', scope, d, h, ret=d.result_type.spelling, params=ps, template=d.kind==K.FUNCTION_TEMPLATE,
                static=d.is_static_method(), const=d.is_const_method(), virtual=d.is_virtual_method(), pure=d.is_pure_virtual_method(),
                access=acc.name.lower() if acc.name!='INVALID' else 'public')
def sig(d):
    toks = []
    for t in d.get_tokens():
        s = t.spelling
        if s in ('{',';'): break
        if t.kind.name == 'COMMENT': continue
        toks.append(s)
    s = ' '.join(toks)
    for a,b in ((' :: ','::'),(' ( ','('),('( ','('),(' )',')'),(' < ','<'),(' >','>'),(' ,',','),(' &','&'),(' *','*')): s = s.replace(a,b)
    return s.strip()
def add(kind, scope, d, h, **kw):
    q = '::'.join([x for x in scope if x] + [d.spelling])
    e = dict(kind=kind, name=q, header=os.path.relpath(h, root), **kw)
    if kind == 'fn': e['sig'] = sig(d)
    out.setdefault((kind, q, e.get('sig','')), e)
for h in heads:
    tu = idx.parse(h, args=args)
    for dg in tu.diagnostics:
        if dg.severity >= 3: errs[dg.spelling[:90]] += 1
    walk(tu.cursor, [], h)
cpp = list(out.values())
for e in cpp:
    e.pop("sig", None)

# Cross-check against the raw header text.
got = collections.defaultdict(set)
for e in cpp:
    if e["kind"] in ("fn", "type"):
        got[e["header"]].add(e["name"].split("::")[-1])
missed = {}
for h in heads:
    text = open(h, errors="ignore").read()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    names = set(re.findall(r"\bvirtual\s+[^;{(]*?\b(\w+)\s*\(", text))
    names |= set(re.findall(r"\bQDLLEXPORT\s+[^;{(=]*?\b(\w+)\s*\(", text))
    rel = os.path.relpath(h, root)
    left = {n for n in names - got[rel] if n != "tr" and not n.startswith("Q_")}
    if left and rel != "dllimport.h":
        missed[rel] = sorted(left)
if missed:
    sys.exit(f"parser dropped functions: {missed}")

pybase = sorted(glob.glob(stubs + "/stubs/*/mobase-stubs"),
                key=lambda p: [int(x) for x in p.split("/")[-2].split(".")])[-1]
pyout = {}
def pywalk(body,scope,mod,enum=False):
    for n in body:
        if isinstance(n,ast.ClassDef):
            q=scope+[n.name]
            bases=[ast.unparse(b) for b in n.bases]
            pyout[('type','.'.join(q))]=dict(kind='type',name='.'.join(q),bases=bases,mod=mod)
            pywalk(n.body,q,mod,any('Enum' in b for b in bases))
        elif isinstance(n,(ast.FunctionDef,ast.AsyncFunctionDef)):
            q='.'.join(scope+[n.name])
            a=ast.unparse(n.args); r=ast.unparse(n.returns) if n.returns else 'None'
            pyout[('fn',q,a)]=dict(kind='fn',name=q,sig=f'({a}) -> {r}',mod=mod)
        elif isinstance(n,(ast.Assign,ast.AnnAssign)) and scope:
            for t in (n.targets if isinstance(n,ast.Assign) else [n.target]):
                if isinstance(t,ast.Name) and not t.id.startswith('__'):
                    q='.'.join(scope+[t.id]); pyout[('value',q)]=dict(kind='value',name=q,mod=mod)
for f, mod in ((pybase + "/__init__.pyi", "mobase"), (pybase + "/widgets/__init__.pyi", "mobase.widgets")):
    pywalk(ast.parse(open(f).read()).body, [], mod)

rev = subprocess.check_output(["git", "-C", uibase, "rev-parse", "--short", "HEAD"], text=True).strip()
OUT.write_text(json.dumps(dict(uibase_rev=rev, stubs=pybase.split("/")[-2], cpp=cpp,
                               python=list(pyout.values())), separators=(",", ":")))
print(collections.Counter(e["kind"] for e in cpp), len(pyout), "python entries")
