#include "engine/modpack/gmmpack/unpacker.h"
#include "engine/modpack/gmmpack/ini_edit_parser.h"
#include "engine/modpack/gmmpack/schema_validator.h"
#include "engine/modpack/gmmpack/tree_parser.h"

#include "engine/network/network_manager.h"
#include "engine/source/update_policy.h"

#include <archive.h>
#include <archive_entry.h>
#include <openssl/evp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include <QString>
#include <QTemporaryDir>

#include "platform/platform.h"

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

static constexpr const char *schema_names[] = {
    "manifest.schema.json", "mod.schema.json", "executable.schema.json",
    "patch.schema.json",    "ini.schema.json", "tree.schema.json",
};

SchemaSet load_schema_set(const std::filesystem::path &schema_dir) {
  SchemaSet schemas;
  if (schema_dir.empty())
    return schemas;
  for (const char *name : schema_names) {
    std::ifstream f(schema_dir / name);
    if (f) {
      auto schema = nlohmann::json::parse(f, nullptr, false);
      if (schema.is_discarded())
        continue;
      try {
        SchemaValidator{}.check_rules(schema);
      } catch (const std::invalid_argument &) {
        continue;  // check_schema_set names missing or invalid documents.
      } catch (const std::length_error &) {
        continue;
      }
      schemas.emplace(name, std::move(schema));
    }
  }
  return schemas;
}

std::filesystem::path find_schema_dir(const std::filesystem::path &app_dir) {
  std::string missing;
  return find_schema_dir(app_dir, missing);
}

std::filesystem::path find_schema_dir(const std::filesystem::path &app_dir,
                                      std::string &missing) {
  missing.clear();
  if (!app_dir.is_absolute())
    return {};
  size_t best = std::size(schema_names) + 1;
  for (const auto &dir : {app_dir / "schemas",
                          app_dir / ".." / "share" / "gamemodmanager" / "schemas"}) {
    std::error_code ec;
    size_t count = 0;
    std::string absent;
    for (const auto *name : schema_names) {
      if (!std::filesystem::is_regular_file(dir / name, ec)) {
        if (count++)
          absent += ", ";
        absent += name;
      }
    }
    if (!count) {
      missing.clear();
      return dir;
    }
    if (count < best) {
      best = count;
      missing = std::move(absent);
    }
  }
  return {};
}

