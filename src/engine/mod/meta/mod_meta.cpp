#include "engine/mod/meta/mod_meta.h"
#include "engine/profile/safe_write_file.h"

#include <vector>
#include <string_view>
#include <cctype>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace engine {

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

static std::string trim(std::string s) {
  auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return {};
  auto last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

// ---------------------------------------------------------------------------
// INI value escaping
// ---------------------------------------------------------------------------
//
// The INI format has no native way to embed a literal newline inside a value:
// any newline is a record separator, not part of the value. Raw Nexus / Steam
// descriptions are multi-line BBCode, so we MUST encode newlines when writing
// and decode them when reading, otherwise:
//   - serialize() injects a literal newline mid-value, breaking INI structure
//     (anything after the first newline is re-parsed as a new section header
//     / key-value / comment, silently corrupting subsequent data)
//   - On re-parse, the value is truncated at the first newline and the rest
//     leaks into other keys / sections. Nexus descriptions are typically
//     several paragraphs of BBCode, so almost every fetch would lose data.
//
// Convention: backslash-escape a small set of control characters. We use
// the same two-character sequences as JSON-ish strings:
//   '\n' (LF)   -> "\\n"
//   '\r' (CR)   -> "\\r"
//   '\\' (literal backslash) -> "\\\\"
// All other bytes are emitted verbatim. Order matters: encode the backslash
// FIRST so a value containing "\n" becomes "\\\\n" (one literal backslash
// followed by 'n'), not a real newline. This is intentionally minimal - we
// don't need to escape " or ' or anything else that the INI grammar accepts
// in values.
// QSettings' own encoding (MO2's separator colors). It is one line already, and
// has to stay byte for byte for MO2 and its plugins to read it back.
static bool is_qsettings_value(const std::string &v) {
  return v.starts_with("@Variant(") || v.starts_with("\"@Variant(");
}

static std::string ini_escape_value(const std::string &v) {
  if (is_qsettings_value(v))
    return v;
  std::string out;
  out.reserve(v.size());
  for (char c : v) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      out += c;
      break;
    }
  }
  return out;
}

static std::string ini_unescape_value(const std::string &v) {
  if (is_qsettings_value(v))
    return v;
  std::string out;
  out.reserve(v.size());
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == '\\' && i + 1 < v.size()) {
      char next = v[i + 1];
      switch (next) {
      case 'n':
        out += '\n';
        ++i;
        continue;
      case 'r':
        out += '\r';
        ++i;
        continue;
      case '\\':
        out += '\\';
        ++i;
        continue;
      default:
        break;  // unknown escape: keep the backslash
      }
    }
    out += v[i];
  }
  return out;
}

std::string ModMeta::color_from_ini(const std::string &value) {
  const auto start = value.find("@Variant(");
  if (start == std::string::npos)
    return value;
  // The QDataStream bytes of a QColor: u32 type, i8 spec, u16 alpha, red,
  // green, blue, pad.
  std::vector<unsigned char> bytes;
  const auto hex = [](char c) {
    return std::isxdigit(static_cast<unsigned char>(c)) != 0;
  };
  for (size_t i = start + 9; i < value.size() && bytes.size() < 15; ++i) {
    if (value[i] != '\\') {
      bytes.push_back(static_cast<unsigned char>(value[i]));
      continue;
    }
    // GMM once doubled the backslashes when it rewrote a meta.ini.
    while (i + 1 < value.size() && value[i + 1] == '\\')
      ++i;
    if (++i >= value.size())
      break;
    const char c = value[i];
    if (c == 'x') {
      unsigned byte = 0;
      while (i + 1 < value.size() && hex(value[i + 1]))
        byte = byte * 16 +
               static_cast<unsigned>(std::stoi(std::string(1, value[++i]), nullptr, 16));
      bytes.push_back(static_cast<unsigned char>(byte));
      continue;
    }
    static constexpr std::string_view codes = "0abfnrtv";
    static constexpr char values[] = {0, 7, 8, 12, 10, 13, 9, 11};
    const auto code = codes.find(c);
    bytes.push_back(static_cast<unsigned char>(
        code == std::string_view::npos ? c : values[code]));
  }
  // type 67 is QColor, spec 1 is RGB
  if (bytes.size() < 13 || bytes[3] != 67 || bytes[4] != 1)
    return {};
  char out[8];
  std::snprintf(out, sizeof out, "#%02x%02x%02x", bytes[7], bytes[9], bytes[11]);
  return out;
}

