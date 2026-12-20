#include "engine/modpack/pack/source_detector.h"

#include "engine/modpack/collection/nexus/adapter.h"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace engine::Pack {

namespace {

  // ---------------------------------------------------------------------------
  // Small string helpers (ASCII-only; URLs and extensions are ASCII)
  // ---------------------------------------------------------------------------

  bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
  }

  std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (auto &c : out) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
  }

  std::string trim_ascii(std::string_view s) {
    std::size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) {
      ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
      --end;
    }
    return std::string(s.substr(begin, end - begin));
  }

  // Zip content sniffing - reads the End Of Central Directory and walks entry
  // names only (no decompression, no full-file reads).
  // ---------------------------------------------------------------------------

  std::uint16_t read_u16le(const std::vector<char> &buf, std::size_t pos) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(buf[pos]) |
                                      (static_cast<unsigned char>(buf[pos + 1]) << 8));
  }

  std::uint32_t read_u32le(const std::vector<char> &buf, std::size_t pos) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(buf[pos]) |
                                      (static_cast<unsigned char>(buf[pos + 1]) << 8) |
                                      (static_cast<unsigned char>(buf[pos + 2]) << 16) |
                                      (static_cast<unsigned char>(buf[pos + 3]) << 24));
  }

  std::uint64_t read_u64le(const std::vector<char> &buf, std::size_t pos) {
    return read_u32le(buf, pos) |
           (static_cast<std::uint64_t>(read_u32le(buf, pos + 4)) << 32);
  }

  bool read_exact(std::ifstream &f, std::uint64_t offset, char *dst,
                  std::size_t count) {
    f.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!f)
      return false;
    f.read(dst, static_cast<std::streamsize>(count));
    return f.gcount() == static_cast<std::streamsize>(count);
  }

  // True when the file is a zip containing an entry whose name matches
  // want_name_lower (ASCII case-insensitive - the gmmpack parser itself owns
  // strict name validation).
  bool zip_has_entry(const std::filesystem::path &path,
                     std::string_view want_name_lower) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
      return false;
    f.seekg(0, std::ios::end);
    const auto end_pos = f.tellg();
    if (end_pos == std::ifstream::pos_type(-1))
      return false;
    const auto size = static_cast<std::uint64_t>(end_pos);
    if (size < 22)
      return false;  // smaller than the EOCD itself

    // The EOCD sits within the last (64k comment + 22 byte EOCD) bytes.
    const std::uint64_t window     = size < 65557 ? size : 65557;
    const std::uint64_t tail_start = size - window;
    std::vector<char> tail(static_cast<std::size_t>(window));
    if (!read_exact(f, tail_start, tail.data(), static_cast<std::size_t>(window))) {
      return false;
    }

    // Scan backwards for the EOCD signature PK\x05\x06.
    std::size_t eocd = tail.size();
    for (std::size_t i = tail.size() - 22;; --i) {
      if (tail[i] == '\x50' && tail[i + 1] == '\x4b' && tail[i + 2] == '\x05' &&
          tail[i + 3] == '\x06' && i + 22 + read_u16le(tail, i + 20) == tail.size()) {
        eocd = i;
        break;
      }
      if (i == 0)
        return false;
    }

    std::uint64_t total     = read_u16le(tail, eocd + 10);
    std::uint64_t cd_size   = read_u32le(tail, eocd + 12);
    std::uint64_t cd_offset = read_u32le(tail, eocd + 16);
    std::uint64_t limit     = tail_start + eocd;
    if (total == 0xffff || cd_size == 0xffffffff || cd_offset == 0xffffffff) {
      // Single-disk Zip64 locator immediately precedes the classic EOCD.
      std::vector<char> locator(20), record(56);
      if (limit < 76 || !read_exact(f, limit - 20, locator.data(), locator.size()) ||
          read_u32le(locator, 0) != 0x07064b50 || read_u32le(locator, 4) != 0 ||
          read_u32le(locator, 16) != 1)
        return false;
      const auto offset = read_u64le(locator, 8);
      if (offset > limit - 76 || !read_exact(f, offset, record.data(), record.size()) ||
          read_u32le(record, 0) != 0x06064b50 || read_u64le(record, 4) < 44 ||
          read_u32le(record, 16) != 0 || read_u32le(record, 20) != 0)
        return false;
      total     = read_u64le(record, 32);
      cd_size   = read_u64le(record, 40);
      cd_offset = read_u64le(record, 48);
      limit     = offset;
    }
    if (cd_offset > limit || cd_size > limit - cd_offset || total > cd_size / 46 ||
        total > 1000000)
      return false;
    const auto cd_end = cd_offset + cd_size;

    std::uint64_t pos = cd_offset;
    std::vector<char> header(46);
    for (std::uint64_t i = 0; i < total; ++i) {
      if (pos + 46 > cd_end)
        return false;
      if (!read_exact(f, pos, header.data(), 46))
        return false;
      if (!(header[0] == '\x50' && header[1] == '\x4b' && header[2] == '\x01' &&
            header[3] == '\x02')) {
        return false;  // not a central-directory entry
      }
      const std::uint16_t name_len    = read_u16le(header, 28);
      const std::uint16_t extra_len   = read_u16le(header, 30);
      const std::uint16_t comment_len = read_u16le(header, 32);
      const std::uint64_t name_pos    = pos + 46;
      const std::uint64_t next        = name_pos + name_len + extra_len + comment_len;
      if (next > cd_end || next < pos)
        return false;
      if (name_len > 0 && name_len < 4096) {
        std::string name(name_len, '\0');
        if (!read_exact(f, name_pos, name.data(), name_len))
          return false;
        if (lower_ascii(name) == want_name_lower)
          return true;
      }
      pos = next;
    }
    return false;
  }

  bool file_starts_with_pk(const std::filesystem::path &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
      return false;
    char magic[2] = {0, 0};
    f.read(magic, 2);
    return f.gcount() == 2 && magic[0] == '\x50' && magic[1] == '\x4b';
  }

  // ---------------------------------------------------------------------------
  // Detection outcome helpers
  // ---------------------------------------------------------------------------

  Detection make_detection(PackFormat format, std::string reason) {
    Detection d;
    d.format    = format;
    d.format_id = std::string(format_id_of(format));
    d.reason    = std::move(reason);
    return d;
  }

  Detection make_unknown(std::string reason) {
    Detection d;
    d.reason = std::move(reason);
    return d;
  }

  // A probe returns a Detection when decisive, std::nullopt to pass the input
  // on to the next probe. URL decisions always precede archive sniffing.
  using Probe = std::optional<Detection> (*)(std::string_view);

  std::optional<Detection> probe_collection(std::string_view input) {
    const auto ref = Collection::Nexus::parse_source_id(std::string(input));
    if (ref.is_file || !ref.slug.empty())
      return make_detection(PackFormat::NexusCollection,
                            ref.is_file ? "local collection JSON" : "Nexus collection");
    if (input.find("://") != input.npos)
      return make_unknown("Expected a Nexus collection link. Download remote packs "
                          "first, then select the local file.");
    return std::nullopt;
  }

  // .gmmpack extension (a .gmmpack is a zip). A missing file is trusted - the
  // reference may be validated before anything is downloaded. An existing file
  // must at least be a zip; the gmmpack parser owns manifest validation.
  std::optional<Detection> probe_gmmpack_extension(std::string_view input) {
    if (!ends_with(lower_ascii(input), ".gmmpack"))
      return std::nullopt;

    std::error_code ec;
    const std::filesystem::path path(input);
    if (std::filesystem::is_regular_file(path, ec)) {
      if (!file_starts_with_pk(path)) {
        return make_unknown("file has a .gmmpack extension but is not a zip archive");
      }
    }
    return make_detection(PackFormat::Gmmpack,
                          "file with .gmmpack extension (zip archive)");
  }

  // Last resort: an existing file whose content proves it is a pack. Currently
  // a zip whose central directory lists manifest.json at the root - i.e. a
  // .gmmpack saved under the wrong name. Zip magic alone is not enough: a
  // plain zip is not routable to any adapter.
  std::optional<Detection> probe_zip_sniff(std::string_view input) {
    if (input.find("://") != std::string_view::npos)
      return std::nullopt;
    const std::filesystem::path path(input);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
      return std::nullopt;
    if (!zip_has_entry(path, "manifest.json"))
      return std::nullopt;
    return make_detection(PackFormat::Gmmpack,
                          "zip archive containing manifest.json (gmmpack content)");
  }

  constexpr Probe kProbes[] = {
      probe_collection,
      probe_gmmpack_extension,
      probe_zip_sniff,
  };

}  // namespace

std::string_view format_id_of(PackFormat format) {
  switch (format) {
  case PackFormat::Gmmpack:
    return "gmmpack";
  case PackFormat::NexusCollection:
    return "nexus-collection";
  case PackFormat::Unknown:
    return "";
  }
  return "";
}

Detection detect_pack_source(const std::string &url_or_path) {
  const std::string input = trim_ascii(url_or_path);
  if (input.empty())
    return make_unknown("empty pack reference");
  for (const Probe probe : kProbes) {
    if (auto decision = probe(input))
      return *decision;
  }
  return make_unknown("unsupported pack reference (expected a .gmmpack file, "
                      "collection JSON, slug, nxm:// "
                      "link, or a nexusmods.com/collections/ URL)");
}

}  // namespace engine::Pack
