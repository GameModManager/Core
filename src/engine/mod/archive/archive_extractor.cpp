#include "engine/mod/archive/archive_extractor.h"
#include "engine/mod/archive/sevenzip_backend.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"
#include "engine/util/thread_priority.h"
#include "engine/log/logger.h"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <memory>
#include <set>
#include <string>
#include <system_error>

namespace engine {

static std::string lower_extension(const std::filesystem::path &path) {
  auto ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char ch) { return std::tolower(ch); });
  return ext;
}

bool ArchiveExtractor::has_mod_archive_extension(const std::filesystem::path &path) {
  static const std::set<std::string> extensions = {
      ".zip", ".fomod", ".rar", ".7z", ".7zip", ".tar", ".gz", ".tgz",
      ".xz", ".txz", ".bz2", ".tbz2"};
  return extensions.count(lower_extension(path)) != 0;
}

bool ArchiveExtractor::drop_candidate(const std::filesystem::path &path) {
  std::error_code ec;
  return (has_mod_archive_extension(path) || lower_extension(path) == ".gmmpack") &&
         std::filesystem::is_regular_file(path, ec);
}

ArchiveExtractor::DropKind ArchiveExtractor::inspect_drop(
    const std::filesystem::path &path) {
  if (!drop_candidate(path))
    return DropKind::Unsupported;
  if (route_archive(path) == ArchiveEngine::kSevenZip)
    return DropKind::Mod;

  std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(
      archive_read_new(), &archive_read_free);
  auto *a = reader.get();
  if (!a)
    return DropKind::Unsupported;
  archive_read_support_filter_all(a);
  archive_read_support_format_tar(a);
  archive_read_support_format_zip_seekable(a);
  if (archive_read_open_filename(a, path.string().c_str(), 10240) != ARCHIVE_OK)
    return DropKind::Unsupported;

  // A mod can ship its own manifest.json. The pack writer also emits tree.json.
  bool has_file = false;
  bool manifest = false;
  bool tree = false;
  struct archive_entry *entry = nullptr;
  int result;
  while ((result = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
    const char *name = archive_entry_pathname(entry);
    if (!name || archive_entry_filetype(entry) != AE_IFREG)
      continue;
    if ((archive_format(a) & ARCHIVE_FORMAT_BASE_MASK) == ARCHIVE_FORMAT_TAR)
      return DropKind::Mod;
    has_file = true;
    manifest |= std::strcmp(name, "manifest.json") == 0;
    tree |= std::strcmp(name, "tree.json") == 0;
    if (manifest && tree)
      return DropKind::Pack;
  }
  return result == ARCHIVE_EOF && has_file
             ? DropKind::Mod
             : DropKind::Unsupported;
}


namespace archive_detail {
namespace fs = std::filesystem;

std::string utf8(const fs::path &path) {
  return path_to_utf8(path);
}

bool valid_component(const std::string &name) {
  if (name.empty() || name.back() == '.' || name.back() == ' ' ||
      name.find_first_of("<>:\"/\\|?*") != std::string::npos ||
      std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; }))
    return false;
  auto stem = toLower(name.substr(0, name.find('.')));
  while (!stem.empty() && stem.back() == ' ')
    stem.pop_back();
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      stem == "conin$" || stem == "conout$")
    return false;
  if (stem.starts_with("com") || stem.starts_with("lpt")) {
    const auto suffix = stem.substr(3);
    if ((suffix.size() == 1 && suffix[0] >= '0' && suffix[0] <= '9') ||
        suffix == "\xc2\xb9" || suffix == "\xc2\xb2" || suffix == "\xc2\xb3")
      return false;
  }
  return true;
}

bool Output::declare_size(uint64_t bytes) {
  if (bytes > static_cast<uint64_t>(max_bytes - declared)) {
    error = "archive is too large to extract safely";
    return false;
  }
  declared += static_cast<int64_t>(bytes);
  return true;
}

