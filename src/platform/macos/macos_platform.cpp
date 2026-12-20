#ifndef __APPLE__
#error "This file should only be compiled on the correct platform"
#endif

#include "platform/macos/macos_platform.h"
#include "engine/game/detect/game_detector.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// _NSGetExecutablePath, the only supported way to learn the running binary's
// path on macOS (readlink on /proc/self/exe is Linux-only).
#include <mach-o/dyld.h>

#import <Foundation/Foundation.h>
#include <CoreFoundation/CFString.h>
#include <CoreFoundation/CFURL.h>
#include <CoreServices/CoreServices.h>

extern char **environ;

namespace engine {

std::filesystem::path application_data_dir() {
  return safe_home_dir() / ".local/share/GameModManager";
}

namespace {

  std::filesystem::path home_dir() {
    auto home = std::getenv("HOME");
    if (!home)
      return {};
    return std::filesystem::path(home);
  }

}  // namespace

// --- Library directory resolution ---

std::filesystem::path MacOSPlatform::data_dir() const {
  auto home = home_dir();
  if (home.empty())
    return "/tmp/GameModManager";
  return home / "Library" / "Application Support" / "GameModManager";
}

std::filesystem::path MacOSPlatform::config_dir() const {
  auto home = home_dir();
  if (home.empty())
    return "/tmp/GameModManager";
  return home / "Library" / "Application Support" / "GameModManager";
}

std::filesystem::path MacOSPlatform::cache_dir() const {
  auto home = home_dir();
  if (home.empty())
    return "/tmp/GameModManager";
  return home / "Library" / "Caches" / "GameModManager";
}

// --- Steam discovery ---

std::vector<std::filesystem::path> MacOSPlatform::steam_library_paths() const {
  const auto root = find_steam_root();
  if (root.empty())
    return {};
  return steam_metadata::libraries(root);
}

std::filesystem::path MacOSPlatform::find_steam_root() const {
  auto home = home_dir_or_empty();
  if (home.empty())
    return {};

  auto root = home / "Library" / "Application Support" / "Steam";
  std::error_code ec;
  const auto apps = root / "steamapps";
  if (root.is_absolute() &&
      (std::filesystem::is_regular_file(apps / "libraryfolders.vdf", ec) ||
       std::filesystem::is_directory(apps / "common", ec)))
    return root;
  return {};
}

// Native macOS games keep user files in ~/Documents.
std::filesystem::path MacOSPlatform::native_documents_dir() const {
  auto home = home_dir();
  if (home.empty())
    return {};
  return home / "Documents";
}

std::filesystem::path MacOSPlatform::steam_userdata_dir() const {
  auto root = find_steam_root();
  if (root.empty())
    return {};
  return root / "userdata";
}

// --- Process launch ---

bool MacOSPlatform::launch_executable(const std::filesystem::path &executable,
                                      const std::vector<std::string> &args) const {
  if (!std::filesystem::exists(executable))
    return false;

  std::vector<char *> argv;
  argv.push_back(const_cast<char *>(executable.c_str()));
  for (const auto &arg : args) {
    argv.push_back(const_cast<char *>(arg.c_str()));
  }
  argv.push_back(nullptr);

  // Double-fork so the game process is reparented to launchd and never
  // becomes a zombie of this long-lived GUI process.
  pid_t pid = fork();
  if (pid < 0)
    return false;
  if (pid == 0) {
    setsid();
    pid_t inner = fork();
    if (inner == 0) {
      execvp(executable.c_str(), argv.data());
      _exit(127);  // exec failed
    }
    _exit(inner < 0 ? 127 : 0);
  }

  int status = 0;
  pid_t waited;
  do {
    waited = ::waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != pid)
    return false;
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// --- Privilege check ---

bool MacOSPlatform::is_elevated() const {
  return geteuid() == 0;
}

// --- Home / temp / thread priority ---

std::filesystem::path MacOSPlatform::home_dir() const {
  if (const char *home = std::getenv("HOME"); home && home[0] != '\0')
    return std::filesystem::path(home);
  return std::filesystem::temp_directory_path();
}

std::filesystem::path MacOSPlatform::temp_dir() const {
  return std::filesystem::temp_directory_path();
}

void MacOSPlatform::set_thread_low_priority() const {
  setpriority(PRIO_PROCESS, 0, 10);
}

// --- Protocol handler registration ---
//
// macOS has no per-user "make me the default for nxm://" call that works for a
// plain executable: LaunchServices identifies an app by its bundle id, and only
// a real .app carries one. So registration materializes a minimal bundle that
// wraps the running binary - Info.plist declaring the URL type, an executable
// symlink so the bundle tracks whatever build the user is on - and hands that
// bundle id to LSSetDefaultHandlerForURLScheme. Same binary, same behaviour as
// the other two adaptors, reached through the same interface.

namespace {

  struct SchemeSpec {
    const char *scheme;
    const char *role;  // Info.plist CFBundleTypeRole, descriptive only
  };

  SchemeSpec spec_for(ProtocolHandler protocol) {
    switch (protocol) {
    case ProtocolHandler::Nxm:
      return {"nxm", "Viewer"};
    case ProtocolHandler::Gmm:
      return {"gmm", "Viewer"};
    case ProtocolHandler::Modl:
      return {"modl", "Viewer"};
    }
    return {nullptr, nullptr};
  }

  std::string bundle_id_for(ProtocolHandler protocol) {
    const SchemeSpec spec = spec_for(protocol);
    return std::string("org.gamemodmanager.protocol.") +
           (spec.scheme ? spec.scheme : "");
  }

  std::filesystem::path bundle_path_for(ProtocolHandler protocol) {
    const SchemeSpec spec = spec_for(protocol);
    return std::filesystem::temp_directory_path() /
           ("GameModManager-" + std::string(spec.scheme ? spec.scheme : "") + ".app");
  }

  CFStringRef cf_string(const std::string &s) {
    return CFStringCreateWithCString(kCFAllocatorDefault, s.c_str(),
                                     kCFStringEncodingUTF8);
  }

  // Narrow a CFString to UTF-8, empty on failure.
  std::string narrow(CFStringRef s) {
    if (!s)
      return {};
    const CFIndex max_bytes =
        CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8);
    if (max_bytes < 0 || max_bytes == std::numeric_limits<CFIndex>::max() ||
        static_cast<std::size_t>(max_bytes) >= std::string{}.max_size())
      return {};
    const CFIndex cap = max_bytes + 1;
    std::string out(static_cast<std::size_t>(cap), '\0');
    const bool ok = CFStringGetCString(s, out.data(), cap, kCFStringEncodingUTF8);
    if (ok)
      out.resize(std::strlen(out.c_str()));
    return ok ? out : std::string{};
  }

}  // namespace

bool MacOSPlatform::register_protocol_handler(
    ProtocolHandler protocol, const std::filesystem::path &exe_path) const {
  const SchemeSpec spec = spec_for(protocol);
  if (!spec.scheme)
    return false;

  const auto bundle = bundle_path_for(protocol);
  std::error_code ec;
  std::filesystem::create_directories(bundle / "Contents" / "MacOS", ec);
  if (ec)
    return false;

  const auto link = bundle / "Contents" / "MacOS" / "GameModManager";
  std::filesystem::remove(link, ec);
  ec.clear();
  std::filesystem::create_symlink(exe_path, link, ec);
  if (ec)
    return false;

  const std::string scheme    = spec.scheme;
  const std::string bundle_id = bundle_id_for(protocol);

  {
    std::ofstream f(bundle / "Contents" / "Info.plist");
    if (!f)
      return false;
    f << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      << "<plist version=\"1.0\">\n<dict>\n"
      << "<key>CFBundleExecutable</key><string>GameModManager</string>\n"
      << "<key>CFBundleIdentifier</key><string>" << bundle_id << "</string>\n"
      << "<key>CFBundleName</key><string>GameModManager</string>\n"
      << "<key>CFBundlePackageType</key><string>APPL</string>\n"
      << "<key>CFBundleURLTypes</key><array><dict>\n"
      << "<key>CFBundleURLName</key><string>org.gamemodmanager." << scheme
      << "</string>\n"
      << "<key>CFBundleURLSchemes</key><array><string>" << scheme
      << "</string></array>\n"
      << "<key>CFBundleTypeRole</key><string>" << spec.role << "</string>\n"
      << "</dict></array>\n"
      << "</dict>\n</plist>\n";
    if (!f.good())
      return false;
  }

  // Hand the bundle to LaunchServices, then claim the scheme for its id.
  CFStringRef path = cf_string(bundle.string());
  if (!path)
    return false;
  const CFURLRef url = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, path,
                                                     kCFURLPOSIXPathStyle, true);
  CFRelease(path);
  if (!url)
    return false;
  const OSStatus reg = LSRegisterURL(url, true);
  CFRelease(url);
  if (reg != noErr)
    return false;

