#ifdef _WIN32

#include "platform/windows/windows_platform.h"
#include "engine/game/detect/game_detector.h"

#include "engine/deploy/launch/launcher.h"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <utility>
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
#include <sddl.h>
#include <shobjidl.h>
#include <versionhelpers.h>

namespace engine {

std::filesystem::path application_data_dir() {
  return safe_home_dir() / ".local/share/GameModManager";
}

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
    DWORD size = ExpandEnvironmentStringsW(pattern, nullptr, 0);
    while (size != 0) {
      std::wstring buf(size, L'\0');
      const DWORD len = ExpandEnvironmentStringsW(pattern, buf.data(), size);
      if (len != 0 && len <= size) {
        buf.resize(len - 1);  // Expansion counts the terminator.
        return buf;
      }
      size = len;
    }
    return {};
  }

  std::filesystem::path env_path(const wchar_t *var) {
    DWORD size = GetEnvironmentVariableW(var, nullptr, 0);
    while (size != 0) {
      std::wstring buf(size, L'\0');
      const DWORD len = GetEnvironmentVariableW(var, buf.data(), size);
      if (len < size) {
        buf.resize(len);  // A successful read excludes the terminator.
        return buf;
      }
      size = len;
    }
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

std::filesystem::path configured_data_dir() {
  return WindowsPlatform{}.data_dir();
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

std::vector<std::filesystem::path> WindowsPlatform::steam_library_paths() const {
  const auto root = find_steam_root();
  if (root.empty())
    return {};
  return steam_metadata::libraries(root);
}

std::filesystem::path WindowsPlatform::find_steam_root() const {
  // 1. Try registry first
  auto reg_path = registry_read_string(LR"(SOFTWARE\Valve\Steam)", L"SteamPath");

  // 2. Try common Windows install paths
  std::vector<std::filesystem::path> candidates = {
      LR"(C:\Program Files (x86)\Steam)",
      LR"(C:\Program Files\Steam)",
      expand_env(LR"(%PROGRAMFILES(X86)%\Steam)"),
      expand_env(LR"(%PROGRAMFILES%\Steam)"),
  };

  if (!reg_path.empty())
    candidates.insert(candidates.begin(), reg_path.make_preferred());

  std::filesystem::path fallback;
  for (const auto &root : candidates) {
    if (!root.is_absolute())
      continue;
    std::error_code ec;
    const auto apps = root / L"steamapps";
    if (!std::filesystem::is_directory(apps, ec))
      continue;
    if (std::filesystem::is_regular_file(apps / L"libraryfolders.vdf", ec))
      return root;
    if (fallback.empty() && std::filesystem::is_directory(apps / "common", ec))
      fallback = root;
  }
  return fallback;
}

// --- Registry access ---

std::filesystem::path
WindowsPlatform::registry_read_string(const std::wstring &key_path,
                                      const std::wstring &value_name) {
  constexpr DWORD flags = RRF_RT_REG_SZ | RRF_NOEXPAND;
  DWORD bytes = 0;
  if (RegGetValueW(HKEY_CURRENT_USER, key_path.c_str(), value_name.c_str(),
                   flags, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
      bytes == 0 || bytes % sizeof(wchar_t) != 0)
    return {};

  // RegGetValueW adds a terminator if the stored string lacks one.
  std::wstring value(bytes / sizeof(wchar_t) + 1, L'\0');
  bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
  if (RegGetValueW(HKEY_CURRENT_USER, key_path.c_str(), value_name.c_str(),
                   flags, nullptr, value.data(), &bytes) != ERROR_SUCCESS ||
      bytes % sizeof(wchar_t) != 0)
    return {};
  value.resize(bytes / sizeof(wchar_t));
  if (!value.empty() && value.back() == L'\0')
    value.pop_back();
  if (value.find(L'\0') != std::wstring::npos)
    return {};
  return value;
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

bool probe_file_symlink(const std::filesystem::path &directory) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const auto probe = directory / (".gmm-probe-" + std::to_string(GetCurrentProcessId()) +
                                    "-" + std::to_string(attempt));
    const auto destination = probe.filename().string() + ".target";
    fs::create_symlink(destination, probe, ec);
    if (ec == std::errc::file_exists)
      continue;
    if (ec || fs::read_symlink(probe, ec) != destination || ec)
      return false;
    return fs::remove(probe, ec) && !ec;
  }
  return false;
}

bool WindowsPlatform::symlinks_available() const {
  std::error_code ec;
  const auto dir = std::filesystem::temp_directory_path(ec);
  return !ec && probe_file_symlink(dir);
}

// --- Home / temp / thread priority ---

std::filesystem::path WindowsPlatform::home_dir() const {
  auto path = env_path(L"USERPROFILE");
  return path.empty() ? std::filesystem::temp_directory_path() : path;
}

std::filesystem::path WindowsPlatform::temp_dir() const {
  auto path = env_path(L"TEMP");
  return path.empty() ? std::filesystem::temp_directory_path() : path;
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
  return WindowsPlatform().unregister_protocol_handler(ProtocolHandler::Nxm);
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
  return WindowsPlatform().unregister_protocol_handler(ProtocolHandler::Modl);
}

bool WindowsPlatform::is_modl_handler_registered() {
  return WindowsPlatform().is_protocol_handler_registered(ProtocolHandler::Modl);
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

  std::wstring handler_command(const std::filesystem::path &exe, const SchemeSpec &spec) {
    return L"\"" + exe.wstring() + L"\" " + spec.flag + L" \"%1\"";
  }

  bool owned_handler(ProtocolHandler protocol, bool remove) {
    const auto spec = spec_for(protocol);
    const auto exe = current_executable_path();
    if (!spec.scheme || exe.empty())
      return false;
    const auto expected = handler_command(exe, spec);
    std::vector<wchar_t> command(expected.size() + 1);
    const auto path = class_key(protocol, LR"(\shell\open\command)");
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0,
                      KEY_QUERY_VALUE | (remove ? KEY_SET_VALUE : 0), &key) != ERROR_SUCCESS)
      return false;

    // Compare the entire REG_SZ, including its terminator. Leave shared scheme
    // metadata, other verbs and named values alone even when we own the command.
    DWORD type = 0;
    const DWORD capacity = static_cast<DWORD>(command.size() * sizeof(wchar_t));
    DWORD bytes = capacity;
    const bool ours = RegQueryValueExW(key, nullptr, nullptr, &type,
                                      reinterpret_cast<BYTE *>(command.data()),
                                      &bytes) == ERROR_SUCCESS &&
                      type == REG_SZ && bytes == capacity &&
                      std::memcmp(command.data(), expected.c_str(), bytes) == 0;
    const bool ok = ours && (!remove || RegDeleteValueW(key, nullptr) == ERROR_SUCCESS);
    RegCloseKey(key);
    return ok;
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
  const auto shell_cmd = handler_command(exe_path, spec);

  bool ok = true;
  ok &= write_reg(root, nullptr, spec.desc);
  ok &= write_reg(root, L"URL Protocol", L"");
  ok &= write_reg(cmd_key, nullptr, shell_cmd.c_str());
  return ok;
}

bool WindowsPlatform::unregister_protocol_handler(ProtocolHandler protocol) const {
  return owned_handler(protocol, true);
}

bool WindowsPlatform::is_protocol_handler_registered(ProtocolHandler protocol) const {
  return owned_handler(protocol, false);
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

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<WindowsPlatform>();
}

bool supports_fakeroot() {
  return false;
}

std::vector<std::filesystem::path> executable_fallback_roots() {
  return {};
}

std::filesystem::path epic_manifest_dir() {
  const auto data = env_path(L"ProgramData");
  if (!data.is_absolute())
    return {};
  return data / L"Epic/EpicGamesLauncher/Data/Manifests";
}

std::filesystem::path gog_install(const std::string &id) {
  if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos)
    return {};
  const auto key = LR"(SOFTWARE\GOG.com\Games\)" + utf8_to_wide(id);
  for (DWORD view : {RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY}) {
    wchar_t buffer[32768];
    DWORD size = sizeof(buffer);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), L"path", RRF_RT_REG_SZ | view,
                     nullptr, buffer, &size) != ERROR_SUCCESS)
      continue;
    const std::filesystem::path path(buffer);
    std::error_code ec;
    if (path.is_absolute() && std::filesystem::is_directory(path, ec))
      return path;
  }
  return {};
}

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