bool Output::preflight() {
  std::error_code ec;
  // Collection imports can supply a destination that doesn't exist yet.
  while (!root.empty() && !root.has_filename() && root != root.root_path())
    root = root.parent_path();
  std::vector<fs::path> missing;
  for (auto p = root; !p.empty() && !fs::exists(p, ec); p = p.parent_path()) {
    if (ec || p == p.parent_path()) {
      error = "cannot inspect extraction destination " + utf8(p);
      return false;
    }
    missing.push_back(p);
  }
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
    if (!fs::create_directory(*it, ec)) {
      error = "cannot create extraction destination " + utf8(*it) + ": " + ec.message();
      return false;
    }
    created.push_back(*it);
  }
  if (root.empty())
    root = ".";
  if (!fs::is_directory(fs::symlink_status(root, ec))) {
    error = "unsafe extraction destination " + utf8(root);
    return false;
  }
  const auto space = fs::space(root, ec);
  constexpr uintmax_t reserve = 1ULL << 30;
  if (!ec && space.available < max_bytes + reserve)
    limit = space.available > reserve ? static_cast<int64_t>(space.available - reserve) : 0;
  return fits(declared);
}

bool Output::fits(int64_t bytes) {
  if (bytes <= limit - written)
    return true;
  error = limit < max_bytes ? "not enough free space to extract archive"
                            : "archive is too large to extract safely";
  return false;
}

std::FILE *Output::open(const std::string &name, bool directory, fs::path &path) {
  std::vector<std::string> parts;
  for (size_t start = 0; start < name.size();) {
    const auto end = name.find('/', start);
    auto part = name.substr(start, end - start);
    if (part != "." && !(part.empty() && start != 0)) {
      if (!valid_component(part)) {
        error = "archive entry has an unsafe path: " + name;
        return nullptr;
      }
      parts.push_back(std::move(part));
    }
    if (end == std::string::npos)
      break;
    start = end + 1;
  }
  if (!directory && (parts.empty() || name.ends_with("/."))) {
    error = "archive entry has an unsafe path: " + name;
    return nullptr;
  }

  path = root;
  size_t parent = 0;
  for (size_t i = 0; i < parts.size(); ++i) {
    const bool dir = directory || i + 1 < parts.size();
    auto [it, inserted] = nodes.try_emplace({parent, toLower(parts[i])},
                                            Node{nodes.size() + 1, parts[i], dir});
    const auto &node = it->second;
    if (node.directory != dir) {
      error = "archive file/directory conflict: " + name;
      return nullptr;
    }
    parent = node.id;
    try {
      path /= path_from_utf8(node.spelling);
    } catch (const fs::filesystem_error &) {
      error = "invalid archive filename encoding";
      return nullptr;
    }
    if (!inserted)
      continue;  // First spelling and first file win, including implicit parents.
    if (dir) {
      std::error_code ec;
      if (fs::create_directory(path, ec))
        created.push_back(path);
      else if (ec || !fs::is_directory(fs::symlink_status(path, ec))) {
        error = "cannot create safe directory " + utf8(path);
        return nullptr;
      }
      continue;
    }
    // Exclusive create prevents truncation of pre-existing files and links.
    auto *file = create_archive_output(path);
    if (file)
      created.push_back(path);
    else
      error = "cannot create " + utf8(path) + ": " + std::strerror(errno);
    return file;
  }
  return nullptr;
}

void Output::metadata(const fs::path &path, bool executable,
                      std::optional<std::chrono::sys_time<std::chrono::nanoseconds>> mtime) {
  apply_archive_metadata(path, executable, mtime);
}

bool Output::rollback(std::string &reason) {
  bool ok = true;
  for (auto it = created.rbegin(); it != created.rend(); ++it) {
    std::error_code ec;
    fs::remove(*it, ec);
    if (ec && ok) {
      reason += " (cannot remove " + utf8(*it) + ": " + ec.message() + ")";
      ok = false;
    }
  }
  return ok;
}
}  // namespace archive_detail

using archive_detail::Output;
using archive_detail::utf8;

namespace {

  // Total number of passwords extract() will ask for on one archive. libarchive
  // re-invokes the passphrase callback on every failed decryption attempt and
  // gives up only after 10000 of them, so this cap is what keeps a wrong
  // password from turning into thousands of prompts: the callback returns
  // nothing once the budget is spent, the reader fails, and extract() reports
  // the reason. Two is one typo's worth of margin over a single try.
  constexpr int kMaxPassphraseAttempts = 3;

