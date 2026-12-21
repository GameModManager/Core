#include "engine/update/update_signature.h"

#include <openssl/evp.h>

#include <cctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <vector>

#ifndef GMM_UPDATE_PUBLIC_KEY_HEX
#define GMM_UPDATE_PUBLIC_KEY_HEX ""
#endif

namespace engine::update {

namespace {

  constexpr std::string_view kUpdatePublicKeyHex = GMM_UPDATE_PUBLIC_KEY_HEX;

  bool from_hex(std::string_view hex, std::vector<unsigned char> &out) {
    if (hex.size() % 2 != 0)
      return false;
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9')
        return c - '0';
      if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
      if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
      return -1;
    };
    out.clear();
    for (size_t i = 0; i < hex.size(); i += 2) {
      const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
      if (hi < 0 || lo < 0)
        return false;
      out.push_back(static_cast<unsigned char>(hi * 16 + lo));
    }
    return true;
  }

  // Accept the 64 raw bytes or their hex spelling; nothing else.
  bool parse_signature(std::string_view text, std::vector<unsigned char> &out) {
    if (text.size() == 64) {
      out.assign(text.begin(), text.end());
      return true;
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
      text.remove_suffix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
      text.remove_prefix(1);
    return text.size() == 128 && from_hex(text, out);
  }

}  // namespace

bool update_signing_enabled() { return !kUpdatePublicKeyHex.empty(); }

bool verify_ed25519_file(const std::filesystem::path &file, std::string_view signature,
                         std::string_view public_key_hex) {
  std::vector<unsigned char> key, sig;
  if (!from_hex(public_key_hex, key) || key.size() != 32 ||
      !parse_signature(signature, sig) || sig.size() != 64)
    return false;

  std::ifstream in(file, std::ios::binary);
  if (!in)
    return false;
  // Ed25519 signs the whole message (no streaming API), so the update asset is
  // read once into memory. Installers are tens of MB; that is acceptable here.
  const std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
  if (in.bad())
    return false;

  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
      EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key.data(), key.size()),
      &EVP_PKEY_free);
  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                              &EVP_MD_CTX_free);
  if (!pkey || !ctx)
    return false;
  if (EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) != 1)
    return false;
  return EVP_DigestVerify(ctx.get(), sig.data(), sig.size(), data.data(),
                          data.size()) == 1;
}

bool verify_update_file(const std::filesystem::path &file, std::string_view signature) {
  if (!update_signing_enabled())
    return false;
  return verify_ed25519_file(file, signature, kUpdatePublicKeyHex);
}

}  // namespace engine::update