DownloadHandlerPolicy download_handler_policy() {
  return {};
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

static ExclusiveWriteResult write_new_file(const std::filesystem::path &path,
                                            const FileProducer &produce,
                                            SECURITY_ATTRIBUTES *security) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, security, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const auto error = GetLastError();
    return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
               ? ExclusiveWriteResult::Exists
               : ExclusiveWriteResult::Failed;
  }

  bool complete = false;
  try {
    complete = produce([&](std::string_view content) {
      std::size_t offset = 0;
      while (offset < content.size()) {
        const auto chunk = std::min<std::size_t>(content.size() - offset, 1 << 20);
        DWORD written = 0;
        if (!WriteFile(file, content.data() + offset, static_cast<DWORD>(chunk),
                       &written, nullptr) || written == 0)
          break;
        offset += written;
      }
      return offset == content.size();
    });
  } catch (...) {
    // Close and remove the incomplete file even if the producer throws.
  }
  const bool synced = complete && FlushFileBuffers(file);
  if (!CloseHandle(file) || !synced) {
    DeleteFileW(path.c_str());
    return ExclusiveWriteResult::Failed;
  }
  return ExclusiveWriteResult::Written;
}

ExclusiveWriteResult write_exclusive_file(const std::filesystem::path &path,
                                          const std::string &content,
                                          std::filesystem::perms access) {
  return write_exclusive_stream(path, [&](const FileSink &sink) { return sink(content); },
                                access);
}

