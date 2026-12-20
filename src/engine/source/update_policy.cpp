#include "engine/source/update_policy.h"

#include <fstream>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

namespace engine::Source {

// ---------------------------------------------------------------------------
// parse_source_pin
// ---------------------------------------------------------------------------

SourcePin parse_source_pin(const std::string &source_json) {
  SourcePin pin;
  pin.policy = UpdatePolicy::Invalid;
  try {
    const auto j = nlohmann::json::parse(source_json);
    if (!j.is_object())
      return pin;
    const auto policy = j.value("updatePolicy", std::string("exact"));
    if (j.contains("version") && !j.at("version").is_null())
      pin.version = j.at("version").get<std::string>();
    pin.file_name = j.value("fileName", std::string{});
    if (j.contains("sha256")) {
      pin.sha256 = j.at("sha256").get<std::string>();
      if (pin.sha256.size() != 64 ||
          pin.sha256.find_first_not_of("0123456789abcdef") != std::string::npos)
        return pin;
    }
    if (j.contains("fileId")) {
      if (!j.at("fileId").is_number_integer())
        return pin;
      pin.file_id = j.at("fileId").get<int64_t>();
      if (pin.file_id <= 0)
        return pin;
    }
    if (j.contains("fileSize")) {
      if (!j.at("fileSize").is_number_integer())
        return pin;
      pin.file_size = j.at("fileSize").get<int64_t>();
      pin.size_declared = true;
      if (pin.file_size < 0)
        return pin;
    }
    if (policy == "exact")
      pin.policy = UpdatePolicy::Exact;
    else if (policy == "prefer")
      pin.policy = UpdatePolicy::Prefer;
    else if (policy == "latest")
      pin.policy = UpdatePolicy::Latest;
  } catch (const nlohmann::json::exception &) {
    pin.policy = UpdatePolicy::Invalid;
  }
  return pin;
}

VerifyResult verify_resolved(const SourcePin &pin, const ResolvedIdentity &resolved) {
  if (pin.policy == UpdatePolicy::Invalid)
    return {PinVerdict::Mismatch, "invalid source pin"};
  // Latest chooses the current file ID, but supplied byte constraints still bind.
  const bool check_id = pin.policy != UpdatePolicy::Latest && pin.file_id > 0;
  const bool size = pin.size_declared || pin.file_size > 0;
  if (pin.sha256.empty() && !check_id && !size)
    return {PinVerdict::NoPin, "no archive identity declared"};

  if (!pin.sha256.empty() && !resolved.sha256.empty() && pin.sha256 != resolved.sha256)
    return {PinVerdict::Mismatch, "SHA-256 mismatch"};
  if (check_id && resolved.file_id > 0 && pin.file_id != resolved.file_id)
    return {PinVerdict::Mismatch, "fileId mismatch"};
  if (size && resolved.file_size >= 0 && pin.file_size != resolved.file_size)
    return {PinVerdict::Mismatch, "fileSize mismatch"};
  if ((!pin.sha256.empty() && resolved.sha256.empty()) ||
      (check_id && resolved.file_id <= 0) || (size && resolved.file_size < 0))
    return {PinVerdict::Incomplete, "missing archive identity data"};
  return {PinVerdict::Match, "pin verified successfully"};
}

// ---------------------------------------------------------------------------
// compute_file_sha256
// ---------------------------------------------------------------------------

std::string compute_file_sha256(const std::string &file_path) {
  std::ifstream file(file_path, std::ios::binary);
  if (!file.is_open())
    return {};

  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx)
    return {};

  if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    EVP_MD_CTX_free(ctx);
    return {};
  }

  char buf[8192];
  while (file.good()) {
    file.read(buf, sizeof(buf));
    auto count = file.gcount();
    if (count > 0) {
      if (EVP_DigestUpdate(ctx, buf, static_cast<size_t>(count)) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
      }
    }
  }

  if (file.bad() || !file.eof()) {
    EVP_MD_CTX_free(ctx);
    return {};
  }

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hash_len = 0;
  if (EVP_DigestFinal_ex(ctx, hash, &hash_len) != 1) {
    EVP_MD_CTX_free(ctx);
    return {};
  }
  EVP_MD_CTX_free(ctx);

  // Convert to lowercase hex
  std::string result;
  result.reserve(hash_len * 2);
  static constexpr char hex[] = "0123456789abcdef";
  for (unsigned int i = 0; i < hash_len; ++i) {
    result.push_back(hex[hash[i] >> 4]);
    result.push_back(hex[hash[i] & 0x0f]);
  }
  return result;
}

// ---------------------------------------------------------------------------
// verify_file_hash
// ---------------------------------------------------------------------------

bool verify_file_hash(const std::string &expected_sha256,
                      const std::string &file_path) {
  if (expected_sha256.empty())
    return false;
  std::string actual = compute_file_sha256(file_path);
  if (actual.empty())
    return false;
  return actual == expected_sha256;
}

}  // namespace engine::Source