  CFStringRef bid   = cf_string(bundle_id_for(protocol));
  CFStringRef sch   = cf_string(spec.scheme);
  const OSStatus ok = LSSetDefaultHandlerForURLScheme(bid, sch);
  if (bid)
    CFRelease(bid);
  if (sch)
    CFRelease(sch);
  return ok == noErr;
}

bool MacOSPlatform::unregister_protocol_handler(ProtocolHandler protocol) const {
  if (!spec_for(protocol).scheme)
    return false;

  // Drop the claim first; whether LaunchServices accepts the reset is not
  // worth failing over, the bundle removal below is the part that must work.
  CFStringRef bid = cf_string(bundle_id_for(protocol));
  CFStringRef sch = cf_string(spec_for(protocol).scheme);
  if (bid && sch)
    LSSetDefaultHandlerForURLScheme(bid, sch);
  if (bid)
    CFRelease(bid);
  if (sch)
    CFRelease(sch);

  std::error_code ec;
  std::filesystem::remove_all(bundle_path_for(protocol), ec);
  return !ec;
}

bool MacOSPlatform::is_protocol_handler_registered(ProtocolHandler protocol) const {
  const SchemeSpec spec = spec_for(protocol);
  if (!spec.scheme)
    return false;
  CFStringRef sch     = cf_string(spec.scheme);
  CFStringRef handler = LSCopyDefaultHandlerForURLScheme(sch);
  if (sch)
    CFRelease(sch);
  if (!handler)
    return false;
  CFStringRef bid    = cf_string(bundle_id_for(protocol));
  const bool is_ours = bid && CFEqual(handler, bid);
  if (bid)
    CFRelease(bid);
  CFRelease(handler);
  return is_ours;
}

