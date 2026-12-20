#include "engine/keyring/keyring.h"

#include "engine/log/logger.h"
#include "platform/platform.h"

#include <QFileInfo>
#include <QLockFile>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <random>

namespace engine {

namespace {

  constexpr const char *kLegacyFile = "nexus_auth.dat";

  // Deliberately not a keyring_*.dat name: a blob is always
  // keyring_<sanitized-name>.dat, and sanitize() maps every non-alphanumeric
  // char to '_', so a name can never produce a leading dot. That makes this
  // path collision-proof against a secret literally named "seed".
  constexpr const char *kSeedFile = ".keyring_seed";

  // The key material builds predating keyring_seed.dat used when machine-id
  // was unreadable. Every such install shared it, and it is in the binary, so
  // it is only ever used to READ a blob written then - never to create one.
  constexpr const char *kLegacySeed = "gmm-generic-seed-2024";

  // Name -> file stem mapping. Non-alphanumeric chars become '_'.
  std::string sanitize(const std::string &name) {
    std::string out = name;
    for (auto &c : out) {
      if (!std::isalnum(static_cast<unsigned char>(c)))
        c = '_';
    }
    return out;
  }

  void warn_insecure_storage() {
    static const bool warned = [] {
      Logger::instance().error(
          "FileKeyring: no OS keyring available; storing secrets in an "
          "obfuscated file that is recoverable from the binary (insecure)");
      return true;
    }();
    (void)warned;
  }

