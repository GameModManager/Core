#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/modpack/gmmpack/ini_edit_parser.h"
#include "engine/modpack/gmmpack/schema_validator.h"
#include "engine/modpack/gmmpack/tree_parser.h"

#include "engine/network/network_manager.h"
#include "engine/source/update_policy.h"

#include <QString>
#include <archive.h>
#include <archive_entry.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace engine::gmmpack {

// ---------------------------------------------------------------------------
// SHA-256 via OpenSSL EVP
// ---------------------------------------------------------------------------

static std::string sha256_hex(const std::string &data) {
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx)
    throw std::runtime_error("EVP_MD_CTX_new failed");

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int len = 0;

  EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
  EVP_DigestUpdate(ctx, data.data(), data.size());
  EVP_DigestFinal_ex(ctx, hash, &len);
  EVP_MD_CTX_free(ctx);

  static const char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(len * 2);
  for (unsigned int i = 0; i < len; ++i) {
    result.push_back(hex[hash[i] >> 4]);
    result.push_back(hex[hash[i] & 0x0f]);
  }
  return result;
}

// ---------------------------------------------------------------------------
// libarchive helpers
// ---------------------------------------------------------------------------

static std::string archive_error_msg(struct archive *a) {
  const char *msg = archive_error_string(a);
  return msg ? msg : "unknown libarchive error";
}

// ---------------------------------------------------------------------------
// Schema set loading
// ---------------------------------------------------------------------------

SchemaSet load_schema_set(const std::filesystem::path &schema_dir) {
  SchemaSet schemas;
  static const char *names[] = {
      "manifest.schema.json", "mod.schema.json", "executable.schema.json",
      "patch.schema.json",    "ini.schema.json", "tree.schema.json",
  };
  for (const char *name : names) {
    auto p = schema_dir / name;
    if (std::filesystem::exists(p)) {
      std::ifstream f(p);
      if (f.is_open()) {
        schemas[name] = nlohmann::json::parse(f);
      }
    }
  }
  return schemas;
}

std::filesystem::path find_schema_dir(const std::filesystem::path &app_dir) {
  // Installed layout first, then the source tree (a dev run under
  // projects/Core/build finds projects/Core/schemas by walking up).
  std::vector<std::filesystem::path> candidates = {
      app_dir / "schemas",
      app_dir / ".." / "share" / "gamemodmanager" / "schemas",
  };
  std::error_code ec;
  for (std::filesystem::path dir = app_dir; !dir.empty(); dir = dir.parent_path()) {
    candidates.push_back(dir / "schemas");
    if (dir == dir.root_path())
      break;
  }
  for (const auto &dir : candidates) {
    ec.clear();
    if (std::filesystem::exists(dir / "manifest.schema.json", ec))
      return dir;
  }
  return {};
}

// ---------------------------------------------------------------------------
// Stage 1: Extract archive into memory
// ---------------------------------------------------------------------------

// Archive keys use forward slashes on every host. Reject aliases instead of
// rewriting names that must match the manifest and embedded payload verbatim.
std::string archive_path_key(std::string_view path) {
  return QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size()))
      .normalized(QString::NormalizationForm_C).toCaseFolded().toStdString();
}

bool valid_archive_path(std::string_view path) {
  if (QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size())).toStdString() != path)
    return false;
  if (path.find_first_of("\\:") != std::string_view::npos ||
      path.find('\0') != std::string_view::npos)
    return false;
  for (;;) {
    auto slash = path.find('/');
    auto part = path.substr(0, slash);
    if (part.empty() || part.back() == '.' || part.back() == ' ' ||
        part.find_first_of("<>\"|?*") != std::string_view::npos ||
        std::any_of(part.begin(), part.end(), [](unsigned char c) { return c < 32; }))
      return false;
    std::string stem(part.substr(0, part.find('.')));
    for (char &c : stem)
      if (c >= 'a' && c <= 'z')
        c -= 'a' - 'A';
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
        (stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) &&
         stem.back() >= '1' && stem.back() <= '9'))
      return false;
    if (slash == std::string_view::npos)
      return true;
    path.remove_prefix(slash + 1);
  }
}