std::string MacOSPlatform::current_protocol_handler(ProtocolHandler protocol) const {
  const SchemeSpec spec = spec_for(protocol);
  if (!spec.scheme)
    return {};
  CFStringRef sch     = cf_string(spec.scheme);
  CFStringRef handler = LSCopyDefaultHandlerForURLScheme(sch);
  if (sch)
    CFRelease(sch);
  const std::string name = narrow(handler);
  if (handler)
    CFRelease(handler);
  return name;
}

// --- Free-function forms (see platform.h) ---

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<MacOSPlatform>();
}

bool supports_fakeroot() {
  return false;
}

std::vector<std::filesystem::path> executable_fallback_roots() {
  return {MacOSPlatform().home_dir() / "Applications", "/Applications"};
}

std::filesystem::path epic_manifest_dir() {
  return {};
}

std::filesystem::path gog_install(const std::string &) {
  return {};
}

std::string platform_id() {
  return MacOSPlatform().platform_name();
}

std::filesystem::path find_steam_root() {
  return MacOSPlatform().find_steam_root();
}

std::filesystem::path default_cache_dir() {
  return MacOSPlatform().cache_dir();
}

std::filesystem::path find_wine() {
  return MacOSPlatform().find_wine();
}

bool register_protocol_handler(ProtocolHandler protocol,
                               const std::filesystem::path &exe_path) {
  return MacOSPlatform().register_protocol_handler(protocol, exe_path);
}

