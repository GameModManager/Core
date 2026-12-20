#include "engine/modpack/gmmpack/packer.h"

#include <archive.h>
#include <archive_entry.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <stdexcept>
#include "engine/profile/safe_write_file.h"
#include <type_traits>
#include <unordered_set>

#include "engine/instance/instance_utils.h"
#include "engine/modpack/gmmpack/bsdiff.h"
#include "engine/modpack/gmmpack/codec.h"
#include "engine/modpack/gmmpack/ini_edit_parser.h"
#include "engine/modpack/gmmpack/sha256.h"
#include "engine/modpack/gmmpack/tree_parser.h"
#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/modpack/gmmpack/uuid.h"
#include "engine/modpack/ini_edits.h"

namespace engine::gmmpack {

namespace {

  // ---------------------------------------------------------------------------
  // Small parsing helpers
  // ---------------------------------------------------------------------------

  void warn(const PackOptions &options, const std::string &message) {
    if (options.report)
      options.report->warnings.push_back(message);
  }

  int64_t parse_int64(const std::string &s, bool &ok) {
    try {
      size_t pos = 0;
      int64_t v  = std::stoll(s, &pos);
      ok         = pos == s.size();
      return v;
    } catch (...) {
      ok = false;
      return 0;
    }
  }

  bool is_numeric_id(const std::string &s) {
    if (s.empty())
      return false;
    size_t i = (s[0] == '-') ? 1 : 0;
    if (i == s.size())
      return false;
    for (; i < s.size(); ++i) {
      if (!std::isdigit(static_cast<unsigned char>(s[i])))
        return false;
    }
    return true;
  }

  std::variant<int64_t, std::string> int_or_string_id(const std::string &s) {
    bool ok   = false;
    int64_t v = parse_int64(s, ok);
    if (ok)
      return v;
    return s;
  }

  std::string non_empty(const ModMeta &meta, const std::string &section,
                        const std::string &key) {
    std::string v = meta.get(section, key);
    return v.empty() ? std::string{} : v;
  }

  // First non-empty value across several (section, key) candidates.
  std::string
  first_of(const ModMeta &meta,
           std::initializer_list<std::pair<const char *, const char *>> keys) {
    for (const auto &[section, key] : keys) {
      std::string v = meta.get(section, key);
      if (!v.empty())
        return v;
    }
    return {};
  }

  // ---------------------------------------------------------------------------
  // Slug + timestamp + UUID
  // ---------------------------------------------------------------------------

  std::string unique_slug(const std::string &name,
                          std::unordered_set<std::string> &used) {
    const auto base = mod_slug(name);
    std::string id = base;
    for (size_t n = 2; !used.insert(id).second; ++n)
      id = base + "-" + std::to_string(n);
    return id;
  }

  // Folder -> exported-mod-id map shared by build_mod_entries/build_tree/
  // build_executables so all three agree. Sorted input -> deterministic.
  std::map<std::string, std::string>
  slug_all(const std::unordered_map<std::string, ModTrackingEntry> &entries) {
    std::vector<std::string> folders;
    folders.reserve(entries.size());
    for (const auto &[folder, _] : entries)
      folders.push_back(folder);
    std::sort(folders.begin(), folders.end());

    std::map<std::string, std::string> out;
    std::unordered_set<std::string> used;
    std::unordered_map<std::string, size_t> counts;
    for (const auto &folder : folders)
      ++counts[mod_slug(folder)];
    for (const auto &folder : folders) {
      auto id = mod_slug(folder);
      // A third colliding name must not renumber the first two.
      if (counts[id] > 1)
        id += "-" + sha256_hex(folder).substr(0, 16);
      out[folder] = unique_slug(id, used);
    }
    return out;
  }

  std::string utc_now_iso8601() {
    auto now       = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    const auto tm = engine::utc_time(tt);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
  }

  // ---------------------------------------------------------------------------
  // Tree construction
  // ---------------------------------------------------------------------------

  int32_t sort_pos(int32_t p) {
    // Unset (-1) sorts last.
    return p < 0 ? INT32_MAX : p;
  }

  // Coarse install-sequencing bucket. Deliberately NOT the mod's list
  // position - tree.json already carries display order, and the schema calls
  // phase "NOT display order". A required mod has to be on disk before an
  // optional add-on that depends on it, which is exactly the sequencing the
  // install widget walks phase by phase.
  int phase_for(ModCategory category) {
    switch (category) {
    case ModCategory::Required:
      return 0;
    case ModCategory::Recommended:
      return 1;
    case ModCategory::Optional:
    default:
      return 2;
    }
  }

  ModCategory category_for(const std::string &name) {
    if (name == "optional")
      return ModCategory::Optional;
    if (name == "recommended")
      return ModCategory::Recommended;
    // Unlabelled or unrecognised = required. An exported pack exists to
    // reproduce the instance it was made from, and every mod in it was put
    // there on purpose, so "the author never said" cannot mean "the importer
    // may drop it".
    return ModCategory::Required;
  }

  std::string lower(std::string s) {
    for (char &c : s)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  }

  std::string utf8_path(const std::filesystem::path &path) {
    const auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
  }

  std::filesystem::path native_path(const std::string &name) {
    return std::filesystem::path(std::u8string(name.begin(), name.end()));
  }

  // Archive path of a payload file: files/<root>/<rel>.
  std::string root_prefix(const ModSourceEmbedded &src) {
    return "files/" + src.root + "/";
  }

  // Every regular file under root, relative and sorted for a deterministic
  // archive (and a deterministic hash list).
  std::vector<std::string> scan_files(const std::filesystem::path &root) {
    std::vector<std::string> out;
    namespace fs = std::filesystem;
    if (!fs::is_directory(fs::symlink_status(root)))
      throw std::runtime_error("Missing or linked mod folder: " + utf8_path(root));
    std::unordered_set<std::string> names;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
      auto rel = utf8_path(entry.path().lexically_relative(root));
      const auto status = entry.symlink_status();
      if (!valid_archive_path(rel) || !names.insert(archive_path_key(rel)).second)
        throw std::runtime_error("Invalid or case-conflicting path: " + rel);
      if (fs::is_directory(status))
        continue;
      if (!fs::is_regular_file(status))
        throw std::runtime_error("Cannot export link or special file: " + rel);
      out.push_back(std::move(rel));
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  bool read_file(const std::filesystem::path &path, std::string &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open())
      return false;
    char buffer[65536];
    while (f) {
      f.read(buffer, sizeof(buffer));
      if (static_cast<size_t>(f.gcount()) > kMaxArchiveFileBytes - out.size())
        return false;
      out.append(buffer, static_cast<size_t>(f.gcount()));
    }
    return f.eof() && !f.bad();
  }

  // True once the caller has raised the cancel flag. Every loop that walks a
  // mod folder tests this per file, so an abandoned build stops at the next
  // boundary instead of running to completion.
  bool pack_cancelled(const PackCancel *cancel) {
    return cancel != nullptr && cancel->cancelled();
  }

  // ---------------------------------------------------------------------------
  // Progress reporting
  // ---------------------------------------------------------------------------
  //
  // Every call is a no-op without a progress sink, and each one publishes a real
  // count: the stage's own unit (a mod, a colliding file) for the bar, and the
  // files inside the current unit for the "what is it doing right now" line.
  // Nothing here invents motion - a stage that cannot count itself reports
  // total 0 and the bar holds its boundary until the next stage hands over.

  void report_stage(const PackCancel *cancel, PackStage stage, int total,
                    const std::string &name = {}) {
    if (cancel == nullptr || cancel->progress == nullptr)
      return;
    PackProgress &p = *cancel->progress;
    p.stage.store(static_cast<int>(stage), std::memory_order_relaxed);
    p.total.store(total, std::memory_order_relaxed);
    p.item.store(0, std::memory_order_relaxed);
    p.detail_item.store(0, std::memory_order_relaxed);
    p.detail_total.store(0, std::memory_order_relaxed);
    const std::lock_guard lock(p.name_mutex);
    p.name = name;
  }

  // One unit of the current stage finished. The unit is also what the detail
  // line names, so switching to it clears the previous unit's file counts.
  void report_step(const PackCancel *cancel, const std::string &name) {
    if (cancel == nullptr || cancel->progress == nullptr)
      return;
    PackProgress &p = *cancel->progress;
    p.item.fetch_add(1, std::memory_order_relaxed);
    p.detail_item.store(0, std::memory_order_relaxed);
    p.detail_total.store(0, std::memory_order_relaxed);
    const std::lock_guard lock(p.name_mutex);
    p.name = name;
  }

  // The current unit's own file count, then one file at a time. This is what
  // moves while a single 5 MB texture is being hashed inside one stage unit.
  void report_detail(const PackCancel *cancel, int files) {
    if (cancel == nullptr || cancel->progress == nullptr)
      return;
    PackProgress &p = *cancel->progress;
    p.detail_total.store(files, std::memory_order_relaxed);
    p.detail_item.store(0, std::memory_order_relaxed);
  }

  void report_detail_step(const PackCancel *cancel) {
    if (cancel == nullptr || cancel->progress == nullptr)
      return;
    cancel->progress->detail_item.fetch_add(1, std::memory_order_relaxed);
  }