  // Best-effort libarchive diagnostic for the last operation on `a`.
  std::string archive_error_message(struct archive *a) {
    const char *msg = archive_error_string(a);
    if (!msg || !*msg)
      return "unknown libarchive error";
    return msg;
  }

  // The password state shared by every reader created for one archive: the
  // size pre-pass and the extraction pass, whichever engine ends up reading it.
  // The stored answer is reused by every later request within the same attempt,
  // so one prompt covers the whole archive; extract() clears it to force a
  // re-prompt when a reader rejected what it was given.
  //
  // The deque is deliberate: libarchive asks for a password once per encrypted
  // entry, and a value returned to an earlier request must stay valid while a
  // later one is handed out. Never holding a pointer into a std::string that a
  // later assignment can reallocate removes the question entirely.
  struct PassphraseSession {
    const PassphraseFn *ask = nullptr;  // null = no prompt available
    std::string archive_name;
    std::deque<std::string> supplied;
    bool asked    = false;  // the user was actually prompted
    bool canceled = false;  // the user dismissed the prompt
    int attempts  = 0;

    bool has_passphrase() const { return !supplied.empty(); }
    const std::string &passphrase() const { return supplied.back(); }
    void forget() { supplied.clear(); }
  };

  // libarchive's C callback. Returns the password to decrypt with, or null to
  // refuse - which is how a dismissed prompt, an exhausted attempt budget and
  // a headless run with no prompt all reach the reader, without it needing to
  // know which it was.
  const char *passphrase_callback(struct archive *, void *data) {
    auto *s = static_cast<PassphraseSession *>(data);
    if (!s || s->canceled || !s->ask)
      return nullptr;
    if (s->has_passphrase())
      return s->passphrase().c_str();
    if (s->attempts >= kMaxPassphraseAttempts)
      return nullptr;
    ++s->attempts;
    s->asked = true;
    std::string answer;
    // An empty answer is a dismissal, not a blank password: handing an empty
    // string back would leave the reader retrying against nothing.
    if (!(*s->ask)(s->archive_name, answer) || answer.empty()) {
      s->canceled = true;
      return nullptr;
    }
    s->supplied.push_back(std::move(answer));
    return s->passphrase().c_str();
  }

  // Ask for a password outside a libarchive reader - the 7-Zip backend, whose
  // callbacks are driven by 7-Zip rather than by libarchive. Routed through the
  // same session so both readers spend one shared budget rather than one each.
  bool request_passphrase(PassphraseSession &session) {
    return passphrase_callback(nullptr, &session) != nullptr;
  }

  // Attach the session to a fresh read handle. The handle is useless for an
  // encrypted archive without this, so both the pre-pass and the extraction
  // pass call it before opening.
  void attach_passphrase(struct archive *a, PassphraseSession &session) {
    if (session.ask)
      archive_read_set_passphrase_callback(a, &session, passphrase_callback);
  }

  using InputFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

  // Even a partial header walk supplies a lower bound for preflight.
  void read_sizes(const std::filesystem::path &path, PassphraseSession &session,
                  Output &output) {
    auto *reader = archive_read_new();
    if (!reader) {
      output.known = false;
      return;
    }
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    attach_passphrase(reader, session);
    InputFile input(open_archive_input(path), &std::fclose);
    int status = input ? archive_read_open_FILE(reader, input.get()) : ARCHIVE_FATAL;
    size_t count = 0;
    struct archive_entry *entry;
    while (status == ARCHIVE_OK &&
           (status = archive_read_next_header(reader, &entry)) == ARCHIVE_OK) {
      if (++count > 100000) {
        output.error = "archive contains too many entries";
        break;
      }
      if (archive_entry_filetype(entry) == AE_IFDIR)
        continue;
      if (!archive_entry_size_is_set(entry) || archive_entry_size(entry) < 0)
        output.known = false;
      else if (!output.declare_size(archive_entry_size(entry)))
        break;
    }
    if (status != ARCHIVE_EOF)
      output.known = false;
    archive_read_free(reader);
  }

