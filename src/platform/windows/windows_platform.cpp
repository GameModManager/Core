#ifdef _WIN32

#include "platform/windows/windows_platform.h"

#include "engine/deploy/launch/launcher.h"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

// Windows headers
#include <cerrno>
#include <fcntl.h>
#include <io.h>
#include <optional>
#include <process.h>
#include <shellapi.h>
#include <sys/stat.h>
#include <windows.h>

namespace engine {

// --- Helper: expand environment variables ---

namespace {

  std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty())
      return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                         static_cast<int>(s.size()), nullptr, 0);
    if (need <= 0)
      return {};
    std::wstring out(static_cast<std::size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(),
                        need);
    return out;
  }

  // Quote one argument per the CommandLineToArgvW rules, which is what
  // CreateProcessW parses the command line with. A backslash is only special
  // immediately before a quote or at the end of the argument, so the general
  // case is "wrap in quotes and double any interior quotes"; a run of
  // backslashes before a quote or before the closing quote has to be doubled as
  // well or the quote comes out escaped instead of literal.
  std::wstring QuoteForWindows(const std::wstring &arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
      return arg;

    std::wstring out;
    out.push_back(L'"');
    for (std::size_t i = 0;; ++i) {
      std::size_t backslashes = 0;
      while (i < arg.size() && arg[i] == L'\\') {
        ++i;
        ++backslashes;
      }
      if (i == arg.size()) {
        // Trailing run: double it so the closing quote is not escaped.
        out.append(backslashes * 2, L'\\');
        break;
      }
      if (arg[i] == L'"') {
        out.append(backslashes * 2 + 1, L'\\');
      } else {
        out.append(backslashes, L'\\');
      }
      out.push_back(arg[i]);
    }
    out.push_back(L'"');
    return out;
  }

  std::wstring expand_env(const wchar_t *pattern) {
    wchar_t buf[MAX_PATH];
    DWORD len = ExpandEnvironmentStringsW(pattern, buf, MAX_PATH);
    if (len == 0 || len > MAX_PATH)
      return {};
    return buf;
  }

  std::filesystem::path env_path(const wchar_t *var) {
    auto *val = _wgetenv(var);
    if (val && val[0] != L'\0')
      return val;
    return {};
  }

}  // namespace

// --- Directory resolution ---

std::filesystem::path WindowsPlatform::appdata_dir() const {
  auto path = env_path(L"APPDATA");
  if (path.empty()) {
    path = expand_env(LR"(%USERPROFILE%\AppData\Roaming)");
  }
  return path / L"gamemodmanager";
}

std::filesystem::path WindowsPlatform::localappdata_dir() const {
  auto path = env_path(L"LOCALAPPDATA");
  if (path.empty()) {
    path = expand_env(LR"(%USERPROFILE%\AppData\Local)");
  }
  return path / L"gamemodmanager";
}

std::filesystem::path WindowsPlatform::data_dir() const {
  return localappdata_dir();
}

std::filesystem::path WindowsPlatform::config_dir() const {
  return appdata_dir();
}

std::filesystem::path WindowsPlatform::cache_dir() const {
  return localappdata_dir() / L"cache";
}

// Native Windows game dirs - the prefix is the native OS, so the game's
// Documents and Local AppData are the real user folders.
std::filesystem::path
WindowsPlatform::game_documents_dir(uint32_t /*steam_appid*/) const {
  auto path = env_path(L"USERPROFILE");
  if (path.empty())
    return {};
  return path / L"Documents";
}

std::filesystem::path
WindowsPlatform::game_local_appdata_dir(uint32_t /*steam_appid*/) const {
  auto path = env_path(L"LOCALAPPDATA");
  if (path.empty()) {
    path = expand_env(LR"(%USERPROFILE%\AppData\Local)");
  }
  return path;
}

// Native Windows game dirs - the prefix is the native OS, so the native
// Documents dir is what game_documents_dir() already returns.
std::filesystem::path WindowsPlatform::native_documents_dir() const {
  return game_documents_dir(0);
}

std::filesystem::path WindowsPlatform::steam_userdata_dir() const {
  auto root = find_steam_root();
  if (root.empty())
    return {};
  return root / "userdata";
}

// --- Steam discovery ---

std::filesystem::path WindowsPlatform::find_steam_root() const {
  // 1. Try registry first
  auto reg_path = registry_read_string(LR"(SOFTWARE\Valve\Steam)", L"SteamPath");
  if (!reg_path.empty()) {
    // Registry stores forward slashes; normalize
    std::string s = reg_path.string();
    for (auto &c : s) {
      if (c == '/')
        c = '\\';
    }
    auto root = std::filesystem::path(s);
    auto vdf  = root / "steamapps" / "libraryfolders.vdf";
    if (std::filesystem::exists(vdf))
      return root;
  }

  // 2. Try common Windows install paths
  std::vector<std::filesystem::path> candidates = {
      LR"(C:\Program Files (x86)\Steam)",
      LR"(C:\Program Files\Steam)",
      expand_env(LR"(%PROGRAMFILES(X86)%\Steam)"),
      expand_env(LR"(%PROGRAMFILES%\Steam)"),
  };

  for (const auto &root : candidates) {
    auto vdf = root / "steamapps" / "libraryfolders.vdf";
    if (std::filesystem::exists(vdf))
      return root;
  }

  return {};
}

// --- Registry access ---

std::filesystem::path
WindowsPlatform::registry_read_string(const std::wstring &key_path,
                                      const std::wstring &value_name) {
  HKEY hkey;
  LONG result = RegOpenKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, KEY_READ, &hkey);
  if (result != ERROR_SUCCESS)
    return {};

  wchar_t buf[MAX_PATH];
  DWORD buf_size = sizeof(buf);
  DWORD type     = REG_SZ;

  result = RegQueryValueExW(hkey, value_name.c_str(), nullptr, &type,
                            reinterpret_cast<LPBYTE>(buf), &buf_size);

  RegCloseKey(hkey);

  if (result != ERROR_SUCCESS || type != REG_SZ)
    return {};
  return std::filesystem::path(std::wstring(buf, buf_size / sizeof(wchar_t)));
}