static std::string current_timestamp() {
  auto now = std::chrono::system_clock::now();
  auto tt  = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  gmtime_r(&tt, &tm);
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
  return buf;
}

// MO2 Nexus-specific fields that get moved from [General] to [Nexusmods]
static const std::unordered_set<std::string> kNexusFields = {
    "modid",
    "nexusfilestatus",
    "lastnexusquery",
    "lastnexusupdate",
    "nexuslastmodified",
    "nexuscategory",
    "nexusdescription",
};

// Fields we drop from MO2's [General] (engine-internal, no value to us)
static const std::unordered_set<std::string> kDropFields = {
    "gamename",
    "repository",
};

// ---------------------------------------------------------------------------
// Section management
// ---------------------------------------------------------------------------

static int section_index(
    const std::vector<
        std::pair<std::string, std::unordered_map<std::string, std::string>>> &sections,
    const std::string &name) {
  for (int i = 0; i < static_cast<int>(sections.size()); ++i) {
    if (sections[i].first == name)
      return i;
  }
  return -1;
}

// Ensure a section exists (return its index, create if needed at end)
static int ensure_section(
    std::vector<std::pair<std::string, std::unordered_map<std::string, std::string>>>
        &sections,
    const std::string &name) {
  int idx = section_index(sections, name);
  if (idx < 0) {
    idx = static_cast<int>(sections.size());
    sections.emplace_back(name, std::unordered_map<std::string, std::string>{});
  }
  return idx;
}

// ---------------------------------------------------------------------------
// ModMeta implementation
// ---------------------------------------------------------------------------

std::string ModMeta::get(const std::string &section, const std::string &key) const {
  int idx = section_index(sections_, section);
  if (idx < 0)
    return {};
  auto it = sections_[idx].second.find(key);
  if (it == sections_[idx].second.end())
    return {};
  return it->second;
}

void ModMeta::set(const std::string &section, const std::string &key,
                  const std::string &value) {
  int idx                    = ensure_section(sections_, section);
  sections_[idx].second[key] = value;
}

bool ModMeta::has_section(const std::string &section) const {
  return section_index(sections_, section) >= 0;
}

std::vector<std::string> ModMeta::sections() const {
  std::vector<std::string> out;
  out.reserve(sections_.size());
  for (const auto &[name, _] : sections_) {
    out.push_back(name);
  }
  return out;
}

std::vector<std::string> ModMeta::keys(const std::string &section) const {
  std::vector<std::string> out;
  int idx = section_index(sections_, section);
  if (idx < 0)
    return out;
  for (const auto &[k, _] : sections_[idx].second) {
    out.push_back(k);
  }
  return out;
}

// ---------------------------------------------------------------------------
// Serialize
// ---------------------------------------------------------------------------

std::string ModMeta::serialize() const {
  std::ostringstream out;
  bool first = true;
  for (const auto &[section, kv] : sections_) {
    if (!first)
      out << "\n";
    first = false;
    out << "[" << section << "]\n";
    for (const auto &[key, value] : kv) {
      // Escape control bytes that would otherwise corrupt the INI
      // structure. A raw '\n' would end the value mid-line, so the
      // parser re-reads the rest as a new section / key, silently
      // losing data. See ini_escape_value() above for the encoding.
      out << key << " = " << ini_escape_value(value) << "\n";
    }
  }
  return out.str();
}

// ---------------------------------------------------------------------------
// Parse INI
// ---------------------------------------------------------------------------