bool unregister_protocol_handler(ProtocolHandler protocol) {
  return MacOSPlatform().unregister_protocol_handler(protocol);
}

bool is_protocol_handler_registered(ProtocolHandler protocol) {
  return MacOSPlatform().is_protocol_handler_registered(protocol);
}

std::string current_protocol_handler(ProtocolHandler protocol) {
  return MacOSPlatform().current_protocol_handler(protocol);
}

// --- OS primitives that have no Platform instance to hang off ---

std::tm local_time(std::time_t t) {
  std::tm out{};
  if (!localtime_r(&t, &out))
    return {};
  return out;
}

std::tm utc_time(std::time_t t) {
  std::tm out{};
  if (!gmtime_r(&t, &out))
    return {};
  return out;
}

long current_process_id() {
  return static_cast<long>(getpid());
}

void set_thread_low_priority() {
  MacOSPlatform().set_thread_low_priority();
}

ExclusiveWriteResult write_exclusive_file(const std::filesystem::path &path,
                                          const std::string &content,
                                          std::filesystem::perms access) {
  const mode_t mode = static_cast<mode_t>(access) & 0777;
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 0600);
  if (fd < 0)
    return errno == EEXIST ? ExclusiveWriteResult::Exists : ExclusiveWriteResult::Failed;

  std::size_t offset = 0;
  while (offset < content.size()) {
    const auto n = ::write(fd, content.data() + offset,
                           std::min<std::size_t>(content.size() - offset, 1 << 20));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    offset += static_cast<std::size_t>(n);
  }
  // Keep the staging file private until the complete payload is present.
  const bool synced = offset == content.size() &&
                      ::fchmod(fd, mode) == 0 &&
                      ::fsync(fd) == 0;
  if (::close(fd) != 0 || !synced) {
    ::unlink(path.c_str());
    return ExclusiveWriteResult::Failed;
  }
  return ExclusiveWriteResult::Written;
}

bool sync_replacement_directory(const std::filesystem::path &directory) {
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  const bool synced = ::fsync(fd) == 0;
  return ::close(fd) == 0 && synced;
}

bool atomic_replace(const std::filesystem::path &from,
                    const std::filesystem::path &to) {
  std::error_code ec;
  std::filesystem::rename(from, to, ec);
  return !ec;
}

DirectoryMatch pin_directory(const std::filesystem::path &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return {};
  const std::shared_ptr<int> held(new int(fd), [](int *value) {
    ::close(*value);
    delete value;
  });
  return [held](const std::filesystem::path &candidate) {
    struct stat expected{}, actual{};
    return ::fstat(*held, &expected) == 0 && ::lstat(candidate.c_str(), &actual) == 0 &&
           S_ISDIR(actual.st_mode) && actual.st_dev == expected.st_dev &&
           actual.st_ino == expected.st_ino;
  };
}

bool create_private_directory(const std::filesystem::path &path) {
  return ::mkdir(path.c_str(), 0700) == 0;
}

std::FILE *open_archive_input(const std::filesystem::path &path) {
  return std::fopen(path.c_str(), "rb");
}

std::FILE *create_archive_output(const std::filesystem::path &path) {
  return std::fopen(path.c_str(), "wbx");
}

int64_t seek_archive_input(std::FILE *file, int64_t offset, int origin) {
  if (::fseeko(file, offset, origin) != 0)
    return -1;
  return ::ftello(file);
}

std::size_t filename_limit(const std::filesystem::path &directory) {
  const long limit = ::pathconf(directory.c_str(), _PC_NAME_MAX);
  return limit > 0 ? static_cast<std::size_t>(limit) : 0;
}

