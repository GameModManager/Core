# Applies the Linux port to a pristine copy of upstream uibase (run from its root).
import pathlib, re
U = pathlib.Path('.')
def edit(path, old, new, count=1):
    p = U / path; s = p.read_text(errors='surrogateescape')
    assert old in s, (path, old)
    p.write_text(s.replace(old, new, count), errors='surrogateescape')
def guard_lines(path, ranges):
    p = U / path; L = p.read_text(errors='surrogateescape').split('\n')
    for a, b in sorted(ranges, reverse=True):
        L.insert(b, '#endif'); L.insert(a - 1, '#ifdef _WIN32')
    p.write_text('\n'.join(L), errors='surrogateescape')

d = 'include/uibase/dllimport.h'
s = (U / d).read_text(); i = s.index('#if defined(UIBASE_EXPORT)'); j = s.index('}  // namespace MOBase')
(U / d).write_text(s[:i] + '''#if defined(UIBASE_EXPORT)
#define QDLLEXPORT Q_DECL_EXPORT
#elif defined(_NODLL)
#define QDLLEXPORT
#else
#undef DLLEXPORT
#define QDLLEXPORT Q_DECL_IMPORT
#endif

''' + s[j:])
edit(d, 'namespace MOBase\n{', '#include <QtGlobal>\n\nnamespace MOBase\n{')

(U / 'include/uibase/wintypes.h').write_text('''#pragma once
// Windows types that appear in public signatures.
#ifdef _WIN32
#include <Windows.h>
#else
#include <cstdint>
using BYTE      = std::uint8_t;
using WORD      = std::uint16_t;
using DWORD     = std::uint32_t;
using UINT      = unsigned int;
using BOOL      = int;
using HRESULT   = std::int32_t;
using NTSTATUS  = std::int32_t;
using HANDLE    = void*;
using HWND      = void*;
using HINSTANCE = void*;
using HMODULE   = void*;
using HICON     = void*;
using LPCWSTR   = const wchar_t*;
using LPWSTR    = wchar_t*;
using LPDWORD   = DWORD*;
struct SYSTEMTIME {
  WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
};
// Identity only: the value is an index into GMM's table, not the Windows GUID.
struct KNOWNFOLDERID { std::uint32_t id; };
inline constexpr KNOWNFOLDERID FOLDERID_Profile{1};
inline constexpr KNOWNFOLDERID FOLDERID_Documents{2};
inline constexpr KNOWNFOLDERID FOLDERID_Desktop{3};
inline constexpr KNOWNFOLDERID FOLDERID_Downloads{4};
inline constexpr KNOWNFOLDERID FOLDERID_Music{5};
inline constexpr KNOWNFOLDERID FOLDERID_Pictures{6};
inline constexpr KNOWNFOLDERID FOLDERID_Videos{7};
inline constexpr KNOWNFOLDERID FOLDERID_SavedGames{8};
inline constexpr KNOWNFOLDERID FOLDERID_RoamingAppData{9};
inline constexpr KNOWNFOLDERID FOLDERID_LocalAppData{10};
inline constexpr KNOWNFOLDERID FOLDERID_LocalAppDataLow{11};
inline constexpr KNOWNFOLDERID FOLDERID_StartMenu{12};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramData{13};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramFiles{14};
inline constexpr KNOWNFOLDERID FOLDERID_ProgramFilesX86{15};
inline constexpr KNOWNFOLDERID FOLDERID_Public{16};
inline constexpr KNOWNFOLDERID FOLDERID_PublicDocuments{17};
inline constexpr KNOWNFOLDERID FOLDERID_Windows{18};
inline constexpr KNOWNFOLDERID FOLDERID_Fonts{19};
inline const HANDLE INVALID_HANDLE_VALUE = reinterpret_cast<HANDLE>(-1);
// process "handles" are pids here: nothing to close
inline BOOL CloseHandle(HANDLE) { return 1; }
#endif
''')
for f in list(U.glob('include/uibase/**/*.h')) + [U / 'src/pch.h', U / 'src/report.cpp', U / 'src/utility.cpp']:
    if f.name == 'wintypes.h': continue
    s = f.read_text(errors='surrogateescape')
    n = re.sub(r'#include <(Windows|windows)\.h>', '#include <uibase/wintypes.h>', s)
    n = re.sub(r'#include <(ShlObj|shobjidl)\.h>\n', lambda m: '#ifdef _WIN32\n' + m.group(0) + '#endif\n', n)
    if n != s: f.write_text(n, errors='surrogateescape')

g = 'include/uibase/game_features/game_feature.h'
edit(g, 'virtual ~GameFeature() = 0 {}', 'virtual ~GameFeature() = 0;')
s = (U / g).read_text()
k = s.index('\n};', s.index('class GameFeature\n')) + 3
(U / g).write_text(s[:k] + '\n\ninline GameFeature::~GameFeature() = default;' + s[k:])

t = 'include/uibase/taskprogressmanager.h'
edit(t, '  ITaskbarList3* m_Taskbar;', '#ifdef _WIN32\n  ITaskbarList3* m_Taskbar;\n#endif')

guard_lines('src/utility.cpp', [(114, 289), (291, 662), (745, 755), (792, 840), (930, 1016), (1031, 1099)])