  // GMM's own bookkeeping at a mod's root (meta.ini, metadata.xml) is manager
  // state, never mod content: exclude it from bundles, patches and INI
  // tweaks. The same file name deeper in the tree (data/foo/meta.ini) is real
  // content and stays.
  bool is_manager_metadata(const std::string &relative) {
    if (relative.find('/') != std::string::npos)
      return false;
    const auto name = archive_path_key(relative);
    return name == "meta.ini" || name == "metadata.xml";
  }

  bool is_hex64(const std::string &s) {
    if (s.size() != 64)
      return false;
    for (char c : s) {
      if (!std::isxdigit(static_cast<unsigned char>(c)))
        return false;
    }
    return true;
  }

  // Never publish userinfo, query tokens or fragments. Stripping them could
  // silently change the download target, so reject the entire source.
  bool public_direct_url(const std::string &url) {
    const auto start = url.find("://");
    if (start == std::string::npos)
      return false;
    const auto scheme = lower(url.substr(0, start));
    const auto host = start + 3;
    return (scheme == "http" || scheme == "https") && host < url.size() &&
           url[host] != '/' && url.find_first_of("@?#\\") == std::string::npos &&
           std::none_of(url.begin(), url.end(), [](unsigned char c) {
             return std::isspace(c) || std::iscntrl(c);
           });
  }

  // One-shot setup generators: they read the deployed mod set and write
  // output, which is what role=setup exists for. Matched on the file name so
  // a mod folder can ship the tool under any path.
  // ponytail: a name list, not content sniffing. A mod shipping a tool GMM
  // does not know stays a launcher - add the name here when it shows up.
  bool setup_executable_name(const std::string &basename_lower) {
    static const char *kSetupNames[] = {
        "nemesis.exe", "nemesis",          "fnisis.exe", "fnisis",
        "fnispatch",   "pandora.exe",      "pandora",    "bodyslide.exe",
        "bodyslide",   "synthesis.exe",    "synthesis",  "zedit.exe",
        "zedit",       "ssedit.exe",       "ssedit",     "mutagen.exe",
        "mutagen",     "dyndolved.exe",    "dyndolved",  "addresslibrary.exe",
        "mo2.exe",     "modorganizer.exe",
    };
    for (const char *name : kSetupNames) {
      if (basename_lower == name)
        return true;
    }
    return false;
  }

}  // namespace

std::string mod_slug(const std::string &folder_name) {
  std::string slug;
  slug.reserve(folder_name.size());
  bool last_dash = true;  // trims leading dashes
  for (char c : folder_name) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      slug.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c);
      last_dash = false;
    } else if (!last_dash) {
      slug.push_back('-');
      last_dash = true;
    }
  }
  if (!slug.empty() && slug.back() == '-')
    slug.pop_back();
  if (slug.empty())
    slug = "mod";
  return slug;
}

// ---------------------------------------------------------------------------
// resolve_mod_source
// ---------------------------------------------------------------------------
// resolve_mod_source itself always yields updatePolicy "latest"; it only maps
// a meta.ini to a provider. Upgrading a mod to "exact" is
// build_mod_entries' job, and it does so only when the download's identity
// (fileSize/sha256, plus fileId/version on Nexus) can actually be resolved -
// from the mod's recorded install metadata or from the archive in the
// instance's downloads folder. A pin the pack cannot back up is a pack GMM
// refuses to import, so an unresolved one degrades to "latest" instead.

std::optional<ModSource> resolve_mod_source(const ModMeta &meta,
                                            const std::string &game_id,
                                            uint32_t steam_appid) {
  const std::string type    = meta.source_type();
  const std::string sid     = meta.source_id();
  const std::string version = meta.version();

  if (type == "nexus") {
    if (sid.empty())
      return std::nullopt;
    bool ok        = false;
    int64_t mod_id = parse_int64(sid, ok);
    if (!ok)
      return std::nullopt;
    ModSourceNexus s;
    s.game_domain =
        first_of(meta, {{"Nexusmods", "gameDomain"}, {"Nexusmods", "game_domain"}});
    if (s.game_domain.empty())
      s.game_domain = game_id;
    s.mod_id           = mod_id;
    std::string fileid = meta.get("Nexusmods", "fileid");
    if (fileid.empty())
      fileid = meta.get("Nexusmods", "file_id");
    if (!fileid.empty()) {
      bool fok    = false;
      int64_t fid = parse_int64(fileid, fok);
      if (fok && fid > 0)
        s.file_id = fid;
    }
    s.resolution = s.file_id ? "api" : "browser";
    if (!version.empty())
      s.version = version;
    std::string fn = first_of(
        meta, {{"General", "installationFile"}, {"General", "installationfile"}});
    if (!fn.empty())
      s.file_name = fn;
    s.update_policy = "latest";
    return ModSource{s};
  }

  if (type == "loverslab") {
    std::string mid =
        first_of(meta, {{"LoversLab", "fileid"}, {"LoversLab", "file_id"}});
    if (mid.empty())
      mid = sid;
    if (mid.empty())
      return std::nullopt;
    ModSourceLoversLab s;
    s.resolution   = "browser";
    s.mod_id       = int_or_string_id(mid);
    s.section_slug = meta.get("LoversLab", "section_slug");
    if (!version.empty())
      s.version = version;
    std::string fn = meta.get("LoversLab", "archive_filename");
    if (!fn.empty())
      s.file_name = fn;
    s.update_policy = "latest";
    return ModSource{s};
  }

  if (type == "modpub") {
    std::string mid = meta.get("ModPub", "mod_id");
    if (mid.empty())
      mid = sid;
    if (mid.empty())
      return std::nullopt;
    ModSourceModPub s;
    s.resolution = "browser";
    s.mod_id     = int_or_string_id(mid);
    if (!version.empty())
      s.version = version;
    s.update_policy = "latest";
    return ModSource{s};
  }

  if (type == "steam" || type == "steam_workshop") {
    if (sid.empty() || !is_numeric_id(sid))
      return std::nullopt;
    bool ok         = false;
    int64_t item_id = parse_int64(sid, ok);
    if (!ok)
      return std::nullopt;
    ModSourceSteamWorkshop s;
    s.resolution       = "client-subscription";
    s.app_id           = static_cast<int64_t>(steam_appid);
    s.workshop_item_id = item_id;
    s.update_policy    = "latest";
    return ModSource{s};
  }

  if (type == "direct") {
    if (!public_direct_url(sid))
      return std::nullopt;
    ModSourceDirect s;
    s.resolution = "browser";
    s.url        = sid;
    if (!version.empty())
      s.version = version;
    s.update_policy = "latest";
    return ModSource{s};
  }

  return std::nullopt;  // manual + unknown
}

// ---------------------------------------------------------------------------
// Embedded sources
// ---------------------------------------------------------------------------

bool can_embed_folder(const std::filesystem::path &mods_dir, const std::string &folder) {
  return can_embed_folder(mods_dir, folder, nullptr);
}

bool can_embed_folder(const std::filesystem::path &mods_dir,
                      const std::string &folder, std::string *error) {
  if (mods_dir.empty() || folder.empty())
    return false;
  // Directory walk only: resolve_embedded_source hashes every file, which is
  // not something to do once per row while the Mods page is being built.
  try {
    const auto files = scan_files(mods_dir / native_path(folder));
    return std::any_of(files.begin(), files.end(), [](const auto &rel) {
      return !is_manager_metadata(rel);
    });
  } catch (const std::exception &e) {
    if (error)
      *error = e.what();
    return false;
  }
}

// Retain the same bytes we hash only when assembling an in-memory pack.
static bool hash_file(const std::filesystem::path &path, int64_t &size,
                      std::string &digest, std::string *content,
                      const PackCancel *cancel, struct archive *writer = nullptr,
                      int64_t limit = INT64_MAX) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return false;
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(),
                                                               EVP_MD_CTX_free);
  if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
    return false;
  char buffer[64 * 1024];
  int64_t total = 0;
  while (input) {
    if (pack_cancelled(cancel))
      return false;
    input.read(buffer, sizeof(buffer));
    const auto count = static_cast<size_t>(input.gcount());
    if (static_cast<int64_t>(count) > limit - total ||
        (writer && count && archive_write_data(writer, buffer, count) !=
                                static_cast<la_ssize_t>(count)) ||
        EVP_DigestUpdate(hash.get(), buffer, count) != 1)
      return false;
    if (content)
      content->append(buffer, count);
    total += static_cast<int64_t>(count);
  }
  if (input.bad() || !input.eof())
    return false;
  unsigned char bytes[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(hash.get(), bytes, &length) != 1 || length != 32)
    return false;
  static constexpr char hex[] = "0123456789abcdef";
  digest.resize(2 * length);
  for (unsigned int i = 0; i < length; ++i) {
    digest[2 * i]     = hex[bytes[i] >> 4];
    digest[2 * i + 1] = hex[bytes[i] & 15];
  }
  size = total;
  return true;
}

struct PayloadBudget {
  size_t remaining_files = kMaxArchiveEntries - 2;  // manifest and tree
  size_t remaining_bytes = kMaxArchiveTotalBytes;
};

