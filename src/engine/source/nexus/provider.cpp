#include "engine/source/nexus/provider.h"
#include "engine/source/download/curl_download.h"
#include "engine/mod/model/mod.h"
#include "engine/pipeline/pipeline.h"
#include "engine/log/logger.h"
#include "engine/source/nexus/auth.h"
#include "engine/source/nexus/account.h"
#include "engine/source/nexus/http.h"
#include "engine/source/nexus/servers.h"
#include "engine/source/nexus/update_check.h"
#include "engine/network/network_manager.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
#include <cctype>
#include <sstream>

namespace engine::Source::Nexus {

// Pack and resume requests can originate outside the URI parser. Validate
// both path components before constructing any authenticated API URL.
static bool valid_game_and_mod(const std::string &domain, const std::string &id) {
  int64_t number = 0;
  const auto end = id.data() + id.size();
  const auto result = std::from_chars(id.data(), end, number);
  return !domain.empty() &&
         domain.find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
             std::string::npos &&
         result.ec == std::errc{} && result.ptr == end && number > 0;
}

static void reject_credentials(PipelineContext &ctx) {
  ctx.download_auth_rejected = true;
  ctx.error_message = "Nexus rejected the download credentials. Click Mod Manager "
                      "Download again in your browser to get a fresh link. If this "
                      "continues, check your Nexus API key and account.";
}

static bool add_signed_query(std::string &url, const std::string &key, int64_t expiry) {
  if (key.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      key.find('\0') != std::string::npos)
    return false;
  CURLU *parts = curl_url();
  if (!parts)
    return false;
  auto append = [parts](const std::string &field) {
    return curl_url_set(parts, CURLUPART_QUERY, field.c_str(),
                        CURLU_APPENDQUERY | CURLU_URLENCODE) == CURLUE_OK;
  };
  char *result = nullptr;
  const bool ok = curl_url_set(parts, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK &&
                  append("key=" + key) &&
                  (expiry <= 0 || append("expires=" + std::to_string(expiry))) &&
                  curl_url_get(parts, CURLUPART_URL, &result, 0) == CURLUE_OK;
  if (ok)
    url = result;
  curl_free(result);
  curl_url_cleanup(parts);
  return ok;
}

static bool contains_ci(const std::string &haystack, const std::string &needle) {
  std::string h = haystack, n = needle;
  for (auto &c : h)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (auto &c : n)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return h.find(n) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Update policy: which file to ask Nexus for
// ---------------------------------------------------------------------------

// A mod's downloadable files, from mods/{game}/mods/{id}/files.json.
Provider::FileList Provider::parse_file_list(const std::string &body) {
  FileList list;
  try {
    auto j = nlohmann::json::parse(body);
    // The same reply the update sweep reads, and the same two names that used
    // to be wrong here: `files` is TOP LEVEL (no `data` envelope) and each
    // entry's scalar id is `file_id`, while `id` is the pair `[file_id,
    // mod_id]`. MO2 takes the bare document and indexes `files` in it
    // (mainwindow.cpp:3313-3315). Reading it any other way returns an empty
    // list, so `ok` was false and `select_file_id` fell back for every mod.
    // The envelope is still accepted because /categories.json genuinely uses
    // one (categories.cpp:17) and a wrapped reply should not read as empty.
    const nlohmann::json *files_at = nullptr;
    if (j.is_object() && j.contains("files") && j["files"].is_array())
      files_at = &j["files"];
    else if (j.is_object() && j.contains("data") && j["data"].is_object() &&
             j["data"].contains("files") && j["data"]["files"].is_array())
      files_at = &j["data"]["files"];
    if (files_at == nullptr)
      return list;

    for (const auto &f : *files_at) {
      if (!f.is_object() || !f.contains("file_id") ||
          !f.at("file_id").is_number_integer())
        return {};
      const long long id = f.value("file_id", 0LL);
      if (id <= 0)
        return {};
      // Archived and removed files are not downloadable, so they are not
      // offered as a target: the same filter the update sweep applies, decided
      // on `category_id` as MO2 does (nexusinterface.h:181-193).
      const auto cat = f.find("category_id");
      if (cat != f.end() && cat->is_number_integer()) {
        const int status = cat->get<int>();
        if (status != 1 && status != 2 && status != 3 && status != 5)
          continue;
      } else {
        // Null on most files, so it cannot be read with value(): that throws
        // and takes the whole parse with it.
        const auto name = f.find("category_name");
        if (name != f.end() && name->is_string() &&
            name->get<std::string>() == "ARCHIVED")
          continue;
      }
      list.available.push_back(id);
    }
    list.ok = !list.available.empty();
  } catch (const std::exception &e) {
    Logger::instance().error(
        std::string("[NexusProvider] Failed to parse file list: ") + e.what());
    list.ok = false;
  }
  return list;
}

long long Provider::select_file_id(std::string_view policy, long long pinned,
                                   const FileList &list) {
  // Nexus file ids increase with upload order, so the highest id is the
  // newest file the mod has.
  const auto newest = [&list]() -> long long {
    return list.available.empty()
               ? 0LL
               : *std::max_element(list.available.begin(), list.available.end());
  };

  if (policy == "latest")
    return newest();
  if (policy == "prefer" && pinned > 0 &&
      std::find(list.available.begin(), list.available.end(), pinned) !=
          list.available.end())
    return pinned;
  if (policy == "prefer")
    return newest();
  return pinned > 0 ? pinned : 0;  // exact, and anything we do not recognise
}

// Live file list for one mod. Empty on any failure - the caller then reports
// it rather than silently downloading a different file than the pack pinned.
Provider::FileList Provider::fetch_file_list(const std::string &nexus_domain,
                                             const std::string &mod_id) const {
  FileList list;
  const std::string api_key = Auth::instance().get_api_key();
  if (api_key.empty())
    return list;

  const std::string url = "https://api.nexusmods.com/v1/games/" + nexus_domain +
                          "/mods/" + mod_id + "/files.json";
  curl_slist *headers   = nullptr;
  headers               = curl_slist_append(headers, ("apikey: " + api_key).c_str());
  headers               = curl_slist_append(headers, "Accept: application/json");

  std::string response;
  std::string resp_headers;
  long http_code = 0;
  const bool ok =
      Http::nexus_http_request(url, "", response, http_code, headers, &resp_headers);
  curl_slist_free_all(headers);

  if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
    Account::parse_rate_limits(resp_headers);
  if (!ok || http_code != 200) {
    Logger::instance().error("[NexusProvider] File list request failed for mod=" +
                             mod_id + " (HTTP " + std::to_string(http_code) + ")");
    return list;
  }
  return parse_file_list(response);
}

// ---------------------------------------------------------------------------
// Provider::fetch
// ---------------------------------------------------------------------------

int64_t Provider::resolve_file_id(const Mod &mod) const {
  const auto &nxm = mod.download_nxm;
  if (!valid_game_and_mod(nxm.nexus_domain, mod.download_source_id))
    return 0;

  // ---- Step 0: decide WHICH file this policy asks for ----
  //
  // exact  - the pinned fileId or a failure; no fallback to offer.
  // prefer - the pinned fileId while Nexus still serves it, the mod's newest
  //          file once it was archived or deleted upstream.
  // latest - whatever Nexus currently reports as newest.
  // The file list is only fetched when the answer can differ from the pin, so
  // an exact pin costs no extra request.
  const std::string policy = nxm.update_policy.empty() ? "exact" : nxm.update_policy;
  int64_t file_id          = nxm.file_id;
  const bool allows_fallback = allows_file_selection(policy);
  if (policy != "exact" && !allows_fallback)
    return 0;
  if (file_id <= 0 && policy != "latest") {
    // Both exact and prefer need an original file to compare against.
    Logger::instance().error("[NexusProvider] Invalid file_id: " +
                             std::to_string(nxm.file_id));
    return 0;
  }
  if (allows_fallback) {
    const FileList list    = fetch_file_list(nxm.nexus_domain, mod.download_source_id);
    const long long picked = select_file_id(policy, nxm.file_id, list);
    if (!list.ok || picked <= 0) {
      Logger::instance().error("[NexusProvider] No downloadable file for mod " +
                               mod.download_source_id + " under policy '" + policy +
                               "'" + (list.ok ? "" : " (file list unavailable)"));
      return 0;
    }
    if (policy == "prefer" && picked != file_id)
      Logger::instance().warn("[NexusProvider] updatePolicy=" + policy +
                              ": pinned file " + std::to_string(nxm.file_id) +
                              " is unavailable, using file " + std::to_string(picked));
    file_id = picked;
  }

  return file_id;
}

bool Provider::fetch(const Mod &mod, PipelineContext &ctx,
                     const std::filesystem::path &dest_path) {
  Logger::instance().debug(
      "[NexusProvider] fetch called: mod_id=" + mod.download_source_id +
      " file_id=" + std::to_string(mod.download_nxm.file_id) +
      " domain=" + mod.download_nxm.nexus_domain);
  if (mod.download_source_type != "nexus") {
    Logger::instance().warn(
        "[NexusProvider] fetch called with non-nexus source_type: " +
        mod.download_source_type);
    return false;
  }

  const auto &nxm = mod.download_nxm;

  // Direct-URL path: the caller already resolved a working download URL, so
  // no API auth or URL resolution is needed.
  if (!mod.download_url.empty()) {
    Logger::instance().debug(
        "[NexusProvider] Direct URL path, calling download_from_url");
    return download_from_url(mod.download_url, ctx, dest_path);
  }

  const auto file_id = resolve_file_id(mod);
  if (file_id <= 0)
    return false;

  bool use_api_key  = nxm.key.empty() && Auth::instance().has_api_key();
  bool use_nxm_auth = !nxm.key.empty();

  Logger::instance().debug(
      "[NexusProvider] Auth: use_api_key=" +
      std::string(use_api_key ? "true" : "false") +
      " use_nxm_auth=" + std::string(use_nxm_auth ? "true" : "false") +
      " has_api_key=" + std::string(Auth::instance().has_api_key() ? "true" : "false") +
      " key_empty=" + std::string(nxm.key.empty() ? "true" : "false"));

  if (!use_api_key && !use_nxm_auth) {
    Logger::instance().error(
        "[NexusProvider] No NXM download key and no API key configured");
    return false;
  }

  std::string download_url;
  std::string server_name;

  // Collects the download_link entries, records each as a known server, then
  // picks the most preferred URL. Mirrors MO2's ServerByPreference ordering:
  // the user's preferred mirrors first (rank), then the CDN, then the rest
  // in the API's own order. Fills download_url + server_name.
  auto parse_and_pick = [&](const std::string &body) -> bool {
    try {
      auto j = nlohmann::json::parse(body);
      if (!j.is_array()) {
        Logger::instance().error(
            "[NexusProvider] Unexpected download-link response format (not array)");
        return false;
      }

      struct Entry {
        std::string name;
        std::string uri;
      };
      std::vector<Entry> entries;
      std::vector<Servers::Discovery> mirrors;
      for (const auto &e : j) {
        if (!e.is_object())
          continue;
        std::string uri = e.value("URI", "");
        if (uri.empty())
          uri = e.value("download_url", "");
        if (!network::valid_download_url(uri))
          continue;

        std::string long_name = e.value("name", "");
        std::string name      = e.value("short_name", "");
        if (name.empty())
          name = long_name;
        const bool premium = contains_ci(long_name, "Premium");
        if (!name.empty())
          mirrors.push_back({name, premium});
        entries.push_back({name, uri});
      }

      if (entries.empty()) {
        Logger::instance().error(
            "[NexusProvider] No usable download server in response");
        return false;
      }

      Servers::instance().record_discovered(mirrors);
      std::stable_sort(entries.begin(), entries.end(),
                       [](const Entry &a, const Entry &b) {
                         const int pa = Servers::instance().preferred_rank(a.name);
                         const int pb = Servers::instance().preferred_rank(b.name);
                         if (pa != pb)
                           return pa > pb;
                         const bool cda = contains_ci(a.name, "CDN");
                         const bool cdb = contains_ci(b.name, "CDN");
                         if (cda != cdb)
                           return cda;
                         return false;  // preserve the API's order for the rest
                       });

      download_url = entries.front().uri;
      server_name  = entries.front().name;
      return true;
    } catch (const std::exception &) {
      // Parse errors can quote signed URLs from the response.
      Logger::instance().error(
          "[NexusProvider] Failed to parse download-link response");
      return false;
    }
  };

  // ---- Step 1: Resolve a direct download URL ----

  if (use_api_key) {
    // -- API-key path ----------------------------------------------
    std::string api_url = "https://api.nexusmods.com/v1/games/" + nxm.nexus_domain +
                          "/mods/" + mod.download_source_id + "/files/" +
                          std::to_string(file_id) + "/download_link.json";

    Logger::instance().debug(
        "[NexusProvider] API-key path: requesting download_link.json for mod=" +
        mod.download_source_id + " file=" + std::to_string(file_id));

    std::string api_key = Auth::instance().get_api_key();
    if (api_key.empty()) {
      Logger::instance().error("[NexusProvider] API key file exists but is empty");
      return false;
    }

    curl_slist *headers = nullptr;
    headers             = curl_slist_append(headers, ("apikey: " + api_key).c_str());
    headers             = curl_slist_append(headers, "Accept: application/json");

    std::string response;
    std::string resp_headers;
    long http_code = 0;

    bool ok = Http::nexus_http_request(api_url, "", response, http_code, headers,
                                       &resp_headers);
    curl_slist_free_all(headers);

    if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
      Account::parse_rate_limits(resp_headers);

    if (http_code == 401 || http_code == 403) {
      reject_credentials(ctx);
      Logger::instance().error(ctx.error_message);
      return false;
    }
    if (!ok) {
      Logger::instance().error("[NexusProvider] API-key request failed (curl error)");
      return false;
    }
    if (http_code != 200) {
      Logger::instance().error("[NexusProvider] Nexus API returned HTTP " +
                               std::to_string(http_code) + " for API-key request");
      return false;
    }

    if (!parse_and_pick(response))
      return false;

  } else {
    // -- NXM auth path (signed-link flow, MO2-compatible) ----------
    // The nxm:// link carries a signed key+expires token minted when the
    // user visited nexusmods.com. That token - not the API key - is what
    // authorizes a download for non-premium accounts, so it is passed as
    // query params to the API's download_link endpoint (note: NOT
    // download_link.json, which is premium-only). The API key still
    // authenticates the caller on top of it. The old web endpoint
    // ("Managers/Downloads?GenerateDownloadUrl") was Cloudflare-gated and
    // returned an anti-bot page instead of a URL.
    std::string api_url = "https://api.nexusmods.com/v1/games/" + nxm.nexus_domain +
                          "/mods/" + mod.download_source_id + "/files/" +
                          std::to_string(file_id) + "/download_link";

    Logger::instance().debug(
        "[NexusProvider] NXM-auth path: requesting download_link for mod=" +
        mod.download_source_id + " file=" + std::to_string(file_id));

    if (!add_signed_query(api_url, nxm.key, nxm.expire))
      return false;

    curl_slist *headers = nullptr;
    headers             = curl_slist_append(headers, "Accept: application/json");
    std::string api_key = Auth::instance().get_api_key();
    if (!api_key.empty())
      headers = curl_slist_append(headers, ("apikey: " + api_key).c_str());

    std::string api_response;
    std::string resp_headers;
    long http_code = 0;

    bool ok = Http::nexus_http_request(api_url, "", api_response, http_code, headers,
                                       &resp_headers);
    curl_slist_free_all(headers);

    if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
      Account::parse_rate_limits(resp_headers);

    if (http_code == 401 || http_code == 403) {
      reject_credentials(ctx);
      Logger::instance().error(ctx.error_message);
      return false;
    }
    if (!ok) {
      Logger::instance().error("[NexusProvider] NXM-auth request failed (curl error)");
      return false;
    }
    if (http_code != 200) {
      Logger::instance().error("NexusProvider: Nexus API returned HTTP " +
                               std::to_string(http_code) + " for NXM-auth request");
      return false;
    }

    if (!parse_and_pick(api_response))
      return false;
  }

  // ---- Step 2: Download the file ----
  Logger::instance().debug("[NexusProvider] Step 2: Downloading file");
  return download_from_url(download_url, ctx, dest_path, server_name);
}

bool Provider::download_from_url(const std::string &download_url, PipelineContext &ctx,
                                 const std::filesystem::path &dest_path,
                                 const std::string &server_name) {
  Logger::instance().debug("[NexusProvider] download_from_url: dest=" +
                           dest_path.string() + " server=" + server_name +
                           " resume_from=" + std::to_string(ctx.download_resume_from));
  long dl_code = 0;

  engine::download::Progress dp;
  dp.callback     = ctx.on_progress;
  dp.should_abort = ctx.should_abort;
  dp.resume_base  = ctx.download_resume_from;
  dp.start        = std::chrono::steady_clock::now();

  // Large archives routinely exceed a fixed transfer timeout (Nexus is
  // often slow). long_lived removes the overall cap - only the connect
  // timeout applies - matching LoversLabProvider's large-file handling.
  engine::download::Options opts;
  opts.long_lived = true;

  bool aborted = false;
  Logger::instance().debug("[NexusProvider] Calling engine::download::curl_download");
  if (!engine::download::curl_download(download_url, dest_path, dl_code, opts, &dp,
                                       ctx.download_resume_from, &aborted,
                                       NET_CALLER)) {
    if (aborted) {
      // Pause requested - partial file is kept for resume.
      ctx.download_paused = true;
      Logger::instance().debug(
          "[NexusProvider] Download aborted (pause), partial kept at " +
          dest_path.string());
    } else {
      if (dl_code == 401 || dl_code == 403)
        reject_credentials(ctx);
      Logger::instance().error("[NexusProvider] Download failed (HTTP " +
                               std::to_string(dl_code) + ")");
    }
    return false;
  }

  // MO2 parity: record a speed sample for the serving server so the Servers
  // settings box can show a per-mirror average. Short downloads (<5s) are
  // skipped, their rate is too imprecise.
  if (!server_name.empty()) {
    const auto elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - dp.start)
            .count();
    std::error_code ec;
    const auto size = std::filesystem::file_size(dest_path, ec);
    if (!ec && elapsed > 5.0) {
      const double bytes =
          static_cast<double>(size) - static_cast<double>(dp.resume_base);
      if (bytes > 0)
        Servers::instance().record_speed(server_name, bytes / elapsed);
    }
  }

  Logger::instance().debug("[NexusProvider] Download complete -> " +
                           dest_path.string());
  return true;
}

// ---------------------------------------------------------------------------
// Provider::resolve_download_info
// ---------------------------------------------------------------------------

SourceDownloadInfo Provider::resolve_download_info(const Mod &mod) const {
  SourceDownloadInfo info;
  if (mod.download_source_type != "nexus")
    return info;
  const auto &nxm = mod.download_nxm;
  if (nxm.file_id <= 0 || !valid_game_and_mod(nxm.nexus_domain, mod.download_source_id))
    return info;

  // The file-metadata endpoint works on free accounts (unlike
  // download_link.json); it needs the API key. No key -> keep the default
  // names (fetch() will fail anyway without one, except via NXM auth).
  if (!Auth::instance().has_api_key())
    return info;

  std::string api_key = Auth::instance().get_api_key();
  if (api_key.empty())
    return info;

  std::string url = "https://api.nexusmods.com/v1/games/" + nxm.nexus_domain +
                    "/mods/" + mod.download_source_id + "/files/" +
                    std::to_string(nxm.file_id) + ".json";

  curl_slist *headers = nullptr;
  headers             = curl_slist_append(headers, ("apikey: " + api_key).c_str());
  headers             = curl_slist_append(headers, "Accept: application/json");

  std::string response;
  std::string resp_headers;
  long http_code = 0;
  bool ok =
      Http::nexus_http_request(url, "", response, http_code, headers, &resp_headers);
  curl_slist_free_all(headers);

  if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
    Account::parse_rate_limits(resp_headers);

  if (!ok || http_code != 200) {
    Logger::instance().debug("NexusProvider: file metadata request failed (HTTP " +
                             std::to_string(http_code) + "), using default names");
    return info;
  }

  try {
    auto j                   = nlohmann::json::parse(response);
    std::string archive_name = j.value("file_name", "");
    if (archive_name.find('/') != std::string::npos ||
        archive_name.find('\\') != std::string::npos) {
      Logger::instance().debug(
          "NexusProvider: file metadata returned no usable file_name");
      return info;
    }
    info.archive_name = archive_name;
    info.display_name = j.value("name", "");
    return info;
  } catch (const std::exception &e) {
    Logger::instance().debug("NexusProvider: failed to parse file metadata: " +
                             std::string(e.what()));
    return info;
  }
}

std::string Provider::display_name() const {
  return "Nexus Mods";
}

SourceRateLimit Provider::rate_limit_readout() const {
  // Nexus is metered: the server enforces an hourly and a daily API budget
  // and reports what is left of each in the response headers.
  SourceRateLimit out;
  out.metered = true;

  const auto rl = Nexus::Auth::instance().get_rate_limit();
  if (rl.hourly_limit <= 0 || rl.daily_limit <= 0) {
    out.readout = "--";
    return out;
  }
  out.readout =
      std::to_string(rl.hourly_remaining) + "/" + std::to_string(rl.hourly_limit);
  return out;
}

// ---------------------------------------------------------------------------
// Provider::query_info (Query Info, MO2 downloadlistview.cpp:235)
// ---------------------------------------------------------------------------

bool Provider::can_query_info(const DownloadInfoQuery &query) const {
  (void)query;
  // md5_search answers for any archive on disk - the row needs nothing but
  // the archive itself. The API key is the one prerequisite: without it the
  // request cannot be made at all, so the action hides until Settings >
  // Sources has a key, rather than advertising a query that would be
  // refused.
  return !Auth::instance().get_api_key().empty();
}

DownloadInfoResult Provider::query_info(const DownloadInfoQuery &query) const {
  DownloadInfoResult result;
  // Defensive re-check of the same prerequisites the menu gate tested (the
  // key could have been cleared between the right-click and the click, and
  // the domain fallback is filled by the caller): an unaskable question is
  // Unsupported, never a guess.
  if (query.domain.empty() || query.md5_hex.empty() ||
      Auth::instance().get_api_key().empty())
    return result;

  UpdateCheck::Md5Candidate match;
  const auto outcome =
      UpdateCheck::query_file_by_md5(query.domain, Auth::instance().get_api_key(),
                                     query.md5_hex, query.archive_name, match);
  switch (outcome) {
  case UpdateCheck::Md5QueryOutcome::Matched:
    result.outcome = DownloadInfoResult::Outcome::Matched;
    result.mod_id  = match.mod_id;
    result.file_id = match.file_id;
    result.name    = match.name;
    result.version = match.version;
    result.domain  = query.domain;
    break;
  case UpdateCheck::Md5QueryOutcome::NotFound:
    result.outcome = DownloadInfoResult::Outcome::NotFound;
    break;
  case UpdateCheck::Md5QueryOutcome::Ambiguous:
    result.outcome = DownloadInfoResult::Outcome::Ambiguous;
    break;
  case UpdateCheck::Md5QueryOutcome::Unreachable:
    result.outcome = DownloadInfoResult::Outcome::Unreachable;
    break;
  }
  return result;
}

// ---------------------------------------------------------------------------
// Provider::check_updates (the mod-update sweep, MO2 ModInfo::checkAllForUpdate)
// ---------------------------------------------------------------------------

bool Provider::can_check_updates() const {
  return true;
}

SourceUpdateReport Provider::check_updates(const UpdateSweepContext &ctx) const {
  // Pure delegation: the bulk updated.json request, the per-mod files.json
  // follow-ups and the meta.ini verdict writes are all UpdateCheck::run()'s,
  // unchanged. This only translates the report into the generic shape the UI
  // aggregates across sources - the per-source detail the generic report
  // drops (rate_limited, requests, checked, the per-mod unreachable list)
  // already travels inside `message`.
  const auto report = UpdateCheck::run(ctx.game_domain, ctx.credential, ctx.mods_dir,
                                       ctx.now, ctx.force);
  SourceUpdateReport out;
  out.ok      = report.ok;
  out.message = report.message;
  out.updates = report.updates;
  out.total   = report.total;
  return out;
}

// ---------------------------------------------------------------------------
// Provider::fetch_mod_info
// ---------------------------------------------------------------------------

ModInfoResult Provider::fetch_mod_info(const std::string &nexus_domain,
                                       const std::string &mod_id) const {
  ModInfoResult result;
  if (!valid_game_and_mod(nexus_domain, mod_id))
    return result;
  if (!Auth::instance().has_api_key()) {
    Logger::instance().debug(
        "NexusProvider: fetch_mod_info skipped (no API key configured)");
    return result;
  }

  const std::string api_key = Auth::instance().get_api_key();
  if (api_key.empty())
    return result;

  const std::string url = "https://api.nexusmods.com/v1/games/" + nexus_domain +
                          "/mods/" + mod_id + ".json";

  curl_slist *headers = nullptr;
  headers             = curl_slist_append(headers, ("apikey: " + api_key).c_str());
  headers             = curl_slist_append(headers, "Accept: application/json");

  std::string response;
  std::string resp_headers;
  long http_code = 0;
  const bool ok =
      Http::nexus_http_request(url, "", response, http_code, headers, &resp_headers);
  curl_slist_free_all(headers);

  if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
    Account::parse_rate_limits(resp_headers);

  if (!ok || http_code != 200) {
    Logger::instance().debug("NexusProvider: fetch_mod_info failed (HTTP " +
                             std::to_string(http_code) + ") for mod " + mod_id);
    return result;
  }

  return parse_mod_info(response);
}

ModInfoResult Provider::parse_mod_info(const std::string &body) {
  ModInfoResult result;
  try {
    auto j = nlohmann::json::parse(body);
    if (!j.is_object())
      return result;
    result.available      = j.value("available", false);
    result.name           = j.value("name", "");
    result.version        = j.value("version", "");
    result.newest_version = j.value("newest_version", "");
    if (j.contains("category_id")) {
      const auto &c = j["category_id"];
      if (c.is_number())
        result.category_id = std::to_string(c.get<int>());
      else if (c.is_string())
        result.category_id = c.get<std::string>();
    }
    result.description = j.value("description", "");
    result.author      = j.value("author", "");
    return result;
  } catch (const std::exception &) {
    return result;
  }
}

}  // namespace engine::Source::Nexus