ExtractResult extract_archive(const std::filesystem::path &archive_path) {
  ExtractResult result;
  auto fail = [](const std::string &path, const std::string &message) {
    ExtractResult failure;
    failure.diagnostics.push_back({Diagnostic::Severity::Error, path, message});
    return failure;
  };

  std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(
      archive_read_new(), archive_read_free);
  auto *a = reader.get();
  if (!a)
    return fail("", "cannot allocate archive reader");
  archive_read_support_filter_all(a);
  archive_read_support_format_all(a);

  // Use libarchive's native-width overload without converting Unicode paths
  // through the current Windows code page.
  const auto open_path = [a](const auto *name) {
    if constexpr (sizeof(*name) == sizeof(char))
      return archive_read_open_filename(a, name, 10240);
    else
      return archive_read_open_filename_w(a, name, 10240);
  };
  const auto opened = open_path(archive_path.c_str());
  if (opened != ARCHIVE_OK)
    return fail("", "cannot open archive: " + archive_error_msg(a));

  std::unordered_set<std::string> names;
  size_t entries = 0, total = 0;
  for (;;) {
    struct archive_entry *entry;
    int status = archive_read_next_header(a, &entry);
    if (status == ARCHIVE_EOF)
      break;
    if (status != ARCHIVE_OK)
      return fail("", "cannot read archive header: " + archive_error_msg(a));

    if (++entries > kMaxArchiveEntries)
      return fail("", "too many archive entries");
    const char *name = archive_entry_pathname_utf8(entry);
    if (!name)
      name = archive_entry_pathname(entry);
    if (!name)
      return fail("", "missing archive path");
    std::string path(name);
    if (archive_entry_hardlink(entry) || archive_entry_symlink(entry))
      return fail(path, "archive links are not supported");
    // ZIP writers often emit directory headers alongside the actual files.
    // A single trailing slash is valid on those headers only.
    if (archive_entry_filetype(entry) == AE_IFDIR) {
      if (!path.empty() && path.back() == '/')
        path.pop_back();
      if (!valid_archive_path(path) || archive_read_data_skip(a) != ARCHIVE_OK)
        return fail(path, "invalid archive directory");
      continue;
    }
    if (!valid_archive_path(path))
      return fail(path, "invalid archive path");
    if (archive_entry_filetype(entry) != AE_IFREG)
      return fail(path, "archive entry is not a regular file");
    if (!names.insert(archive_path_key(path)).second)
      return fail(path, "duplicate archive entry");

    std::string content;
    const auto size = archive_entry_size(entry);
    if (!archive_entry_size_is_set(entry) || size < 0 ||
        static_cast<std::uintmax_t>(size) > content.max_size())
      return fail(path, "invalid archive entry size");
    if (static_cast<std::uintmax_t>(size) > kMaxArchiveFileBytes ||
        static_cast<std::uintmax_t>(size) > kMaxArchiveTotalBytes - total)
      return fail(path, "archive size limit exceeded");
    const auto expected = static_cast<size_t>(size);
    total += expected;

    // Read through EOF even for empty entries to catch trailing data and errors.
    bool saw_empty_block = false;
    for (;;) {
      const void *buf;
      size_t buf_size;
      la_int64_t offset;
      int r = archive_read_data_block(a, &buf, &buf_size, &offset);
      if (r == ARCHIVE_EOF)
        break;
      if (r != ARCHIVE_OK)
        return fail(path, "archive read error: " + archive_error_msg(a));
      if (saw_empty_block || offset != static_cast<la_int64_t>(content.size()) ||
          buf_size > expected - content.size())
        return fail(path, "invalid archive data block");
      // A compressed stream can finish with no output. Require EOF next.
      if (buf_size == 0) {
        saw_empty_block = true;
        continue;
      }
      if (!buf)
        return fail(path, "invalid archive data block");
      content.append(static_cast<const char *>(buf), buf_size);
    }
    if (content.size() != expected)
      return fail(path, "incomplete archive entry");

    result.archive.path_index.emplace(path, result.archive.files.size());
    result.archive.files.push_back({std::move(path), std::move(content)});
  }

  if (archive_read_close(a) != ARCHIVE_OK)
    return fail("", "cannot close archive: " + archive_error_msg(a));

  // Parse manifest.json
  auto it = result.archive.path_index.find("manifest.json");
  if (it == result.archive.path_index.end()) {
    result.diagnostics.push_back(
        {Diagnostic::Severity::Error, "", "archive does not contain manifest.json"});
    return result;
  }

  try {
    result.manifest_json =
        nlohmann::json::parse(result.archive.files[it->second].content);
  } catch (const nlohmann::json::parse_error &e) {
    result.diagnostics.push_back({Diagnostic::Severity::Error, "manifest.json",
                                  std::string("JSON parse error: ") + e.what()});
    return result;
  }

  result.ok = true;
  return result;
}

// ---------------------------------------------------------------------------
// Stage 1b: Archive integrity (sha256 per file vs manifest.fileHashes)
// ---------------------------------------------------------------------------

Diagnostics verify_archive_integrity(const ArchiveContents &archive,
                                     const nlohmann::json &manifest_json) {
  Diagnostics diag;

  if (!manifest_json.contains("archive") || !manifest_json["archive"].is_object() ||
      !manifest_json["archive"].contains("fileHashes") ||
      !manifest_json["archive"]["fileHashes"].is_object()) {
    diag.push_back({Diagnostic::Severity::Error, "archive.fileHashes",
                    "missing fileHashes in manifest"});
    return diag;
  }

  const auto &hashes = manifest_json["archive"]["fileHashes"];

  // Check every file in fileHashes exists and matches
  for (auto it = hashes.begin(); it != hashes.end(); ++it) {
    std::string path = it.key();
    if (!it.value().is_string()) {
      diag.push_back({Diagnostic::Severity::Error, "archive.fileHashes." + path,
                      "hash must be a string"});
      continue;
    }
    std::string expected = it.value().get<std::string>();

    // Strip "sha256:" prefix
    if (expected.rfind("sha256:", 0) != 0) {
      diag.push_back({Diagnostic::Severity::Error, "archive.fileHashes." + path,
                      "hash must start with sha256:"});
      continue;
    }
    std::string expected_hex = expected.substr(7);

    auto fidx = archive.path_index.find(path);
    if (fidx == archive.path_index.end()) {
      diag.push_back({Diagnostic::Severity::Error, "archive.fileHashes." + path,
                      "file listed in fileHashes but not in archive"});
      continue;
    }

    std::string actual_hex = sha256_hex(archive.files[fidx->second].content);
    if (actual_hex != expected_hex) {
      diag.push_back(
          {Diagnostic::Severity::Error, "archive.fileHashes." + path,
           "sha256 mismatch: expected " + expected_hex + ", got " + actual_hex});
    }
  }

  // Check for files in archive not listed in fileHashes (except manifest.json)
  for (const auto &f : archive.files) {
    if (f.path == "manifest.json")
      continue;
    if (!hashes.contains(f.path)) {
      diag.push_back({Diagnostic::Severity::Error, f.path,
                      "file in archive but not listed in fileHashes"});
    }
  }

  return diag;
}