std::error_code rename_no_replace(const std::filesystem::path &from,
                                  const std::filesystem::path &to) {
#ifdef RENAME_EXCL
  if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0)
    return {};
  return {errno, std::generic_category()};
#else
  (void)from;
  (void)to;
  return std::make_error_code(std::errc::operation_not_supported);
#endif
}

bool create_truncated_file(const std::filesystem::path &path, std::error_code &ec) {
  ec.clear();
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    ec.assign(errno, std::generic_category());
    return false;
  }
  ::close(fd);
  return true;
}

bool move_to_recycle_bin(const std::filesystem::path &path) {
  if (path.empty() || path.native().find('\0') != std::string::npos)
    return false;
  const auto leaf = path.filename().empty() ? path.parent_path() : path;
  if (leaf.filename().empty() || leaf.filename() == "." || leaf.filename() == "..")
    return false;
  std::error_code ec;
  const auto parent = std::filesystem::canonical(
      leaf.has_parent_path() ? leaf.parent_path() : ".", ec);
  if (ec)
    return false;
  const auto absolute = parent / leaf.filename();
  struct stat entry {};
  if (::lstat(absolute.c_str(), &entry) != 0)
    return false;

  // Let the system select the volume's Trash and handle collisions.
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:absolute.c_str()
                                               isDirectory:S_ISDIR(entry.st_mode)
                                             relativeToURL:nil];
    return url && [[NSFileManager defaultManager] trashItemAtURL:url
                                               resultingItemURL:nullptr
                                                          error:nullptr];
  }
}

bool supports_wine_tools() {
  return false;
}

std::filesystem::path find_wine_helper(const std::string &) {
  return {};
}

bool path_is_executable(const std::filesystem::path &path) {
  return ::access(path.c_str(), X_OK) == 0;
}

bool open_with_default_handler(const std::filesystem::path &path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec))
    return false;
  // No caller tracks this child. Reap the intermediate process and let
  // launchd reap open, leaving tracked launches available to their pollers.
  return MacOSPlatform().launch_executable("/usr/bin/open", {"--", path.string()});
}

bool filesystem_is_case_insensitive(const std::filesystem::path &root) {
  if (root.empty())
    return false;

  auto path = root;
  for (;;) {
    errno = 0;
    const auto sensitive = ::pathconf(path.c_str(), _PC_CASE_SENSITIVE);
    if (sensitive != -1)
      return sensitive == 0;
    // Only missing components justify trying a different path. An unsupported
    // query or access failure tells us nothing about this volume.
    if (errno != ENOENT || path == path.root_path() || path == ".")
      return false;
    path = path.has_parent_path() ? path.parent_path() : ".";
  }
}

bool filesystem_is_case_insensitive() {
  std::error_code ec;
  const auto temp = std::filesystem::temp_directory_path(ec);
  return !ec && filesystem_is_case_insensitive(temp);
}

std::string machine_id() {
  // macOS has no /etc/machine-id and no registry. The hardware UUID lives in
  // IOPlatformUUID, reachable without IOKit through the ioreg command line;
  // shelled out rather than linked so src/platform/ stays framework-light.
  // Empty when it cannot be read, which is what the keyring treats as "no
  // machine binding available" and falls back to a per-install seed.
  std::unique_ptr<FILE, int (*)(FILE *)> pipe(
      ::popen("/usr/sbin/ioreg -rd1 -c IOPlatformExpertDevice 2>/dev/null", "r"),
      ::pclose);
  if (!pipe)
    return {};
  char line[512];
  while (std::fgets(line, sizeof(line), pipe.get())) {
    const std::string text(line);
    const auto key = text.find("\"IOPlatformUUID\"");
    if (key == std::string::npos)
      continue;
    const auto open  = text.find('"', text.find('=', key));
    const auto close = text.find('"', open + 1);
    if (open == std::string::npos || close == std::string::npos || close <= open + 1)
      continue;
    return text.substr(open + 1, close - open - 1);
  }
  return {};
}