bool ModMeta::parse(const std::string &content) {
  sections_.clear();

  std::istringstream in(content);
  std::string line;
  std::string current_section;

  while (std::getline(in, line)) {
    auto trimmed_line = trim(line);
    if (trimmed_line.empty())
      continue;

    // Comment
    if (trimmed_line[0] == ';' || trimmed_line[0] == '#')
      continue;

    // Section header
    if (trimmed_line[0] == '[') {
      auto close = trimmed_line.find(']');
      if (close == std::string::npos)
        return false;  // malformed
      current_section = trim(trimmed_line.substr(1, close - 1));
      if (current_section.empty())
        return false;  // empty section name
      ensure_section(sections_, current_section);
      continue;
    }

    // Key-value
    auto eq = trimmed_line.find('=');
    if (eq == std::string::npos)
      continue;  // no '=' → skip

    if (current_section.empty())
      return false;  // value outside section

    auto key = trim(trimmed_line.substr(0, eq));
    auto val = trim(trimmed_line.substr(eq + 1));
    if (key.empty())
      continue;

    // Reverse the encode applied in serialize(): backslash-escaped
    // control bytes (\\n, \\r, \\\\) in the raw text become real
    // bytes here. Without this round-trip, every multi-line value
    // (e.g. raw Nexus / Steam BBCode descriptions) would come back
    // truncated at the first literal newline.
    val = ini_unescape_value(val);

    int idx                    = ensure_section(sections_, current_section);
    sections_[idx].second[key] = val;
  }

  return true;
}

// ---------------------------------------------------------------------------
// From MO2 import
// ---------------------------------------------------------------------------

ModMeta ModMeta::from_mo2_import(const std::string &content,
                                 const std::string &folder_name) {
  ModMeta raw;
  raw.parse(content);

  ModMeta meta;

  // Detect source. Workspace-fqf5: a meta.ini that says repository=Nexus
  // but carries modid=0 (or empty / unparsable) is MO2's "no Nexus id"
  // sentinel - NOT a real Nexus attribution. Tagging such a mod as nexus
  // would fabricate provenance the same way write_game_metadata used to.
  // Require a positive numeric modid before we believe the Nexus claim.
  std::string repository = raw.get("General", "repository");
  std::string raw_modid  = raw.get("General", "modid");
  long long modid_value  = 0;
  if (!raw_modid.empty()) {
    try {
      modid_value = std::stoll(raw_modid);
    } catch (...) {
      modid_value = 0;
    }
  }
  bool is_nexus = (repository == "Nexus") && (modid_value > 0);

  // Copy [General] fields, splitting Nexus-specific ones
  std::string source_type = "manual";
  std::string source_id;

  if (raw.has_section("General")) {
    // Determine key ordering: generic first, MO2-origin generic, then nexus fields
    // We copy non-nexus, non-dropped fields to our [General]
    for (const auto &[key, value] :
         raw.sections_[section_index(raw.sections_, "General")].second) {
      if (kDropFields.count(key))
        continue;

      if (is_nexus && kNexusFields.count(key)) {
        meta.set("Nexusmods", key, value);
        if (key == "modid") {
          meta.set("Nexusmods", "mod_id", value);  // alias for clarity
          source_id = value;
        }
        continue;
      }

      meta.set("General", key, value);
    }

    if (is_nexus) {
      source_type = "nexus";
      // Store the MO2 gamename for reference
      std::string gamename = raw.get("General", "gamename");
      if (!gamename.empty()) {
        meta.set("GameModManager", "mo2_gamename", gamename);
      }
    }
  }

  // Copy [installedFiles] into [Nexusmods] as installedFiles\key
  if (is_nexus && raw.has_section("installedFiles")) {
    for (const auto &[key, value] :
         raw.sections_[section_index(raw.sections_, "installedFiles")].second) {
      meta.set("Nexusmods", "installedFiles\\" + key, value);
      // Extract primary fileid from 1\fileid
      if (key == "1\\fileid" && source_id.empty()) {
        // source_id already set from modid above, but store fileid separately
        meta.set("Nexusmods", "fileid", value);
      }
    }
    // Also promote fileid to top-level Nexusmods key if we have it
    std::string f1_id = raw.get("installedFiles", "1\\fileid");
    if (!f1_id.empty()) {
      meta.set("Nexusmods", "fileid", f1_id);
    }
  }

  // --- [GameModManager] ---
  meta.set("GameModManager", "folder", folder_name);
  meta.set("GameModManager", "source_type", source_type);
  meta.set("GameModManager", "source_id", source_id);
  meta.set("GameModManager", "imported_from_mo2", "true");
  meta.set("GameModManager", "original_meta_path", folder_name + "/meta.ini");
  meta.set_meta_version(CURRENT_META_VERSION);

  return meta;
}