static std::optional<ModSource>
collect_embedded(const std::filesystem::path &mods_dir, const std::string &folder,
                 const std::string &mod_id, const PackCancel *cancel,
                 std::vector<ArchiveFile> *payload, PayloadBudget &budget) {
  if (mods_dir.empty() || folder.empty())
    return std::nullopt;
  const std::filesystem::path root = mods_dir / native_path(folder);
  const auto files = scan_files(root);
  if (files.size() > budget.remaining_files)
    throw std::runtime_error("Too many embedded files in " + folder);
  budget.remaining_files -= files.size();
  ModSourceEmbedded s;
  s.root = mod_id;
  report_detail(cancel, static_cast<int>(files.size()));
  for (const auto &rel : files) {
    if (pack_cancelled(cancel))
      return std::nullopt;
    report_detail_step(cancel);
    if (is_manager_metadata(rel))
      continue;
    ModSourceEmbedded::File f;
    std::string content;
    if (!hash_file(root / native_path(rel), f.size, f.sha256, payload ? &content : nullptr,
                   cancel, nullptr, std::min(kMaxArchiveFileBytes, budget.remaining_bytes))) {
      if (pack_cancelled(cancel))
        return std::nullopt;
      throw std::runtime_error("Unreadable or oversized embedded file: " + rel);
    }
    budget.remaining_bytes -= static_cast<size_t>(f.size);
    if (payload)
      payload->push_back({root_prefix(s) + rel, std::move(content)});
    f.path = rel;
    s.files.push_back(std::move(f));
  }
  if (s.files.empty() || pack_cancelled(cancel))
    return std::nullopt;
  return ModSource{std::move(s)};
}

std::optional<ModSource> resolve_embedded_source(const std::filesystem::path &mods_dir,
                                                 const std::string &folder,
                                                 const PackCancel *cancel) {
  try {
    PayloadBudget budget;
    return collect_embedded(mods_dir, folder, mod_slug(folder), cancel, nullptr, budget);
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

static std::optional<ModSource>
collect_source(const ModMeta &meta, const std::filesystem::path &mods_dir,
               const std::string &folder, const std::string &mod_id,
               const std::string &game_id, uint32_t steam_appid, const PackOptions &options,
               const PackCancel *cancel, std::vector<ArchiveFile> *payload,
               PayloadBudget *shared_budget = nullptr) {
  if (options.embed_folders.count(folder)) {
    PayloadBudget local;
    auto embedded = collect_embedded(mods_dir, folder, mod_id, cancel, payload,
                                     shared_budget ? *shared_budget : local);
    if (!embedded && !pack_cancelled(cancel))
      throw std::runtime_error("Cannot bundle folder: " + folder);
    return embedded;
  }
  return resolve_mod_source(meta, game_id, steam_appid);
}

std::optional<ModSource>
resolve_for_export(const ModMeta &meta, const std::filesystem::path &mods_dir,
                   const std::string &folder, const std::string &game_id,
                   uint32_t steam_appid, const PackOptions &options,
                   const PackCancel *cancel) {
  return collect_source(meta, mods_dir, folder, mod_slug(folder), game_id, steam_appid,
                        options, cancel, nullptr);
}

// ---------------------------------------------------------------------------
// Download identity (what an "exact" pin needs)
// ---------------------------------------------------------------------------

DownloadIdentity read_download_identity(const ModMeta &meta) {
  DownloadIdentity id;
  // InstallStage stamps these under the provider's own section on every
  // download install, so an exact pin is backed by the bytes that were
  // actually fetched.
  static const char *kSections[] = {"GameModManager", "Nexusmods", "General"};
  id.version                     = meta.version();
  id.file_name                   = first_of(
      meta, {{"General", "installationFile"}, {"General", "installationfile"}});
  for (const char *section : kSections) {
    if (id.file_size == 0) {
      const std::string size = first_of(
          meta,
          {{section, "download_size"}, {section, "filesize"}, {section, "fileSize"}});
      if (!size.empty()) {
        bool ok        = false;
        int64_t parsed = parse_int64(size, ok);
        if (ok)
          id.file_size = parsed;
      }
    }
    if (id.sha256.empty()) {
      const std::string hash =
          first_of(meta, {{section, "download_sha256"}, {section, "sha256"}});
      if (is_hex64(hash))
        id.sha256 = lower(hash);
    }
  }
  return id;
}

DownloadIdentity resolve_download_identity(const ModMeta &meta,
                                           const std::filesystem::path &downloads_dir) {
  DownloadIdentity id = read_download_identity(meta);
  if (id.file_size > 0 && !id.sha256.empty())
    return id;
  // Installed before the identity was recorded: the archive is usually still
  // in the instance's downloads folder, so hash it now.
  namespace fs = std::filesystem;
  if (downloads_dir.empty() || id.file_name.empty() ||
      id.file_name.find_first_of("\\:") != std::string::npos ||
      id.file_name.find('\0') != std::string::npos)
    return id;
  const fs::path name(id.file_name);
  if (name.has_root_path() || std::find(name.begin(), name.end(), "..") != name.end())
    return id;

  std::error_code ec;
  const auto root = fs::canonical(downloads_dir, ec);
  if (ec)
    return id;
  const auto archive = fs::canonical(root / name, ec);
  if (ec)
    return id;
  const auto relative = archive.lexically_relative(root);
  if (relative.empty() || *relative.begin() == ".." || !fs::is_regular_file(archive, ec))
    return id;

  int64_t size = 0;
  std::string digest;
  if (hash_file(archive, size, digest, nullptr, nullptr) && size > 0) {
    id.file_size = size;
    id.sha256    = std::move(digest);
  }
  return id;
}

// ---------------------------------------------------------------------------
// build_tree
// ---------------------------------------------------------------------------

using ExportedFolders = std::unordered_set<std::string>;

std::unordered_set<std::string> separator_folders(const InstanceSnapshot &snapshot) {
  std::unordered_set<std::string> separators;
  for (const auto &[folder, entry] : snapshot.mod_entries) {
    if (!entry.parent_separator.empty())
      separators.insert(entry.parent_separator);
    if (folder.ends_with("_separator") || !entry.separator_color.empty() || entry.collapsed)
      separators.insert(folder);
  }
  return separators;
}

static void validate_layout(const InstanceSnapshot &snapshot) {
  std::unordered_set<std::string> done;
  for (const auto &[folder, entry] : snapshot.mod_entries) {
    if (!valid_archive_path(folder) || folder.find('/') != std::string::npos)
      throw std::runtime_error("Invalid mod folder: " + folder);
    std::unordered_set<std::string> chain;
    auto current = snapshot.mod_entries.find(folder);
    while (current != snapshot.mod_entries.end() && !done.count(current->first)) {
      if (!chain.insert(current->first).second)
        throw std::runtime_error("Separator cycle at " + current->first);
      current = snapshot.mod_entries.find(current->second.parent_separator);
    }
    done.insert(chain.begin(), chain.end());
  }
}

// Standalone layout builders have no mod entries to reuse.
static ExportedFolders resolve_folders(const InstanceSnapshot &snapshot,
                                       const std::filesystem::path &mods_dir,
                                       const PackOptions &options, PackStage stage,
                                       const PackCancel *cancel) {
  const auto separators = separator_folders(snapshot);

  // Which non-separator folders survive export (resolvable source)?
  std::unordered_set<std::string> exported;
  const int resolvable = static_cast<int>(std::count_if(
      snapshot.mod_entries.begin(), snapshot.mod_entries.end(),
      [&](const auto &row) { return !separators.count(row.first); }));
  report_stage(cancel, stage, resolvable);
  if (mods_dir.empty()) {
    for (const auto &[folder, _] : snapshot.mod_entries) {
      if (!separators.count(folder))
        exported.insert(folder);
    }
  } else {
    const auto slugs = slug_all(snapshot.mod_entries);
    for (const auto &[folder, _] : snapshot.mod_entries) {
      if (separators.count(folder))
        continue;
      if (pack_cancelled(cancel))
        break;
      report_step(cancel, folder);
      ModMeta meta = ModMeta::load(mods_dir, folder);
      if (collect_source(meta, mods_dir, folder, slugs.at(folder), snapshot.game_id,
                         snapshot.steam_appid, options, cancel, nullptr))
        exported.insert(folder);
    }
  }
  return exported;
}

static TreeRoot tree_from_folders(const InstanceSnapshot &snapshot,
                                  const ExportedFolders &exported) {
  const auto separators = separator_folders(snapshot);

  auto slugs = slug_all(snapshot.mod_entries);

  // Children lookup: parent folder -> member folders, sorted by position.
  std::unordered_map<std::string, std::vector<std::string>> children;
  std::vector<std::string> top_level;
  for (const auto &[folder, entry] : snapshot.mod_entries) {
    if (separators.count(folder))
      continue;  // separators handled below
    if (!exported.count(folder))
      continue;
    if (!entry.parent_separator.empty() && separators.count(entry.parent_separator)) {
      children[entry.parent_separator].push_back(folder);
    } else {
      top_level.push_back(folder);
    }
  }
  auto by_pos = [&](const std::string &a, const std::string &b) {
    int32_t pa = sort_pos(snapshot.mod_entries.at(a).list_position);
    int32_t pb = sort_pos(snapshot.mod_entries.at(b).list_position);
    return pa != pb ? pa < pb : a < b;
  };
  for (auto &[_, v] : children)
    std::sort(v.begin(), v.end(), by_pos);
  std::sort(top_level.begin(), top_level.end(), by_pos);

  // Separator folders sorted by their own position.
  std::vector<std::string> sep_folders(separators.begin(), separators.end());
  std::sort(sep_folders.begin(), sep_folders.end(),
            [&](const std::string &a, const std::string &b) {
              auto it_a  = snapshot.mod_entries.find(a);
              auto it_b  = snapshot.mod_entries.find(b);
              int32_t pa = it_a == snapshot.mod_entries.end()
                               ? INT32_MAX
                               : sort_pos(it_a->second.list_position);
              int32_t pb = it_b == snapshot.mod_entries.end()
                               ? INT32_MAX
                               : sort_pos(it_b->second.list_position);
              return pa != pb ? pa < pb : a < b;
            });

  // Recursive builder: a separator node nests its child mods and any
  // separator whose parent_separator chains through it. Depth-first via
  // explicit parent links; separator-as-child-of-separator is supported
  // through the same children map (keyed on separator folders that are
  // themselves nested).
  std::function<TreeNode(const std::string &)> mod_node =
      [&](const std::string &folder) {
        const auto &e = snapshot.mod_entries.at(folder);
        return TreeNode{ModNode{slugs.at(folder), !e.hidden && !e.disabled}};
      };

  // Nested separators: a separator folder with a parent_separator that is
  // itself a known separator nests inside it; the rest are top-level.
  std::unordered_map<std::string, std::vector<std::string>> sep_children;
  std::vector<std::string> top_seps;
  for (const auto &s : sep_folders) {
    auto it = snapshot.mod_entries.find(s);
    std::string parent =
        it == snapshot.mod_entries.end() ? "" : it->second.parent_separator;
    if (!parent.empty() && separators.count(parent) && parent != s) {
      sep_children[parent].push_back(s);
    } else {
      top_seps.push_back(s);
    }
  }

  std::function<TreeNode(const std::string &)> sep_node =
      [&](const std::string &sep) -> TreeNode {
    SeparatorNode node;
    node.name      = sep;
    auto it        = snapshot.mod_entries.find(sep);
    node.collapsed = it != snapshot.mod_entries.end() && it->second.collapsed;
    node.color     = it != snapshot.mod_entries.end() ? it->second.separator_color : "";
    auto mit       = children.find(sep);
    if (mit != children.end()) {
      for (const auto &m : mit->second)
        node.children.push_back(mod_node(m));
    }
    auto sit = sep_children.find(sep);
    if (sit != sep_children.end()) {
      // Merge nested separators into position order with mods by
      // list_position (both lists already sorted; merge here).
      // ponytail: append after mods - order within a separator beyond
      // mod priority is cosmetic.
      for (const auto &s : sit->second)
        node.children.push_back(sep_node(s));
    }
    return TreeNode{node};
  };

  TreeRoot root;
  // Merge top-level mods and separators by list_position.
  struct Item {
    int32_t pos = 0;
    std::string name;
    bool is_sep = false;
  };
  std::vector<Item> items;
  for (const auto &m : top_level) {
    items.push_back({sort_pos(snapshot.mod_entries.at(m).list_position), m, false});
  }
  for (const auto &s : top_seps) {
    auto it = snapshot.mod_entries.find(s);
    items.push_back({it == snapshot.mod_entries.end()
                         ? INT32_MAX
                         : sort_pos(it->second.list_position),
                     s, true});
  }
  std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
    return a.pos != b.pos ? a.pos < b.pos : a.name < b.name;
  });
  for (const auto &item : items) {
    root.nodes.push_back(item.is_sep ? sep_node(item.name) : mod_node(item.name));
  }
  return root;
}