std::optional<std::int64_t> file_birth_time(const std::filesystem::path &path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0 || st.st_birthtimespec.tv_sec == 0)
    return std::nullopt;
  return static_cast<std::int64_t>(st.st_birthtimespec.tv_sec);
}

std::filesystem::path current_executable_path() {
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  if (size == 0)
    return {};
  std::string buf(size, '\0');
  if (_NSGetExecutablePath(buf.data(), &size) != 0)
    return {};
  buf.resize(std::strlen(buf.c_str()));
  std::error_code ec;
  return std::filesystem::weakly_canonical(std::filesystem::path(buf), ec);
}

std::filesystem::path home_dir_or_empty() {
  const char *home = std::getenv("HOME");
  return (home && home[0] != '\0') ? std::filesystem::path(home)
                                   : std::filesystem::path{};
}

bool path_is_writable(const std::filesystem::path &dir) {
  if (dir.empty())
    return false;
  return ::access(dir.c_str(), W_OK) == 0;
}

std::filesystem::path volume_root_of(const std::filesystem::path &p) {
  if (p.empty())
    return {};
  // Walk up to the first ancestor that is a mount point, so the answer does
  // not depend on the bundle sitting at a fixed depth below /Volumes. Compared
  // by st_dev against the parent, which is the definition of a mount point and
  // does not need std::filesystem::is_mount_point.
  struct stat here{};
  if (::stat(p.c_str(), &here) != 0)
    return {};
  const auto parent = p.parent_path();
  struct stat up{};
  if (::stat(parent.empty() ? "/" : parent.c_str(), &up) != 0)
    return {};
  if (here.st_dev == up.st_dev)
    return p;
  for (auto dir = p; !dir.empty() && dir != dir.root_path(); dir = dir.parent_path()) {
    struct stat d{};
    if (::stat(dir.c_str(), &d) != 0)
      break;
    struct stat dparent{};
    if (::stat(dir.parent_path().c_str(), &dparent) != 0)
      break;
    if (d.st_dev != dparent.st_dev)
      return dir;
  }
  return p;
}

std::filesystem::path recorded_install_location() {
  // macOS has no registry and no install method that records one, so there is
  // nothing to read. Empty is the honest answer; a caller that treats it as
  // "not an installer install" is doing the right thing.
  return {};
}

void *load_shared_library(const std::filesystem::path &path) {
  // RTLD_LOCAL for the same reason as every other OS: a GMM plugin's symbols
  // must not interpose on another plugin's. RTLD_LAZY so a plugin that only
  // resolves a symbol on a rarely-taken path still loads.
  return ::dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
}

void *shared_library_symbol(void *handle, const char *name) {
  return handle ? ::dlsym(handle, name) : nullptr;
}

void unload_shared_library(void *handle) noexcept {
  if (handle)
    ::dlclose(handle);
}

const char *dlerror_message() {
  const char *msg = ::dlerror();
  return msg ? msg : "";
}

int wait_process_exit(std::int64_t pid) {
  if (pid <= 0)
    return -1;
  int status;
  pid_t result;
  do {
    result = ::waitpid(static_cast<pid_t>(pid), &status, 0);
  } while (result < 0 && errno == EINTR);
  return result > 0 ? status : -1;
}

int process_exit_code(int status, bool include_signal) {
  if (status < 0)
    return -1;
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  return include_signal && WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
}

bool process_alive(std::int64_t pid) {
  return pid > 0 && (::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM);
}

std::error_code terminate_process_group(std::int64_t pgid, bool force) {
  if (pgid <= 1 || pgid > INT32_MAX)
    return std::make_error_code(std::errc::invalid_argument);
  if (::kill(-static_cast<pid_t>(pgid), force ? SIGKILL : SIGTERM) == 0)
    return {};
  return {errno, std::generic_category()};
}

std::vector<ProcessInfo>
process_snapshot(const std::optional<std::vector<std::int64_t>> &) {
  return {};
}