ExclusiveWriteResult write_exclusive_stream(const std::filesystem::path &path,
                                          const FileProducer &produce,
                                          std::filesystem::perms) {
  return write_new_file(path, produce, nullptr);
}

ExclusiveWriteResult write_private_file(const std::filesystem::path &path,
                                         const std::string &content) {
  const FileProducer produce = [&](const FileSink &sink) { return sink(content); };
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    return ExclusiveWriteResult::Failed;
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  const auto result = write_new_file(path, produce, &security);
  LocalFree(descriptor);
  return result;
}

IpcPaths resolve_ipc_paths(const std::filesystem::path &runtime,
                           const std::filesystem::path &,
                           const std::filesystem::path &local_data,
                           const std::string &profile_id) {
  const auto &dir = runtime.empty() ? local_data : runtime;
  if (!dir.is_absolute())
    return {};
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec)
    return {};
  // Named pipes have a flat namespace. Separate profiles and restrict the ACL.
  return {dir, profile_id + "-gmm.sock", profile_id + "-gmm-focus.sock"};
}

IpcListenAction ipc_listen_action(const std::filesystem::path &) {
  return IpcListenAction::ProbeAndRestrict;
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

namespace {
  std::shared_ptr<void> open_directory(const std::filesystem::path &path,
                                       BY_HANDLE_FILE_INFORMATION &info) {
    HANDLE handle = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS |
                                                              FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE)
      return {};
    std::shared_ptr<void> held(handle, ::CloseHandle);
    if (!::GetFileInformationByHandle(handle, &info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return {};
    return held;
  }
}  // namespace

DirectoryMatch pin_directory(const std::filesystem::path &path) {
  BY_HANDLE_FILE_INFORMATION expected{};
  auto held = open_directory(path, expected);
  if (!held)
    return {};
  return [held, expected](const std::filesystem::path &candidate) {
    BY_HANDLE_FILE_INFORMATION actual{};
    return held && open_directory(candidate, actual) &&
           actual.dwVolumeSerialNumber == expected.dwVolumeSerialNumber &&
           actual.nFileIndexHigh == expected.nFileIndexHigh &&
           actual.nFileIndexLow == expected.nFileIndexLow;
  };
}

bool create_private_directory(const std::filesystem::path &path) {
  // Protected DACL with an inheritable full-access ACE for the owner.
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;OICI;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
    return false;
  SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
  const bool created = CreateDirectoryW(path.c_str(), &attributes) != FALSE;
  LocalFree(descriptor);
  return created;
}

std::FILE *open_archive_input(const std::filesystem::path &path) {
  return _wfopen(path.c_str(), L"rb");
}

std::FILE *create_archive_output(const std::filesystem::path &path) {
  return _wfopen(path.c_str(), L"wbx");
}

int64_t seek_archive_input(std::FILE *file, int64_t offset, int origin) {
  if (_fseeki64(file, offset, origin) != 0)
    return -1;
  return _ftelli64(file);
}

std::size_t filename_limit(const std::filesystem::path &directory) {
  wchar_t root[MAX_PATH];
  DWORD limit = 0;
  if (!GetVolumePathNameW(directory.c_str(), root, MAX_PATH) ||
      !GetVolumeInformationW(root, nullptr, 0, nullptr, &limit, nullptr, nullptr, 0))
    return 0;
  return limit;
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

namespace {

  // DeleteItem holds this sink through PerformOperations. Veto a permanent
  // deletion before the Shell touches the item, including a fallback attempt.
  class RecycleSink final : public IFileOperationProgressSink {
  public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
      if (!out)
        return E_POINTER;
      *out = nullptr;
      if (iid != IID_IUnknown && iid != __uuidof(IFileOperationProgressSink))
        return E_NOINTERFACE;
      *out = static_cast<IFileOperationProgressSink *>(this);
      AddRef();
      return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
      const auto refs = InterlockedDecrement(&refs_);
      if (!refs)
        delete this;
      return refs;
    }

    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem *) override {
      if (!(flags & TSF_DELETE_RECYCLE_IF_POSSIBLE)) {
        failed_ = true;
        return E_ABORT;
      }
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem *, HRESULT result,
                                             IShellItem *recycled) override {
      completed_ = true;
      if (result != S_OK || !recycled)
        failed_ = true;
      return S_OK;
    }

    bool succeeded() const { return completed_ && !failed_; }

    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem *, LPCWSTR) override {
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem *, LPCWSTR, HRESULT,
                                             IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem *, IShellItem *,
                                          LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem *, IShellItem *, LPCWSTR,
                                           HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem *, IShellItem *,
                                          LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem *, IShellItem *, LPCWSTR,
                                           HRESULT, IShellItem *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem *, LPCWSTR) override {
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem *, LPCWSTR, LPCWSTR,
                                          DWORD, HRESULT, IShellItem *) override {
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

  private:
    LONG refs_ = 1;
    bool completed_ = false;
    bool failed_ = false;
  };

  struct ReleaseCom {
    void operator()(IUnknown *object) const { object->Release(); }
  };

}  // namespace

bool move_to_recycle_bin(const std::filesystem::path &path) {
  // FOFX_RECYCLEONDELETE requires Windows 8. Older shells can ignore it.
  if (!IsWindows8OrGreater() || path.empty() ||
      path.native().find(L'\0') != std::wstring::npos)
    return false;
  std::error_code ec;
  auto absolute = std::filesystem::absolute(path, ec);
  if (ec || !absolute.is_absolute())
    return false;
  absolute.make_preferred();
  if (absolute == absolute.root_path() || path.filename() == L"." ||
      path.filename() == L"..")
    return false;

  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
    return false;
  struct Apartment {
    ~Apartment() { CoUninitialize(); }
  } apartment;

  IShellItem *item = nullptr;
  if (SHCreateItemFromParsingName(absolute.c_str(), nullptr, IID_PPV_ARGS(&item)) != S_OK)
    return false;
  std::unique_ptr<IShellItem, ReleaseCom> target(item);
  // Shell parsing can normalize an ambiguous name to a different target.
  PWSTR parsed = nullptr;
  if (target->GetDisplayName(SIGDN_FILESYSPATH, &parsed) != S_OK || !parsed)
    return false;
  const bool same_target = absolute.native() == parsed;
  CoTaskMemFree(parsed);
  if (!same_target)
    return false;

  IFileOperation *operation = nullptr;
  if (CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                       IID_PPV_ARGS(&operation)) != S_OK)
    return false;
  std::unique_ptr<IFileOperation, ReleaseCom> op(operation);
  std::unique_ptr<RecycleSink, ReleaseCom> sink(new RecycleSink);
  // Some MinGW headers omit the Windows 8 flag.
#ifdef FOFX_RECYCLEONDELETE
  constexpr DWORD recycle = FOFX_RECYCLEONDELETE;
#else
  constexpr DWORD recycle = 0x00080000;
#endif
  BOOL aborted = TRUE;
  return op->SetOperationFlags(recycle | FOF_SILENT | FOF_NOERRORUI |
                               FOF_NO_CONNECTED_ELEMENTS | FOF_WANTNUKEWARNING) == S_OK &&
         op->DeleteItem(target.get(), sink.get()) == S_OK &&
         op->PerformOperations() == S_OK &&
         op->GetAnyOperationsAborted(&aborted) == S_OK && !aborted &&
         sink->succeeded();
}