TreeRoot build_tree(const InstanceSnapshot &snapshot,
                    const std::filesystem::path &mods_dir, const PackCancel *cancel) {
  PackOptions options;
  return build_tree(snapshot, mods_dir, options, cancel);
}

TreeRoot build_tree(const InstanceSnapshot &snapshot,
                    const std::filesystem::path &mods_dir, const PackOptions &options,
                    const PackCancel *cancel) {
  validate_layout(snapshot);
  return tree_from_folders(snapshot, resolve_folders(snapshot, mods_dir, options,
                                                      PackStage::Tree, cancel));
}

// ---------------------------------------------------------------------------
// build_manifest
// ---------------------------------------------------------------------------

Manifest build_manifest(const InstanceSnapshot &snapshot, const PackOptions &options) {
  Manifest m;
  m.gmmpack_schema = "1.0.0";
  // Stable pack identity: reuse the instance's modpack_id so re-exports of
  // the same instance keep one id; fresh UUID v4 only for instances that
  // have never been assigned one. Revision bumps monotonically from the
  // instance's last exported revision.
  m.id = snapshot.modpack_id.empty() ? engine::generate_uuid_v4() : snapshot.modpack_id;
  if (snapshot.modpack_revision < 0 || snapshot.modpack_revision >= INT32_MAX)
    throw std::runtime_error("Invalid pack revision");
  m.revision = static_cast<int>(snapshot.modpack_revision + 1);
  m.info.name =
      snapshot.display_name.empty() ? "Exported Modpack" : snapshot.display_name;
  m.info.author      = options.author.empty() ? "Unknown" : options.author;
  m.info.description = options.description;
  m.info.gmm_game_id = snapshot.game_id.empty() ? "unknown" : snapshot.game_id;
  m.info.homepage    = options.homepage;
  m.info.created_at  = utc_now_iso8601();
  m.info.updated_at  = m.info.created_at;
  // Per-instance settings from snapshot (default-profile settings: the
  // three flags come from profiles[0], the strategy from the snapshot).
  auto &prof                         = snapshot.profiles;
  m.instance_settings.local_saves    = !prof.empty() && prof[0].local_saves;
  m.instance_settings.local_settings = !prof.empty() && prof[0].local_settings;
  m.instance_settings.auto_archive_invalidation =
      !prof.empty() && prof[0].auto_archive_invalidation;
  m.instance_settings.deploy_strategy = snapshot.deploy_strategy;

  // Load-order hint: the default profile's resolved plugin list. LOOT is what
  // turns it into a final order, so declare it as a tool the pack needs.
  if (!snapshot.profiles.empty()) {
    m.load_order.plugin_hint = snapshot.profiles.front().load_order;
  }
  if (!m.load_order.plugin_hint.empty()) {
    ManifestTool loot;
    loot.id       = "loot";
    loot.name     = "LOOT";
    loot.homepage = "https://loot.github.io";
    m.tools.push_back(std::move(loot));
  }

  // Platform: the instance's Proton runner is the one per-OS setting an
  // instance actually knows. GMM tries the pin and falls back when that
  // build is not installed locally (the pin is advisory).
  if (!snapshot.proton_runner.empty()) {
    PlatformOverride linux_override;
    linux_override.proton_version_pin = snapshot.proton_runner;
    m.platform.linux_plat    = std::move(linux_override);
  }

  m.choice_groups = options.choice_groups;
  return m;
}

// ---------------------------------------------------------------------------
// build_mod_entries
// ---------------------------------------------------------------------------

static std::vector<ModEntry>
collect_mod_entries(const InstanceSnapshot &snapshot, const std::filesystem::path &mods_dir,
                    const PackOptions &options, const PackCancel *cancel,
                    std::vector<ArchiveFile> *payload) {
  auto slugs = slug_all(snapshot.mod_entries);

  const auto separators = separator_folders(snapshot);

  struct Row {
    int32_t pos = 0;
    std::string folder;
  };
  std::vector<Row> rows;
  for (const auto &[folder, entry] : snapshot.mod_entries) {
    if (separators.count(folder))
      continue;
    rows.push_back({sort_pos(entry.list_position), folder});
  }
  std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
    return a.pos != b.pos ? a.pos < b.pos : a.folder < b.folder;
  });

  // Does this source have everything updatePolicy "exact" requires? Providers
  // differ: Nexus pins fileId + version + size + hash, the browser-only ones
  // version + hash.
  auto pin_is_complete = [](const ModSource &source) {
    return std::visit(
        [](const auto &s) {
          using T = std::decay_t<decltype(s)>;
          if constexpr (std::is_same_v<T, ModSourceEmbedded> ||
                        std::is_same_v<T, ModSourceSteamWorkshop>) {
            return false;
          } else if constexpr (std::is_same_v<T, ModSourceNexus>) {
            return s.file_id.has_value() && s.version.has_value() &&
                   s.file_size.has_value() && s.sha256.has_value();
          } else {
            return s.version.has_value() && s.sha256.has_value();
          }
        },
        source);
  };

  std::vector<ModEntry> out;
  PayloadBudget budget;
  report_stage(cancel, PackStage::Sources, static_cast<int>(rows.size()));
  for (const auto &row : rows) {
    if (pack_cancelled(cancel))
      break;
    report_step(cancel, row.folder);
    ModMeta meta = ModMeta::load(mods_dir, row.folder);
    const auto &mod_id = slugs.at(row.folder);
    auto source = collect_source(meta, mods_dir, row.folder, mod_id, snapshot.game_id,
                                 snapshot.steam_appid, options, cancel, payload, &budget);
    if (!source) {
      if (pack_cancelled(cancel))
        break;
      const auto message = row.folder + (meta.source_type() == "direct"
                                             ? ": unsafe or invalid direct URL"
                                             : ": mod could not be resolved or bundled");
      if (options.categories.count(row.folder))
        throw std::runtime_error(message);
      warn(options, "Omitted " + message);
      continue;
    }
    const auto policy = options.update_policies.find(row.folder);
    if (policy != options.update_policies.end() && policy->second == "exact" &&
        !std::holds_alternative<ModSourceEmbedded>(*source) &&
        !std::holds_alternative<ModSourceSteamWorkshop>(*source) &&
        !pin_is_complete(*source)) {
      // User asked to pin this mod. Steam workshop resolution is
      // client-subscription based and an embedded mod carries its bytes in the
      // pack, so exact is meaningless for both - they keep "latest". For the
      // rest, fill the pin from the download's recorded identity and claim
      // "exact" only once every field the schema requires under it is there: an
      // unbacked pin is a pack GMM refuses to reopen.
      const DownloadIdentity id =
          resolve_download_identity(meta, options.downloads_dir);
      ModSource candidate = *source;
      std::visit(
          [&](auto &s) {
            using T = std::decay_t<decltype(s)>;
            if constexpr (std::is_same_v<T, ModSourceNexus>) {
              // Missing download metadata has no size constraint.
              if (id.file_size > 0)
                s.file_size = id.file_size;
              else
                s.file_size.reset();
              if (!id.sha256.empty())
                s.sha256 = id.sha256;
              if (!id.version.empty())
                s.version = id.version;
            } else if constexpr (!std::is_same_v<T, ModSourceSteamWorkshop> &&
                                 !std::is_same_v<T, ModSourceEmbedded>) {
              if (!id.sha256.empty())
                s.sha256 = id.sha256;
              if (!id.version.empty())
                s.version = id.version;
            }
          },
          candidate);
      if (pin_is_complete(candidate)) {
        std::visit(
            [](auto &s) {
              s.update_policy = "exact";
            },
            candidate);
        *source = std::move(candidate);
      }
    }
    ModEntry e;
    e.id       = mod_id;
    e.name     = row.folder;
    e.category = category_for(options.categories.count(row.folder)
                                  ? options.categories.at(row.folder)
                                  : std::string{});
    e.phase    = phase_for(e.category);
    e.source   = std::move(*source);
    out.push_back(std::move(e));
  }
  return out;
}