static nlohmann::json parse_document(const std::string &text) {
  // Bound recursive schema validation and tree conversion, even for small files.
  size_t events = 0;
  using Event = nlohmann::json::parse_event_t;
  std::vector<std::set<std::string>> keys;
  return nlohmann::json::parse(text, [&](int depth, Event event, nlohmann::json &value) {
    if (++events > 1000000)
      throw std::invalid_argument("JSON document complexity limit exceeded");
    if (depth > 64)
      throw std::invalid_argument("JSON nesting limit exceeded");
    if (event == Event::object_start)
      keys.emplace_back();
    else if (event == Event::object_end)
      keys.pop_back();
    else if (event == Event::key &&
             !keys.back().insert(value.get_ref<const std::string &>()).second)
      throw std::invalid_argument("duplicate JSON object key");
    return true;
  });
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

static constexpr size_t kMaxArchivePathBytes = 4096;

bool valid_archive_path(std::string_view path) {
  if (path.size() > kMaxArchivePathBytes ||
      QString::fromUtf8(path.data(), static_cast<qsizetype>(path.size())).toStdString() != path)
    return false;
  while (true) {
    const auto slash = path.find('/');
    const auto part = path.substr(0, slash);
    // Trailing dots include both "." and "..", but allow "a..b".
    if (part.empty() || part.back() == '.' || part.back() == ' ' ||
        part.find_first_of("\\:<>\"|?*") != std::string_view::npos ||
        std::any_of(part.begin(), part.end(), [](unsigned char c) { return c < 32; }))
      return false;
    auto stem = std::string(part.substr(0, part.find('.')));
    while (!stem.empty() && stem.back() == ' ')
      stem.pop_back();
    for (char &c : stem)
      if (c >= 'a' && c <= 'z')
        c -= 'a' - 'A';
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
        stem == "CONIN$" || stem == "CONOUT$" ||
        ((stem.starts_with("COM") || stem.starts_with("LPT")) &&
         ((stem.size() == 4 && stem[3] >= '0' && stem[3] <= '9') ||
          stem.substr(3) == "¹" || stem.substr(3) == "²" || stem.substr(3) == "³")))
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

  // Check aliases independently of the host filesystem and archive order.
  std::map<std::string, bool> names;  // normalized name -> directory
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
    if (!name || !*name || std::strlen(name) > kMaxArchivePathBytes)
      return fail("", "missing or oversized archive pathname");
    std::string path(name);
    if (archive_entry_hardlink(entry) || archive_entry_symlink(entry))
      return fail(path, "archive links are not supported");
    // ZIP writers often emit directory headers alongside the actual files.
    // A single trailing slash is valid on those headers only.
    const bool directory = archive_entry_filetype(entry) == AE_IFDIR;
    if (directory && path.ends_with('/'))
      path.pop_back();
    if (!valid_archive_path(path))
      return fail(path, "invalid archive path");
    if (!names.emplace(archive_path_key(path), directory).second)
      return fail(path, "duplicate archive entry");

    const auto size = archive_entry_size(entry);
    if (directory) {
      if (archive_entry_size_is_set(entry) && size != 0)
        return fail(path, "unexpected directory data");
      if (archive_read_data_skip(a) != ARCHIVE_OK)
        return fail(path, "invalid archive directory");
      continue;
    }
    if (archive_entry_filetype(entry) != AE_IFREG)
      return fail(path, "archive entry is not a regular file");

    std::string content;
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

    if (!result.archive.path_index.emplace(path, result.archive.files.size()).second)
      return fail(path, "duplicate archive entry");
    result.archive.files.push_back({std::move(path), std::move(content)});
  }

  if (archive_read_close(a) != ARCHIVE_OK)
    return fail("", "cannot close archive: " + archive_error_msg(a));

  for (const auto &[key, directory] : names) {
    if (directory)
      continue;
    const auto prefix = key + '/';
    auto child = names.lower_bound(prefix);
    if (child != names.end() && child->first.starts_with(prefix))
      return fail(key, "archive file also used as directory");
  }

  // Parse manifest.json
  auto it = result.archive.path_index.find("manifest.json");
  if (it == result.archive.path_index.end()) {
    result.diagnostics.push_back(
        {Diagnostic::Severity::Error, "", "archive does not contain manifest.json"});
    return result;
  }

  try {
    result.manifest_json =
        parse_document(result.archive.files[it->second].content);
  } catch (const std::exception &e) {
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
    const auto &expected = it.value().get_ref<const std::string &>();
    if (expected.size() != 71) {
      diag.push_back({Diagnostic::Severity::Error, "archive.fileHashes." + path,
                      "expected sha256: followed by 64 hex digits"});
      continue;
    }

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

static Diagnostics check_schema_set(const SchemaSet &schemas) {
  Diagnostics diag;
  for (const char *name : schema_names) {
    auto it = schemas.find(name);
    if (it == schemas.end() || !it->second.is_object() ||
        !it->second.contains("type") || it->second.at("type") != "object" ||
        !it->second.contains("required") || !it->second.at("required").is_array() ||
        it->second.at("required").empty() || !it->second.contains("properties") ||
        !it->second.at("properties").is_object() || it->second.at("properties").empty())
      diag.push_back({Diagnostic::Severity::Error, name, "missing or invalid schema"});
    else {
      try {
        SchemaValidator{}.check_rules(it->second);
      } catch (const std::exception &e) {
        diag.push_back({Diagnostic::Severity::Error, name, e.what()});
      }
    }
  }
  return diag;
}

static void check_provider(const std::string &provider) {
  if (provider != "nexus" && provider != "loverslab" && provider != "modpub" &&
      provider != "steam_workshop" && provider != "direct" && provider != "embedded")
    throw std::invalid_argument("unsupported mod provider: " + provider);
}

// The exporter only needs diagnostics. Import consumes each validated document
// immediately, keeping neither a second JSON tree nor a second parsing pass.
static Diagnostics validate_documents(const ArchiveContents &archive,
                                      const nlohmann::json &manifest_json,
                                      const SchemaSet &schemas, Gmmpack *pack) {
  Diagnostics diag;
  SchemaValidator validator;
  auto validate = [&](const nlohmann::json &doc, const std::string &schema_name,
                      const std::string &path) {
    auto errors = validator.validate(doc, schemas.at(schema_name));
    for (auto &d : errors) {
      d.path = d.path.empty() ? path : path + "/" + d.path;
      diag.push_back(std::move(d));
    }
    return errors.empty();
  };

  try {
    if (validate(manifest_json, "manifest.schema.json", "manifest.json") && pack)
      pack->manifest = parse_manifest(manifest_json);
  } catch (const std::exception &e) {
    diag.push_back({Diagnostic::Severity::Error, "manifest.json", e.what()});
  }

  for (const auto &f : archive.files) {
    if (f.path == "manifest.json" || f.path == "instructions.md" ||
        f.path.starts_with("files/"))
      continue;

    std::string schema_name;
    if (f.path.starts_with("mods/"))
      schema_name = "mod.schema.json";
    else if (f.path.starts_with("executables/"))
      schema_name = "executable.schema.json";
    else if (f.path.starts_with("patches/"))
      schema_name = "patch.schema.json";
    else if (f.path.starts_with("ini/"))
      schema_name = "ini.schema.json";
    else if (f.path == "tree.json")
      schema_name = "tree.schema.json";
    else {
      diag.push_back({Diagnostic::Severity::Warning, f.path, "unknown archive entry ignored"});
      continue;
    }

    try {
      const auto doc = parse_document(f.content);
      if (schema_name == "mod.schema.json" && doc.contains("source")) {
        const auto &source = doc.at("source");
        if (source.contains("provider") && source.at("provider").is_string())
          check_provider(source.at("provider").get<std::string>());
      }
      if (!validate(doc, schema_name, f.path))
        continue;
      if (schema_name == "ini.schema.json") {
        auto ini = parse_ini_entry(doc);
        if (pack)
          pack->ini_edits.push_back(std::move(ini));
      } else if (pack) {
        if (schema_name == "mod.schema.json")
          pack->mods.push_back(parse_mod_entry(doc));
        else if (schema_name == "executable.schema.json")
          pack->executables.push_back(parse_executable_entry(doc));
        else if (schema_name == "patch.schema.json") {
          auto patch = parse_patch_entry(doc);
          patch.archive_path = f.path;
          pack->patches.push_back(std::move(patch));
        } else if (schema_name == "tree.schema.json")
          pack->tree = parse_tree(doc);
      }
    } catch (const std::exception &e) {
      diag.push_back({Diagnostic::Severity::Error, f.path, e.what()});
    }
  }
  return diag;
}

Diagnostics validate_schemas(const ArchiveContents &archive,
                             const nlohmann::json &manifest_json,
                             const SchemaSet &schemas) {
  auto diag = check_schema_set(schemas);
  if (!diag.empty())
    return diag;
  return validate_documents(archive, manifest_json, schemas, nullptr);
}

// ---------------------------------------------------------------------------
// Stage 3: Referential integrity
// ---------------------------------------------------------------------------

Diagnostics check_referential_integrity(const Gmmpack &pack) {
  Diagnostics diag = validate_tree(pack.tree);
  if (!diag.empty())
    return diag;

  // Build ID sets
  std::unordered_set<std::string> mod_ids;
  for (const auto &m : pack.mods)
    if (!mod_ids.insert(m.id).second)
      diag.push_back({Diagnostic::Severity::Error, "mods", "duplicate mod id: " + m.id});

  std::unordered_set<std::string> exec_ids;
  for (const auto &e : pack.executables)
    if (!exec_ids.insert(e.id).second)
      diag.push_back({Diagnostic::Severity::Error, "executables", "duplicate executable id: " + e.id});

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

// JSON Schema permits integral floats. Check range before narrowing into
// the model, including unsigned JSON values above the signed maximum.
template <typename T>
static T integer_field(const nlohmann::json &object, const char *name) {
  const auto &v = object.at(name);
  if (v.is_number_unsigned()) {
    const auto n = v.get<uint64_t>();
    if (n <= static_cast<uint64_t>(std::numeric_limits<T>::max()))
      return static_cast<T>(n);
  } else if (v.is_number_integer()) {
    const auto n = v.get<int64_t>();
    if (n >= std::numeric_limits<T>::min() && n <= std::numeric_limits<T>::max())
      return static_cast<T>(n);
  } else if (v.is_number_float()) {
    const auto n = v.get<double>();
    const auto bound = std::ldexp(1.0, std::numeric_limits<T>::digits);
    if (n >= -bound && n < bound && std::trunc(n) == n)
      return static_cast<T>(n);
  }
  throw std::invalid_argument(std::string(name) + " is not a representable integer");
}

Manifest parse_manifest(const nlohmann::json &j) {
  Manifest m;
  m.gmmpack_schema = j.value("gmmpackSchema", "");
  m.id             = j.value("id", "");
  m.revision       = integer_field<int>(j, "revision");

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
    s.mod_id      = integer_field<int64_t>(j, "modId");
    if (j.contains("fileId"))
      s.file_id = integer_field<int64_t>(j, "fileId");
    if (j.contains("version"))
      s.version = j["version"].get<std::string>();
    if (j.contains("fileName"))
      s.file_name = j["fileName"].get<std::string>();
    if (j.contains("fileSize"))
      s.file_size = integer_field<int64_t>(j, "fileSize");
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
    if (j.at("modId").is_number())
      s.mod_id = integer_field<int64_t>(j, "modId");
    else
      s.mod_id = j.at("modId").get<std::string>();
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
    if (j.at("modId").is_number())
      s.mod_id = integer_field<int64_t>(j, "modId");
    else
      s.mod_id = j.at("modId").get<std::string>();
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
    s.app_id           = integer_field<int64_t>(j, "appId");
    s.workshop_item_id = integer_field<int64_t>(j, "workshopItemId");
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
        f.size   = integer_field<int64_t>(fj, "size");
        f.sha256 = fj.value("sha256", "");
        s.files.push_back(std::move(f));
      }
    }
    return s;
  }

  throw std::invalid_argument("unsupported mod provider: " + provider);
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
  m.phase    = j.contains("phase") ? integer_field<int>(j, "phase") : 0;
  m.category = parse_category(j.value("category", ""));
  m.source = parse_mod_source(j.at("source"));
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
    p.sequence = integer_field<int>(j, "sequence");
  p.target_path      = j.value("targetPath", "");
  p.base_file_sha256 = j.value("baseFileSha256", "");
  p.algorithm        = j.value("algorithm", "");
  p.payload_base64   = j.value("payloadBase64", "");
  return p;
}