// ---------------------------------------------------------------------------
// Stage 2: Schema validation
// ---------------------------------------------------------------------------

Diagnostics validate_schemas(const ArchiveContents &archive,
                             const nlohmann::json &manifest_json,
                             const SchemaSet &schemas) {
  Diagnostics diag;
  SchemaValidator validator;

  // Validate manifest.json against manifest.schema.json
  if (schemas.count("manifest.schema.json")) {
    const auto &schema = schemas.at("manifest.schema.json");
    auto manifest_diag = validator.validate(manifest_json, schema, schema);
    diag.insert(diag.end(), manifest_diag.begin(), manifest_diag.end());
  }

  // Validate each file against its schema
  for (const auto &f : archive.files) {
    if (f.path == "manifest.json" || f.path == "instructions.md")
      continue;

    std::string schema_name;
    if (f.path.rfind("mods/", 0) == 0)
      schema_name = "mod.schema.json";
    else if (f.path.rfind("executables/", 0) == 0)
      schema_name = "executable.schema.json";
    else if (f.path.rfind("patches/", 0) == 0)
      schema_name = "patch.schema.json";
    else if (f.path.rfind("ini/", 0) == 0)
      schema_name = "ini.schema.json";
    else if (f.path == "tree.json")
      schema_name = "tree.schema.json";
    else
      continue;  // unknown path, skip (not in schema set)

    if (schemas.count(schema_name) == 0)
      continue;

    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(f.content);
    } catch (const nlohmann::json::parse_error &e) {
      diag.push_back({Diagnostic::Severity::Error, f.path,
                      std::string("JSON parse error: ") + e.what()});
      continue;
    }

    const auto &schema = schemas.at(schema_name);
    auto file_diag     = validator.validate(parsed, schema, schema);
    for (auto &d : file_diag) {
      if (!d.path.empty())
        d.path = f.path + "/" + d.path;
      else
        d.path = f.path;
    }
    diag.insert(diag.end(), file_diag.begin(), file_diag.end());
  }

  return diag;
}

// ---------------------------------------------------------------------------
// Stage 3: Referential integrity
// ---------------------------------------------------------------------------