  // Whether a decrypted blob is a value this keyring could have stored rather
  // than the output of a wrong key. Every secret here is text - a Nexus API
  // key, a cookie header, a URL - so a decrypt containing bytes no text value
  // carries did not come from the key it was tried with. `!plaintext.empty()`
  // is not that test: a wrong-key decrypt is never empty, it is garbage, which
  // is how a blob could be read as a success and then written back over.
  //
  // This is a check, not proof - XOR leaves no integrity signal of its own. A
  // 36-byte random payload is entirely printable ASCII with probability
  // (95/256)^36, so the odds of a wrong key passing are negligible, and the
  // consequence of one that did is bounded: the value read is wrong, and it is
  // not written anywhere.
  bool looks_like_stored_value(const std::string &s) {
    if (s.empty())
      return false;
    for (const unsigned char c : s) {
      if (c == '\t' || c == '\n' || c == '\r')
        continue;
      if (c < 0x20 || c > 0x7e)
        return false;
    }
    return true;
  }

}  // namespace

FileKeyring::FileKeyring(std::filesystem::path config_dir)
    : config_dir_(std::move(config_dir)) {}

// -----------------------------------------------------------------------
// Machine ID (Linux only; fallback on other platforms)
// -----------------------------------------------------------------------

std::string FileKeyring::machine_id() {
  return engine::machine_id();
}

// -----------------------------------------------------------------------
// Per-install seed - 16 random bytes, hex, owner-only
// -----------------------------------------------------------------------

// -----------------------------------------------------------------------
// Key derivation - XOR key from seed + app salt
// -----------------------------------------------------------------------

std::string FileKeyring::derive_key(const std::string &seed) {
  std::string salted = seed + "::GMM_NEXUS_2026_SALT";
  std::string key(64, '\0');
  for (size_t i = 0; i < salted.size(); ++i) {
    uint8_t b = static_cast<uint8_t>(salted[i]);
    key[i % 64] ^= static_cast<char>(b);
    b = static_cast<uint8_t>((b << 3) | (b >> 5));
    key[(i + 7) % 64] ^= static_cast<char>(b);
    key[(i + 13) % 64] ^= static_cast<char>(~b);
  }
  return key;
}

// -----------------------------------------------------------------------
// Base64 (RFC 4648) - minimal, no external dependency
// -----------------------------------------------------------------------

static const char kBase64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string FileKeyring::base64_encode(const std::string &in) {
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  uint8_t buf[3];
  for (size_t i = 0; i < in.size(); i += 3) {
    size_t n = std::min<size_t>(3, in.size() - i);
    std::memset(buf, 0, 3);
    std::memcpy(buf, &in[i], n);
    out += kBase64[buf[0] >> 2];
    out += kBase64[((buf[0] & 0x03) << 4) | (buf[1] >> 4)];
    out += (n > 1) ? kBase64[((buf[1] & 0x0F) << 2) | (buf[2] >> 6)] : '=';
    out += (n > 2) ? kBase64[buf[2] & 0x3F] : '=';
  }
  return out;
}

std::string FileKeyring::base64_decode(const std::string &in) {
  uint8_t rev[256];
  std::memset(rev, 0xFF, sizeof(rev));
  for (int i = 0; i < 64; ++i)
    rev[static_cast<uint8_t>(kBase64[i])] = static_cast<uint8_t>(i);

  std::string out;
  out.reserve((in.size() / 4) * 3);
  uint8_t buf[4];
  size_t pos = 0;
  while (pos < in.size()) {
    size_t n = 0;
    for (; n < 4 && pos < in.size(); ++n, ++pos) {
      char c = in[pos];
      if (c == '=')
        break;
      buf[n] = rev[static_cast<uint8_t>(c)];
      if (buf[n] == 0xFF) {
        n = 0;
        break;
      }
    }
    if (n == 0)
      break;
    if (n < 4) {
      for (size_t j = n; j < 4; ++j)
        buf[j] = 0;
    }
    out += static_cast<char>((buf[0] << 2) | (buf[1] >> 4));
    if (n > 2)
      out += static_cast<char>(((buf[1] & 0x0F) << 4) | (buf[2] >> 2));
    if (n > 3)
      out += static_cast<char>(((buf[2] & 0x03) << 6) | buf[3]);
  }
  return out;
}

// -----------------------------------------------------------------------
// Encrypt / Decrypt (XOR with derived key + base64 transport)
// -----------------------------------------------------------------------

std::string FileKeyring::encrypt_with(const std::string &seed,
                                      const std::string &plaintext) {
  const std::string key = derive_key(seed);
  std::string xored     = plaintext;
  for (size_t i = 0; i < xored.size(); ++i)
    xored[i] ^= key[i % key.size()];
  return base64_encode(xored);
}

std::string FileKeyring::decrypt_with(const std::string &seed,
                                      const std::string &ciphertext) {
  const std::string key = derive_key(seed);
  std::string xored     = base64_decode(ciphertext);
  for (size_t i = 0; i < xored.size(); ++i)
    xored[i] ^= key[i % key.size()];
  return xored;
}

// -----------------------------------------------------------------------
// Public storage API
// -----------------------------------------------------------------------

std::filesystem::path FileKeyring::file_for(const std::string &name) const {
  return config_dir_ / ("keyring_" + sanitize(name) + ".dat");
}

// A blob written by an older build is still world-readable until something
// reads it back, so tightening happens on the read path too - not only on
// write, which would leave every existing install exposed.
void FileKeyring::restrict(const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::permissions(
      path,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
      ec);
  if (ec) {
    Logger::instance().warn("FileKeyring: could not restrict storage permissions");
  }
}

namespace {

  enum class Publish { CreateOnce, Replace };

  // Stage beside the destination so publication never crosses filesystems.
  // Never remove a temporary path unless we created it exclusively.
  bool publish_private(const std::filesystem::path &path, std::string data,
                       Publish mode) {
    namespace fs = std::filesystem;
    if (path.native().find(fs::path::value_type{}) != fs::path::string_type::npos)
      return false;
    data += '\n';
    std::random_device rd;
    auto temp = path;
    temp += ".tmp-" + std::to_string(rd()) + "-" + std::to_string(rd());
    if (write_private_file(temp, data) != ExclusiveWriteResult::Written)
      return false;

    const bool published = mode == Publish::CreateOnce
                               ? !rename_no_replace(temp, path)
                               : atomic_replace(temp, path);
    if (!published) {
      std::error_code ec;
      fs::remove(temp, ec);
      return false;
    }
    if (!sync_replacement_directory(path.parent_path()))
      Logger::instance().warn("FileKeyring: could not sync credential directory");
    return true;
  }