// ---------------------------------------------------------------------------
// From default (fresh mod, no MO2)
// ---------------------------------------------------------------------------

ModMeta ModMeta::from_default(const std::string &folder_name,
                              const std::string &source_type,
                              const std::string &source_id,
                              const std::string &installation_file,
                              const std::string &version) {
  ModMeta meta;

  if (!version.empty())
    meta.set("General", "version", version);
  if (!installation_file.empty())
    meta.set("General", "installationfile", installation_file);
  meta.set("General", "installed", current_timestamp());

  meta.set("GameModManager", "folder", folder_name);
  meta.set("GameModManager", "source_type", source_type);
  meta.set("GameModManager", "source_id", source_id);
  meta.set("GameModManager", "imported_from_mo2", "false");
  meta.set_meta_version(CURRENT_META_VERSION);

  return meta;
}

// ---------------------------------------------------------------------------
// Versioning
// ---------------------------------------------------------------------------

int ModMeta::meta_version() const {
  auto v = get("GameModManager", "meta_version");
  if (v.empty())
    return 0;
  try {
    return std::stoi(v);
  } catch (...) {
    return 0;
  }
}

void ModMeta::set_meta_version(int v) {
  set("GameModManager", "meta_version", std::to_string(v));
}

// ---------------------------------------------------------------------------
// Convenience accessors
// ---------------------------------------------------------------------------

std::string ModMeta::folder() const {
  return get("GameModManager", "folder");
}

std::string ModMeta::source_type() const {
  return get("GameModManager", "source_type");
}

std::string ModMeta::source_id() const {
  return get("GameModManager", "source_id");
}

std::string ModMeta::source_page_url() const {
  // Provider sections are arbitrary; check the known ones that persist a
  // page link. LoversLab is the only source today that cannot reconstruct
  // its page from source_id alone (the slug lives in the download link).
  if (has_section("LoversLab")) {
    auto url = get("LoversLab", "page_url");
    if (!url.empty())
      return url;
  }
  // Legacy: [Modl] is no longer written (modl is a transport, not a
  // source) but existing mods still carry the section. Read it as a
  // fallback so old installs do not break the "open source page" action.
  if (has_section("Modl")) {
    auto url = get("Modl", "page_url");
    if (!url.empty())
      return url;
  }
  // ModPub is metadata-only; the page URL is the only way to point at
  // the mod (it carries both the game-slug and the slug-suffix, neither
  // of which can be reconstructed from the bare numeric mod id).
  if (has_section("ModPub")) {
    auto url = get("ModPub", "page_url");
    if (!url.empty())
      return url;
  }
  return {};
}

std::string ModMeta::separator_id() const {
  return get("GameModManager", "separator_id");
}

void ModMeta::set_separator_id(const std::string &id) {
  set("GameModManager", "separator_id", id);
}

std::string ModMeta::version() const {
  return get("General", "version");
}

int ModMeta::priority() const {
  auto v = get("GameModManager", "priority");
  if (v.empty())
    return -1;
  try {
    return std::stoi(v);
  } catch (...) {
    return -1;
  }
}

void ModMeta::set_priority(int p) {
  set("GameModManager", "priority", std::to_string(p));
}

bool ModMeta::imported_from_mo2() const {
  return get("GameModManager", "imported_from_mo2") == "true";
}