// ---------------------------------------------------------------------------
// Embedded mod payload (files/<root>/)
// ---------------------------------------------------------------------------

namespace fs = std::filesystem;

bool extract_embedded_mod(const Gmmpack &pack, const std::string &mod_id,
                          const std::filesystem::path &dest_dir, std::string &error) try {
  if (mod_id.empty() || mod_id.size() > 1024 || mod_id.front() == '-' || mod_id.back() == '-' ||
      mod_id.find("--") != std::string::npos ||
      mod_id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") !=
          std::string::npos || !valid_archive_path(mod_id)) {
    error = "invalid embedded mod id: " + mod_id;
    return false;
  }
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

  if (!valid_archive_path(src->root) || src->files.empty()) {
    error = "mod '" + mod_id + "' has an invalid or empty payload";
    return false;
  }
  const std::string root = "files/" + src->root + "/";
  // Verify every file before writing anything: a half-written mod folder is
  // worse than no mod folder.
  std::vector<std::pair<std::string, const ArchiveFile *>> resolved;
  std::unordered_map<std::string_view, const ArchiveFile *> payload;
  for (const auto &file : pack.payload)
    payload.emplace(file.path, &file);
  std::unordered_set<std::string_view> requested;
  for (const auto &f : src->files) {
    if (root.size() + f.path.size() > kMaxArchivePathBytes || !valid_archive_path(f.path) ||
        !requested.insert(f.path).second) {
      error = "mod '" + mod_id + "' has an unsafe payload path: " + f.path;
      return false;
    }
    auto it = payload.find(root + f.path);
    if (it == payload.end()) {
      error = "mod '" + mod_id + "' payload is missing " + root + f.path;
      return false;
    }
    const auto *file = it->second;
    if (static_cast<int64_t>(file->content.size()) != f.size) {
      error = "mod '" + mod_id + "' payload size mismatch for " + f.path;
      return false;
    }
    if (f.sha256.size() != 64 || sha256_hex(file->content) != f.sha256) {
      error = "mod '" + mod_id + "' payload sha256 mismatch for " + f.path;
      return false;
    }
    resolved.emplace_back(f.path, file);
  }

  const auto absolute = fs::absolute(dest_dir);
  if (!absolute.has_filename() || absolute.filename() == "." ||
      absolute.filename() == "..") {
    error = "invalid embedded mod destination";
    return false;
  }
  fs::create_directories(absolute.parent_path());
  const auto parent = fs::canonical(absolute.parent_path());
  const auto dest = parent / absolute.filename();
  if (fs::symlink_status(dest).type() != fs::file_type::not_found) {
    error = "destination already exists: " + dest.string();
    return false;
  }

  QTemporaryDir stage(QString::fromStdU16String((parent / ".gmm-stage-XXXXXX").u16string()));
  if (!stage.isValid()) {
    error = "cannot create staging folder in " + parent.string();
    return false;
  }
  const fs::path staging_path(stage.path().toStdU16String());
  for (const auto &[rel, af] : resolved) {
    const fs::path relative(std::u8string(rel.begin(), rel.end()));
    auto dir = staging_path;
    for (const auto &part : relative.parent_path()) {
      dir /= part;
      if (!fs::create_directory(dir) &&
          (!fs::is_directory(fs::symlink_status(dir)) || fs::canonical(dir) != dir)) {
        error = "unsafe staging directory for " + rel;
        return false;
      }
    }
    // Exclusive creation rejects duplicate paths, links and filesystem aliases.
    const auto out = dir / relative.filename();
    if (engine::write_exclusive_file(out, af->content,
                                     fs::perms::owner_read | fs::perms::owner_write) !=
        engine::ExclusiveWriteResult::Written) {
      error = "cannot finish staged file " + rel;
      return false;
    }
  }
  if (const auto ec = engine::rename_no_replace(staging_path, dest)) {
    error = "cannot install " + mod_id + ": " + ec.message();
    return false;
  }
  stage.setAutoRemove(false);
  return true;
} catch (const std::exception &e) {
  error = e.what();
  return false;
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
  result.diagnostics = check_schema_set(schemas);
  if (!result.diagnostics.empty())
    return result;

  // Stage 1: Extract archive
  auto extract = extract_archive(archive_path);
  if (!extract.ok) {
    result.diagnostics = std::move(extract.diagnostics);
    return result;
  }

  // Check full decimal components without converting untrusted digits to int.
  const auto version = extract.manifest_json.find("gmmpackSchema");
  const auto valid_version = [](std::string_view v) {
    if (v.size() > 1024 || !v.starts_with("1."))
      return false;
    v.remove_prefix(2);
    const auto dot = v.find('.');
    const auto decimal = [](std::string_view part) {
      return !part.empty() && (part.size() == 1 || part.front() != '0') &&
             part.find_first_not_of("0123456789") == std::string_view::npos;
    };
    return dot != std::string_view::npos && decimal(v.substr(0, dot)) &&
           decimal(v.substr(dot + 1));
  };
  if (version == extract.manifest_json.end() || !version->is_string() ||
      !valid_version(version->get_ref<const std::string &>())) {
    result.diagnostics.push_back({Diagnostic::Severity::Error, "manifest.json/gmmpackSchema",
                                  "invalid or unsupported version (expected 1.MINOR.PATCH)"});
    return result;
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

  Gmmpack pack;
  result.diagnostics =
      validate_documents(extract.archive, extract.manifest_json, schemas, &pack);
  for (const auto &d : result.diagnostics)
    if (d.severity == Diagnostic::Severity::Error)
      return result;

  for (auto &f : extract.archive.files) {
    if (f.path == "instructions.md")
      pack.instructions = std::move(f.content);
    else if (f.path.starts_with("files/"))
      pack.payload.push_back(std::move(f));
  }

  // Tree order is priority. Unlisted mods follow in stable ID order.
  std::unordered_map<std::string, size_t> priority;
  // Avoid copying the entire separator path once per mod.
  auto index_nodes = [&](auto &visit, const std::vector<TreeNode> &nodes) -> void {
    for (const auto &node : nodes) {
      if (const auto *sep = std::get_if<SeparatorNode>(&node.data))
        visit(visit, sep->children);
      else if (const auto *mod = std::get_if<ModNode>(&node.data))
        priority.emplace(mod->id, priority.size());
    }
  };
  index_nodes(index_nodes, pack.tree.nodes);
  auto rank = [&](const ModEntry &mod) {
    auto it = priority.find(mod.id);
    return it == priority.end() ? priority.size() : it->second;
  };
  std::sort(pack.mods.begin(), pack.mods.end(), [&](const auto &lhs, const auto &rhs) {
    return rank(lhs) == rank(rhs) ? lhs.id < rhs.id : rank(lhs) < rank(rhs);
  });
  result.pack = std::move(pack);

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