def span(path, start, end, new):
    """replace text from `start` up to (not including) `end`"""
    p = U / path; s = p.read_text(errors='surrogateescape')
    i = s.index(start); j = s.index(end, i)
    p.write_text(s[:i] + new + s[j:], errors='surrogateescape')

# portable file reading (was CreateFileW/ReadFile)
span('include/uibase/utility.h', '  HANDLE h =\n      ::CreateFileW', '  const char* lineStart',
     '''  QFile file(filePath);
  if (!file.open(QIODevice::ReadOnly)) {
    return false;
  }
  const QByteArray data = file.readAll();
  const char* buffer    = data.constData();
  const auto byteCount  = data.size();

''')
edit('include/uibase/utility.h', 'const char* lineStart = buffer.get();', 'const char* lineStart = buffer;')
edit('include/uibase/utility.h', 'buffer.get() + byteCount;', 'buffer + byteCount;')

span('src/tutorialcontrol.cpp', 'static QString canonicalPath', '\n}\n',
     '''static QString canonicalPath(const QString& path)
{
  const QString canonical = QFileInfo(path).canonicalFilePath();
  return canonical.isEmpty() ? path : canonical;''')

edit('src/report.cpp', '    ::MessageBoxW(0, message.toStdWString().c_str(),\n                  QObject::tr("Error").toStdWString().c_str(), MB_ICONERROR | MB_OK);',
     '#ifdef _WIN32\n    ::MessageBoxW(0, message.toStdWString().c_str(),\n                  QObject::tr("Error").toStdWString().c_str(), MB_ICONERROR | MB_OK);\n#else\n    qCritical("%s", qUtf8Printable(message));\n#endif')

# libstdc++ needs the arithmetic a random-access iterator promises
edit('include/uibase/ifiletree.h', '    friend bool operator!=(convert_iterator a, convert_iterator b)',
     '''    friend difference_type operator-(convert_iterator a, convert_iterator b)
    {
      return a.v - b.v;
    }

    friend bool operator!=(convert_iterator a, convert_iterator b)''')

# spike container only (Qt 6.4; NonPathWildcardConversion is 6.6+, GMM needs 6.7)
import os
if os.environ.get('SPIKE_QT64', '1') == '1':
    edit('src/ifiletree.cpp', 'part, QRegularExpression::NonPathWildcardConversion)', 'part)')

# console log sink
edit('src/log.cpp', '  DWORD console_mode;\n', '''#ifndef _WIN32
  m_console.reset(new spdlog::sinks::stderr_color_sink_mt);
  addSink(m_console);
#else
  DWORD console_mode;
''')
edit('src/log.cpp', '    addSink(m_console);\n  }\n\n  m_logger.reset', '    addSink(m_console);\n  }\n#endif\n\n  m_logger.reset')
p = U / 'src/log.cpp'; s = p.read_text()
s = re.sub(r'(#include <spdlog/sinks/wincolor_sink\.h>)', r'#ifdef _WIN32\n\1\n#else\n#include <spdlog/sinks/stdout_color_sinks.h>\n#endif', s)
if 'stdout_color_sinks' not in s:
    s = s.replace('#include "log.h"', '#include "log.h"\n#ifndef _WIN32\n#include <spdlog/sinks/stdout_color_sinks.h>\n#endif', 1)
p.write_text(s)

w = 'src/utility.cpp'
edit(w, '        ::SetFileAttributesW(ToWString(info.absoluteFilePath()).c_str(),\n                             FILE_ATTRIBUTE_NORMAL);\n',
     '#ifdef _WIN32\n        ::SetFileAttributesW(ToWString(info.absoluteFilePath()).c_str(),\n                             FILE_ATTRIBUTE_NORMAL);\n#endif\n')
span(w, 'struct CoTaskMemFreer', '#ifdef _WIN32', '''#ifdef _WIN32
struct CoTaskMemFreer
{
  void operator()(void* p) { ::CoTaskMemFree(p); }
};

template <class T>
using COMMemPtr = std::unique_ptr<T, CoTaskMemFreer>;
#endif

''')

p = U / w; s = p.read_text()
s = s.replace('      const auto e = ::GetLastError();\n      log::warn("failed to remove log files: {}", formatSystemMessage(e));',
              '      log::warn("failed to remove old log files in {}", path);')
s = s.replace('sprintf_s(', 'snprintf(buffer, sizeof(buffer), ').replace('snprintf(buffer, sizeof(buffer), buffer, ', 'snprintf(buffer, sizeof(buffer), ')
s = s.replace('    DebugBreak();', '    Q_ASSERT(false);')
p.write_text(s)

# symlinks are ordinary on Linux: remove the link, never what it points to
edit(w, '      if (info.isDir()) {\n        if (!removeDir(', '      if (info.isDir() && !info.isSymLink()) {\n        if (!removeDir(')

# GMM additions ship in their own header directory
import shutil, pathlib as _p
(U / 'include/uibase/gmm').mkdir(exist_ok=True)
for h in (_p.Path(__file__).parent / 'gmm').glob('*.h'):
    shutil.copy(h, U / 'include/uibase/gmm' / h.name)