Diagnostics check_referential_integrity(const Gmmpack &pack) {
  Diagnostics diag;

  // Build ID sets
  std::unordered_set<std::string> mod_ids;
  for (const auto &m : pack.mods)
    mod_ids.insert(m.id);

  std::unordered_set<std::string> exec_ids;
  for (const auto &e : pack.executables)
    exec_ids.insert(e.id);

  // syntheticModId from executables
  std::unordered_set<std::string> synthetic_ids;
  for (const auto &e : pack.executables) {
    if (e.output && e.output->capture == "syntheticMod") {
      synthetic_ids.insert(e.output->synthetic_mod_id);
    }
  }

  auto is_valid_id = [&](const std::string &id) {
    return mod_ids.count(id) || exec_ids.count(id) || synthetic_ids.count(id);
  };
  auto is_valid_mod_id = [&](const std::string &id) {
    return mod_ids.count(id) > 0;
  };

  // rules[].from / rules[].to must resolve to a real mod or executable id
  for (size_t i = 0; i < pack.manifest.rules.size(); ++i) {
    const auto &rule   = pack.manifest.rules[i];
    std::string prefix = "rules[" + std::to_string(i) + "]";
    if (!is_valid_id(rule.from)) {
      diag.push_back(
          {Diagnostic::Severity::Error, prefix + ".from", "unknown id: " + rule.from});
    }
    if (!is_valid_id(rule.to)) {
      diag.push_back(
          {Diagnostic::Severity::Error, prefix + ".to", "unknown id: " + rule.to});
    }
  }

  // choiceGroups[].memberModIds[] must resolve to real mod ids
  for (size_t i = 0; i < pack.manifest.choice_groups.size(); ++i) {
    const auto &cg     = pack.manifest.choice_groups[i];
    std::string prefix = "choiceGroups[" + std::to_string(i) + "]";
    for (size_t j = 0; j < cg.member_mod_ids.size(); ++j) {
      if (!is_valid_mod_id(cg.member_mod_ids[j])) {
        diag.push_back({Diagnostic::Severity::Error,
                        prefix + ".memberModIds[" + std::to_string(j) + "]",
                        "unknown mod id: " + cg.member_mod_ids[j]});
      }
    }
  }

  // executables[].sourceModId must resolve to a real mod id
  for (size_t i = 0; i < pack.executables.size(); ++i) {
    const auto &e = pack.executables[i];
    if (!is_valid_mod_id(e.source_mod_id)) {
      diag.push_back({Diagnostic::Severity::Error,
                      "executables/" + e.id + ".json.sourceModId",
                      "unknown mod id: " + e.source_mod_id});
    }
  }

  // tree.json mod nodes' id must resolve to a real mod id or syntheticModId
  std::function<void(const std::vector<TreeNode> &, const std::string &)> check_tree =
      [&](const std::vector<TreeNode> &nodes, const std::string &prefix) {
        for (size_t i = 0; i < nodes.size(); ++i) {
          if (auto *sep = std::get_if<SeparatorNode>(&nodes[i].data)) {
            check_tree(sep->children,
                       prefix + "nodes[" + std::to_string(i) + "].children");
          } else if (auto *mod = std::get_if<ModNode>(&nodes[i].data)) {
            if (!is_valid_mod_id(mod->id) && !synthetic_ids.count(mod->id)) {
              diag.push_back({Diagnostic::Severity::Error,
                              prefix + "nodes[" + std::to_string(i) + "].id",
                              "unknown mod id: " + mod->id});
            }
          }
        }
      };
  check_tree(pack.tree.nodes, "");

  // patches/*.json: modId must match filename id, and filename cross-check
  for (const auto &p : pack.patches) {
    if (!is_valid_mod_id(p.mod_id)) {
      diag.push_back({Diagnostic::Severity::Error,
                      p.archive_path.empty() ? "patches/<unknown>.json.modId"
                                             : p.archive_path + ".modId",
                      "unknown mod id: " + p.mod_id});
    }

    // Cross-check filename mod_id/sequence vs JSON modId/sequence fields
    if (!p.archive_path.empty()) {
      auto parsed_name = parse_patch_filename(p.archive_path);
      if (parsed_name) {
        const auto &filename_mod_id = parsed_name->first;
        if (filename_mod_id != p.mod_id) {
          diag.push_back({Diagnostic::Severity::Error, p.archive_path,
                          "filename mod_id '" + filename_mod_id +
                              "' does not match modId field '" + p.mod_id + "'"});
        }
        int filename_seq = parsed_name->second;
        if (filename_seq == 0 && p.sequence.has_value()) {
          diag.push_back({Diagnostic::Severity::Error, p.archive_path,
                          "single patch file must not carry a sequence field"});
        } else if (filename_seq != 0 && !p.sequence.has_value()) {
          diag.push_back({Diagnostic::Severity::Error, p.archive_path,
                          "chain patch file '" + p.archive_path +
                              "' is missing its sequence field"});
        } else if (filename_seq != 0 && *p.sequence != filename_seq) {
          diag.push_back({Diagnostic::Severity::Error, p.archive_path,
                          "filename sequence " + std::to_string(filename_seq) +
                              " does not match sequence field " +
                              std::to_string(*p.sequence)});
        }
      }
    }
  }

  // patches: a mod has either one single patch or a chain, never both;
  // chain sequences must be contiguous starting at 1
  std::unordered_map<std::string, std::vector<int>> patch_sequences;
  std::unordered_map<std::string, int> patch_single_counts;
  for (const auto &p : pack.patches) {
    if (p.sequence) {
      patch_sequences[p.mod_id].push_back(*p.sequence);
    } else {
      patch_single_counts[p.mod_id]++;
    }
  }
  for (const auto &[mod_id, single_count] : patch_single_counts) {
    if (patch_sequences.contains(mod_id)) {
      diag.push_back({Diagnostic::Severity::Error, "patches/" + mod_id,
                      "mod has both a single patch and chained patches"});
    }
  }
  for (const auto &[mod_id, seqs] : patch_sequences) {
    auto sorted = seqs;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 0; i < sorted.size(); ++i) {
      if (sorted[i] != static_cast<int>(i + 1)) {
        diag.push_back({Diagnostic::Severity::Error, "patches/" + mod_id,
                        "non-contiguous sequence: expected " + std::to_string(i + 1) +
                            ", got " + std::to_string(sorted[i])});
      }
    }
  }

  // ini/*.json: tweak sourceModId (when non-null) must resolve to a real
  // mod id; tweak ids must be unique within the file (uniqueness is not
  // expressible in JSON Schema, so it is checked here).
  for (size_t fi = 0; fi < pack.ini_edits.size(); ++fi) {
    const auto &ini = pack.ini_edits[fi];
    std::unordered_set<std::string> seen_ids;
    for (size_t ti = 0; ti < ini.tweaks.size(); ++ti) {
      const auto &tweak = ini.tweaks[ti];
      const std::string where =
          "ini/" + ini.target_file + ".tweaks[" + std::to_string(ti) + "]";
      if (!seen_ids.insert(tweak.id).second) {
        diag.push_back({Diagnostic::Severity::Error, where + ".id",
                        "duplicate tweak id: " + tweak.id});
      }
      if (tweak.has_source_mod_id && !is_valid_mod_id(tweak.source_mod_id)) {
        diag.push_back({Diagnostic::Severity::Error, where + ".sourceModId",
                        "unknown mod id: " + tweak.source_mod_id});
      }
    }
  }

  // platform.prefixFiles[].sourceModId must resolve to a real mod id
  auto check_platform_prefix_files = [&](const std::optional<PlatformOverride> &plat,
                                         const std::string &os_name) {
    if (!plat)
      return;
    for (size_t i = 0; i < plat->prefix_files.size(); ++i) {
      const auto &pf = plat->prefix_files[i];
      if (!pf.source_mod_id.empty() && !is_valid_mod_id(pf.source_mod_id)) {
        diag.push_back({Diagnostic::Severity::Error,
                        "platform." + os_name + ".prefixFiles[" + std::to_string(i) +
                            "].sourceModId",
                        "unknown mod id: " + pf.source_mod_id});
      }
    }
  };
  check_platform_prefix_files(pack.manifest.platform.linux_plat, "linux");
  check_platform_prefix_files(pack.manifest.platform.macos, "macos");
  check_platform_prefix_files(pack.manifest.platform.windows, "windows");

  return diag;
}