// ---------------------------------------------------------------------------
// Per-mod UI state (in-folder meta.ini)
// ---------------------------------------------------------------------------

bool ModMeta::folded() const {
  return get("GameModManager", "folded") == "true";
}

void ModMeta::set_folded(bool folded_state) {
  set("GameModManager", "folded", folded_state ? "true" : "false");
}

std::string ModMeta::parent_id() const {
  return get("GameModManager", "parent_id");
}

void ModMeta::set_parent_id(const std::string &id) {
  set("GameModManager", "parent_id", id);
}

// ---------------------------------------------------------------------------
// Collection tracking (in-folder meta.ini, Workspace-5wmu)
// ---------------------------------------------------------------------------

std::string ModMeta::collection_id() const {
  return get("GameModManager", "collection_id");
}

void ModMeta::set_collection_id(const std::string &id) {
  set("GameModManager", "collection_id", id);
}

int64_t ModMeta::collection_revision() const {
  auto v = get("GameModManager", "collection_revision");
  if (v.empty())
    return 0;
  try {
    return std::stoll(v);
  } catch (...) {
    return 0;
  }
}

void ModMeta::set_collection_revision(int64_t revision) {
  set("GameModManager", "collection_revision", std::to_string(revision));
}

bool ModMeta::in_collection() const {
  return get("GameModManager", "in_collection") == "true";
}

void ModMeta::set_in_collection(bool tracked) {
  set("GameModManager", "in_collection", tracked ? "true" : "false");
}

void ModMeta::clear_collection() {
  unset("GameModManager", "collection_id");
  unset("GameModManager", "collection_revision");
  unset("GameModManager", "in_collection");
}

// ---------------------------------------------------------------------------
// Git provenance ([Git])
// ---------------------------------------------------------------------------

bool ModMeta::has_git() const {
  return has_section("Git");
}

std::string ModMeta::git_remote_url() const {
  return get("Git", "remote_url");
}

std::string ModMeta::git_commit() const {
  return get("Git", "commit");
}

std::string ModMeta::git_branch() const {
  return get("Git", "branch");
}

void ModMeta::set_git(const std::string &remote_url, const std::string &commit,
                      const std::string &branch) {
  // Keys are only written when known, so a repo with no configured remote
  // keeps an absent remote_url rather than an empty one - the two read the
  // same to callers but the absent form survives a round-trip cleanly.
  if (!remote_url.empty())
    set("Git", "remote_url", remote_url);
  if (!commit.empty())
    set("Git", "commit", commit);
  if (!branch.empty())
    set("Git", "branch", branch);
}

// ---------------------------------------------------------------------------
// Mirror/backup tracking (Workspace-0pi5)
// ---------------------------------------------------------------------------

bool ModMeta::is_mirrored() const {
  return has_section("Mirror");
}

std::string ModMeta::mirror_source_path() const {
  return get("Mirror", "sourcePath");
}

int64_t ModMeta::mirror_source_timestamp() const {
  auto v = get("Mirror", "sourceTimestamp");
  if (v.empty())
    return 0;
  try {
    return std::stoll(v);
  } catch (...) {
    return 0;
  }
}

void ModMeta::set_mirror(const std::string &source_path, int64_t source_mtime) {
  set("Mirror", "sourcePath", source_path);
  set("Mirror", "sourceTimestamp", std::to_string(source_mtime));
}

void ModMeta::clear_mirror() {
  // Drop the whole section (unset() only clears single keys).
  sections_.erase(std::remove_if(sections_.begin(), sections_.end(),
                                 [](const auto &named) {
                                   return named.first == "Mirror";
                                 }),
                  sections_.end());
}

void ModMeta::unset(const std::string &section, const std::string &key) {
  int idx = section_index(sections_, section);
  if (idx < 0)
    return;
  sections_[idx].second.erase(key);
}

void ModMeta::clear_section(const std::string &section) {
  sections_.erase(std::remove_if(sections_.begin(), sections_.end(),
                                 [&section](const auto &named) {
                                   return named.first == section;
                                 }),
                  sections_.end());
}

