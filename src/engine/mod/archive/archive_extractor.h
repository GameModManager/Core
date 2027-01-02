#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace engine {

struct ExtractedFile {
  std::string archive_path;
  std::filesystem::path dest_path;
};

// Install-time extraction progress. Invoked with the bytes written so far and
// the archive's total uncompressed size (summed in a cheap header pre-pass, so
// the bar shows a real percent instead of a busy spinner). `total <= 0` means
// the size could not be determined - the caller should show an indeterminate
// bar. Qt-free; the UI wires it to its progress dialog via PipelineContext.
using ExtractProgressFn = std::function<void(int64_t done, int64_t total)>;

// Install-time passphrase request (MO2's InstallationManager::queryPassword).
// Invoked on the pipeline thread with the archive's filename when a reader
// needs a decryption key. Return true and write the password to `passphrase`
// to continue; return false when the user dismissed the prompt, which aborts
// the install rather than failing it. Called again after a rejected password
// so a mistyped one can be retyped, and bounded by a small attempt budget so
// a wrong password can never loop forever. Qt-free, like ExtractProgressFn.
//
// The password is held only in these strings for the lifetime of the
// extraction: it is never logged, never put in an error string, and never
// written anywhere.
using PassphraseFn = std::function<bool(const std::string &archive_name,
                                         std::string &passphrase)>;

class ArchiveExtractor {
public:
  enum class DropKind { Unsupported, Mod, Pack };
  static bool has_mod_archive_extension(const std::filesystem::path &path);
  // Cheap drag feedback. Inspect headers only once the user drops the file.
  static bool drop_candidate(const std::filesystem::path &path);
  static DropKind inspect_drop(const std::filesystem::path &path);

  // Extract any supported archive
  // to dest_dir. Returns true on success; on failure `error` holds a
  // human-readable reason (libarchive diagnostics + filesystem errors) so
  // the caller can log *why* extraction failed.
  // Directory components share their first case spelling. The first file at
  // each folded path wins. File/directory conflicts and existing target files
  // fail extraction. Only newly created paths are removed on failure.
  // File mtimes and Unix owner execute are restored when available. Other
  // permission bits follow normal file creation and the current umask.
  // `on_progress`, when set, reports done/total bytes (see ExtractProgressFn);
  // it is invoked on the calling thread and is throttled to avoid flooding
  // the UI on archives with many small files.
  // `low_priority`, when true, lowers the calling thread/process
  // priority before extracting so large archives don't monopolize the CPU
  // (see engine::set_low_priority). Defaults to false so extraction runs at
  // full speed unless opted in. The engine is Qt-free, so the value is
  // supplied by the caller (the UI reads the QSettings toggle and passes it
  // through PipelineContext); it is read on every call, never cached.
  // `on_passphrase`, when set, is asked for a password if (and only if) a
  // reader needs one; the same answer is reused by every entry of this
  // archive, and a reader that rejects it makes extract() ask again, up to a
  // small attempt budget. When it returns false the extraction is abandoned
  // and `*canceled` (when non-null) is set to true, which is a cancel, not a
  // failure. Unset (headless/CLI): an encrypted archive fails with a reason
  // naming that. The budget is shared by every reader, so switching engines
  // mid-archive cannot buy a fresh set of attempts. The password reaches the
  // reader in this process and nowhere else: never a command line, an
  // environment entry or a temp file.
  // `canceled`, when non-null, is set to true only when the user dismissed the
  // password prompt; `error` then stays empty.
  static bool extract(const std::filesystem::path &archive,
                      const std::filesystem::path &dest_dir,
                      std::vector<ExtractedFile> &out_files, std::string &error,
                      const ExtractProgressFn &on_progress    = {},
                      bool low_priority                       = false,
                      const PassphraseFn &on_passphrase       = {},
                      bool *canceled                          = nullptr);
};

}  // namespace engine