// ---------------------------------------------------------------------------
// JSON -> typed struct parsing
// ---------------------------------------------------------------------------

Manifest parse_manifest(const nlohmann::json &j) {
  Manifest m;
  m.gmmpack_schema = j.value("gmmpackSchema", "");
  m.id             = j.value("id", "");
  m.revision       = j.value("revision", 0);

  if (j.contains("info")) {
    const auto &info   = j["info"];
    m.info.name        = info.value("name", "");
    m.info.author      = info.value("author", "");
    m.info.description = info.value("description", "");
    m.info.gmm_game_id = info.value("gmmGameId", "");
    m.info.homepage    = info.value("homepage", "");
    m.info.created_at  = info.value("createdAt", "");
    m.info.updated_at  = info.value("updatedAt", "");
  }

  if (j.contains("tools")) {
    for (const auto &t : j["tools"]) {
      ManifestTool tool;
      tool.id       = t.value("id", "");
      tool.name     = t.value("name", "");
      tool.homepage = t.value("homepage", "");
      m.tools.push_back(std::move(tool));
    }
  }

  auto parse_platform_override = [](const nlohmann::json &j) {
    PlatformOverride po;
    po.proton_version_pin = j.value("protonVersionPin", "");
    if (j.contains("steamOverlay"))
      po.steam_overlay = j["steamOverlay"].get<bool>();
    po.launch_options = j.value("launchOptions", "");
    if (j.contains("prefixFiles")) {
      for (const auto &pf : j["prefixFiles"]) {
        PlatformPrefixFile ppf;
        ppf.path          = pf.value("path", "");
        ppf.source_mod_id = pf.value("sourceModId", "");
        po.prefix_files.push_back(std::move(ppf));
      }
    }
    return po;
  };

  if (j.contains("platform")) {
    const auto &plat = j["platform"];
    if (plat.contains("linux"))
      m.platform.linux_plat = parse_platform_override(plat["linux"]);
    if (plat.contains("macos"))
      m.platform.macos = parse_platform_override(plat["macos"]);
    if (plat.contains("windows"))
      m.platform.windows = parse_platform_override(plat["windows"]);
  }

  if (j.contains("rules")) {
    for (const auto &r : j["rules"]) {
      ManifestRule rule;
      rule.type = r.value("type", "");
      rule.from = r.value("from", "");
      rule.to   = r.value("to", "");
      rule.note = r.value("note", "");
      m.rules.push_back(std::move(rule));
    }
  }

  if (j.contains("loadOrder")) {
    const auto &lo = j["loadOrder"];
    if (lo.contains("pluginHint")) {
      for (const auto &h : lo["pluginHint"]) {
        m.load_order.plugin_hint.push_back(h.get<std::string>());
      }
    }
  }

  if (j.contains("choiceGroups")) {
    for (const auto &cg : j["choiceGroups"]) {
      ChoiceGroup group;
      group.id   = cg.value("id", "");
      group.name = cg.value("name", "");
      group.mode = cg.value("mode", "");
      if (cg.contains("memberModIds")) {
        for (const auto &id : cg["memberModIds"]) {
          group.member_mod_ids.push_back(id.get<std::string>());
        }
      }
      m.choice_groups.push_back(std::move(group));
    }
  }

  if (j.contains("archive") && j["archive"].contains("fileHashes")) {
    for (auto it = j["archive"]["fileHashes"].begin();
         it != j["archive"]["fileHashes"].end(); ++it) {
      m.archive.file_hashes[it.key()] = it.value().get<std::string>();
    }
  }

  // Absent key = pack exported before per-instance settings existed:
  // all-false/empty defaults (see InstanceSettings member initializers).
  if (j.contains("instanceSettings")) {
    const auto &is                     = j["instanceSettings"];
    m.instance_settings.local_saves    = is.value("localSaves", false);
    m.instance_settings.local_settings = is.value("localSettings", false);
    m.instance_settings.auto_archive_invalidation =
        is.value("automaticArchiveInvalidation", false);
    m.instance_settings.deploy_strategy = is.value("deployStrategy", "");
  }

  return m;
}

