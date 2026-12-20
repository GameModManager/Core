#include "engine/modpack/collection/nexus/collection_zip.h"

#include "engine/log/logger.h"
#include "engine/modpack/gmmpack/uuid.h"
#include "engine/network/network_manager.h"
#include "engine/source/nexus/account.h"
#include "engine/source/nexus/auth.h"

#include <archive.h>
#include <archive_entry.h>

#include <exception>
#include <filesystem>
#include <memory>
#include <string_view>

namespace engine::Collection::Nexus {

namespace {

  constexpr std::int64_t kMaxZipBytes = 64 * 1024 * 1024;

  bool download_archive(network::DownloadRequest &req, std::string &error) {
    // Resolve each Location separately so a custom API header cannot follow a
    // redirect to a CDN. Signed HTTPS URLs outside the API need no credentials.
    req.follow_redirect = false;
    req.max_bytes       = kMaxZipBytes;
    for (int hop = 0; hop <= 5; ++hop) {
      std::string_view url(req.url);
      if (!url.starts_with("https://") || url.find_first_of(" \t\r\n\\") != url.npos ||
          url.find('\0') != url.npos) {
        error = "collection downloads require an HTTPS URL";
        return false;
      }
      url.remove_prefix(8);
      const auto authority = url.substr(0, url.find_first_of("/?#"));
      if (authority.empty() || authority.find('@') != authority.npos) {
        error = "invalid collection download host";
        return false;
      }
      req.headers.clear();
      const bool api =
          authority == "api.nexusmods.com" || authority == "api.nexusmods.com:443";
      if (api) {
        const auto key = Source::Nexus::Auth::instance().get_api_key();
        if (!key.empty())
          req.headers.push_back("apikey: " + key);
      }
      const auto res = network::instance().download(req);
      if (api && res.response_headers.size() > 20)
        Source::Nexus::Account::parse_rate_limits(res.response_headers);
      if (!res.ok) {
        error = "could not download the collection archive (HTTP " +
                std::to_string(res.http_code) + "): " + res.error;
        return false;
      }
      std::error_code ec;
      const auto size = std::filesystem::file_size(req.dest, ec);
      if (ec || size > static_cast<std::uintmax_t>(req.max_bytes)) {
        error = "collection archive unavailable or too large";
        return false;
      }
      if (res.http_code == 200)
        return true;
      if ((res.http_code != 301 && res.http_code != 302 && res.http_code != 303 &&
           res.http_code != 307 && res.http_code != 308) ||
          res.redirect_url.empty() ||
          size == static_cast<std::uintmax_t>(req.max_bytes)) {
        error = "unexpected collection response (HTTP " +
                std::to_string(res.http_code) + ")";
        return false;
      }
      req.max_bytes -= static_cast<std::int64_t>(size);
      req.url = res.redirect_url;
    }
    error = "too many collection archive redirects";
    return false;
  }

  bool read_metadata(const std::filesystem::path &zip, std::string &json,
                     std::string &error) {
    using Reader = std::unique_ptr<archive, decltype(&archive_read_free)>;
    Reader reader(archive_read_new(), archive_read_free);
    error = "cannot read collection ZIP";
    if (!reader ||
        archive_read_support_format_zip_seekable(reader.get()) != ARCHIVE_OK ||
        archive_read_open_filename(reader.get(), zip.string().c_str(), 10240) !=
            ARCHIVE_OK)
      return false;

    // Seek past unrelated assets without expanding them. Prefer a root entry
    // over a wrapped copy, charging both against the same expansion budget.
    std::size_t remaining = kMaxZipBytes;
    archive_entry *entry  = nullptr;
    for (int count = 0; count < 100000; ++count) {
      const int status = archive_read_next_header(reader.get(), &entry);
      if (status == ARCHIVE_EOF) {
        if (!json.empty())
          return true;
        error = "the collection archive contains no readable collection.json";
        return false;
      }
      if (status != ARCHIVE_OK)
        return false;
      const char *name = archive_entry_pathname(entry);
      if (!name || archive_entry_filetype(entry) != AE_IFREG ||
          archive_entry_hardlink(entry) || archive_entry_symlink(entry))
        continue;
      const std::string_view path(name);
      const auto slash = path.find('/');
      const bool root  = path == "collection.json";
      if (!root && (!json.empty() || slash == path.npos || slash == 0 ||
                    path.substr(0, slash) == ".." || path.find('\\') != path.npos ||
                    path.substr(slash + 1) != "collection.json"))
        continue;
      std::string data;
      char buffer[16384];
      for (;;) {
        const auto n = archive_read_data(reader.get(), buffer, sizeof(buffer));
        if (n < 0)
          return false;
        if (!n)
          break;
        if (static_cast<std::size_t>(n) > remaining) {
          error = "collection.json exceeds the metadata size limit";
          return false;
        }
        remaining -= static_cast<std::size_t>(n);
        data.append(buffer, static_cast<std::size_t>(n));
      }
      if (data.empty())
        continue;
      json = std::move(data);
      if (root)
        return true;
    }
    error = "too many collection archive entries";
    return false;
  }

}  // namespace

bool fetch_collection_json(const std::string &download_link, std::string &out_json,
                           std::string &out_error) try {
  out_json.clear();
  out_error.clear();
  if (download_link.empty()) {
    out_error = "Nexus reported no download link for this revision";
    return false;
  }

  std::error_code ec;
  const auto temp = std::filesystem::temp_directory_path(ec);
  if (ec) {
    out_error = "cannot locate the temporary directory for the collection archive";
    return false;
  }

  // Only a successful creation grants ownership, even if a name collides.
  const auto dir = temp / ("gmm-collection-nexus-fetch-" + generate_uuid_v4());
  const auto zip = dir / "collection.zip";
  if (!std::filesystem::create_directory(dir, ec)) {
    out_error = "cannot create a temporary directory for the collection archive";
    return false;
  }
  struct Cleanup {
    const std::filesystem::path &zip;
    const std::filesystem::path &dir;
    ~Cleanup() {
      std::error_code cleanup_ec;
      std::filesystem::remove(zip, cleanup_ec);
      if (cleanup_ec)
        Logger::instance().warn("[NexusCollection] could not remove temporary archive");
      std::filesystem::remove(dir, cleanup_ec);
      if (cleanup_ec)
        Logger::instance().warn("[NexusCollection] could not remove temporary directory");
    }
  } cleanup{zip, dir};

  std::filesystem::permissions(dir, std::filesystem::perms::owner_all, ec);
  if (ec) {
    out_error = "cannot restrict access to the collection archive directory";
    return false;
  }
  network::DownloadRequest req;
  req.url    = download_link;
  req.dest   = zip;
  req.caller = NET_CALLER;
  if (!download_archive(req, out_error))
    return false;
  std::string json;
  if (!read_metadata(req.dest, json, out_error))
    return false;
  out_json = std::move(json);
  out_error.clear();
  return true;
} catch (const std::exception &e) {
  out_json.clear();
  out_error = std::string("could not fetch the collection archive: ") + e.what();
  return false;
}

}  // namespace engine::Collection::Nexus