bool supports_wine_tools() {
  return false;
}

std::filesystem::path find_wine_helper(const std::string &) {
  return {};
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
  auto profile = env_path(L"USERPROFILE");
  return profile.empty() ? env_path(L"HOME") : profile;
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

namespace {
  bool wait_for_pid(std::int64_t pid, DWORD timeout, int &status) {
    status = -1;
    if (pid <= 0)
      return true;
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, static_cast<DWORD>(pid));
    if (!proc)
      return true;
    const DWORD result = WaitForSingleObject(proc, timeout);
    DWORD code;
    if (result == WAIT_OBJECT_0 && GetExitCodeProcess(proc, &code))
      status = static_cast<int>(code);
    CloseHandle(proc);
    return result != WAIT_TIMEOUT;
  }
}  // namespace

bool poll_process_exit(std::int64_t pid, int &status) {
  return wait_for_pid(pid, 0, status);
}

int wait_process_exit(std::int64_t pid) {
  int status;
  wait_for_pid(pid, INFINITE, status);
  return status;
}

int process_exit_code(int status, bool) {
  return status;
}

bool process_alive(std::int64_t pid) {
  int status;
  return !poll_process_exit(pid, status);
}

std::error_code terminate_process_group(std::int64_t, bool) {
  return std::make_error_code(std::errc::operation_not_supported);
}