  std::string read_seed(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    // Accept the original hex token with either platform's line ending.
    char bytes[35];
    file.read(bytes, sizeof(bytes));
    if (file.bad() || !file.eof() || file.gcount() < 32)
      return {};
    std::string seed(bytes, static_cast<size_t>(file.gcount()));
    if (seed.size() != 32 && seed.substr(32) != "\n" &&
        seed.substr(32) != "\r\n")
      return {};
    seed.resize(32);
    if (seed.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
      return {};
    return seed;
  }

}  // namespace

std::string FileKeyring::load_or_create_seed(const std::filesystem::path &dir) {
  const auto path = dir / kSeedFile;
  std::error_code ec;
  auto status = std::filesystem::symlink_status(path, ec);
  if (status.type() == std::filesystem::file_type::not_found) {
    std::random_device rd;
    static const char hex[] = "0123456789abcdef";
    std::string candidate;
    candidate.reserve(32);
    for (int i = 0; i < 16; ++i) {
      const auto b = static_cast<unsigned char>(rd());
      candidate += hex[b >> 4];
      candidate += hex[b & 0x0F];
    }
    // Even if we lost a race, use only the seed actually published.
    const bool created = publish_private(path, candidate, Publish::CreateOnce);
    status = std::filesystem::symlink_status(path, ec);
    if (!created && !std::filesystem::is_regular_file(status)) {
      Logger::instance().warn("FileKeyring: cannot publish install seed");
      return {};
    }
  }
  if (!ec && std::filesystem::is_regular_file(status)) {
    auto seed = read_seed(path);
    if (!seed.empty()) {
      restrict(path);
      return seed;
    }
  }
  Logger::instance().warn("FileKeyring: install seed unavailable or invalid; "
                          "skipping credential writes");
  return {};
}

std::string FileKeyring::legacy_seed() {
  return legacy_seeds().front();
}

std::vector<std::string> FileKeyring::legacy_seeds() {
  // Both, not just the one this machine would have chosen: a blob records the
  // key it was written with and nothing about the conditions at the time, so an
  // install whose machine-id was unreadable when the blob was written, or whose
  // config dir has since moved to a machine with a different one, is still
  // holding a blob the current machine-id cannot open.
  std::vector<std::string> out;
  const std::string mid = machine_id();
  if (!mid.empty())
    out.push_back(mid);
  out.emplace_back(kLegacySeed);
  return out;
}

std::string FileKeyring::decrypt_if_valid(const std::string &seed,
                                          const std::string &ciphertext) {
  const std::string plaintext = decrypt_with(seed, ciphertext);
  return looks_like_stored_value(plaintext) ? plaintext : std::string{};
}

bool FileKeyring::has(const std::string &name) const {
  std::error_code ec;
  return std::filesystem::exists(file_for(name), ec);
}

namespace {

  // Lock the stable sibling path, since publication replaces the blob itself.
  bool acquire_credential_lock(QLockFile &lock) {
    lock.setStaleLockTime(0);
    if (lock.tryLock(3000))
      return true;
    Logger::instance().warn("FileKeyring: credential lock unavailable");
    return false;
  }

  std::string read_blob(const std::filesystem::path &path) {
    std::ifstream file(path);
    std::string encrypted;
    if (!(file >> encrypted))
      return {};
    return encrypted;
  }