// --- Process launch ---

bool WindowsPlatform::launch_executable(const std::filesystem::path &executable,
                                        const std::vector<std::string> &args) const {
  if (!std::filesystem::exists(executable))
    return false;

  // Build command line using UTF-8 -> wide conversion and proper quoting.
  std::wstring cmd = QuoteForWindows(executable.wstring());
  for (const auto &arg : args) {
    cmd.push_back(L' ');
    cmd += QuoteForWindows(utf8_to_wide(arg));
  }

  STARTUPINFOW si        = {};
  si.cb                  = sizeof(si);
  PROCESS_INFORMATION pi = {};

  BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                           nullptr, &si, &pi);

  if (ok) {
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  }
  return ok != FALSE;
}

// --- Privilege check ---

bool WindowsPlatform::is_elevated() const {
  BOOL is_admin = FALSE;
  HANDLE token  = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    TOKEN_ELEVATION elevation;
    DWORD size = sizeof(elevation);
    if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation),
                            &size)) {
      is_admin = elevation.TokenIsElevated;
    }
    CloseHandle(token);
  }
  return is_admin != FALSE;
}

// --- Symlink availability ---

bool WindowsPlatform::symlinks_available() const {
  // Symlinks on Windows require either:
  // - SeCreateSymbolicLinkPrivilege (admin or Developer Mode enabled)
  // - The process is elevated
  return is_elevated();
}

// --- Home / temp / thread priority ---

std::filesystem::path WindowsPlatform::home_dir() const {
  wchar_t buf[MAX_PATH];
  DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
  if (len > 0 && len <= MAX_PATH)
    return std::filesystem::path(std::wstring(buf, len));
  return std::filesystem::temp_directory_path();
}

std::filesystem::path WindowsPlatform::temp_dir() const {
  wchar_t buf[MAX_PATH];
  DWORD len = GetEnvironmentVariableW(L"TEMP", buf, MAX_PATH);
  if (len > 0 && len <= MAX_PATH)
    return std::filesystem::path(std::wstring(buf, len));
  return std::filesystem::temp_directory_path();
}

void WindowsPlatform::set_thread_low_priority() const {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}

// --- nxm:// protocol handler registration ---

bool WindowsPlatform::register_nxm_handler(const std::filesystem::path &exe_path) {
  std::wstring exe_w = exe_path.wstring();

  // Register under HKCU\Software\Classes\nxm
  auto set_reg = [](const wchar_t *key, const wchar_t *name, const wchar_t *value) {
    HKEY hkey;
    LONG r =
        RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, REG_OPTION_NON_VOLATILE,
                        KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (r != ERROR_SUCCESS)
      return false;
    r = RegSetValueExW(hkey, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value),
                       (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(hkey);
    return r == ERROR_SUCCESS;
  };

  std::wstring shell_cmd = L"\"" + exe_w + L"\" --handle-nxm \"%1\"";

  bool ok = true;
  ok &= set_reg(LR"(Software\Classes\nxm)", nullptr, L"URL:NXM Protocol");
  ok &= set_reg(LR"(Software\Classes\nxm)", L"URL Protocol", L"");
  ok &= set_reg(LR"(Software\Classes\nxm\shell\open\command)", nullptr,
                shell_cmd.c_str());
  return ok;
}

bool WindowsPlatform::unregister_nxm_handler() {
  // Recursively delete the nxm key
  LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, LR"(Software\Classes\nxm)");
  return r == ERROR_SUCCESS;
}

// --- modl:// protocol handler registration ---

bool WindowsPlatform::register_modl_handler(const std::filesystem::path &exe_path) {
  std::wstring exe_w = exe_path.wstring();

  auto set_reg = [](const wchar_t *key, const wchar_t *name, const wchar_t *value) {
    HKEY hkey;
    LONG r =
        RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, REG_OPTION_NON_VOLATILE,
                        KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (r != ERROR_SUCCESS)
      return false;
    r = RegSetValueExW(hkey, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value),
                       (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(hkey);
    return r == ERROR_SUCCESS;
  };

  std::wstring shell_cmd = L"\"" + exe_w + L"\" --handle-modl \"%1\"";

  bool ok = true;
  ok &= set_reg(LR"(Software\Classes\modl)", nullptr, L"URL:MODL Protocol");
  ok &= set_reg(LR"(Software\Classes\modl)", L"URL Protocol", L"");
  ok &= set_reg(LR"(Software\Classes\modl\shell\open\command)", nullptr,
                shell_cmd.c_str());
  return ok;
}

bool WindowsPlatform::unregister_modl_handler() {
  LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, LR"(Software\Classes\modl)");
  return r == ERROR_SUCCESS;
}

bool WindowsPlatform::is_modl_handler_registered() {
  // Check that the protocol key exists and points at a shell\open\command
  // value. The Windows side does not know which executable we expect here
  // (the linux implementation cross-checks the desktop file id) - it just
  // reports whether a modl:// handler has been registered under HKCU at
  // all. The UI treats this as "registered" and shows the right state.
  HKEY hkey;
  LONG r =
      RegOpenKeyExW(HKEY_CURRENT_USER, LR"(Software\Classes\modl\shell\open\command)",
                    0, KEY_READ, &hkey);
  if (r != ERROR_SUCCESS)
    return false;
  wchar_t buf[1024] = {};
  DWORD buf_size    = sizeof(buf);
  DWORD type        = REG_SZ;
  r = RegQueryValueExW(hkey, nullptr, nullptr, &type, reinterpret_cast<LPBYTE>(buf),
                       &buf_size);
  RegCloseKey(hkey);
  if (r != ERROR_SUCCESS || type != REG_SZ || buf_size == 0)
    return false;
  // The command must reference our flag. The exact binary path is not
  // portable across installations, so a substring check on "--handle-modl"
  // is good enough.
  std::wstring cmd(buf, (buf_size / sizeof(wchar_t)) - 1);
  return cmd.find(L"--handle-modl") != std::wstring::npos;
}

