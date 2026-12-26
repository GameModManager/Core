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
    inline const std::array<KnownFolder, 19> KNOWN_FOLDERS{{
        {"Profile", FOLDERID_Profile},
        {"Documents", FOLDERID_Documents},
        {"Desktop", FOLDERID_Desktop},
        {"Downloads", FOLDERID_Downloads},
        {"Music", FOLDERID_Music},
        {"Pictures", FOLDERID_Pictures},
        {"Videos", FOLDERID_Videos},
        {"SavedGames", FOLDERID_SavedGames},
        {"RoamingAppData", FOLDERID_RoamingAppData},
        {"LocalAppData", FOLDERID_LocalAppData},
        {"LocalAppDataLow", FOLDERID_LocalAppDataLow},
        {"StartMenu", FOLDERID_StartMenu},
        {"ProgramData", FOLDERID_ProgramData},
        {"ProgramFiles", FOLDERID_ProgramFiles},
        {"ProgramFilesX86", FOLDERID_ProgramFilesX86},
        {"Public", FOLDERID_Public},
        {"PublicDocuments", FOLDERID_PublicDocuments},
        {"Windows", FOLDERID_Windows},
        {"Fonts", FOLDERID_Fonts},
    }};
}
#endif
''', errors='surrogateescape')

# the prefix setting, visible to the Python side as mobase.gmm (cf. uibase/gmm)
f = 'src/mobase/mobase.cpp'
edit(f, '    // utils\n    //\n', '''#ifndef _WIN32
    py::module_ gmm = m.def_submodule("gmm");
    gmm.def("setWinePrefix", &MOBase::gmm::setWinePrefix, py::arg("prefix"));
    gmm.def("winePrefix", &MOBase::gmm::winePrefix);
    gmm.def("windowsFolder", &MOBase::gmm::windowsFolder, py::arg("name"));
#endif

    // utils
    //
''')
p = pathlib.Path(f); s = p.read_text()
p.write_text('#ifndef _WIN32\n#include <uibase/gmm/wineprefix.h>\n#endif\n' + s)