static ModSource parse_mod_source(const nlohmann::json &j) {
  std::string provider = j.value("provider", "");

  if (provider == "nexus" || provider == "direct" || provider == "modpub" ||
      provider == "loverslab") {
    const auto pin = Source::parse_source_pin(j.dump());
    if (pin.policy == Source::UpdatePolicy::Invalid)
      throw std::invalid_argument("invalid updatePolicy or archive identity");
    if (provider == "nexus" && pin.policy != Source::UpdatePolicy::Latest &&
        pin.file_id <= 0)
      throw std::invalid_argument("missing Nexus fileId");
  } else if (j.contains("updatePolicy") && j.at("updatePolicy") != "latest") {
    throw std::invalid_argument("invalid updatePolicy");
  }

  if (provider == "nexus") {
    ModSourceNexus s;
    s.resolution  = j.value("resolution", "");
    s.game_domain = j.value("gameDomain", "");
    s.mod_id      = j.value("modId", int64_t(0));
    if (j.contains("fileId"))
      s.file_id = j["fileId"].get<int64_t>();
    if (j.contains("version"))
      s.version = j["version"].get<std::string>();
    if (j.contains("fileName"))
      s.file_name = j["fileName"].get<std::string>();
    if (j.contains("fileSize"))
      s.file_size = j["fileSize"].get<int64_t>();
    if (j.contains("sha256"))
      s.sha256 = j["sha256"].get<std::string>();
    if (j.contains("md5"))
      s.md5 = j["md5"].get<std::string>();
    s.update_policy = j.value("updatePolicy", "exact");
    return s;
  }
  if (provider == "loverslab") {
    ModSourceLoversLab s;
    s.resolution = j.value("resolution", "browser");
    if (j["modId"].is_number())
      s.mod_id = j["modId"].get<int64_t>();
    else
      s.mod_id = j["modId"].get<std::string>();
    s.section_slug = j.value("sectionSlug", "");
    if (j.contains("version"))
      s.version = j["version"].get<std::string>();
    if (j.contains("fileName"))
      s.file_name = j["fileName"].get<std::string>();
    if (j.contains("sha256"))
      s.sha256 = j["sha256"].get<std::string>();
    s.update_policy = j.value("updatePolicy", "exact");
    return s;
  }
  if (provider == "modpub") {
    ModSourceModPub s;
    s.resolution = j.value("resolution", "browser");
    if (j["modId"].is_number())
      s.mod_id = j["modId"].get<int64_t>();
    else
      s.mod_id = j["modId"].get<std::string>();
    if (j.contains("version"))
      s.version = j["version"].get<std::string>();
    if (j.contains("fileName"))
      s.file_name = j["fileName"].get<std::string>();
    if (j.contains("sha256"))
      s.sha256 = j["sha256"].get<std::string>();
    s.update_policy = j.value("updatePolicy", "exact");
    return s;
  }
  if (provider == "steam_workshop") {
    ModSourceSteamWorkshop s;
    s.resolution       = j.value("resolution", "client-subscription");
    s.app_id           = j.value("appId", int64_t(0));
    s.workshop_item_id = j.value("workshopItemId", int64_t(0));
    if (j.contains("version") && !j["version"].is_null())
      s.version = j["version"].get<std::string>();
    s.update_policy = j.value("updatePolicy", "latest");
    return s;
  }
  if (provider == "direct") {
    ModSourceDirect s;
    s.resolution = j.value("resolution", "");
    s.url        = j.value("url", "");
    if (!network::valid_download_url(s.url))
      throw std::invalid_argument("direct download requires HTTPS");
    if (j.contains("version"))
      s.version = j["version"].get<std::string>();
    if (j.contains("fileName"))
      s.file_name = j["fileName"].get<std::string>();
    if (j.contains("sha256"))
      s.sha256 = j["sha256"].get<std::string>();
    s.update_policy = j.value("updatePolicy", "exact");
    return s;
  }
  if (provider == "embedded") {
    ModSourceEmbedded s;
    s.resolution = j.value("resolution", "archive");
    s.root       = j.value("root", "");
    if (j.contains("files")) {
      for (const auto &fj : j["files"]) {
        ModSourceEmbedded::File f;
        f.path   = fj.value("path", "");
        f.size   = fj.value("size", int64_t(0));
        f.sha256 = fj.value("sha256", "");
        s.files.push_back(std::move(f));
      }
    }
    return s;
  }

  // Unknown provider - return default nexus with empty fields
  return ModSourceNexus{};
}

static ModCategory parse_category(const std::string &s) {
  if (s == "required")
    return ModCategory::Required;
  if (s == "recommended")
    return ModCategory::Recommended;
  return ModCategory::Optional;
}