// --- Platform protocol handler virtuals ---
//
// Windows has one registry shape for every scheme: a per-user
// HKCU\Software\Classes\<scheme> key carrying "URL Protocol" plus a
// shell\open\command value. The per-protocol registrars above predate this
// table and stay for their existing callers; everything else goes through here.

namespace {

  struct SchemeSpec {
    const wchar_t *scheme;
    const wchar_t *flag;  // argv flag only our own registration writes
    const wchar_t *desc;  // default value of the scheme key
  };

  SchemeSpec spec_for(ProtocolHandler protocol) {
    switch (protocol) {
    case ProtocolHandler::Nxm:
      return {L"nxm", L"--handle-nxm", L"URL:NXM Protocol"};
    case ProtocolHandler::Gmm:
      return {L"gmm", L"--handle-gmm", L"URL:GMM Protocol"};
    case ProtocolHandler::Modl:
      return {L"modl", L"--handle-modl", L"URL:MODL Protocol"};
    }
    return {nullptr, nullptr, nullptr};
  }

  // "Software\Classes\nxm" plus an optional sub-path tail.
  std::wstring class_key(ProtocolHandler protocol, const wchar_t *tail) {
    const SchemeSpec spec = spec_for(protocol);
    if (!spec.scheme)
      return {};
    std::wstring key = LR"(Software\Classes\)" + std::wstring(spec.scheme);
    if (tail)
      key += tail;
    return key;
  }

  bool write_reg(const std::wstring &key_path, const wchar_t *name,
                 const wchar_t *value) {
    HKEY hkey;
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, nullptr,
                             REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hkey,
                             nullptr);
    if (r != ERROR_SUCCESS)
      return false;
    r = RegSetValueExW(hkey, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value),
                       (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(hkey);
    return r == ERROR_SUCCESS;
  }

  bool read_reg_string(const std::wstring &key_path, const wchar_t *name,
                       std::wstring &out) {
    HKEY hkey;
    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, key_path.c_str(), 0, KEY_READ, &hkey);
    if (r != ERROR_SUCCESS)
      return false;
    wchar_t buf[2048] = {};
    DWORD buf_size    = sizeof(buf);
    DWORD type        = REG_SZ;
    r = RegQueryValueExW(hkey, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf),
                         &buf_size);
    RegCloseKey(hkey);
    if (r != ERROR_SUCCESS || type != REG_SZ || buf_size == 0)
      return false;
    out.assign(buf, (buf_size / sizeof(wchar_t)) - 1);
    return true;
  }

  std::string narrow(const std::wstring &s) {
    if (s.empty())
      return {};
    const int need =
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr,
                            0, nullptr, nullptr);
    if (need <= 0)
      return {};
    std::string out(static_cast<std::size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(),
                        need, nullptr, nullptr);
    return out;
  }

}  // namespace

bool WindowsPlatform::register_protocol_handler(
    ProtocolHandler protocol, const std::filesystem::path &exe_path) const {
  const SchemeSpec spec = spec_for(protocol);
  if (!spec.scheme)
    return false;

  const std::wstring root    = class_key(protocol, nullptr);
  const std::wstring cmd_key = class_key(protocol, LR"(\shell\open\command)");
  const std::wstring shell_cmd =
      L"\"" + exe_path.wstring() + L"\" " + spec.flag + L" \"%1\"";

  bool ok = true;
  ok &= write_reg(root, nullptr, spec.desc);
  ok &= write_reg(root, L"URL Protocol", L"");
  ok &= write_reg(cmd_key, nullptr, shell_cmd.c_str());
  return ok;
}

bool WindowsPlatform::unregister_protocol_handler(ProtocolHandler protocol) const {
  const std::wstring root = class_key(protocol, nullptr);
  if (root.empty())
    return false;
  return RegDeleteTreeW(HKEY_CURRENT_USER, root.c_str()) == ERROR_SUCCESS;
}

bool WindowsPlatform::is_protocol_handler_registered(ProtocolHandler protocol) const {
  std::wstring cmd;
  if (!read_reg_string(class_key(protocol, LR"(\shell\open\command)"), nullptr, cmd))
    return false;
  // The binary path differs per installation, so match the argv flag instead:
  // it is what our own registration writes and nothing else does.
  const SchemeSpec spec = spec_for(protocol);
  return cmd.find(spec.flag) != std::wstring::npos;
}

std::string WindowsPlatform::current_protocol_handler(ProtocolHandler protocol) const {
  std::wstring cmd;
  if (!read_reg_string(class_key(protocol, LR"(\shell\open\command)"), nullptr, cmd))
    return {};
  // `"C:\...\GameModManager.exe" --handle-nxm "%1"` -> "GameModManager.exe".
  const std::size_t quoted = cmd.find(L'"');
  std::wstring exe         = quoted == std::wstring::npos ? cmd : cmd.substr(0, quoted);
  const std::size_t sep    = exe.find_last_of(L"\\/");
  if (sep != std::wstring::npos)
    exe = exe.substr(sep + 1);
  return narrow(exe);
}

// --- Free-function forms (see platform.h) ---

std::string platform_id() {
  return WindowsPlatform().platform_name();
}

