# Linux port of MO2's plugin_python bindings (run from a pristine copy's root).
import pathlib
def edit(path, old, new, count=1):
    p = pathlib.Path(path); s = p.read_text(errors='surrogateescape')
    assert old in s, (path, old)
    p.write_text(s.replace(old, new, count), errors='surrogateescape')

f = 'src/mobase/pybind11_all.h'
edit(f, 'QString::fromStdWString(path.native())', 'QString::fromStdWString(path.wstring())')

f = 'src/mobase/wrappers/known_folders.h'
p = pathlib.Path(f); s = p.read_text(errors='surrogateescape')
p.write_text('''#ifdef _WIN32
''' + s + '''
#else
// Windows known folders do not exist here; the game's live in its Proton prefix.
#include <array>
#include <uibase/wintypes.h>
namespace mo2::python {
    struct KnownFolder {
        const char* name;
        KNOWNFOLDERID guid;
    };
    inline const std::array<KnownFolder, 0> KNOWN_FOLDERS{};
}
#endif
''', errors='surrogateescape')