std::vector<ProcessInfo>
process_snapshot(const std::optional<std::vector<std::int64_t>> &) {
  return {};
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

namespace {
  thread_local std::shared_ptr<void> *game_process_slot = nullptr;
}

GameProcessCapture::GameProcessCapture()
    : previous_(std::exchange(game_process_slot, &process_)) {}

GameProcessCapture::~GameProcessCapture() {
  game_process_slot = previous_;
}

std::shared_ptr<void> GameProcessCapture::take(std::int64_t pid) {
  if (!process_ || GetProcessId(process_.get()) != pid)
    return {};
  return std::move(process_);
}

namespace {
  // Declare first so cleanup of handles, attributes and buffers cannot mask
  // the error reported to the caller.
  struct LaunchError {
    DWORD value = ERROR_SUCCESS;
    ~LaunchError() {
      if (value != ERROR_SUCCESS)
        SetLastError(value);
    }
    std::int64_t fail(DWORD error = GetLastError()) {
      value = error;
      return -1;
    }
  };

  struct ChildStreams {
    HANDLE handles[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    std::vector<BYTE> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;

    ~ChildStreams() {
      if (attributes)
        DeleteProcThreadAttributeList(attributes);
      for (HANDLE handle : handles)
        if (handle != INVALID_HANDLE_VALUE)
          CloseHandle(handle);
    }
  };

  std::int64_t launch_detached(const std::filesystem::path &executable,
                               const std::vector<std::string> &argv,
                               const std::filesystem::path &work_dir,
                               const std::filesystem::path &log, wchar_t *environment,
                               LaunchError &error) {
    if (argv.empty() || executable.empty())
      return error.fail(ERROR_INVALID_PARAMETER);

    // argv[0] may differ from the executable.
    std::wstring cmd = QuoteForWindows(utf8_to_wide(argv.front()));
    for (std::size_t i = 1; i < argv.size(); ++i) {
      cmd.push_back(L' ');
      cmd += QuoteForWindows(utf8_to_wide(argv[i]));
    }

    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    if (environment)
      flags |= CREATE_UNICODE_ENVIRONMENT;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    ChildStreams streams;
    if (!log.empty()) {
      std::error_code ec;
      auto full = std::filesystem::absolute(log, ec);
      full.make_preferred();
      OutputDirectory parent;
      bool created = false;
      if (ec || full.filename().empty() ||
          full.filename().native().find(L':') != std::wstring::npos ||
          full.native().find(L'\0') != std::wstring::npos ||
          !parent.open_tree(full.parent_path(), false, created))
        return error.fail(ERROR_ACCESS_DENIED);

      SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
      streams.handles[0] = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (streams.handles[0] == INVALID_HANDLE_VALUE)
        return error.fail();
      // Pin the parent and inspect the file before truncating an existing log.
      const auto path = L"\\\\?\\" + full.native();
      streams.handles[1] = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                       &security, OPEN_ALWAYS,
                                       FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
      if (streams.handles[1] == INVALID_HANDLE_VALUE)
        return error.fail();
      BY_HANDLE_FILE_INFORMATION info{};
      if (!GetFileInformationByHandle(streams.handles[1], &info))
        return error.fail();
      if (info.nNumberOfLinks != 1 ||
          (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return error.fail(ERROR_ACCESS_DENIED);

      SIZE_T bytes = 0;
      InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
      if (!bytes)
        return error.fail();
      streams.storage.resize(bytes);
      auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(streams.storage.data());
      if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes))
        return error.fail();
      streams.attributes = list;
      if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     streams.handles, sizeof(streams.handles), nullptr,
                                     nullptr) ||
          !SetEndOfFile(streams.handles[1]))
        return error.fail();

      flags |= EXTENDED_STARTUPINFO_PRESENT;
      si.StartupInfo.cb = sizeof(si);
      si.lpAttributeList = list;
      si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
      si.StartupInfo.hStdInput = si.StartupInfo.hStdOutput = streams.handles[0];
      si.StartupInfo.hStdError = streams.handles[1];
    }

    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(executable.c_str(), cmd.data(), nullptr, nullptr,
                        streams.attributes != nullptr, flags, environment,
                        work_dir.empty() ? nullptr : work_dir.c_str(), &si.StartupInfo, &pi))
      return error.fail();
    CloseHandle(pi.hThread);
    if (game_process_slot)
      game_process_slot->reset(pi.hProcess, CloseHandle);
    else
      CloseHandle(pi.hProcess);
    return static_cast<std::int64_t>(pi.dwProcessId);
  }
}  // namespace