std::filesystem::path find_steam_root() {
  return WindowsPlatform().find_steam_root();
}

std::filesystem::path default_cache_dir() {
  return WindowsPlatform().cache_dir();
}

std::filesystem::path find_wine() {
  return WindowsPlatform().find_wine();
}

bool register_protocol_handler(ProtocolHandler protocol,
                               const std::filesystem::path &exe_path) {
  return WindowsPlatform().register_protocol_handler(protocol, exe_path);
}

bool unregister_protocol_handler(ProtocolHandler protocol) {
  return WindowsPlatform().unregister_protocol_handler(protocol);
}

bool is_protocol_handler_registered(ProtocolHandler protocol) {
  return WindowsPlatform().is_protocol_handler_registered(protocol);
}

std::string current_protocol_handler(ProtocolHandler protocol) {
  return WindowsPlatform().current_protocol_handler(protocol);
}

// --- OS primitives that have no Platform instance to hang off ---

std::tm local_time(std::time_t t) {
  std::tm out{};
  localtime_s(&out, &t);
  return out;
}

std::tm utc_time(std::time_t t) {
  std::tm out{};
  gmtime_s(&out, &t);
  return out;
}

long current_process_id() {
  return static_cast<long>(_getpid());
}

void set_thread_low_priority() {
  WindowsPlatform().set_thread_low_priority();
}

ExclusiveWriteResult write_exclusive_file(const std::filesystem::path &path,
                                          const std::string &content,
                                          std::filesystem::perms) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const auto error = GetLastError();
    return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
               ? ExclusiveWriteResult::Exists
               : ExclusiveWriteResult::Failed;
  }

  std::size_t offset = 0;
  while (offset < content.size()) {
    const auto chunk = std::min<std::size_t>(content.size() - offset, 1 << 20);
    DWORD written = 0;
    if (!WriteFile(file, content.data() + offset, static_cast<DWORD>(chunk),
                   &written, nullptr) || written == 0)
      break;
    offset += written;
  }
  const bool synced = offset == content.size() && FlushFileBuffers(file);
  if (!CloseHandle(file) || !synced) {
    DeleteFileW(path.c_str());
    return ExclusiveWriteResult::Failed;
  }
  return ExclusiveWriteResult::Written;
}

bool sync_replacement_directory(const std::filesystem::path &) {
  // atomic_replace already requested MOVEFILE_WRITE_THROUGH.
  return true;
}

bool atomic_replace(const std::filesystem::path &from,
                    const std::filesystem::path &to) {
  return MoveFileExW(from.c_str(), to.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::error_code rename_no_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to) {
  if (::MoveFileExW(from.c_str(), to.c_str(), 0))
    return {};
  const DWORD error = ::GetLastError();
  if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
    return std::make_error_code(std::errc::file_exists);
  return {static_cast<int>(error), std::system_category()};
}

bool create_truncated_file(const std::filesystem::path &path, std::error_code &ec) {
  ec.clear();
  const std::wstring w = path.wstring();
  const int flags      = _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY;
  const int fd         = ::_wopen(w.c_str(), flags, _S_IREAD | _S_IWRITE);
  if (fd < 0) {
    ec.assign(errno, std::generic_category());
    return false;
  }
  ::_close(fd);
  return true;
}

bool move_to_recycle_bin(const std::filesystem::path &path) {
  // SHFileOperationW takes a double-NUL-terminated multi-string of paths;
  // FOF_ALLOWUNDO is what routes it to the Recycle Bin instead of deleting.
  const std::wstring w = path.wstring();
  std::vector<wchar_t> from(w.begin(), w.end());
  from.push_back(L'\0');
  from.push_back(L'\0');

  SHFILEOPSTRUCTW op{};
  op.wFunc  = FO_DELETE;
  op.pFrom  = from.data();
  op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
  return SHFileOperationW(&op) == 0;
}

bool path_is_executable(const std::filesystem::path &path) {
  // NTFS has no execute bit: the ACL is what says whether this user may run
  // the file. _waccess with mode 0 asks "can this user open it at all", which
  // is the closest the CRT gets, and is the same question a PATHEXT lookup
  // ends up asking.
  return ::_waccess(path.wstring().c_str(), 0) == 0;
}

bool open_with_default_handler(const std::filesystem::path &path) {
  // ShellExecuteW "open" is the OS default-handler hand-off: the shell
  // association table decides what can open the file, not GMM. The working
  // directory is the file's folder so relative-document handlers resolve.
  // BUILD-ONLY (Windows): compiled by the mingw syntax check, never executed
  // here; the return contract is "a value > 32 is a successful hand-off".
  if (path.empty())
    return false;
  const HINSTANCE result =
      ::ShellExecuteW(nullptr, L"open", path.wstring().c_str(), nullptr,
                      path.parent_path().wstring().c_str(), SW_SHOWNORMAL);
  return reinterpret_cast<intptr_t>(result) > 32;
}

bool set_process_env_var(const std::string &key, const std::string &value) {
  // SetEnvironmentVariableW, not _wputenv_s: this changes the process
  // environment BLOCK, and that block is what both CreateProcessW sites here
  // pass on (they call it with lpEnvironment == nullptr, which MSDN defines as
  // "the new process uses the environment of the calling process"). Building
  // an explicit block for CreateProcessW is not needed and would be the wrong
  // shape anyway - it would have to carry every inherited variable or the game
  // loses PATH.
  const std::wstring wkey = utf8_to_wide(key);
  const std::wstring wval = utf8_to_wide(value);
  return ::SetEnvironmentVariableW(wkey.c_str(), wval.c_str()) != FALSE;
}

bool unset_process_env_var(const std::string &key) {
  const std::wstring wkey = utf8_to_wide(key);
  return ::SetEnvironmentVariableW(wkey.c_str(), nullptr) != FALSE;
}

bool filesystem_is_case_insensitive() {
  return true;  // Assume standard Win32 case-insensitive lookup.
}

bool filesystem_is_case_insensitive(const std::filesystem::path &) {
  return filesystem_is_case_insensitive();
}

std::string machine_id() {
  HKEY hkey = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", 0,
                    KEY_READ, &hkey) != ERROR_SUCCESS)
    return {};
  wchar_t buf[256];
  DWORD buf_size = sizeof(buf);
  DWORD type     = 0;
  LPBYTE bytes   = reinterpret_cast<LPBYTE>(buf);
  const LONG rc =
      RegQueryValueExW(hkey, L"MachineGuid", nullptr, &type, bytes, &buf_size);
  const bool ok = rc == ERROR_SUCCESS && type == REG_SZ;
  RegCloseKey(hkey);
  if (!ok)
    return {};

  // The GUID is ASCII hex with braces; narrow it byte-per-wchar and drop the
  // trailing NUL that buf_size counts.
  const std::wstring guid(buf, buf_size / sizeof(wchar_t));
  std::string narrow;
  narrow.reserve(guid.size());
  for (wchar_t wc : guid) {
    if (wc != L'\0')
      narrow += static_cast<char>(wc);
  }
  return narrow;
}

