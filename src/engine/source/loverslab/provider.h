#pragma once

#include "engine/source/interface.h"

#include <functional>
#include <string>

namespace engine::Source::LoversLab {

// Result of a loverslab.com/files/file/{id}/ scrape (the Mod Info LoversLab
// tab's Refresh button). LoversLab has no API so this comes from the
// schema.org WebApplication JSON-LD embedded in the public mod page; the
// dateModified field is the "Updated June 5" stamp on the page (used for
// out-of-date detection against the user's install timestamp). `available`
// is false when the request failed (network error, parse failure, missing
// required fields).
struct ModInfoResult {
  bool available = false;
  std::string name;
  std::string version;      // softwareVersion from JSON-LD
  std::string category;     // applicationCategory
  std::string description;  // plain-text description from JSON-LD
  std::string author;       // author.name
  std::string page_url;     // canonical /files/file/{id}/ URL
  // ISO 8601 timestamp of the last mod update (e.g. "2025-06-05" or
  // "2025-06-05T12:34:56"). Empty when the page did not advertise one.
  std::string date_modified;
};

// Downloads LoversLab files. LoversLab has no public API: downloads are
// authorized by the user's browser session, so this provider sends the stored
// session cookie (Auth) as the Cookie header while fetching the
// pasted ?do=download&r=<revision>&confirm=1&t=1&csrfKey=<key> link. The
// archive name is resolved from the final response's Content-Disposition (or
// the effective URL path) so .7z/.rar/.zip archives keep their real extension.
class Provider : public Interface {
public:
  std::string source_type() const override { return "loverslab"; }
  bool fetch(const ::engine::Mod &mod, ::engine::PipelineContext &ctx,
             const std::filesystem::path &dest_path) override;
  SourceDownloadInfo resolve_download_info(const ::engine::Mod &mod) const override;
  std::string display_name() const override;

  // Query Info (MO2 downloadlistview.cpp:235): LoversLab has no API and no
  // content hash to match against, so the only reliable match path is the
  // row's own stored page URL - the provenance of the download itself. A
  // row without one has nothing to match against and hides the action.
  bool can_query_info(const DownloadInfoQuery &query) const override;
  // Scrapes the stored page (guest fetch, the same path the Mod Info
  // LoversLab tab uses) and answers name + version. One page is one file,
  // so the answer is never ambiguous; a failed scrape is Unreachable, not
  // "no such mod" - the two are indistinguishable here.
  DownloadInfoResult query_info(const DownloadInfoQuery &query) const override;

  // The update sweep: scrape each LoversLab mod's page and compare it
  // against the page state the mod's meta.ini last recorded. Verdicts are
  // written into each mod's own meta.ini ([General] update_available /
  // newestversion), the same shape the Nexus sweep writes. Scrapes are
  // spaced out - LoversLab rate limits aggressively and there is no API
  // budget readout to lean on.
  bool can_check_updates() const override;
  SourceUpdateReport check_updates(const UpdateSweepContext &ctx) const override;
  SourceUpdateReport check_updates(const UpdateSweepContext &ctx,
                                   const std::function<bool()> &cancelled) const;

  // URL helpers (pure, unit-tested, reused by the future browser-extension
  // flow that will hand GMM a bare file-page link).
  static bool is_loverslab_url(const std::string &url);
  // "https://www.loverslab.com/files/file/12345-slug/?do=download..." -> "12345"
  static std::string extract_file_id(const std::string &url);
  // "https://www.loverslab.com/files/file/12345-slug/?do=download&..." ->
  // "https://www.loverslab.com/files/file/12345-slug/" (query/fragment
  // stripped). A bare page link is returned unchanged.
  static std::string mod_page_url(const std::string &url);

  // Scrape the public mod page (no cookie, guest fetch; metadata is
  // guest-visible, downloads are not). Accepts either a full
  // loverslab.com/files/file/... URL or a bare file id (string of digits).
  // Returns ModInfoResult::available=false on any failure (network error,
  // HTTP != 200, parse failure). Never throws. Pure: does not touch any
  // member state, so callers can dispatch through the registry handle
  // (`Provider::fetch_mod_info(...)`) without holding a Provider*.
  static ModInfoResult fetch_mod_info(const std::string &file_id_or_url,
                                      const std::function<bool()> &cancelled = {});

  // Pure body parser for the fetched page - extracted so the mapping is
  // unit-testable without the network. Pulls the schema.org WebApplication
  // JSON-LD block (with og:* meta fallback) and fills the result. Sets
  // available=true only when a name AND description are present.
  static ModInfoResult parse_mod_info(const std::string &html_body);

  // Pure body parser that pulls the rich-text description block out of
  // the page (Invision Community's "About This File" div, class
  // `ipsType_richText`) and returns its raw inner HTML for the UI to
  // render as-is. The LoversLab panel hands the result straight to the
  // description renderer (no bbcode_to_html - that would escape it).
  // Unsafe anchor hrefs (javascript:, data:, ...) are collapsed to
  // their visible text; all other markup (lists, bold, tables, safe
  // links) survives verbatim. Returns empty when the page has no
  // recognizable description block.
  static std::string parse_description_html(const std::string &html_body);
};

}  // namespace engine::Source::LoversLab