bool poll_process_exit(std::int64_t pid, int &status) {
  pid_t r = -1;
  if (pid > 0) {
    do {
      r = ::waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    } while (r < 0 && errno == EINTR);
  }
  if (r < 0) {
    if (pid > 0 && errno != ECHILD)
      return false;
    status = -1;
  }
  return r != 0;
}

void terminate_process(std::int64_t pid) {
  if (pid > 0)
    ::kill(static_cast<pid_t>(pid), SIGTERM);
}

std::int64_t spawn_detached_process(const std::filesystem::path &executable,
                                    const std::vector<std::string> &argv,
                                    const std::filesystem::path &work_dir,
                                    bool shell_fallback,
                                    const std::filesystem::path &stderr_log_path) {
  if (argv.empty() || executable.empty())
    return -1;

  // Built before the fork: no allocation in the child, where it could deadlock
  // against a malloc lock the parent was holding at fork time.
  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (const auto &a : argv)
    args.push_back(const_cast<char *>(a.c_str()));
  args.push_back(nullptr);

  std::vector<char *> sh_args;
  if (shell_fallback) {
    sh_args.reserve(args.size() + 2);
    sh_args.push_back(const_cast<char *>("sh"));
    for (std::size_t i = 0; args[i] != nullptr; ++i)
      sh_args.push_back(args[i]);
    sh_args.push_back(nullptr);
  }
  const std::string exe(executable.string());
  const std::string wdir(work_dir.string());
  const std::string err_log(stderr_log_path.string());

  const pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    ::setsid();
    if (!wdir.empty())
      (void)::chdir(wdir.c_str());
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    if (!err_log.empty()) {
      const int errfd = ::open(err_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (errfd >= 0) {
        ::dup2(errfd, STDERR_FILENO);
        ::close(errfd);
      }
    }
    // execvp, not execv: a bare name resolves through PATH, a path containing
    // a separator is exec'd directly, which is what the Proton path needs.
    ::execvp(exe.c_str(), args.data());
    if (shell_fallback)
      ::execv("/bin/sh", sh_args.data());
    ::_exit(1);
  }
  return static_cast<std::int64_t>(pid);
}