std::optional<std::int64_t> file_birth_time(const std::filesystem::path &path) {
  // GetFileTimeEx needs a handle, and GetFileAttributesEx does not expose a
  // creation time, so this is the only route to one on Windows.
  HANDLE h = CreateFileW(path.wstring().c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return std::nullopt;
  FILETIME created{};
  const bool ok = GetFileTime(h, &created, nullptr, nullptr) != FALSE;
  CloseHandle(h);
  if (!ok)
    return std::nullopt;

  // FILETIME counts 100ns ticks since 1601-01-01; the Unix epoch is 11644473600
  // seconds later.
  ULARGE_INTEGER ticks{};
  ticks.LowPart  = created.dwLowDateTime;
  ticks.HighPart = created.dwHighDateTime;
  return static_cast<std::int64_t>(ticks.QuadPart / 10000000ULL - 11644473600LL);
}

std::filesystem::path current_executable_path() {
  // MAX_PATH is 260 but a per-user install under a long profile can exceed it,
  // so grow the buffer until the value fits. GetModuleFileNameW returns the
  // untruncated length when the buffer is too small, which is the loop condition.
  std::wstring buf(512, L'\0');
  for (;;) {
    const DWORD n =
        GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0)
      return {};
    if (n < buf.size()) {
      buf.resize(n);
      return std::filesystem::path(buf);
    }
    buf.resize(buf.size() * 2);
  }
}

std::filesystem::path home_dir_or_empty() {
  // USERPROFILE is what Windows sets for an interactive user; HOME is the
  // fallback some tooling (git bash, MSYS) sets instead. Empty when neither is
  // there, so a caller can tell "no home configured" from "home is temp".
  const char *profile = std::getenv("USERPROFILE");
  if (profile && profile[0] != '\0')
    return std::filesystem::path(profile);
  const char *home = std::getenv("HOME");
  return (home && home[0] != '\0') ? std::filesystem::path(home)
                                   : std::filesystem::path{};
}

bool OutputDirectory::remove_empty(const std::filesystem::path &path) {
  OutputDirectory parent;
  bool created = false;
  if (!parent.open_tree(path.parent_path(), false, created))
    return false;
  const auto dir = parent.path_ / path.filename();
  const auto attr = GetFileAttributesW(dir.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
         !(attr & FILE_ATTRIBUTE_REPARSE_POINT) && RemoveDirectoryW(dir.c_str());
}

OutputDirectory::~OutputDirectory() {
  for (HANDLE parent : parents_)
    CloseHandle(parent);
}

bool OutputDirectory::open_tree(const std::filesystem::path &path, bool create,
                                bool &created) {
  if (!path_.empty() || path.empty() || path.native().find(L'\0') != std::wstring::npos)
    return false;
  std::error_code ec;
  const auto full = std::filesystem::absolute(path, ec);
  const auto drive = full.root_name().native();
  if (ec || drive.size() != 2 || drive.back() != L':' || !full.is_absolute())
    return false;
  path_ = L"\\\\?\\" + drive + L"\\";
  created = false;
  // Hold every ancestor without write/delete sharing through publication.
  // OPEN_REPARSE_POINT opens the link itself, including directory junctions.
  for (const auto &part : full.relative_path()) {
    if (part.empty() || part == L".")
      continue;
    if (part == L".." || part.native().find(L':') != std::wstring::npos)
      return false;
    path_ /= part;
    created = false;
    const auto pin = [&]() {
      return CreateFileW(path_.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                         nullptr);
    };
    HANDLE h = pin();
    if (h == INVALID_HANDLE_VALUE && create && GetLastError() == ERROR_FILE_NOT_FOUND) {
      if (!CreateDirectoryW(path_.c_str(), nullptr))
        return false;
      created = true;
      h = pin();
    }
    if (h == INVALID_HANDLE_VALUE)
      return false;
    parents_.push_back(h);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return false;
  }
  return true;
}

bool OutputDirectory::matches(const std::filesystem::path &path) const {
  OutputDirectory current;
  bool created = false;
  BY_HANDLE_FILE_INFORMATION before{}, after{};
  return current.open_tree(path, false, created) &&
         !parents_.empty() && !current.parents_.empty() &&
         GetFileInformationByHandle(parents_.back(), &before) &&
         GetFileInformationByHandle(current.parents_.back(), &after) &&
         before.dwVolumeSerialNumber == after.dwVolumeSerialNumber &&
         before.nFileIndexHigh == after.nFileIndexHigh &&
         before.nFileIndexLow == after.nFileIndexLow;
}

bool OutputDirectory::create_mod(const std::filesystem::path &name,
                                 const std::filesystem::path &temp,
                                 const std::filesystem::path &metadata,
                                 const std::string &contents) {
  if (name.has_parent_path() || temp.has_parent_path() || metadata.has_parent_path() ||
      name == temp || contents.size() > MAXDWORD)
    return false;
  const auto staging = path_ / temp;
  const auto dest = path_ / name;
  if (!CreateDirectoryW(staging.c_str(), nullptr))
    return false;
  HANDLE dir = CreateFileW(staging.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (dir == INVALID_HANDLE_VALUE)
    return false;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(dir, &info) ||
      !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    CloseHandle(dir);
    return false;
  }
  HANDLE file = CreateFileW((staging / metadata).c_str(), GENERIC_WRITE | DELETE,
                            FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  DWORD written = 0;
  bool ok = file != INVALID_HANDLE_VALUE &&
            WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()),
                      &written, nullptr) && written == contents.size() && FlushFileBuffers(file);
  FILE_DISPOSITION_INFO discard{TRUE};
  if (file != INVALID_HANDLE_VALUE) {
    if (!ok)
      SetFileInformationByHandle(file, FileDispositionInfo, &discard, sizeof(discard));
    ok = CloseHandle(file) && ok;
  }
  if (ok) {
    const auto bytes = dest.native().size() * sizeof(wchar_t);
    std::vector<unsigned char> storage(sizeof(FILE_RENAME_INFO) + bytes);
    auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(storage.data());
    rename->ReplaceIfExists = FALSE;
    rename->FileNameLength = static_cast<DWORD>(bytes);
    std::memcpy(rename->FileName, dest.c_str(), bytes);
    ok = SetFileInformationByHandle(dir, FileRenameInfo, rename,
                                    static_cast<DWORD>(storage.size())) != FALSE;
  }
  if (!ok)
    SetFileInformationByHandle(dir, FileDispositionInfo, &discard, sizeof(discard));
  CloseHandle(dir);
  return ok;
}