// ---------------------------------------------------------------------------
// File I/O
// ---------------------------------------------------------------------------

ModMeta ModMeta::load(const std::filesystem::path &mods_dir,
                      const std::string &folder_name) {
  ModMeta meta;
  if (mods_dir.empty() || folder_name.empty())
    return meta;
  auto filepath = mods_dir / folder_name / "meta.ini";
  std::error_code ec;
  if (std::filesystem::exists(filepath, ec)) {
    std::ifstream f(filepath);
    if (f) {
      std::string content((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
      meta.parse(content);
    }
    return meta;
  }
  // One-release fallback: legacy sidecar at {instance_root}/meta/.
  // Only when the in-folder file is absent AND the sidecar exists.
  // NOTE: the sidecar path is derived from mods_dir's parent, which
  // equals {instance_root} only for the standard layout. Under a Mods
  // path override or portable mode (mods_dir pointed at the game dir)
  // the derived path is wrong and the fallback safely misses -
  // migration (mod_scan_worker, driven by instance_root) is the real
  // fixup path there (Workspace-pmrh M2).
  auto legacy = mods_dir.parent_path() / "meta" / (folder_name + ".ini");
  if (std::filesystem::exists(legacy, ec)) {
    std::ifstream lf(legacy);
    if (lf) {
      std::string content((std::istreambuf_iterator<char>(lf)),
                          std::istreambuf_iterator<char>());
      meta.parse(content);
    }
  }
  return meta;  // empty meta - caller checks has_section("General")
}

// Bound the lock table even as mods are installed and removed. Collisions
// only serialize short local writes to otherwise unrelated folders.
static std::mutex &metadata_mutex(const std::filesystem::path &file) {
  static std::array<std::mutex, 128> locks;
  std::error_code ec;
  auto dir = std::filesystem::weakly_canonical(file.parent_path(), ec);
  if (ec)
    dir = file.parent_path().lexically_normal();
  return locks[std::filesystem::hash_value(dir) % locks.size()];
}

bool ModMeta::save(const std::filesystem::path &mods_dir,
                   const std::string &folder_name) const {
  return save_file(mods_dir / folder_name / "meta.ini");
}

bool ModMeta::update_existing(const std::filesystem::path &mods_dir,
                              const std::string &folder_name,
                              const std::function<bool(ModMeta &)> &merge) {
  if (mods_dir.empty() || folder_name.empty())
    return false;
  const auto file = mods_dir / folder_name / "meta.ini";
  std::lock_guard lock(metadata_mutex(file));
  // A delayed response must never recreate a removed mod from a sidecar
  // or replace a file whose contents could only be partially parsed.
  std::error_code ec;
  if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(file, ec)))
    return false;
  std::ifstream in(file);
  if (!in)
    return false;
  std::string content((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  in.close();
  ModMeta current;
  if (in.fail() || !current.parse(content) || !merge(current))
    return false;
  return profile::safe_write_file(file, current.serialize());
}

ModMeta ModMeta::load_file(const std::filesystem::path &ini_file) {
  ModMeta meta;
  std::ifstream f(ini_file);
  if (!f)
    return meta;  // empty meta
  std::string content((std::istreambuf_iterator<char>(f)),
                      std::istreambuf_iterator<char>());
  meta.parse(content);
  return meta;
}

bool ModMeta::save_file(const std::filesystem::path &ini_file) const {
  std::lock_guard lock(metadata_mutex(ini_file));
  return profile::safe_write_file(ini_file, serialize());
}

bool ModMeta::exists(const std::filesystem::path &mods_dir,
                     const std::string &folder_name) {
  if (mods_dir.empty() || folder_name.empty())
    return false;
  std::error_code ec;
  if (std::filesystem::exists(mods_dir / folder_name / "meta.ini", ec))
    return true;
  return std::filesystem::exists(
      mods_dir.parent_path() / "meta" / (folder_name + ".ini"), ec);
}

std::filesystem::path ModMeta::install_archive(
    const std::filesystem::path &mods_dir, const std::string &folder_name,
    const std::filesystem::path &downloads_dir, std::string *error) {
  if (error)
    *error = {};
  if (mods_dir.empty() || folder_name.empty() || downloads_dir.empty()) {
    if (error)
      *error = "this instance has no downloads folder, so there is no archive to "
               "reinstall from";
    return {};
  }

  const auto meta = load(mods_dir, folder_name);
  auto name       = meta.get("General", "installationFile");
  if (name.empty())
    name = meta.get("General", "installationfile");
  if (name.empty()) {
    if (error)
      *error = "it was not installed from a downloaded archive, so there is "
               "nothing to reinstall from";
    return {};
  }

  // The recorded name is a bare filename; refuse anything that tries to climb
  // out of the downloads dir.
  const std::filesystem::path file(name);
  if (file.filename() != name) {
    if (error)
      *error = "its recorded archive path \"" + name + "\" is not a plain file name";
    return {};
  }

  const auto archive = downloads_dir / file;
  std::error_code ec;
  if (!std::filesystem::exists(archive, ec)) {
    if (error)
      *error = "the archive it was installed from (" + name +
               ") is no longer in the downloads folder";
    return {};
  }
  return archive;
}

// ---------------------------------------------------------------------------
// MO2 detection
// ---------------------------------------------------------------------------

bool ModMeta::has_mo2_meta(const std::filesystem::path &mod_folder) {
  return std::filesystem::exists(mod_folder / "meta.ini");
}

ModMeta ModMeta::import_mo2(const std::filesystem::path &mod_folder,
                            const std::string &folder_name) {
  auto meta_path = mod_folder / "meta.ini";
  std::ifstream f(meta_path);
  if (!f)
    return {};

  std::string content((std::istreambuf_iterator<char>(f)),
                      std::istreambuf_iterator<char>());
  return from_mo2_import(content, folder_name);
}

// ---------------------------------------------------------------------------
// Game-visible metadata files
// ---------------------------------------------------------------------------

bool ModMeta::write_game_metadata(const std::filesystem::path &mod_dir,
                                  const std::string &metadata_file,
                                  const std::string &display_name,
                                  const std::string &version,
                                  const std::string &nexus_mod_id,
                                  const std::string &installation_file) {
  if (mod_dir.empty())
    return false;

  std::error_code ec;
  if (metadata_file.empty() || metadata_file == "meta.ini") {
    auto meta_ini = mod_dir / "meta.ini";
    if (std::filesystem::exists(meta_ini, ec))
      return std::filesystem::is_regular_file(meta_ini, ec);
    if (ec)
      return false;
    std::ostringstream mf;
    // `nexus_mod_id` is the Nexus mod id when the mod came from Nexus
    // and an empty string for every other source (Steam workshop id,
    // LoversLab file id, manual archive, ...). The MO2 meta.ini modid=
    // field is the Nexus id namespace specifically; writing a
    // non-Nexus id here makes any MO2-style reader (and our own
    // importers) treat the mod as Nexus-valid. Empty -> "0", the
    // MO2 sentinel for "no Nexus id", so manual / Steam / LoversLab
    // mods do NOT inherit a fake Nexus attribution.
    mf << "[General]\n";
    mf << "modid=" << (nexus_mod_id.empty() ? "0" : nexus_mod_id) << "\n";
    // A version is WRITTEN, never invented. This used to fall back to "1.0"
    // when the caller had none to give, which made every mod of a MO2-style
    // game display 1.0 forever: only XML-metadata games ship a version inside
    // the archive (extract_stage.cpp reads it from metadata.xml), so for
    // Skyrim and friends `version` was ALWAYS empty here and the fallback was
    // always the one that shipped. An empty key reads back as an empty version
    // and the mod list shows MO2's "?" for a mod it can still update
    // (mod_list_model.cpp, modlist.cpp:198-206) - which is true, where "1.0"
    // was a confident lie. The authoritative version arrives later, from
    // Nexus, in UpdateCheck::run().
    if (!version.empty()) {
      mf << "version=" << version << "\n";
      mf << "newestVersion=" << version << "\n";
    }
    mf << "category=0\n";
    if (!installation_file.empty())
      mf << "installationFile=" << installation_file << "\n";
    return mf.good() && profile::safe_write_file(meta_ini, mf.str());
  }

  auto metadata_path = mod_dir / metadata_file;
  if (std::filesystem::exists(metadata_path, ec))
    return std::filesystem::is_regular_file(metadata_path, ec);
  if (ec)
    return false;
  std::ostringstream mf;
  std::string name = display_name.empty() ? mod_dir.filename().string() : display_name;
  mf << "<?xml version=\"1.0\"?>\n"
     << "<mod>\n"
     << "  <name>" << name << "</name>\n";
  // Same rule as the ini branch: an absent version is written as an absent
  // element, not as a fabricated one.
  if (!version.empty())
    mf << "  <version>" << version << "</version>\n";
  mf << "</mod>\n";
  return mf.good() && profile::safe_write_file(metadata_path, mf.str());
}

static bool valid_metadata_folder(const std::string &folder) {
  const std::filesystem::path name(folder);
  return !folder.empty() && folder != "." && folder != ".." &&
         folder.find('\0') == std::string::npos && name.filename() == name;
}

ManagerMetadata ManagerMetadata::resolve(const std::filesystem::path &mods_dir,
                                         const std::filesystem::path &root,
                                         const std::string &folder,
                                         const std::filesystem::path &content) {
  namespace fs = std::filesystem;
  if (mods_dir.empty() || !valid_metadata_folder(folder))
    return {};
  std::error_code ec;
  const auto local  = mods_dir / folder;
  const auto status = fs::symlink_status(local, ec);
  if (fs::is_directory(status))
    return {local / "meta.ini", local / "meta.ini"};
  if (fs::is_symlink(status))
    return {local / "meta.ini", {}};
  if (status.type() != fs::file_type::not_found || content.empty() ||
      !fs::is_directory(content, ec))
    return {};
  return external(root, folder, content);
}

ManagerMetadata ManagerMetadata::external(const std::filesystem::path &root,
                                          const std::string &folder,
                                          const std::filesystem::path &content) {
  namespace fs = std::filesystem;
  if (!valid_metadata_folder(folder))
    return {};
  std::error_code ec;
  const auto legacy = content.empty() ? fs::path{} : content / "meta.ini";
  if (root.empty())
    return {legacy, {}};
  const auto directory = root / "external-meta";
  const auto status = fs::symlink_status(directory, ec);
  if ((ec && ec != std::errc::no_such_file_or_directory) ||
      (!fs::is_directory(status) && status.type() != fs::file_type::not_found))
    return {};
  const auto target = directory / (folder + ".ini");
  const auto file = fs::symlink_status(target, ec);
  if (file.type() == fs::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory))
    return {legacy, target};
  if (ec || !fs::is_regular_file(file))
    return {};
  return {target, target};
}

bool ManagerMetadata::read(ModMeta &meta, std::string *original) const {
  if (source.empty())
    return false;
  std::error_code ec;
  if (!std::filesystem::exists(source, ec))
    return !ec;
  if (!std::filesystem::is_regular_file(source, ec))
    return false;
  std::ifstream input(source, std::ios::binary);
  if (!input)
    return false;
  std::string bytes(std::istreambuf_iterator<char>(input), {});
  if (input.bad() || !meta.parse(bytes) || meta.sections().empty())
    return false;
  if (original)
    *original = std::move(bytes);
  return true;
}

bool ManagerMetadata::save(const ModMeta &meta) const {
  if (target.empty())
    return false;
  std::error_code ec;
  if (target.filename() == "meta.ini" &&
      !std::filesystem::is_directory(
          std::filesystem::symlink_status(target.parent_path(), ec)))
    return false;
  return meta.save_file(target);
}

}  // namespace engine