std::vector<ModEntry> build_mod_entries(const InstanceSnapshot &snapshot,
                                        const std::filesystem::path &mods_dir,
                                        const PackOptions &options,
                                        const PackCancel *cancel) {
  return collect_mod_entries(snapshot, mods_dir, options, cancel, nullptr);
}

// ---------------------------------------------------------------------------
// build_executables
// ---------------------------------------------------------------------------

bool is_setup_executable(const std::string &relative_path) {
  const std::string base =
      lower(std::filesystem::path(relative_path).filename().string());
  return setup_executable_name(base);
}

static std::vector<ExecutableEntry>
executables_from_folders(const InstanceSnapshot &snapshot, const ExportedFolders &exported,
                         const std::filesystem::path &mods_dir, const PackOptions &options) {
  auto slugs = slug_all(snapshot.mod_entries);

  std::vector<ExecutableEntry> out;
  // Rules refer to mods and executables in one shared ID space.
  std::unordered_set<std::string> used;
  for (const auto &[folder, id] : slugs)
    if (exported.count(folder))
      used.insert(id);
  for (size_t index = 0; index < snapshot.executables.size(); ++index) {
    const auto &exec = snapshot.executables[index];
    if (exec.path.empty())
      continue;
    if (exec.mod.empty())
      continue;  // game-root exe: no source mod
    auto it = slugs.find(exec.mod);
    if (it == slugs.end() || !exported.count(exec.mod)) {
      warn(options, exec.mod + ": omitted executable because its mod is not exported");
      continue;
    }

    auto portable = [&](std::string value) {
      std::replace(value.begin(), value.end(), '\\', '/');
      auto path = native_path(value);
      if (path.is_absolute() && !mods_dir.empty())
        path = path.lexically_relative(mods_dir / native_path(exec.mod));
      path = path.lexically_normal();
      if (!path.empty() && !path.has_filename())
        path = path.parent_path();
      const auto rel = utf8_path(path);
      return valid_archive_path(rel) ? rel : std::string{};
    };
    ExecutableEntry e;
    e.relative_path = portable(exec.path);
    if (e.relative_path.empty()) {
      warn(options, exec.mod + ": omitted executable outside the mod folder");
      continue;
    }
    const auto base = utf8_path(native_path(e.relative_path).stem());
    e.id = unique_slug(!exec.title.empty() ? exec.title : base, used);
    e.source_mod_id = it->second;
    e.arguments = split_launch_arguments(exec.args);
    if (auto selection = options.selected_env.find(index);
        selection != options.selected_env.end()) {
      for (size_t i = 0; i < exec.env.size(); ++i) {
        if (!selection->second.count(i))
          continue;
        const auto &kv = exec.env[i];
        const auto eq = kv.find('=');
        if (eq != std::string::npos && eq != 0)
          e.env_vars[kv.substr(0, eq)] = kv.substr(eq + 1);
      }
    }
    e.working_dir = portable(exec.cwd);
    if (!exec.cwd.empty() && e.working_dir.empty())
      warn(options, exec.mod + ": omitted nonportable working directory");
    e.role = options.setup_executables.count(index) ? "setup" : "launcher";
    e.auto_run               = e.role == "setup";
    e.rerun_on_modset_change = e.role == "setup";
    out.push_back(std::move(e));
  }
  return out;
}

std::vector<ExecutableEntry> build_executables(const InstanceSnapshot &snapshot,
                                               const std::filesystem::path &mods_dir,
                                               const PackCancel *cancel) {
  PackOptions options;
  return build_executables(snapshot, mods_dir, options, cancel);
}

std::vector<ExecutableEntry> build_executables(const InstanceSnapshot &snapshot,
                                               const std::filesystem::path &mods_dir,
                                               const PackOptions &options,
                                               const PackCancel *cancel) {
  return executables_from_folders(
      snapshot, resolve_folders(snapshot, mods_dir, options, PackStage::Executables, cancel),
      mods_dir, options);
}

// ---------------------------------------------------------------------------
// build_ini_entries
// ---------------------------------------------------------------------------

static std::vector<IniEntry> collect_ini_entries(const std::filesystem::path &mods_dir,
                                                 const std::vector<ModEntry> &mods,
                                                 const PackCancel *cancel,
                                                 const PackOptions *options) {
  std::unordered_set<std::string> used;
  if (mods_dir.empty())
    return {};

  // INI files are consolidated per target file: every mod's recommended
  // settings for Skyrim.ini land in one ini/Skyrim.ini.json, each as its own
  // named tweak, so a mod can be removed later without touching the others.
  struct Pending {
    std::string tweak_id;
    std::string name;
    std::string content;
    std::string source_mod_id;
  };
  std::map<std::string, std::vector<Pending>> by_target;  // lowercased target
  std::map<std::string, std::string> target_display;      // first-seen casing

  for (const auto &mod : mods) {
    if (mod.id.empty())
      continue;
    if (pack_cancelled(cancel))
      return {};
    report_step(cancel, mod.name);
    // Only the exported mods have a folder on disk under a known name; the
    // mod entry's name is the folder name.
    const std::filesystem::path mod_root = mods_dir / native_path(mod.name);
    for (const auto &rel : scan_files(mod_root)) {
      if (is_manager_metadata(rel))
        continue;
      if (!archive_path_key(rel).ends_with(".ini"))
        continue;
      const auto key = mod.name + "/" + rel;
      if (!modpack::valid_ini_target(rel)) {
        if (options)
          warn(*options, key + ": not a portable profile INI filename");
        continue;
      }
      std::string text;
      if (!read_file(mod_root / native_path(rel), text)) {
        if (options)
          warn(*options, key + ": cannot read portable INI");
        throw std::runtime_error("Cannot read INI: " + key);
      }
      // Round-trip through the one INI grammar: the tweak content is re-emitted
      // canonical, so what import parses back is what export validated.
      std::string error;
      std::vector<std::string> warnings;
      const auto edits = modpack::parse_ini_content(text, &error, &warnings);
      if (!warnings.empty()) {
        if (options)
          warn(*options, key + ": " + warnings.front());
        continue;
      }
      if (!edits || edits->empty()) {
        if (options)
          warn(*options, key + ": " + (edits ? "no INI settings" : error));
        continue;
      }
      if (options) {
        if (options->report)
          options->report->ini_candidates.push_back(key);
        if (!options->selected_ini.count(key))
          continue;
      }
      std::string canonical;
      std::string section;
      for (const auto &edit : *edits) {
        if (edit.section != section) {
          section = edit.section;
          canonical += "\n[" + section + "]\n";
        }
        canonical += edit.key + "=" + edit.value + "\n";
      }
      const auto stem = utf8_path(native_path(rel).replace_extension());
      auto id = unique_slug(mod.id + "-" + stem, used);
      by_target[lower(rel)].push_back(Pending{std::move(id),
                                              mod.name + " settings (" + rel + ")",
                                              std::move(canonical), mod.id});
      target_display.emplace(lower(rel), rel);
    }
  }

  std::vector<IniEntry> out;
  for (auto &[target, tweaks] : by_target) {
    IniEntry entry;
    entry.target_file = target_display.at(target);
    for (auto &tweak : tweaks) {
      IniTweak t;
      t.id                = tweak.tweak_id;
      t.name              = tweak.name;
      t.status            = "recommended";  // the user's pick, not pack-critical
      t.enabled           = false;
      t.content           = std::move(tweak.content);
      t.source_mod_id     = tweak.source_mod_id;
      t.has_source_mod_id = true;
      entry.tweaks.push_back(std::move(t));
    }
    out.push_back(std::move(entry));
  }
  return out;
}

