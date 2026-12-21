#include "engine/update/update_download.h"

#include <QDir>
#include <QString>
#include <QTemporaryDir>

#include <chrono>
#include <fstream>
#include <iterator>
#include <system_error>

#include "engine/log/logger.h"
#include "engine/network/network_manager.h"
#include "engine/source/download/manager.h"
#include "engine/update/update_signature.h"

namespace engine::update {

namespace {

  VerifiedDownload fail(VerifiedDownload &r, const std::filesystem::path &dir,
                        std::string message) {
    std::error_code ec;
    if (!dir.empty())
      std::filesystem::remove_all(dir, ec);
    r.ok = false;
    r.staging_dir.clear();
    r.file.clear();
    r.error_message = std::move(message);
    return r;
  }

  // The name only ever comes from our own code (a constant per platform), but
  // keep the staged file inside the staging directory regardless.
  bool plain_file_name(const std::string &name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of("/\\") == std::string::npos;
  }

}  // namespace

VerifiedDownload download_verified_update(const UpdateInfo &info,
                                          const std::string &file_name,
                                          std::function<void(float)> progress_cb) {
  VerifiedDownload r;

  if (!info.available || info.download_url.empty()) {
    r.error_message = "No update available or download URL missing.";
    return r;
  }
  if (!update_signing_enabled()) {
    r.error_message = "This build has no update signing key, so an update cannot be "
                      "verified. Download it from the release page instead.";
    return r;
  }
  if (info.signature_url.empty()) {
    r.error_message = "The release has no signature for this update.";
    return r;
  }
  if (!plain_file_name(file_name)) {
    r.error_message = "Invalid update file name.";
    return r;
  }

  // QTemporaryDir creates the directory with owner-only permissions.
  QTemporaryDir dir(QDir::tempPath() + QStringLiteral("/gmm-update-XXXXXX"));
  if (!dir.isValid()) {
    r.error_message = "Could not create a private staging directory.";
    return r;
  }
  dir.setAutoRemove(false);
  const std::filesystem::path staging = dir.path().toStdString();
  const std::filesystem::path file    = staging / file_name;

  // Signature first: it is tiny, and a release without one fails before the
  // large download is spent.
  network::Request req;
  req.url             = info.signature_url;
  req.caller          = NET_CALLER;
  req.timeout         = std::chrono::seconds(30);
  req.follow_redirect = true;
  req.headers.push_back("User-Agent: GameModManager/SelfUpdater");
  const auto sig_resp = network::instance().request(req);
  if (!sig_resp.error.empty() || sig_resp.http_code >= 400 || sig_resp.body.empty() ||
      sig_resp.body.size() > 1024)
    return fail(r, staging, "Could not download the update signature.");

  if (progress_cb)
    progress_cb(0.0f);

  namespace dl   = engine::download;
  long http_code = 0;
  dl::Options opts;
  opts.user_agent = "GameModManager/SelfUpdater";
  opts.long_lived = true;

  dl::Progress progress;
  progress.callback = [&progress_cb](int64_t current, int64_t total, double) {
    if (total > 0 && progress_cb)
      progress_cb(static_cast<float>(current) / static_cast<float>(total));
  };
  progress.start = std::chrono::steady_clock::now();

  if (!dl::curl_download(info.download_url, file, http_code, opts, &progress, 0, nullptr,
                         NET_CALLER) ||
      http_code >= 400)
    return fail(r, staging,
                "Download failed (HTTP " + std::to_string(http_code) + ").");

  if (!verify_update_file(file, sig_resp.body)) {
    Logger::instance().error("SelfUpdater: signature verification failed for " +
                             file_name);
    return fail(r, staging,
                "The update's signature is invalid; it was discarded and not installed.");
  }

  if (progress_cb)
    progress_cb(1.0f);
  r.ok          = true;
  r.staging_dir = staging;
  r.file        = file;
  return r;
}

}  // namespace engine::update