std::int64_t spawn_detached_process_with_env(
    const std::filesystem::path &executable, const std::vector<std::string> &argv,
    const std::filesystem::path &work_dir,
    const std::vector<std::pair<std::string, std::string>> &env_overrides,
    bool sanitize_appimage_env, bool double_fork) {
  if (argv.empty() || executable.empty())
    return -1;

  std::filesystem::path resolved = executable;
  if (resolved.string().find('/') == std::string::npos) {
    const char *path_env = std::getenv("PATH");
    if (!path_env)
      return -1;
    std::filesystem::path hit;
    std::istringstream ss(path_env);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
      if (dir.empty())
        continue;
      const auto candidate = std::filesystem::path(dir) / resolved;
      std::error_code ec;
      if (std::filesystem::is_regular_file(candidate, ec) &&
          ::access(candidate.c_str(), X_OK) == 0) {
        hit = candidate;
        break;
      }
    }
    if (hit.empty())
      return -1;
    resolved = hit;
  }

  std::vector<char *> args;
  args.reserve(argv.size() + 1);
  for (const auto &a : argv)
    args.push_back(const_cast<char *>(a.c_str()));
  args.push_back(nullptr);

  std::vector<std::pair<std::string, std::string>> env_map;
  auto set_env_kv = [&env_map](const std::string &k, const std::string &v) {
    for (auto &kv : env_map) {
      if (kv.first == k) {
        kv.second = v;
        return;
      }
    }
    env_map.emplace_back(k, v);
  };
  auto unset_env_k = [&env_map](const std::string &k) {
    env_map.erase(std::remove_if(env_map.begin(), env_map.end(),
                                 [&k](const auto &kv) {
                                   return kv.first == k;
                                 }),
                  env_map.end());
  };
  if (environ) {
    for (char **ep = environ; *ep != nullptr; ++ep) {
      const char *entry = *ep;
      const char *eq    = std::strchr(entry, '=');
      if (!eq || eq == entry)
        continue;
      env_map.emplace_back(std::string(entry, eq), std::string(eq + 1));
    }
  }
  for (const auto &[key, orig] : process_environment_overrides()) {
    if (orig)
      set_env_kv(key, *orig);
    else
      unset_env_k(key);
  }
  if (sanitize_appimage_env && has_appimage_environment()) {
    for (const auto &key : appimage_environment_keys())
      unset_env_k(key);
  }
  for (const auto &[key, val] : env_overrides) {
    if (!key.empty() && key.find('=') == std::string::npos)
      set_env_kv(key, val);
  }

  std::vector<std::string> env_storage;
  env_storage.reserve(env_map.size());
  for (const auto &[k, v] : env_map)
    env_storage.push_back(k + "=" + v);

  std::vector<char *> envp;
  envp.reserve(env_storage.size() + 1);
  for (const auto &s : env_storage)
    envp.push_back(const_cast<char *>(s.c_str()));
  envp.push_back(nullptr);

  const std::string exe(resolved.string());
  const std::string wdir(work_dir.string());

  auto exec_child = [&]() {
    ::setsid();
    if (!wdir.empty())
      (void)::chdir(wdir.c_str());
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::execve(exe.c_str(), args.data(), envp.data());
    ::_exit(127);
  };

  if (!double_fork) {
    const pid_t pid = ::fork();
    if (pid < 0)
      return -1;
    if (pid == 0)
      exec_child();
    return static_cast<std::int64_t>(pid);
  }

  int pid_pipe[2] = {-1, -1};
  if (::pipe(pid_pipe) != 0)
    return -1;
  ::fcntl(pid_pipe[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(pid_pipe[1], F_SETFD, FD_CLOEXEC);

  const pid_t child1 = ::fork();
  if (child1 < 0) {
    ::close(pid_pipe[0]);
    ::close(pid_pipe[1]);
    return -1;
  }
  if (child1 == 0) {
    ::close(pid_pipe[0]);
    ::setsid();
    const pid_t child2 = ::fork();
    if (child2 < 0) {
      ::close(pid_pipe[1]);
      ::_exit(1);
    }
    if (child2 == 0) {
      ::close(pid_pipe[1]);
      exec_child();
    }
    write_raw_fd(pid_pipe[1], reinterpret_cast<const char *>(&child2), sizeof(child2));
    ::close(pid_pipe[1]);
    ::_exit(0);
  }

  ::close(pid_pipe[1]);
  pid_t grandchild_pid = -1;
  ssize_t got;
  do {
    got = ::read(pid_pipe[0], &grandchild_pid, sizeof(grandchild_pid));
  } while (got < 0 && errno == EINTR);
  ::close(pid_pipe[0]);

  int status = 0;
  while (::waitpid(child1, &status, 0) < 0 && errno == EINTR) {
  }

  if (got != static_cast<ssize_t>(sizeof(grandchild_pid)) || grandchild_pid <= 0)
    return -1;
  return static_cast<std::int64_t>(grandchild_pid);
}

GuardedStack allocate_guarded_stack(std::size_t /*usable_bytes*/) {
  return {};
}

void free_guarded_stack(GuardedStack &stack) noexcept {
  stack = {};
}

bool set_process_env_var(const std::string &key, const std::string &value) {
  // Same call as the Linux adaptor: setenv is POSIX, and macOS is POSIX. The
  // child inherits it through the fork above.
  return ::setenv(key.c_str(), value.c_str(), 1) == 0;
}

bool unset_process_env_var(const std::string &key) {
  return ::unsetenv(key.c_str()) == 0;
}

int open_truncated_write_fd(const std::string &path) {
  return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

void write_raw_fd(int fd, const char *data, std::size_t size) {
  while (size > 0) {
    const auto n = ::write(fd, data, size);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return;
    data += n;
    size -= static_cast<std::size_t>(n);
  }
}

void close_raw_fd(int fd) {
  ::close(fd);
}

}  // namespace engine