bool OutputDirectory::list_children(std::vector<Child> &children) const {
  std::error_code ec;
  std::filesystem::directory_iterator it(path_, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const auto attr = GetFileAttributesW(it->path().c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT))
      return false;
    const bool directory = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!directory && (!it->is_regular_file(ec) || ec ||
                       std::filesystem::hard_link_count(it->path(), ec) != 1 || ec))
      return false;
    children.push_back({it->path().filename(), directory});
  }
  return !ec;
}

bool OutputDirectory::move_child_exclusive(const OutputDirectory &from,
                                            const Child &child) const {
  const auto &name = child.name;
  if (name.has_parent_path() || name == L"." || name == L".." ||
      name.native().find(L':') != std::wstring::npos)
    return false;
  const auto src = from.path_ / name;
  const auto attr = GetFileAttributesW(src.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT) ||
      ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0) != child.directory)
    return false;
  return MoveFileExW(src.c_str(), (path_ / name).c_str(), 0) != 0;
}

bool OutputDirectory::move_in(const std::filesystem::path &source,
                              const std::filesystem::path &name) {
  OutputDirectory from;
  bool created = false;
  if (name.has_parent_path() || !from.open_tree(source.parent_path(), false, created))
    return false;
  const auto dest = path_ / name;
  const DWORD attr = GetFileAttributesW(dest.c_str());
  if (attr == INVALID_FILE_ATTRIBUTES ? GetLastError() != ERROR_FILE_NOT_FOUND
                                      : (attr & (FILE_ATTRIBUTE_DIRECTORY |
                                                 FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return false;
  HANDLE in = CreateFileW((from.path_ / source.filename()).c_str(), GENERIC_READ | DELETE,
                          FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (in == INVALID_HANDLE_VALUE)
    return false;
  from.parents_.push_back(in);
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(in, &info) || info.nNumberOfLinks != 1 ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
    return false;

  // Rename the open file itself. No destination file is opened for writing.
  const auto publish = [&](HANDLE file) {
    const auto bytes = dest.native().size() * sizeof(wchar_t);
    std::vector<unsigned char> storage(sizeof(FILE_RENAME_INFO) + bytes);
    auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(storage.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = static_cast<DWORD>(bytes);
    std::memcpy(rename->FileName, dest.c_str(), bytes);
    if (SetFileInformationByHandle(file, FileRenameInfo, rename,
                                   static_cast<DWORD>(storage.size())))
      return static_cast<DWORD>(ERROR_SUCCESS);
    return GetLastError();
  };
  const auto result = publish(in);
  if (result == ERROR_SUCCESS)
    return true;
  if (result != ERROR_NOT_SAME_DEVICE)
    return false;

  const auto temp = path_ / (L".gmm-output-" + std::to_wstring(GetCurrentProcessId()) +
                             L"-" + std::to_wstring(info.nFileIndexLow));
  HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (out == INVALID_HANDLE_VALUE)
    return false;
  char buffer[65536];
  DWORD count = 0, written = 0;
  bool ok = false;
  while (ReadFile(in, buffer, sizeof(buffer), &count, nullptr)) {
    if (!count) {
      ok = FlushFileBuffers(out) && publish(out) == ERROR_SUCCESS;
      break;
    }
    if (!WriteFile(out, buffer, count, &written, nullptr) || written != count)
      break;
  }
  FILE_DISPOSITION_INFO discard{TRUE};
  if (!ok)
    SetFileInformationByHandle(out, FileDispositionInfo, &discard, sizeof(discard));
  return CloseHandle(out) && ok &&
         SetFileInformationByHandle(in, FileDispositionInfo, &discard, sizeof(discard));
}

bool path_is_writable(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  // POSIX access() semantics and W_OK do not exist here, and W_OK is undefined
  // for directories. The directory's existence and attribute read is the honest
  // equivalent query, and it is still a pure probe: nothing is created.
  const DWORD attrs = GetFileAttributesW(dir.wstring().c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    return false;
  return true;
}

std::filesystem::path volume_root_of(const std::filesystem::path &p) {
  if (p.empty())
    return {};
  // GetVolumePathNameW walks up to the volume root itself, so no manual
  // ancestor loop is needed.
  std::wstring buf(MAX_PATH, L'\0');
  const DWORD n = GetVolumePathNameW(p.wstring().c_str(), buf.data(),
                                     static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size())
    return {};
  buf.resize(n);
  return std::filesystem::path(buf);
}

std::filesystem::path recorded_install_location() {
  // The uninstall subkey our installer writes and the detector reads. Kept as
  // one constant on both sides of the contract: an installer that writes a
  // different subkey reports as "not an installer install", which is a visible
  // report rather than a silent wrong answer.
  static constexpr wchar_t kUninstallSubkey[] =
      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\GameModManager";
  static constexpr wchar_t kInstallLocationValue[] = L"InstallLocation";

  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kUninstallSubkey, 0, KEY_READ, &key) !=
      ERROR_SUCCESS)
    return {};

  wchar_t buf[1024] = {};
  DWORD type        = 0;
  DWORD size        = sizeof(buf) - 1;
  const bool ok =
      RegQueryValueExW(key, kInstallLocationValue, nullptr, &type,
                       reinterpret_cast<BYTE *>(buf), &size) == ERROR_SUCCESS;
  RegCloseKey(key);
  if (!ok || (type != REG_SZ && type != REG_EXPAND_SZ) || buf[0] == L'\0')
    return {};
  return std::filesystem::path(buf);
}

void *load_shared_library(const std::filesystem::path &path) {
  // LOAD_WITH_ALTERED_SEARCH_PATH keeps a plugin's own directory ahead of the
  // process-wide search path, so a plugin that ships a dependency beside itself
  // finds that copy rather than whatever else on PATH happens to share the
  // name. Wide entry point because that is what resolves a Unicode path.
  return static_cast<void *>(
      LoadLibraryExW(path.wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH));
}

void *shared_library_symbol(void *handle, const char *name) {
  return handle ? reinterpret_cast<void *>(
                      GetProcAddress(static_cast<HMODULE>(handle), name))
                : nullptr;
}

void unload_shared_library(void *handle) noexcept {
  if (handle)
    FreeLibrary(static_cast<HMODULE>(handle));
}

bool poll_process_exit(std::int64_t pid, int &status) {
  (void)pid;
  (void)status;
  return true;  // Windows launch path is not wired yet
}

std::vector<GameProcessInfo> game_process_info(const std::vector<std::int64_t> &) {
  return {};
}

bool poll_game_exit(std::int64_t pid, int &code) {
  code = -1;
  HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                            FALSE, static_cast<DWORD>(pid));
  if (!proc)
    return GetLastError() == ERROR_INVALID_PARAMETER;
  const bool finished = WaitForSingleObject(proc, 0) == WAIT_OBJECT_0;
  DWORD result = 0;
  if (finished && GetExitCodeProcess(proc, &result))
    code = result > 0x7fffffffUL ? 1 : static_cast<int>(result);
  CloseHandle(proc);
  return finished;
}

bool terminate_game_group(std::int64_t pid) {
  HANDLE proc = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (!proc)
    return GetLastError() == ERROR_INVALID_PARAMETER;
  const bool stopped = TerminateProcess(proc, 1) != FALSE;
  CloseHandle(proc);
  return stopped;
}

void terminate_process(std::int64_t pid) {
  (void)pid;
}

std::int64_t spawn_detached_process(const std::filesystem::path &executable,
                                    const std::vector<std::string> &argv,
                                    const std::filesystem::path &work_dir,
                                    bool /*shell_fallback*/,
                                    const std::filesystem::path &stderr_log_path) {
  if (argv.empty() || executable.empty())
    return -1;

  // argv[0] is passed through verbatim and is not necessarily the executable,
  // so the command line starts from argv rather than from `executable`.
  std::wstring cmd = QuoteForWindows(utf8_to_wide(argv[0]));
  for (std::size_t i = 1; i < argv.size(); ++i) {
    cmd.push_back(L' ');
    cmd += QuoteForWindows(utf8_to_wide(argv[i]));
  }
  const std::wstring exe(executable.wstring());

  // STARTUPINFO must be zeroed or CreateProcess reads whatever is on the stack.
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};

  HANDLE stderr_handle = nullptr;
  if (!stderr_log_path.empty()) {
    stderr_handle = CreateFileW(stderr_log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stderr_handle != INVALID_HANDLE_VALUE) {
      si.hStdError = stderr_handle;
      si.dwFlags |= STARTF_USESTDHANDLES;
    }
  }

  const std::wstring wdir(work_dir.wstring());
  const wchar_t *cwd = wdir.empty() ? nullptr : wdir.c_str();

  // DETACHED_PROCESS so the game outlives us and does not inherit our console;
  // CREATE_NEW_PROCESS_GROUP so Ctrl-C in our terminal does not reach it. The
  // command line is mutable, so cmd.data() is handed over as-is.
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, cwd, &si,
                      &pi))
    return -1;

  if (stderr_handle && stderr_handle != INVALID_HANDLE_VALUE)
    CloseHandle(stderr_handle);

  CloseHandle(pi.hThread);
  const auto pid = static_cast<std::int64_t>(pi.dwProcessId);
  // Closed rather than kept: nothing here waits on the child, and holding it
  // would leak one handle per launch.
  CloseHandle(pi.hProcess);
  return pid;
}