ModEntry parse_mod_entry(const nlohmann::json &j) {
  ModEntry m;
  m.id       = j.value("id", "");
  m.name     = j.value("name", "");
  m.phase    = j.value("phase", 0);
  m.category = parse_category(j.value("category", ""));
  if (j.contains("source"))
    m.source = parse_mod_source(j["source"]);
  if (j.contains("installerChoices")) {
    InstallerChoices ic;
    const auto &icj = j["installerChoices"];
    ic.type         = icj.value("type", "");
    if (icj.contains("selections")) {
      for (auto it = icj["selections"].begin(); it != icj["selections"].end(); ++it) {
        std::vector<std::string> vals;
        for (const auto &v : *it)
          vals.push_back(v.get<std::string>());
        ic.selections[it.key()] = std::move(vals);
      }
    }
    m.installer_choices = std::move(ic);
  }
  return m;
}

ExecutableEntry parse_executable_entry(const nlohmann::json &j) {
  ExecutableEntry e;
  e.id            = j.value("id", "");
  e.source_mod_id = j.value("sourceModId", "");
  e.relative_path = j.value("relativePath", "");
  if (j.contains("arguments")) {
    for (const auto &a : j["arguments"])
      e.arguments.push_back(a.get<std::string>());
  }
  if (j.contains("envVars")) {
    for (auto it = j["envVars"].begin(); it != j["envVars"].end(); ++it)
      e.env_vars[it.key()] = it.value().get<std::string>();
  }
  e.working_dir                 = j.value("workingDir", "");
  e.role                        = j.value("role", "");
  e.auto_run                    = j.value("autoRun", false);
  e.rerun_on_modset_change      = j.value("rerunOnModsetChange", false);
  e.requires_virtual_fs_visible = j.value("requiresVirtualFsVisible", false);
  if (j.contains("output")) {
    ExecOutput o;
    const auto &oj     = j["output"];
    o.path             = oj.value("path", "");
    o.arg_name         = oj.value("argName", "");
    o.capture          = oj.value("capture", "");
    o.synthetic_mod_id = oj.value("syntheticModId", "");
    e.output           = std::move(o);
  }
  auto parse_exec_plat = [](const nlohmann::json &j) {
    ExecPlatformOverride po;
    if (j.contains("envVars")) {
      for (auto it = j["envVars"].begin(); it != j["envVars"].end(); ++it)
        po.env_vars[it.key()] = it.value().get<std::string>();
    }
    po.launch_options     = j.value("launchOptions", "");
    po.proton_version_pin = j.value("protonVersionPin", "");
    if (j.contains("steamOverlay"))
      po.steam_overlay = j["steamOverlay"].get<bool>();
    return po;
  };
  if (j.contains("platform")) {
    const auto &plat = j["platform"];
    if (plat.contains("linux"))
      e.platform.linux_plat = parse_exec_plat(plat["linux"]);
    if (plat.contains("macos"))
      e.platform.macos = parse_exec_plat(plat["macos"]);
    if (plat.contains("windows"))
      e.platform.windows = parse_exec_plat(plat["windows"]);
  }
  return e;
}

PatchEntry parse_patch_entry(const nlohmann::json &j) {
  PatchEntry p;
  p.mod_id = j.value("modId", "");
  if (j.contains("sequence") && !j["sequence"].is_null())
    p.sequence = j["sequence"].get<int>();
  p.target_path      = j.value("targetPath", "");
  p.base_file_sha256 = j.value("baseFileSha256", "");
  p.algorithm        = j.value("algorithm", "");
  p.payload_base64   = j.value("payloadBase64", "");
  return p;
}

// ---------------------------------------------------------------------------
// Embedded mod payload (files/<root>/)
// ---------------------------------------------------------------------------

bool extract_embedded_mod(const Gmmpack &pack, const std::string &mod_id,
                          const std::filesystem::path &dest_dir, std::string &error) {
  const ModEntry *entry = find_mod(pack, mod_id);
  if (entry == nullptr) {
    error = "no mod entry '" + mod_id + "' in pack";
    return false;
  }
  const auto *src = std::get_if<ModSourceEmbedded>(&entry->source);
  if (src == nullptr) {
    error = "mod '" + mod_id + "' is not an embedded source";
    return false;
  }

  if (src->root.empty()) {
    error = "mod '" + mod_id + "' has no payload root";
    return false;
  }
  const std::string root = "files/" + src->root + "/";
  // Verify every file before writing anything: a half-written mod folder is
  // worse than no mod folder.
  std::vector<std::pair<std::string, const ArchiveFile *>> resolved;
  for (const auto &f : src->files) {
    // Reject a payload path that would escape dest_dir.
    if (!valid_archive_path(f.path)) {
      error = "mod '" + mod_id + "' has an unsafe payload path: " + f.path;
      return false;
    }
    auto it = std::find_if(pack.payload.begin(), pack.payload.end(),
                           [&](const ArchiveFile &af) {
                             return af.path == root + f.path;
                           });
    if (it == pack.payload.end()) {
      error = "mod '" + mod_id + "' payload is missing " + root + f.path;
      return false;
    }
    if (static_cast<int64_t>(it->content.size()) != f.size) {
      error = "mod '" + mod_id + "' payload size mismatch for " + f.path;
      return false;
    }
    if (!f.sha256.empty() && sha256_hex(it->content) != f.sha256) {
      error = "mod '" + mod_id + "' payload sha256 mismatch for " + f.path;
      return false;
    }
    resolved.emplace_back(f.path, &*it);
  }

  std::error_code ec;
  for (const auto &[rel, af] : resolved) {
    const auto out = dest_dir / std::u8string(rel.begin(), rel.end());
    std::filesystem::create_directories(out.parent_path(), ec);
    if (ec) {
      error = "cannot create " + out.parent_path().string() + ": " + ec.message();
      return false;
    }
    std::ofstream os(out, std::ios::binary | std::ios::trunc);
    if (!os.is_open()) {
      error = "cannot write " + out.string();
      return false;
    }
    os.write(af->content.data(), static_cast<std::streamsize>(af->content.size()));
  }
  return true;
}