std::vector<IniEntry> build_ini_entries(const std::filesystem::path &mods_dir,
                                        const std::vector<ModEntry> &mods,
                                        const PackCancel *cancel) {
  return collect_ini_entries(mods_dir, mods, cancel, nullptr);
}

// ---------------------------------------------------------------------------
// build_patches
// ---------------------------------------------------------------------------

// A pack should not carry a base64 diff of a game-sized asset.
static constexpr int64_t kMaxPatchFileBytes = 8 * 1024 * 1024;

static std::vector<PatchEntry> collect_patches(
    const InstanceSnapshot &snapshot, const std::filesystem::path &mods_dir,
    const std::vector<ModEntry> &mods, const PackCancel *cancel,
    std::optional<bool> conflict_reversed, const PackOptions *options) {
  if (!conflict_reversed.has_value() || mods_dir.empty() || mods.size() < 2)
    return {};

  // Only embedded sources pin individual installed files. A download hash
  // identifies an archive, not the bytes installed by an upstream installer.
  if (std::none_of(mods.begin(), mods.end(), [](const ModEntry &mod) {
        return std::holds_alternative<ModSourceEmbedded>(mod.source);
      }))
    return {};

  struct Owner {
    const ModEntry *mod;
    const ModSourceEmbedded::File *pin;
    int32_t pos;
  };
  std::map<std::string, std::vector<Owner>> by_path;
  report_stage(cancel, PackStage::Patches, static_cast<int>(mods.size()));
  for (const auto &mod : mods) {
    if (pack_cancelled(cancel))
      return {};
    report_step(cancel, mod.name);
    const auto it = snapshot.mod_entries.find(mod.name);
    if (it != snapshot.mod_entries.end() && (it->second.hidden || it->second.disabled))
      continue;
    const int32_t pos =
        it == snapshot.mod_entries.end() ? -1 : it->second.list_position;
    // Keep ineligible owners in the priority order. Never promote a later
    // file to base just because the winning file cannot be patched.
    if (const auto *src = std::get_if<ModSourceEmbedded>(&mod.source)) {
      for (const auto &file : src->files) {
        if (!is_manager_metadata(file.path))
          by_path[file.path].push_back({&mod, &file, pos});
      }
    } else {
      for (const auto &rel : scan_files(mods_dir / native_path(mod.name))) {
        if (!is_manager_metadata(rel))
          by_path[rel].push_back({&mod, nullptr, pos});
      }
    }
  }

  auto read_candidate = [](const std::filesystem::path &file, std::string &bytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (ec || size == 0 || size > static_cast<uintmax_t>(kMaxPatchFileBytes))
      return false;
    std::ifstream in(file, std::ios::binary);
    bytes.resize(static_cast<size_t>(size));
    return in.read(bytes.data(), static_cast<std::streamsize>(size)) &&
           in.peek() == std::char_traits<char>::eof() && !in.bad();
  };

  std::map<std::string, std::vector<PatchEntry>> by_mod;
  int colliding = 0;
  int omitted_unbundled = 0;
  for (const auto &entry : by_path) {
    if (entry.second.size() >= 2)
      ++colliding;
  }
  report_stage(cancel, PackStage::Patches, colliding);
  for (auto &[rel, owners] : by_path) {
    if (owners.size() < 2)
      continue;
    if (pack_cancelled(cancel))
      return {};
    report_step(cancel, rel);
    // A reversible diff can disclose either input. Check every possible
    // replacement before reading any bytes, including for a bundled winner.
    const bool is_ini = archive_path_key(rel).ends_with(".ini");
    if (is_ini &&
        std::any_of(owners.begin(), owners.end(), [&](const Owner &owner) {
          return !options || !options->selected_ini.count(owner.mod->name + "/" + rel);
        })) {
      if (options)
        warn(*options, rel + ": omitted INI patch because not all sources were selected");
      continue;
    }
    // An unset priority or tied winner cannot identify a reliable base.
    if (std::any_of(owners.begin(), owners.end(), [](const Owner &o) {
          return o.pos < 0;
        }))
      continue;
    std::sort(owners.begin(), owners.end(), [&](const Owner &a, const Owner &b) {
      return *conflict_reversed ? a.pos < b.pos : a.pos > b.pos;
    });
    const auto &winner = owners.front();
    if (winner.pos == owners[1].pos || !winner.pin)
      continue;
    // Provider selection only authorizes a download reference. Only INIs
    // have a separate per-file opt-in for sharing unbundled local bytes.
    if (!is_ini && std::any_of(owners.begin(), owners.end(), [](const Owner &owner) {
          return !owner.pin;
        })) {
      ++omitted_unbundled;
      continue;
    }
    std::string base;
    if (!read_candidate(mods_dir / native_path(winner.mod->name) / native_path(rel), base) ||
        winner.pin->size != static_cast<int64_t>(base.size()) ||
        winner.pin->sha256 != sha256_hex(base))
      continue;

    // Consent is per mod. Competing replacements of one target cannot be
    // represented as a chain: each would expect the original base.
    std::string replacement;
    for (size_t i = 1; i < owners.size(); ++i) {
      if (pack_cancelled(cancel))
        return {};
      std::string content;
      if (!read_candidate(mods_dir / native_path(owners[i].mod->name) / native_path(rel), content) ||
          (content != base && !replacement.empty() && content != replacement)) {
        replacement.clear();
        break;
      }
      if (content != base && replacement.empty())
        replacement = std::move(content);
    }
    if (replacement.empty())
      continue;

    std::vector<uint8_t> payload;
    std::string error;
    if (!bsdiff_create(reinterpret_cast<const uint8_t *>(base.data()), base.size(),
                       reinterpret_cast<const uint8_t *>(replacement.data()),
                       replacement.size(), payload, error))
      continue;
    std::vector<uint8_t> restored;
    if (!bsdiff_apply(reinterpret_cast<const uint8_t *>(base.data()), base.size(),
                      payload.data(), payload.size(), restored, error) ||
        restored.size() != replacement.size() ||
        !std::equal(restored.begin(), restored.end(),
                    reinterpret_cast<const uint8_t *>(replacement.data())))
      continue;
    PatchEntry p;
    p.mod_id           = winner.mod->id;
    p.target_path      = rel;
    p.base_file_sha256 = winner.pin->sha256;
    p.algorithm        = "bsdiff";
    p.payload_base64   = base64_encode(payload);
    by_mod[p.mod_id].push_back(std::move(p));
  }

  if (options && omitted_unbundled > 0)
    warn(*options, "Binary patches skipped to protect unbundled local files: " +
                       std::to_string(omitted_unbundled));

  // The importer and consent wizard sequence per mod, in target path order.
  // A numeric suffix in a bare mod id would be parsed as a sequence number.
  std::vector<PatchEntry> out;
  for (auto &[mod_id, entries] : by_mod) {
    const auto dash = mod_id.rfind('-');
    const bool numeric_suffix =
        dash != std::string::npos && dash + 1 < mod_id.size() &&
        mod_id.find_first_not_of("0123456789", dash + 1) == std::string::npos;
    for (size_t i = 0; i < entries.size(); ++i) {
      if (entries.size() > 1 || numeric_suffix)
        entries[i].sequence = static_cast<int>(i + 1);
      out.push_back(std::move(entries[i]));
    }
  }
  return out;
}

std::vector<PatchEntry> build_patches(const InstanceSnapshot &snapshot,
                                      const std::filesystem::path &mods_dir,
                                      const std::vector<ModEntry> &mods,
                                      const PackCancel *cancel,
                                      std::optional<bool> conflict_reversed) {
  return collect_patches(snapshot, mods_dir, mods, cancel, conflict_reversed, nullptr);
}

// ---------------------------------------------------------------------------
// JSON serializers (reverse of unpacker.cpp parse_*)
// ---------------------------------------------------------------------------