std::int64_t spawn_detached_process_with_env(
    const std::filesystem::path &executable, const std::vector<std::string> &argv,
    const std::filesystem::path &work_dir,
    const std::vector<std::pair<std::string, std::string>> &env_overrides,
    bool /*sanitize_appimage_env*/, bool /*double_fork*/) {
  if (argv.empty() || executable.empty())
    return -1;
  if (env_overrides.empty() && process_environment_overrides().empty())
    return spawn_detached_process(executable, argv, work_dir, false);

  std::vector<std::pair<std::wstring, std::wstring>> env_map;
  auto set_env_kv = [&env_map](const std::wstring &k, const std::wstring &v) {
    for (auto &kv : env_map) {
      if (_wcsicmp(kv.first.c_str(), k.c_str()) == 0) {
        kv.second = v;
        return;
      }
    }
    env_map.emplace_back(k, v);
  };
  auto unset_env_k = [&env_map](const std::wstring &k) {
    env_map.erase(std::remove_if(env_map.begin(), env_map.end(),
                                 [&k](const auto &kv) {
                                   return _wcsicmp(kv.first.c_str(), k.c_str()) == 0;
                                 }),
                  env_map.end());
  };

  if (wchar_t *raw = GetEnvironmentStringsW()) {
    for (const wchar_t *p = raw; *p != L'\0'; p += wcslen(p) + 1) {
      if (*p == L'=')
        continue;
      const wchar_t *eq = wcschr(p, L'=');
      if (!eq || eq == p)
        continue;
      env_map.emplace_back(std::wstring(p, eq), std::wstring(eq + 1));
    }
    FreeEnvironmentStringsW(raw);
  }
  for (const auto &[key, orig] : process_environment_overrides()) {
    if (orig)
      set_env_kv(utf8_to_wide(key), utf8_to_wide(*orig));
    else
      unset_env_k(utf8_to_wide(key));
  }
  for (const auto &[key, val] : env_overrides) {
    if (!key.empty() && key.find('=') == std::string::npos)
      set_env_kv(utf8_to_wide(key), utf8_to_wide(val));
  }

  std::sort(env_map.begin(), env_map.end(), [](const auto &a, const auto &b) {
    return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0;
  });
  std::wstring env_block;
  for (const auto &[k, v] : env_map) {
    env_block += k;
    env_block.push_back(L'=');
    env_block += v;
    env_block.push_back(L'\0');
  }
  env_block.push_back(L'\0');

  std::wstring cmd = QuoteForWindows(utf8_to_wide(argv[0]));
  for (std::size_t i = 1; i < argv.size(); ++i) {
    cmd.push_back(L' ');
    cmd += QuoteForWindows(utf8_to_wide(argv[i]));
  }
  const std::wstring exe(executable.wstring());
  const std::wstring wdir(work_dir.wstring());
  const wchar_t *cwd = wdir.empty() ? nullptr : wdir.c_str();

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP |
                          CREATE_UNICODE_ENVIRONMENT,
                      env_block.data(), cwd, &si, &pi)) {
    return -1;
  }
  CloseHandle(pi.hThread);
  const auto pid = static_cast<std::int64_t>(pi.dwProcessId);
  CloseHandle(pi.hProcess);
  return pid;
}

