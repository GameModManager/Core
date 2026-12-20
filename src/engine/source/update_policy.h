#pragma once

// A supplied digest is binding even for latest. Prefer refers to the pinned
// file only: an explicit provider fallback selects a different identity.

#include <cstdint>
#include <string>
#include <string_view>

namespace engine::Source {

// ---------------------------------------------------------------------------
// Update policy enum
// ---------------------------------------------------------------------------

enum class UpdatePolicy {
  Exact,   // pin to specific fileId/version/hash
  Latest,  // fetch whatever source currently has
  Prefer,
  Invalid,
};

// ---------------------------------------------------------------------------
// Source pin - pack-declared identity (from mods/<id>.json source block)
// ---------------------------------------------------------------------------

struct SourcePin {
  UpdatePolicy policy = UpdatePolicy::Exact;
  std::string version;
  std::string sha256;  // 64-char lowercase hex
  int64_t file_id   = 0;
  int64_t file_size = 0;
  std::string file_name;
  bool size_declared = false;
};

// ---------------------------------------------------------------------------
// Resolved identity - what the provider actually obtained
// ---------------------------------------------------------------------------

struct ResolvedIdentity {
  std::string version;
  std::string sha256;  // computed after download
  int64_t file_id   = 0;
  int64_t file_size = -1;  // unknown, distinct from an empty file
};

// ---------------------------------------------------------------------------
// Verification result
// ---------------------------------------------------------------------------

enum class PinVerdict {
  Match,
  Mismatch,
  NoPin,
  Incomplete,  // declared evidence missing or unreadable
};

struct VerifyResult {
  PinVerdict verdict = PinVerdict::NoPin;
  std::string message;  // human-readable outcome for diagnostics
};

// ---------------------------------------------------------------------------
// Core API
// ---------------------------------------------------------------------------

// Only an absent policy defaults to Exact. Invalid input fails verification.
SourcePin parse_source_pin(const std::string &source_json);

// All declared byte constraints and pinned file IDs must be comparable and agree.
VerifyResult verify_resolved(const SourcePin &pin, const ResolvedIdentity &resolved);

// Verify a downloaded file's SHA-256 against an expected hash.
// Returns true if hashes match, false otherwise.
// Returns false if the file cannot be read.
bool verify_file_hash(const std::string &expected_sha256, const std::string &file_path);

// Compute SHA-256 of a file. Returns the 64-char lowercase hex string,
// or empty string on failure.
std::string compute_file_sha256(const std::string &file_path);

}  // namespace engine::Source