nlohmann::json serialize_mod_source(const ModSource &source) {
  return std::visit(
      [](const auto &s) -> nlohmann::json {
        using T = std::decay_t<decltype(s)>;
        nlohmann::json j;
        j["provider"]   = s.provider;
        j["resolution"] = s.resolution;
        if constexpr (std::is_same_v<T, ModSourceNexus>) {
          j["gameDomain"] = s.game_domain;
          j["modId"]      = s.mod_id;
          if (s.file_id)
            j["fileId"] = *s.file_id;
          if (s.version)
            j["version"] = *s.version;
          if (s.file_name)
            j["fileName"] = *s.file_name;
          if (s.file_size)
            j["fileSize"] = *s.file_size;
          if (s.sha256)
            j["sha256"] = *s.sha256;
          if (s.md5)
            j["md5"] = *s.md5;
          j["updatePolicy"] = s.update_policy;
        } else if constexpr (std::is_same_v<T, ModSourceLoversLab>) {
          std::visit(
              [&](const auto &id) {
                j["modId"] = id;
              },
              s.mod_id);
          j["sectionSlug"] = s.section_slug;
          if (s.version)
            j["version"] = *s.version;
          if (s.file_name)
            j["fileName"] = *s.file_name;
          if (s.sha256)
            j["sha256"] = *s.sha256;
          j["updatePolicy"] = s.update_policy;
        } else if constexpr (std::is_same_v<T, ModSourceModPub>) {
          std::visit(
              [&](const auto &id) {
                j["modId"] = id;
              },
              s.mod_id);
          if (s.version)
            j["version"] = *s.version;
          if (s.file_name)
            j["fileName"] = *s.file_name;
          if (s.sha256)
            j["sha256"] = *s.sha256;
          j["updatePolicy"] = s.update_policy;
        } else if constexpr (std::is_same_v<T, ModSourceSteamWorkshop>) {
          j["appId"]          = s.app_id;
          j["workshopItemId"] = s.workshop_item_id;
          if (s.version)
            j["version"] = *s.version;
          j["updatePolicy"] = s.update_policy;
        } else if constexpr (std::is_same_v<T, ModSourceDirect>) {
          if (public_direct_url(s.url))
            j["url"] = s.url;
          if (s.version)
            j["version"] = *s.version;
          if (s.file_name)
            j["fileName"] = *s.file_name;
          if (s.sha256)
            j["sha256"] = *s.sha256;
          j["updatePolicy"] = s.update_policy;
        } else if constexpr (std::is_same_v<T, ModSourceEmbedded>) {
          j["root"]      = s.root;
          j["fileCount"] = s.files.size();
          j["files"]     = nlohmann::json::array();
          for (const auto &f : s.files) {
            j["files"].push_back(
                {{"path", f.path}, {"size", f.size}, {"sha256", f.sha256}});
          }
          j["updatePolicy"] = s.update_policy;
        }
        return j;
      },
      source);
}

static std::string category_name(ModCategory c) {
  switch (c) {
  case ModCategory::Required:
    return "required";
  case ModCategory::Recommended:
    return "recommended";
  case ModCategory::Optional:
  default:
    return "optional";
  }
}

nlohmann::json serialize_mod_entry(const ModEntry &m) {
  nlohmann::json j;
  j["id"]       = m.id;
  j["name"]     = m.name;
  j["phase"]    = m.phase;
  j["category"] = category_name(m.category);
  j["source"]   = serialize_mod_source(m.source);
  if (m.installer_choices) {
    nlohmann::json ic;
    ic["type"]         = m.installer_choices->type;
    nlohmann::json sel = nlohmann::json::object();
    for (const auto &[k, v] : m.installer_choices->selections)
      sel[k] = v;
    ic["selections"]      = std::move(sel);
    j["installerChoices"] = std::move(ic);
  }
  return j;
}

// ini/<targetFile>.json - reverse of parse_ini_entry (ini_edit_parser.cpp).
nlohmann::json serialize_ini_entry(const IniEntry &entry) {
  nlohmann::json j;
  j["targetFile"] = entry.target_file;
  j["tweaks"]     = nlohmann::json::array();
  for (const auto &tweak : entry.tweaks) {
    j["tweaks"].push_back(
        {{"id", tweak.id},
         {"name", tweak.name},
         {"status", tweak.status},
         {"enabled", tweak.enabled},
         {"sourceModId", tweak.has_source_mod_id ? nlohmann::json(tweak.source_mod_id)
                                                 : nlohmann::json(nullptr)},
         {"content", tweak.content}});
  }
  std::string error;
  if (!modpack::parse_ini_document(j, &error))
    throw std::invalid_argument(error);
  return j;
}

// patches/<id>[-N].json - reverse of parse_patch_entry. The filename carries
// the same mod id and sequence, which import cross-checks.
nlohmann::json serialize_patch_entry(const PatchEntry &p) {
  nlohmann::json j;
  j["modId"] = p.mod_id;
  if (p.sequence)
    j["sequence"] = *p.sequence;
  j["targetPath"]     = p.target_path;
  j["baseFileSha256"] = p.base_file_sha256;
  j["algorithm"]      = p.algorithm;
  j["payloadBase64"]  = p.payload_base64;
  return j;
}

std::string patch_archive_path(const PatchEntry &p) {
  std::string name = "patches/" + p.mod_id;
  if (p.sequence)
    name += "-" + std::to_string(*p.sequence);
  return name + ".json";
}

nlohmann::json serialize_executable_entry(const ExecutableEntry &e) {
  nlohmann::json j;
  j["id"]           = e.id;
  j["sourceModId"]  = e.source_mod_id;
  j["relativePath"] = e.relative_path;
  j["role"]         = e.role;
  if (!e.arguments.empty())
    j["arguments"] = e.arguments;
  if (!e.env_vars.empty()) {
    nlohmann::json env = nlohmann::json::object();
    for (const auto &[k, v] : e.env_vars)
      env[k] = v;
    j["envVars"] = std::move(env);
  }
  if (!e.working_dir.empty())
    j["workingDir"] = e.working_dir;
  if (e.auto_run)
    j["autoRun"] = e.auto_run;
  if (e.rerun_on_modset_change)
    j["rerunOnModsetChange"] = e.rerun_on_modset_change;
  if (e.requires_virtual_fs_visible)
    j["requiresVirtualFsVisible"] = e.requires_virtual_fs_visible;
  return j;
}

nlohmann::json serialize_manifest(const Manifest &m) {
  nlohmann::json j;
  j["gmmpackSchema"] = m.gmmpack_schema;
  j["id"]            = m.id;
  j["revision"]      = m.revision;
  nlohmann::json info;
  info["name"]   = m.info.name;
  info["author"] = m.info.author;
  if (!m.info.description.empty())
    info["description"] = m.info.description;
  info["gmmGameId"] = m.info.gmm_game_id;
  if (!m.info.homepage.empty())
    info["homepage"] = m.info.homepage;
  info["createdAt"] = m.info.created_at;
  info["updatedAt"] = m.info.updated_at;
  j["info"]         = std::move(info);
  if (!m.tools.empty()) {
    j["tools"] = nlohmann::json::array();
    for (const auto &t : m.tools) {
      nlohmann::json tj;
      tj["id"]   = t.id;
      tj["name"] = t.name;
      if (!t.homepage.empty())
        tj["homepage"] = t.homepage;
      j["tools"].push_back(std::move(tj));
    }
  }
  auto ser_plat = [](const std::optional<PlatformOverride> &plat) {
    nlohmann::json pj;
    if (!plat->proton_version_pin.empty())
      pj["protonVersionPin"] = plat->proton_version_pin;
    if (plat->steam_overlay)
      pj["steamOverlay"] = *plat->steam_overlay;
    if (!plat->launch_options.empty())
      pj["launchOptions"] = plat->launch_options;
    if (!plat->prefix_files.empty()) {
      pj["prefixFiles"] = nlohmann::json::array();
      for (const auto &pf : plat->prefix_files) {
        pj["prefixFiles"].push_back(
            {{"path", pf.path}, {"sourceModId", pf.source_mod_id}});
      }
    }
    return pj;
  };
  if (m.platform.linux_plat || m.platform.macos || m.platform.windows) {
    nlohmann::json plat = nlohmann::json::object();
    if (m.platform.linux_plat)
      plat["linux"] = ser_plat(m.platform.linux_plat);
    if (m.platform.macos)
      plat["macos"] = ser_plat(m.platform.macos);
    if (m.platform.windows)
      plat["windows"] = ser_plat(m.platform.windows);
    j["platform"] = std::move(plat);
  }
  if (!m.rules.empty()) {
    j["rules"] = nlohmann::json::array();
    for (const auto &r : m.rules) {
      nlohmann::json rj;
      rj["type"] = r.type;
      rj["from"] = r.from;
      rj["to"]   = r.to;
      if (!r.note.empty())
        rj["note"] = r.note;
      j["rules"].push_back(std::move(rj));
    }
  }
  if (!m.load_order.plugin_hint.empty())
    j["loadOrder"] = {{"pluginHint", m.load_order.plugin_hint}};
  if (!m.choice_groups.empty()) {
    j["choiceGroups"] = nlohmann::json::array();
    for (const auto &cg : m.choice_groups) {
      j["choiceGroups"].push_back({{"id", cg.id},
                                   {"name", cg.name},
                                   {"mode", cg.mode},
                                   {"memberModIds", cg.member_mod_ids}});
    }
  }
  nlohmann::json fh = nlohmann::json::object();
  for (const auto &[path, hash] : m.archive.file_hashes)
    fh[path] = hash;
  j["archive"] = {{"fileHashes", std::move(fh)}};
  nlohmann::json is;
  is["localSaves"]                   = m.instance_settings.local_saves;
  is["localSettings"]                = m.instance_settings.local_settings;
  is["automaticArchiveInvalidation"] = m.instance_settings.auto_archive_invalidation;
  if (!m.instance_settings.deploy_strategy.empty())
    is["deployStrategy"] = m.instance_settings.deploy_strategy;
  j["instanceSettings"] = is;
  return j;
}

// ---------------------------------------------------------------------------
// build_gmmpack
// ---------------------------------------------------------------------------

