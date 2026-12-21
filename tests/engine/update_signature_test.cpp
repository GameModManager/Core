// Ed25519 update verification: valid signature, tampered file, wrong key,
// malformed inputs, and that an unprovisioned build never verifies.

#include "engine/update/update_signature.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using namespace engine::update;

// Throwaway keys; regenerate with tests/engine/update_signature_fixture.sh.
#include "update_signature_fixture.inc"

namespace {
fs::path write_file(const std::string &name, const std::string &data) {
  const auto p = fs::temp_directory_path() / ("gmm_sig_" + name);
  std::ofstream(p, std::ios::binary) << data;
  return p;
}
}  // namespace

TEST_CASE("valid signature verifies") {
  const auto f = write_file("ok", kFixtureMessage);
  CHECK(verify_ed25519_file(f, kFixtureSigHex, kFixturePubHex));
  fs::remove(f);
}

TEST_CASE("tampered file, wrong key and bad input are rejected") {
  const auto f = write_file("bad", std::string(kFixtureMessage) + "x");
  CHECK_FALSE(verify_ed25519_file(f, kFixtureSigHex, kFixturePubHex));
  const auto g = write_file("good", kFixtureMessage);
  CHECK_FALSE(verify_ed25519_file(g, kFixtureSigHex, kFixtureOtherPubHex));
  CHECK_FALSE(verify_ed25519_file(g, "zz", kFixturePubHex));
  CHECK_FALSE(verify_ed25519_file(g, kFixtureSigHex, "abcd"));
  CHECK_FALSE(verify_ed25519_file("/nonexistent/file", kFixtureSigHex, kFixturePubHex));
  fs::remove(f);
  fs::remove(g);
}

TEST_CASE("an unprovisioned build verifies nothing") {
  if (update_signing_enabled())
    return;
  const auto g = write_file("unprov", kFixtureMessage);
  CHECK_FALSE(verify_update_file(g, kFixtureSigHex));
  fs::remove(g);
}