  // One complete attempt at `archive`: the reader the routing table picked,
  // which is libarchive for every format it handles and 7-Zip for RAR and 7z.
  // The whole body exists so extract() can run it again with a different
  // password, which is what makes a mistyped password recoverable rather than
  // fatal.
  bool extract_once(const std::filesystem::path &archive,
                    Output &output,
                    std::vector<ExtractedFile> &out_files, std::string &error,
                    const ExtractProgressFn &on_progress, PassphraseSession &session) {
    // RAR (either generation) and 7z are read by 7-Zip: it puts no cap on the
    // dictionary a RAR5 header may declare, and it reads RAR encryption
    // in-process. Every other format stays on libarchive, the incumbent, which
    // handles them and has the test coverage. The decision is content-based
    // (route_archive) and logged, so a format landing on the wrong engine is
    // visible rather than a mystery.
    //
    // The one RAR capability 7-Zip has no API for is merging a recovery volume:
    // a multi-part set split across a .rev file is unreadable here and fails
    // like any other archive this cannot open.
    const ArchiveEngine engine = route_archive(archive);
    Logger::instance().debug("ArchiveExtractor: " + utf8(archive.filename()) +
                             " -> " + archive_engine_name(engine));
    if (engine == ArchiveEngine::kSevenZip) {
      // The 7-Zip callbacks ask through the same session as the libarchive
      // path, so one archive spends one attempt budget no matter which engine
      // reads it, and a dismissed prompt is still a cancel. The password never
      // leaves this process: it is handed to 7-Zip as a BSTR on this thread and
      // is never on a command line, in the environment, or in a temp file.
      return archive_detail::sevenzip(
          archive, output, out_files, error, on_progress,
          [&session](const std::string &name, std::string &passphrase) {
            if (!request_passphrase(session))
              return false;  // dismissed, or the attempt budget is spent
            passphrase = session.passphrase();
            return true;
          });
    }

    read_sizes(archive, session, output);
    if (session.canceled || !output.error.empty() || !output.preflight()) {
      error = output.error;
      return false;
    }
    const int64_t total_bytes = output.known ? output.declared : -1;

    struct archive *a = archive_read_new();
    if (!a) {
      error = "archive_read_new failed";
      return false;
    }

    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    attach_passphrase(a, session);

    InputFile input(open_archive_input(archive), &std::fclose);
    if (!input) {
      error = "cannot open " + utf8(archive) + ": " + std::strerror(errno);
      archive_read_free(a);
      return false;
    }
    int r = archive_read_open_FILE(a, input.get());
    if (r != ARCHIVE_OK) {
      error = "cannot open " + utf8(archive) + ": " + archive_error_message(a) +
              " (errno " + std::to_string(archive_errno(a)) + ")";
      archive_read_free(a);
      return false;
    }

    struct archive_entry *entry;
    bool failed = false;
    // Bytes written so far; `last_reported` throttles progress updates to at
    // most one per ~128 KiB so a single huge file doesn't flood the callback.
    auto &written = output.written;
    int64_t last_reported = -1;
    size_t entry_count   = 0;
    auto report_progress = [&] {
      if (on_progress)
        on_progress(written, total_bytes);
    };
    // 256 KiB read buffer cuts syscall/decode loop overhead on large archives.
    std::vector<char> buf(256 * 1024);
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
      ++entry_count;
      if (entry_count > 100000) {
        error  = "archive contains too many entries";
        failed = true;
        break;
      }
      const auto read_name =
          archive_name_reader(archive_entry_pathname, archive_entry_pathname_utf8);
      const char *name = read_name(entry);
      if (!name || !*name) {
        error = "cannot read archive entry name";
        failed = true;
        break;
      }
      const auto name_str = normalize_separators(name);
      const bool is_dir = archive_entry_filetype(entry) == AE_IFDIR || name_str.back() == '/';
      std::filesystem::path dest_path;
      std::unique_ptr<std::FILE, decltype(&std::fclose)> out(
          output.open(name_str, is_dir, dest_path), &std::fclose);
      if (!out) {
        if (output.error.empty())
          continue;
        error = output.error;
        failed = true;
        break;
      }

      la_int64_t nread;
      while ((nread = archive_read_data(a, buf.data(), buf.size())) > 0) {
        if (!output.fits(nread)) {
          error = output.error;
          failed = true;
          break;
        }
        const auto size = static_cast<size_t>(nread);
        if (std::fwrite(buf.data(), 1, size, out.get()) != size) {
          error = "write failed for " + utf8(dest_path) + ": " + std::strerror(errno);
          failed = true;
          break;
        }
        written += nread;
        if (on_progress && written - last_reported >= (256 * 1024)) {
          last_reported = written;
          report_progress();
        }
      }
      if (failed)
        break;
      if (nread < 0) {
        // Read error
        error  = "read error in " + utf8(archive) + ": " + archive_error_message(a);
        failed = true;
        break;
      }
      if (std::fclose(out.release()) != 0) {
        error  = "flush/close failed for " + utf8(dest_path);
        failed = true;
        break;
      }
      using namespace std::chrono;
      std::optional<sys_time<nanoseconds>> mtime;
      const auto sec = archive_entry_mtime(entry);
      if (archive_entry_mtime_is_set(entry) && sec >= -8500000000LL && sec <= 8500000000LL)
        mtime = sys_seconds{seconds{sec}} + nanoseconds{archive_entry_mtime_nsec(entry)};
      output.metadata(dest_path, (archive_entry_perm(entry) & 0111) != 0, mtime);

      ExtractedFile ef;
      ef.archive_path = name_str;
      ef.dest_path    = dest_path;
      out_files.push_back(std::move(ef));
    }

