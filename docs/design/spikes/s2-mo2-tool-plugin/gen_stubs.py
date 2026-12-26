# usage: gen_stubs.py <uibase/include/uibase> <out.h>
# For each host interface, a Stub class whose methods abort with their own name.
# A test host overrides only what the plugin under test really calls.
import pathlib, re, sys
inc, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
CLASSES = {'IOrganizer': ['imoinfo.h'], 'IProfile': ['iprofile.h'],
           'IPluginGame': ['iplugin.h', 'iplugingame.h']}

def pure(header, cls):
    s = (inc / header).read_text(errors='ignore')
    s = re.sub(r'/\*.*?\*/|//[^\n]*', '', s, flags=re.S)
    m = re.search(r'class\s+(?:QDLLEXPORT\s+)?%s\b(?!\s*;)[^;{]*\{' % cls, s)
    depth, i = 1, m.end()
    while depth:
        depth += {'{': 1, '}': -1}.get(s[i], 0); i += 1
    return re.findall(r'virtual\b(?:(?!virtual\b)[^;])*?=\s*0\s*;', s[m.end():i])

text = ['#pragma once', '#include <cstdlib>'] + \
       ['#include <uibase/%s>' % h for hs in CLASSES.values() for h in hs]
for cls, headers in CLASSES.items():
    decls = pure(headers[-1], cls) + ([d for d in pure('iplugin.h', 'IPlugin')] if cls == 'IPluginGame' else [])
    text += ['', 'struct Stub%s : public MOBase::%s {' % (cls, cls), '  using Base = MOBase::%s;' % cls]
    for d in decls:
        d = ' '.join(d.split())
        name = re.search(r'(\w+)\s*\(', d.replace('[[nodiscard]]', '')).group(1)
        d = re.sub(r'\s*=\s*0\s*;$', '', d).removeprefix('virtual ')
        text.append('  %s override { qFatal("host does not implement %s::%s"); std::abort(); }' % (d, cls, name))
    text.append('};')
    print(cls, len(decls), 'stubs')
out.write_text('using namespace MOBase;\n'.join(['\n'.join(text[:len(CLASSES) + 3]) + '\n\n', '\n'.join(text[len(CLASSES) + 3:]) + '\n']))
