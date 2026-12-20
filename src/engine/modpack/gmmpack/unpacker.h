#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "engine/modpack/gmmpack/types.h"

namespace engine::gmmpack {

inline constexpr std::size_t kMaxArchiveEntries = 16384;
inline constexpr std::size_t kMaxArchiveFileBytes = 256ULL * 1024 * 1024;
inline constexpr std::size_t kMaxArchiveTotalBytes = 512ULL * 1024 * 1024;

// Load schema JSON files from a directory. The directory should contain
// manifest.schema.json, mod.schema.json, executable.schema.json,
// patch.schema.json, ini.schema.json, tree.schema.json.
// Returns a map of filename -> parsed JSON.
using SchemaSet = std::unordered_map<std::string, nlohmann::json>;

SchemaSet load_schema_set(const std::filesystem::path &schema_dir);

// Require all six schemas beside the binary or in its installed share directory.
// Never search arbitrary ancestors of the application directory.
std::filesystem::path find_schema_dir(const std::filesystem::path &app_dir);
std::filesystem::path find_schema_dir(const std::filesystem::path &app_dir,
                                      std::string &missing);

// Result of unpacking + validating a .gmmpack archive.
struct UnpackResult {
  bool ok = false;
  Diagnostics diagnostics;
  Gmmpack pack;
};

// Top-level entry point: unpack a .gmmpack archive, run all three validation
// stages, and return the parsed result.
//
// Validation order (from the spec):
//   1. Archive integrity (sha256 per file vs manifest.fileHashes)
//   2. Schema validation (JSON Schema draft 2020-12, strict)
//   3. Referential integrity (cross-file ID checks)
//
// `schema_dir` points to the directory containing the 6 schema JSON files.
// `on_progress` is optional, reports extraction progress.
UnpackResult unpack_gmmpack(const std::filesystem::path &archive_path,
                            const std::filesystem::path &schema_dir);

// The importer and exporter must agree on canonical archive entry names.
bool valid_archive_path(std::string_view path);
// Comparison only. Manifest keys always retain their original UTF-8 bytes.
std::string archive_path_key(std::string_view path);

// Stage 1: Extract all files from the archive into memory + parse manifest.
struct ExtractResult {
  bool ok = false;
  ArchiveContents archive;
  nlohmann::json manifest_json;
  Diagnostics diagnostics;
};

ExtractResult extract_archive(const std::filesystem::path &archive_path);

// Stage 1b: Verify sha256 of every file against manifest.fileHashes.
Diagnostics verify_archive_integrity(const ArchiveContents &archive,
                                     const nlohmann::json &manifest_json);

// Stage 2: Schema-validate all JSON files against their schemas.
Diagnostics validate_schemas(const ArchiveContents &archive,
                             const nlohmann::json &manifest_json,
                             const SchemaSet &schemas);

// Stage 3: Check referential integrity (cross-file ID references).
Diagnostics check_referential_integrity(const Gmmpack &pack);

// Parse validated JSON into typed C++ structs.
// (parse_ini_entry lives in ini_edit_parser.h: the thin parse-only layer.)
Manifest parse_manifest(const nlohmann::json &j);
ModEntry parse_mod_entry(const nlohmann::json &j);
ExecutableEntry parse_executable_entry(const nlohmann::json &j);
PatchEntry parse_patch_entry(const nlohmann::json &j);
TreeRoot parse_tree(const nlohmann::json &j);

// Mod lookup, patch filename parsing and patch chain building are pure queries
// over the model and live in engine/modpack/model.h; re-exported here so the
// format layer and the engine tests keep one spelling of them.
using engine::modpack::build_patch_chains;
using engine::modpack::find_mod;
using engine::modpack::parse_patch_filename;

// Write an embedded mod's files/** payload into dest_dir. Every file's size
// and sha256 are verified against the mod entry BEFORE anything is written, so
// a tampered archive fails without leaving a half-extracted mod behind.
// Publishes a staged directory only if dest_dir is absent. Existing folders,
// files and links are never replaced.
// This one stays format-side: it verifies archive hashes and writes to disk.
bool extract_embedded_mod(const Gmmpack &pack, const std::string &mod_id,
                          const std::filesystem::path &dest_dir, std::string &error);

}  // namespace engine::gmmpack
