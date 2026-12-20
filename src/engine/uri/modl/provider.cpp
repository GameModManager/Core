#include "engine/uri/modl/provider.h"

#include "engine/log/logger.h"
#include "engine/mod/model/mod.h"
#include "engine/pipeline/pipeline.h"
#include "engine/source/download/curl_download.h"
#include "engine/network/network_manager.h"

#include <chrono>
#include <filesystem>
#include <string>

namespace engine::Uri::Modl {

bool Provider::fetch(const Mod &mod, PipelineContext &ctx,
                     const std::filesystem::path &dest_path) {
  // The transport: a mod that already resolved its own https URL arrives
  // here with it in mod.download_url. The mod's source attribution
  // (modpub / manual / ...) is its download_source_type; this class only
  // cares that there is a URL to fetch.
  if (!network::valid_download_url(mod.download_url)) {
    Logger::instance().error("ModlProvider: invalid HTTPS download URL");
    return false;
  }

  // modl:// links are assumed to point at a plain https archive (mod.pub
  // does this in the article). v1 sends no cookie; sites that need auth
  // can be added later by mirroring LoversLab's cookie_header pattern.
  engine::download::Progress dp;
  dp.callback     = ctx.on_progress;
  dp.should_abort = ctx.should_abort;
  dp.resume_base  = ctx.download_resume_from;
  dp.start        = std::chrono::steady_clock::now();

  engine::download::Options opts;
  opts.user_agent = "GameModManager/0.1 (modl Provider)";
  opts.long_lived = true;

  long http_code = 0;
  bool aborted   = false;
  if (!engine::download::curl_download(mod.download_url, dest_path, http_code, opts,
                                       &dp, ctx.download_resume_from, &aborted,
                                       NET_CALLER)) {
    if (aborted) {
      ctx.download_paused = true;
      Logger::instance().debug(
          "ModlProvider: download aborted (pause), partial kept at " +
          dest_path.string());
    } else if (http_code == 401 || http_code == 403) {
      Logger::instance().error(
          "ModlProvider: download rejected (HTTP " + std::to_string(http_code) +
          ") - the host may require authentication (not yet supported "
          "for modl:// links)");
    } else {
      Logger::instance().error("ModlProvider: download failed (HTTP " +
                               std::to_string(http_code) + ")");
    }
    return false;
  }
  Logger::instance().debug("ModlProvider: download complete -> " + dest_path.string());
  return true;
}

Source::SourceDownloadInfo Provider::resolve_download_info(const Mod &mod) const {
  Source::SourceDownloadInfo info;
  if (mod.download_url.empty())
    return info;

  // The modl link is the direct download URL with no extra API call, so the
  // basename is the best fallback we can do without an HTTP probe (which
  // would be a wasted network round-trip on every queue). Real
  // Content-Disposition probes are reserved for sources that lack a known
  // file name (Nexus API). The basename still gives the Downloads tab a
  // reasonable placeholder when nothing else resolves a name.
  //
  // ponytail: v1 tradeoff - curl_download's header capture records the
  // final Content-Disposition, but resolve_download_info runs before
  // the transfer and has no probe to read it. The Downloads tab shows
  // the basename placeholder, and FetchStage overwrites it from
  // on_download_meta when the header lands. Upgrade path: pipe
  // captured content-disposition into SourceDownloadInfo when the
  // header-only probe is cheap enough to add per-queue.
  const std::string fname = engine::download::url_path_basename(mod.download_url);
  if (fname.empty())
    return info;
  info.archive_name = fname;
  info.display_name = std::filesystem::path(fname).stem().string();
  return info;
}

std::string Provider::display_name() const {
  // Names the transport, not a source: this is what FetchStage puts in a
  // failure message. The mod's user-facing provenance comes from its own
  // download_source_type (modpub / manual / ...), never from this string.
  return "Direct URL";
}

Source::Interface &transport() {
  static Provider instance;
  return instance;
}

}  // namespace engine::Uri::Modl