std::int64_t spawn_detached_process(const std::filesystem::path &executable,
                                    const std::vector<std::string> &argv,
                                    const std::filesystem::path &work_dir,
                                    bool /*shell_fallback*/,
                                    const std::filesystem::path &stderr_log_path) {
  LaunchError error;
  return launch_detached(executable, argv, work_dir, stderr_log_path, nullptr, error);
}

std::int64_t spawn_detached_process_with_env(
    const std::filesystem::path &executable, const std::vector<std::string> &argv,
    const std::filesystem::path &work_dir,
    const std::vector<std::pair<std::string, std::string>> &env_overrides,
    bool /*sanitize_appimage_env*/, bool /*double_fork*/) {
  LaunchError error;
  if (argv.empty() || executable.empty())
    return error.fail(ERROR_INVALID_PARAMETER);
  if (env_overrides.empty() && process_environment_overrides().empty())
    return launch_detached(executable, argv, work_dir, {}, nullptr, error);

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

  {
    std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> raw(
        GetEnvironmentStringsW(), &FreeEnvironmentStringsW);
    if (!raw)
      return error.fail();
    for (const wchar_t *p = raw.get(); *p != L'\0'; p += wcslen(p) + 1) {
      if (*p == L'=')
        continue;
      const wchar_t *eq = wcschr(p, L'=');
      if (!eq || eq == p)
        continue;
      env_map.emplace_back(std::wstring(p, eq), std::wstring(eq + 1));
    }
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

  return launch_detached(executable, argv, work_dir, {}, env_block.data(), error);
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