// parse_tree() lives in tree_parser.cpp (pure JSON, no archive I/O).
// unpacker.h re-declares it for backward compatibility.

// ---------------------------------------------------------------------------
// Top-level: unpack + validate
// ---------------------------------------------------------------------------

UnpackResult unpack_gmmpack(const std::filesystem::path &archive_path,
                            const std::filesystem::path &schema_dir) {
  UnpackResult result;

  // Load schema set
  SchemaSet schemas = load_schema_set(schema_dir);

  // Stage 1: Extract archive
  auto extract = extract_archive(archive_path);
  if (!extract.ok) {
    result.diagnostics = std::move(extract.diagnostics);
    return result;
  }

  // Reject unknown major versions
  if (extract.manifest_json.contains("gmmpackSchema") &&
      extract.manifest_json["gmmpackSchema"].is_string()) {
    std::string ver = extract.manifest_json["gmmpackSchema"].get<std::string>();
    auto dot1       = ver.find('.');
    if (dot1 != std::string::npos) {
      int major = 0;
      try {
        major = std::stoi(ver.substr(0, dot1));
      } catch (...) {
        major = -1;
      }
      if (major != 1) {
        result.diagnostics.push_back({Diagnostic::Severity::Error, "gmmpackSchema",
                                      "unsupported major version: " + ver +
                                          " (only major version 1 is supported)"});
        result.diagnostics.insert(result.diagnostics.end(), extract.diagnostics.begin(),
                                  extract.diagnostics.end());
        return result;
      }
    }
  }

  // Stage 1b: Archive integrity
  auto integrity_diag =
      verify_archive_integrity(extract.archive, extract.manifest_json);
  bool integrity_ok = true;
  for (const auto &d : integrity_diag) {
    if (d.severity == Diagnostic::Severity::Error) {
      integrity_ok = false;
      break;
    }
  }
  result.diagnostics.insert(result.diagnostics.end(), integrity_diag.begin(),
                            integrity_diag.end());
  if (!integrity_ok) {
    return result;
  }

  // Stage 2: Schema validation
  auto schema_diag = validate_schemas(extract.archive, extract.manifest_json, schemas);
  bool schema_ok   = true;
  for (const auto &d : schema_diag) {
    if (d.severity == Diagnostic::Severity::Error) {
      schema_ok = false;
      break;
    }
  }
  result.diagnostics.insert(result.diagnostics.end(), schema_diag.begin(),
                            schema_diag.end());
  if (!schema_ok) {
    return result;
  }

  // Parse manifest
  result.pack.manifest = parse_manifest(extract.manifest_json);

  // Parse all other files
  for (const auto &f : extract.archive.files) {
    if (f.path == "manifest.json" || f.path == "instructions.md") {
      if (f.path == "instructions.md") {
        result.pack.instructions = f.content;
      }
      continue;
    }

    // Embedded mod payload: raw bytes, carried as-is (per-file integrity is
    // checked by extract_embedded_mod against the hashes in the mod entry).
    if (f.path.rfind("files/", 0) == 0) {
      result.pack.payload.push_back(f);
      continue;
    }

    nlohmann::json parsed;
    try {
      parsed = nlohmann::json::parse(f.content);
    } catch (...) {
      continue;
    }

    if (f.path.rfind("mods/", 0) == 0) {
      try {
        result.pack.mods.push_back(parse_mod_entry(parsed));
      } catch (const std::exception &e) {
        result.diagnostics.push_back({Diagnostic::Severity::Error, f.path, e.what()});
        return result;
      }
    } else if (f.path.rfind("executables/", 0) == 0) {
      result.pack.executables.push_back(parse_executable_entry(parsed));
    } else if (f.path.rfind("patches/", 0) == 0) {
      auto patch         = parse_patch_entry(parsed);
      patch.archive_path = f.path;
      result.pack.patches.push_back(std::move(patch));
    } else if (f.path.rfind("ini/", 0) == 0) {
      result.pack.ini_edits.push_back(parse_ini_entry(parsed));
    } else if (f.path == "tree.json") {
      result.pack.tree = parse_tree(parsed);
    }
  }

  // Stage 3: Referential integrity
  auto ref_diag = check_referential_integrity(result.pack);
  result.diagnostics.insert(result.diagnostics.end(), ref_diag.begin(), ref_diag.end());

  // Check for hard errors
  for (const auto &d : result.diagnostics) {
    if (d.severity == Diagnostic::Severity::Error) {
      return result;
    }
  }

  result.ok = true;
  return result;
}

}  // namespace engine::gmmpack
