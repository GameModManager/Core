#pragma once

#include <filesystem>
#include <string_view>

namespace engine::update {

// Ed25519 verification of a downloaded update. The public key is compiled in
// (GMM_UPDATE_PUBLIC_KEY, 64 hex chars); the matching private key lives only in
// the release workflow's secrets and signs each asset into "<asset>.sig"
// (raw 64-byte signature, or its hex form).
//
// An empty compiled key means "no key shipped": every verification fails, so
// automatic installation stays off until a key is provisioned.
bool update_signing_enabled();

// True when `file` was signed by the compiled-in key. `signature` is the
// contents of the .sig file (raw or hex, surrounding whitespace ignored).
bool verify_update_file(const std::filesystem::path &file, std::string_view signature);

// Same check against an explicit key. Exposed for tests.
bool verify_ed25519_file(const std::filesystem::path &file, std::string_view signature,
                         std::string_view public_key_hex);

}  // namespace engine::update