static Gmmpack assemble_pack(const InstanceSnapshot &snapshot,
                      const std::filesystem::path &mods_dir, const PackOptions &options,
                      const PackCancel *cancel, bool retain_payload) {
  if (options.report)
    *options.report = {};
  validate_layout(snapshot);
  Gmmpack pack;
  pack.manifest = build_manifest(snapshot, options);
  std::vector<ArchiveFile> payload;
  pack.mods = collect_mod_entries(snapshot, mods_dir, options, cancel,
                                  retain_payload ? &payload : nullptr);
  ExportedFolders exported;
  if (mods_dir.empty()) {
    // Layout-only snapshots include every non-separator even without metadata.
    exported = resolve_folders(snapshot, mods_dir, options, PackStage::Executables, cancel);
  } else {
    for (const auto &mod : pack.mods)
      exported.insert(mod.name);
  }
  report_stage(cancel, PackStage::Executables, 0);
  pack.executables = executables_from_folders(snapshot, exported, mods_dir, options);
  pack.ini_edits   = collect_ini_entries(mods_dir, pack.mods, cancel, &options);
  pack.patches     = collect_patches(snapshot, mods_dir, pack.mods, cancel,
                                     options.conflict_reversed, &options);
  report_stage(cancel, PackStage::Tree, 0);
  pack.tree = tree_from_folders(snapshot, exported);
  // Rules need both sides built: an executable needs its source mod on disk
  // before it can run, and executable ids share the mod id-space for
  // before/after/requires (see the format spec's Executables section).
  for (const auto &exe : pack.executables) {
    ManifestRule rule;
    rule.type = "requires";
    rule.from = exe.id;
    rule.to   = exe.source_mod_id;
    pack.manifest.rules.push_back(std::move(rule));
  }
  if (!options.instructions.empty())
    pack.instructions = options.instructions;

  report_stage(cancel, PackStage::Payload, 0);
  pack.payload = std::move(payload);
  return pack;
}

// ---------------------------------------------------------------------------
// Keep filesystem and serialization exceptions inside the worker boundary.
Gmmpack build_gmmpack(const InstanceSnapshot &snapshot,
                      const std::filesystem::path &mods_dir, const PackOptions &options,
                      const PackCancel *cancel) {
  try {
    return assemble_pack(snapshot, mods_dir, options, cancel, !options.metadata_only);
  } catch (const std::exception &e) {
    Gmmpack failed;
    failed.build_error = e.what();
    return failed;
  }
}

// Archive writing
// ---------------------------------------------------------------------------

static bool start_entry(struct archive *writer, const std::string &path, int64_t size) {
  std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(
      archive_entry_new(), archive_entry_free);
  if (!entry)
    return false;
  archive_entry_set_pathname_utf8(entry.get(), path.c_str());
  archive_entry_set_size(entry.get(), size);
  archive_entry_set_filetype(entry.get(), AE_IFREG);
  archive_entry_set_perm(entry.get(), 0644);
  return archive_write_header(writer, entry.get()) == ARCHIVE_OK;
}

static la_ssize_t write_block(struct archive *, void *context, const void *data,
                              size_t size) {
  const auto &sink = *static_cast<const FileSink *>(context);
  return sink({static_cast<const char *>(data), size}) ? static_cast<la_ssize_t>(size)
                                                      : -1;
}

PackResult create_gmmpack(const InstanceSnapshot &snapshot,
                          const std::filesystem::path &mods_dir,
                          const PackOptions &options,
                          const std::filesystem::path &output_path) try {
  PackResult result;
  result.output_path = output_path;

  const auto *cancel = options.export_cancel.get();
  if (options.schema_dir.empty())
    throw std::runtime_error("Missing export schema directory");
  const auto schemas = load_schema_set(options.schema_dir);
  if (schemas.size() != 6)
    throw std::runtime_error("Incomplete export schema set");
  PackOptions build_options = options;
  if (!build_options.report)
    build_options.report = std::make_shared<PackReport>();
  auto pack = assemble_pack(snapshot, mods_dir, build_options, cancel, false);
  result.warnings = build_options.report->warnings;
  if (pack_cancelled(cancel))
    throw std::runtime_error("Export cancelled");

  ArchiveContents metadata;
  struct Payload {
    std::string path;
    std::filesystem::path source;
    const ModSourceEmbedded::File &pin;
  };
  std::vector<Payload> payload;
  std::unordered_set<std::string> names;
  size_t total = 0;
  auto reserve_entry = [&](const std::string &path, size_t size) {
    if (!valid_archive_path(path) || !names.insert(archive_path_key(path)).second)
      throw std::runtime_error("Invalid or conflicting archive path: " + path);
    if (names.size() > kMaxArchiveEntries || size > kMaxArchiveFileBytes ||
        size > kMaxArchiveTotalBytes - total)
      throw std::runtime_error("Archive resource limit exceeded at " + path);
    total += size;
  };
  auto add = [&](const std::string &path, std::string content) {
    reserve_entry(path, content.size());
    if (path != "manifest.json")
      pack.manifest.archive.file_hashes.emplace(path, "sha256:" + sha256_hex(content));
    metadata.path_index.emplace(path, metadata.files.size());
    metadata.files.push_back({path, std::move(content)});
  };
  for (const auto &mod : pack.mods) {
    if (const auto *src = std::get_if<ModSourceEmbedded>(&mod.source)) {
      ++result.embedded_mod_count;
      for (const auto &file : src->files) {
        const auto path = root_prefix(*src) + file.path;
        reserve_entry(path, static_cast<size_t>(file.size));
        pack.manifest.archive.file_hashes.emplace(path, "sha256:" + file.sha256);
        payload.push_back({path, mods_dir / native_path(mod.name) / native_path(file.path),
                           file});
      }
    }
    add("mods/" + mod.id + ".json", serialize_mod_entry(mod).dump(2));
  }
  for (const auto &exec : pack.executables) {
    add("executables/" + exec.id + ".json", serialize_executable_entry(exec).dump(2));
  }
  for (const auto &entry : pack.ini_edits) {
    add("ini/" + entry.target_file + ".json", serialize_ini_entry(entry).dump(2));
  }
  for (const auto &patch : pack.patches) {
    add(patch_archive_path(patch), serialize_patch_entry(patch).dump(2));
  }
  result.embedded_file_count = payload.size();
  add("tree.json", serialize_tree(pack.tree).dump(2));
  if (pack.instructions)
    add("instructions.md", *pack.instructions);
  {
    const auto manifest = serialize_manifest(pack.manifest);
    add("manifest.json", manifest.dump(2));
    auto diagnostics = validate_schemas(metadata, manifest, schemas);
    const Diagnostics refs = check_referential_integrity(pack);
    diagnostics.insert(diagnostics.end(), refs.begin(), refs.end());

    std::string first_error;
    for (const auto &d : diagnostics) {
      if (d.severity != Diagnostic::Severity::Error)
        continue;
      first_error = d.path.empty() ? d.message : d.path + ": " + d.message;
      break;
    }
    if (!first_error.empty()) {
      result.error = "the pack did not validate - " + first_error;
      return result;
    }
  }

  if (pack_cancelled(cancel))
    throw std::runtime_error("Export cancelled");
  const auto written = profile::safe_write_stream(output_path, [&](const FileSink &sink) {
    auto output = sink;
    std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(
        archive_write_new(), archive_write_free);
    auto *a = writer.get();
    if (!a || archive_write_set_format_zip(a) != ARCHIVE_OK ||
        archive_write_set_options(a, "zip:compression=deflate") != ARCHIVE_OK ||
        archive_write_set_bytes_in_last_block(a, 1) != ARCHIVE_OK ||
        archive_write_open(a, &output, nullptr, write_block, nullptr) != ARCHIVE_OK)
      return false;
    for (const auto &[path, content] : metadata.files) {
      if (pack_cancelled(cancel) || !start_entry(a, path, content.size()) ||
          (!content.empty() && archive_write_data(a, content.data(), content.size()) !=
                                   static_cast<la_ssize_t>(content.size())) ||
          archive_write_finish_entry(a) != ARCHIVE_OK)
        return false;
    }
    for (const auto &[path, source, pin] : payload) {
      int64_t size = 0;
      std::string digest;
      if (pack_cancelled(cancel) ||
          !std::filesystem::is_regular_file(std::filesystem::symlink_status(source)) ||
          !start_entry(a, path, pin.size) ||
          !hash_file(source, size, digest, nullptr, cancel, a, pin.size) ||
          size != pin.size || digest != pin.sha256 ||
          archive_write_finish_entry(a) != ARCHIVE_OK) {
        result.error = "Source changed or write failed: " + path;
        return false;
      }
    }
    return archive_write_close(a) == ARCHIVE_OK && !pack_cancelled(cancel);
  });
  result.ok = written != profile::SafeWriteResult::NotReplaced;
  if (!result.ok && (result.error.empty() || pack_cancelled(cancel)))
    result.error = pack_cancelled(cancel) ? "Export cancelled" : "Cannot write archive";
  if (written == profile::SafeWriteResult::ReplacedSyncFailed)
    result.error = "Archive replaced, but directory sync failed";
  return result;
} catch (const std::exception &error) {
  PackResult failure;
  failure.output_path = output_path;
  failure.error = error.what();
  return failure;
}

}  // namespace engine::gmmpack