  bool remove_blob(const std::filesystem::path &path) {
    std::error_code ec;
    if (!std::filesystem::exists(path.parent_path(), ec))
      return !ec;
    QLockFile lock(QFileInfo(path).filePath() + ".lock");
    if (!acquire_credential_lock(lock))
      return false;
    std::filesystem::remove(path, ec);
    return !ec;
  }

}  // namespace

std::string FileKeyring::get(const std::string &name) const {
  const auto path = file_for(name);
  const auto encrypted = read_blob(path);
  if (encrypted.empty())
    return {};

  // The key is a property of this blob, not of the config dir. .keyring_seed is
  // shared by every secret stored here, so its presence says nothing about
  // which key this particular file was written with - using it as the migration
  // gate meant the first secret read created the seed and every later read took
  // the "already migrated" path, decrypted a legacy-key blob with the new seed,
  // and wrote the garbage back over the good one. Whichever secret was read
  // first survived; the other was destroyed.
  //
  // So the key is chosen per blob: the install seed first, then each key an
  // older build could have used. Only a decrypt that actually yields a stored
  // value counts, and only that one is rewritten.
  restrict(path);

  const std::string install_seed = load_or_create_seed(config_dir_);
  if (!install_seed.empty()) {
    if (auto plaintext = decrypt_if_valid(install_seed, encrypted);
        !plaintext.empty())
      return plaintext;
  }

  for (const std::string &old_seed : legacy_seeds()) {
    std::string plaintext = decrypt_if_valid(old_seed, encrypted);
    if (plaintext.empty())
      continue;
    // Re-encrypt under a fresh per-install seed: the readable machine-id (or
    // the shared constant) stops being the key from here on.
    if (!install_seed.empty()) {
      // A concurrent set or removal wins over this opportunistic rewrite.
      QLockFile lock(QFileInfo(path).filePath() + ".lock");
      if (acquire_credential_lock(lock) && read_blob(path) == encrypted &&
          !publish_private(path, encrypt_with(install_seed, plaintext),
                           Publish::Replace))
        Logger::instance().warn("FileKeyring: migration failed; retained old blob");
    }
    return plaintext;
  }

  // No key opens it. Return nothing and leave the file exactly as it is -
  // writing back a decrypt that failed turns a recoverable blob into a lost
  // secret, and there is nothing better to write.
  Logger::instance().warn("FileKeyring: could not decrypt credential, leaving it untouched");
  return {};
}

bool FileKeyring::set(const std::string &name, const std::string &value) {
  const auto path = file_for(name);
  if (value.empty())
    return remove_blob(path);
  std::error_code ec;
  std::filesystem::create_directories(config_dir_, ec);
  if (ec)
    return false;
  // The blobs and the seed in here are secrets; the config dir is this user's
  // own, so owner-only is the correct mode for it too.
  std::filesystem::permissions(config_dir_, std::filesystem::perms::owner_all,
                               ec);
  if (ec) {
    Logger::instance().warn("FileKeyring: could not restrict directory permissions");
  }

  QLockFile lock(QFileInfo(path).filePath() + ".lock");
  if (!acquire_credential_lock(lock))
    return false;
  warn_insecure_storage();
  const auto seed = load_or_create_seed(config_dir_);
  return !seed.empty() &&
         publish_private(path, encrypt_with(seed, value),
                         Publish::Replace);
}

void FileKeyring::remove(const std::string &name) {
  if (!remove_blob(file_for(name)))
    Logger::instance().warn("FileKeyring: could not remove credential");
}

std::string FileKeyring::read_legacy(const std::filesystem::path &config_dir) {
  const auto path = config_dir / kLegacyFile;
  std::ifstream f(path);
  if (!f)
    return {};
  std::string encrypted;
  f >> encrypted;
  if (f.fail() || encrypted.empty())
    return {};
  f.close();
  restrict(path);

  // Key selection is per blob here too, for the same reason it is in get():
  // nexus_auth.dat was written under whichever key was current when it was
  // created, and the seed file that now shares the directory says only what
  // the other blobs in it use. Tried newest first, then each key an older
  // build wrote with, and a decrypt that yields nothing readable is not
  // returned as if it had.
  if (auto seed = load_or_create_seed(config_dir); !seed.empty()) {
    if (auto plaintext = decrypt_if_valid(seed, encrypted); !plaintext.empty())
      return plaintext;
  }
  for (const std::string &old_seed : legacy_seeds()) {
    if (std::string plaintext = decrypt_if_valid(old_seed, encrypted);
        !plaintext.empty())
      return plaintext;
  }
  return {};
}

void FileKeyring::remove_legacy(const std::filesystem::path &config_dir) {
  std::error_code ec;
  std::filesystem::remove(config_dir / kLegacyFile, ec);
}

}  // namespace engine