GuardedStack allocate_guarded_stack(std::size_t /*usable_bytes*/) {
  return {};
}

void free_guarded_stack(GuardedStack &stack) noexcept {
  stack = {};
}

const char *dlerror_message() {
  // Windows has no dlerror. GetLastError is the equivalent, but it is a DWORD
  // and the only way to render it without a static buffer is FormatMessage into
  // one. A thread_local buffer keeps this correct when two threads fail a load
  // at once, which is exactly what the plugin scanner does during a scan.
  static thread_local char buf[256] = {};
  const DWORD err                   = GetLastError();
  if (err == 0)
    return "";
  DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf,
                           sizeof(buf) - 1, nullptr);
  if (n == 0) {
    std::snprintf(buf, sizeof(buf), "LoadLibrary failed (error %lu)",
                  static_cast<unsigned long>(err));
    return buf;
  }
  // FormatMessage appends CRLF; a log line does not want it.
  while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n'))
    buf[--n] = '\0';
  return buf;
}

int open_truncated_write_fd(const std::string &path) {
  // _open on the narrow path: the logger is handed an ASCII-ish path by
  // main() and taking the wide form here would mean threading std::wstring
  // through the Logger for no gain at this layer.
  return ::_open(path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                 _S_IREAD | _S_IWRITE);
}

void write_raw_fd(int fd, const char *data, std::size_t size) {
  while (size > 0) {
    const int n = ::_write(fd, data, static_cast<unsigned>(size));
    if (n <= 0)
      return;
    data += n;
    size -= static_cast<std::size_t>(n);
  }
}

void close_raw_fd(int fd) {
  ::_close(fd);
}

int duplicate_launch_descriptor(int) { return -1; }
void dispatch_launch_helper(const char *, LaunchSetup, LaunchLog, LaunchTrace,
                            LaunchDescendants) {}
LaunchResult spawn_launch_supervisor(const std::vector<uint8_t> &, CgroupHandle, int) {
  return {};
}
bool join_launch_group(const std::string &) { return false; }
std::filesystem::path launch_executable_path(const std::filesystem::path &path) {
  std::error_code ec;
  const auto canonical = std::filesystem::canonical(path, ec);
  return ec ? path : canonical;
}
SupervisorState supervisor_state(int64_t) { return SupervisorState::Unknown; }
Membership launch_membership(const CgroupHandle &h) {
  return h.path.empty() ? Membership::Empty : Membership::Unknown;
}
std::string request_launch_stop(int64_t pid, const CgroupHandle &) {
  terminate_process(pid);
  return {};
}

}  // namespace engine

#endif  // _WIN32