    // Loop ended not by reaching the end of the archive but on a header error
    // (corrupt/truncated archive) - report it instead of returning "success".
    if (!failed && r != ARCHIVE_EOF) {
      error = "archive header error in " + utf8(archive) + ": " +
              archive_error_message(a) + " (errno " + std::to_string(archive_errno(a)) +
              ")";
      failed = true;
    }

    archive_read_close(a);
    archive_read_free(a);
    if (!failed) {
      report_progress();
      return true;
    }

    // No second reader is tried here. A RAR never reaches this function at all:
    // route_archive sends every RAR to 7-Zip, which reads the large
    // dictionaries libarchive's RAR5 reader refuses, so a failure below is
    // final for this attempt and the reason belongs to the caller.
    return false;
  }

}  // namespace

bool ArchiveExtractor::extract(const std::filesystem::path &archive,
                               const std::filesystem::path &dest_dir,
                               std::vector<ExtractedFile> &out_files,
                               std::string &error, const ExtractProgressFn &on_progress,
                               bool low_priority, const PassphraseFn &on_passphrase,
                               bool *canceled) {
  error.clear();
  if (canceled)
    *canceled = false;

  PassphraseSession session;
  session.ask          = on_passphrase ? &on_passphrase : nullptr;
  session.archive_name = utf8(archive.filename());

  // Lower CPU priority up front so the whole extraction (header pre-pass and the
  // read/decompress loop, whichever engine runs them) yields to the rest of the
  // system. Runs on the worker thread that drives the pipeline. Best-effort:
  // a failure here is non-fatal and extraction proceeds at normal priority.
  if (low_priority) {
    set_low_priority();
  }

  for (;;) {
    out_files.clear();
    std::string attempt_error;
    Output output(dest_dir);
    const bool ok =
        extract_once(archive, output, out_files, attempt_error, on_progress, session);
    if (ok) {
      error.clear();
      return true;
    }
    error = std::move(attempt_error);
    out_files.clear();
    if (!output.rollback(error))
      return false;

    // A dismissed prompt ends the install. Not a failure: there is nothing to
    // report, the download keeps its state and the user simply did not want
    // to install this. Whatever the reader said on its way out is dropped with
    // it - it describes the abandoned attempt, not a problem the user has.
    if (session.canceled) {
      error.clear();
      if (canceled)
        *canceled = true;
      return false;
    }

    // Retry only when the user was asked for a password and the reader still
    // failed: that means the archive is encrypted and what was supplied was
    // rejected, so ask again rather than failing on a typo. A pass that never
    // asked was never encrypted and its reason is the real one. The attempt
    // budget bounds the loop; forgetting the rejected answer is what makes the
    // next attempt prompt instead of replaying the same password.
    if (!output.error.empty() || !session.asked || session.attempts >= kMaxPassphraseAttempts)
      return false;
    session.forget();
  }
}

}  // namespace engine
