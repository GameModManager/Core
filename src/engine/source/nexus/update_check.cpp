#include "engine/source/nexus/update_check.h"

#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/source/nexus/account.h"
#include "engine/source/nexus/http.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <set>
#include <unordered_map>

namespace engine::Source::Nexus::UpdateCheck {

namespace {

  // meta.ini keys. `lastnexusquery` is MO2's own key and is already in
  // mod_meta.cpp's kNexusFields set, so an instance imported from MO2 arrives
  // with its cached check time rather than looking freshly unchecked.
  constexpr const char *kSecNexus     = "Nexusmods";
  constexpr const char *kSecGeneral   = "General";
  constexpr const char *kKeyModId     = "modid";
  constexpr const char *kKeyFileId    = "fileid";
  constexpr const char *kKeyLastQuery = "lastnexusquery";
  constexpr const char *kKeyNewest    = "newestversion";
  // MO2's exact spelling (modinforegular.cpp:96 reads it, :260 writes it), so an
  // instance imported from MO2 keeps its ignore instead of silently losing it,
  // and an ignore set here is one MO2 still honours. The lowercase spelling is
  // what this app used to call the same key; kept only so meta.ini files that
  // still carry it are read rather than treated as "nothing ignored".
  constexpr const char *kKeyIgnored       = "ignoredVersion";
  constexpr const char *kKeyIgnoredLegacy = "ignoredversion";
  // The engine-owned verdict. A separate key from newestversion on purpose:
  // newestversion is display text a user can edit, while this answers the one
  // question the UI must not second-guess - does an update exist right now.
  constexpr const char *kKeyUpdate = "nexus_update";

  constexpr int64_t kDay   = 86400;
  constexpr int64_t kWeek  = 7 * kDay;
  constexpr int64_t kMonth = 30 * kDay;

  std::string utc_iso8601(int64_t unix_seconds) {
    const auto tt = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
  }

  int64_t parse_iso8601(const std::string &text) {
    if (text.empty())
      return 0;
    std::tm tm{};
    if (std::sscanf(text.c_str(), "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon,
                    &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
      return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    return static_cast<int64_t>(timegm(&tm));
  }

  int64_t to_i64(const std::string &s) {
    try {
      return s.empty() ? 0 : std::stoll(s);
    } catch (...) {
      return 0;
    }
  }

  // One request, one outcome. `ok` false means the answer is UNKNOWN, which is
  // never the same as an empty answer.
  struct HttpReply {
    bool ok        = false;
    bool refused   = false;  // 429 / 403: the key is out of budget
    long http_code = 0;
    std::string body;
  };

  HttpReply nexus_get(const std::string &url, const std::string &api_key) {
    HttpReply reply;
    curl_slist *headers = nullptr;
    headers             = curl_slist_append(headers, ("apikey: " + api_key).c_str());
    headers             = curl_slist_append(headers, "Accept: application/json");

    std::string resp_headers;
    const bool transport = Http::nexus_http_request(
        url, "", reply.body, reply.http_code, headers, &resp_headers);
    curl_slist_free_all(headers);

    if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
      Account::parse_rate_limits(resp_headers);

    if (reply.http_code == 429 || reply.http_code == 403) {
      reply.refused = true;
      return reply;
    }
    reply.ok = transport && reply.http_code == 200;
    return reply;
  }

  // Why one request could not be used, in words a user can act on. Every
  // failure path in the sweep funnels through here, so no mod can fail without
  // a name and a reason attached to it.
  std::string describe(const HttpReply &r) {
    if (r.refused)
      return "Nexus refused the request (API budget exhausted)";
    if (r.http_code == 0)
      return "the request never reached Nexus";
    return "Nexus answered HTTP " + std::to_string(r.http_code);
  }

  // Read an optional string member, tolerating the JSON `null` that Nexus uses
  // for "no value" - most notably `category_name` on a mod's main file, which
  // is most of them. json::value() THROWS on a null it is asked to convert, and
  // that throw aborts the parse for the whole mod, which is exactly the
  // "every mod comes back unreadable" outcome this parser already had once.
  std::string string_field(const nlohmann::json &object, const char *key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string())
      return {};
    return it->get<std::string>();
  }

  // True for a file Nexus no longer offers. An archived file is not
  // downloadable, so counting it would let a withdrawn file masquerade as the
  // newest one.
  //
  // The decision is made on `category_id`, not the name, because that is what
  // MO2 reads: NexusInterface::FileStatus (nexusinterface.h:181-193) puts MAIN
  // 1, UPDATE 2, OPTIONAL 3 and MISCELLANEOUS 5 outside isActiveFileStatus, so
  // an unknown id counts as not downloadable - the direction that yields "could
  // not tell" and names the mod, rather than one that invents a badge. The name
  // stays as a fallback because the captured response carries both and an entry
  // without an id would otherwise silently pass as current.
  bool is_archived(const nlohmann::json &file) {
    const auto it = file.find("category_id");
    if (it != file.end() && it->is_number_integer()) {
      const int id = it->get<int>();
      return id != 1 && id != 2 && id != 3 && id != 5;
    }
    return string_field(file, "category_name") == "ARCHIVED";
  }

  // MO2 writes newestVersion in camel case; GMM's Mod Info panel has always
  // written the lowercase spelling. An instance imported from MO2 therefore
  // carries the camel one, so read both rather than treating an imported mod as
  // having no known newest version - which would report a spurious update.
  std::string read_newest_version(const ModMeta &meta) {
    std::string v = meta.get(kSecGeneral, kKeyNewest);
    if (v.empty())
      v = meta.get(kSecGeneral, "newestVersion");
    return v;
  }

  // Same shape, same reason, for the ignored version - but that one is NOT
  // private: the mod list has to resolve the identical key to paint the same
  // badge, and an inline copy of this fallback there is a third place to fix
  // the next time the spelling is wrong. Defined below, in the namespace.

  struct Snapshot {
    std::string source_id;
    std::string domain;
    std::string legacy_domain;
    std::string version;

    bool matches(const ModMeta &meta, const InstalledMod &mod) const {
      return meta.source_type() == "nexus" && meta.source_id() == source_id &&
             meta.get(kSecNexus, "gameDomain") == domain &&
             meta.get(kSecNexus, "game_domain") == legacy_domain &&
             to_i64(meta.get(kSecNexus, kKeyModId)) == mod.mod_id &&
             to_i64(meta.get(kSecNexus, kKeyFileId)) == mod.installed_file_id &&
             parse_iso8601(meta.get(kSecNexus, kKeyLastQuery)) == mod.last_checked &&
             read_newest_version(meta) == mod.newest_version;
    }
  };
  using Snapshots = std::unordered_map<std::string, Snapshot>;

  // Every Nexus-sourced mod in the instance, read off its own meta.ini, plus
  // the oldest `lastnexusquery` among them (0 when none was ever checked).
  std::vector<InstalledMod> read_installed(const std::filesystem::path &mods_dir,
                                           int64_t &oldest_checked,
                                           Snapshots &snapshots) {
    std::vector<InstalledMod> out;
    oldest_checked = 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(mods_dir, ec))
      return out;

    for (const auto &entry : std::filesystem::directory_iterator(mods_dir, ec)) {
      if (ec)
        return out;
      if (!entry.is_directory())
        continue;
      const std::string folder = entry.path().filename().string();
      const auto meta          = ModMeta::load(mods_dir, folder);
      if (meta.source_type() != "nexus")
        continue;

      InstalledMod mod;
      mod.folder            = folder;
      mod.mod_id            = to_i64(meta.get(kSecNexus, kKeyModId));
      mod.installed_file_id = to_i64(meta.get(kSecNexus, kKeyFileId));
      mod.last_checked      = parse_iso8601(meta.get(kSecNexus, kKeyLastQuery));
      mod.newest_version    = read_newest_version(meta);
      mod.ignored_version   = read_ignored_version(meta);
      if (mod.mod_id <= 0)
        continue;
      snapshots.emplace(folder, Snapshot{meta.source_id(),
                                         meta.get(kSecNexus, "gameDomain"),
                                         meta.get(kSecNexus, "game_domain"),
                                         meta.get(kSecGeneral, "version")});
      out.push_back(std::move(mod));
    }

    for (const auto &mod : out) {
      if (mod.last_checked > 0 &&
          (oldest_checked == 0 || mod.last_checked < oldest_checked))
        oldest_checked = mod.last_checked;
    }
    return out;
  }

  // ---------------------------------------------------------------------------
  // Query Info: md5_search parsing and MO2's tie-breakers
  // ---------------------------------------------------------------------------

  // Nexus file statuses that mean "no longer served" (MO2
  // NexusInterface::FileStatus, nexusinterface.h:181-193). Note this is a
  // DIFFERENT question from is_archived() above: the sweep asks "is this the
  // newest file" (OLD_VERSION 4 counts out), the md5 tie-breaker asks "is
  // this file still listed at all" (OLD_VERSION counts in, exactly as MO2's
  // nxmFileInfoFromMd5Available decides it, downloadmanager.cpp:2246-2248).
  bool md5_status_active(int category_id) {
    return category_id != 6 && category_id != 7;
  }

  // Parse an md5_search body: a bare top-level array of
  // { "mod": {...}, "file_details": {...} } rows (MO2 reads it as
  // resultData.toList() of maps, downloadmanager.cpp:2213-2216). Defensive
  // throughout - a row missing either sub-object is skipped, not fatal.
  bool parse_md5_search(const std::string &body, std::vector<Md5Candidate> &out) {
    try {
      auto j = nlohmann::json::parse(body);
      if (!j.is_array())
        return false;
      for (const auto &row : j) {
        if (!row.is_object())
          continue;
        const auto mod  = row.find("mod");
        const auto file = row.find("file_details");
        if (mod == row.end() || file == row.end() || !mod->is_object() ||
            !file->is_object())
          continue;
        Md5Candidate c;
        c.mod_id  = mod->value("mod_id", 0LL);
        c.file_id = file->value("file_id", 0LL);
        if (c.mod_id <= 0 || c.file_id <= 0)
          continue;
        c.name      = string_field(*file, "name");
        c.file_name = string_field(*file, "file_name");
        c.version   = string_field(*file, "version");
        if (c.version.empty())
          c.version = string_field(*file, "mod_version");
        c.category_id = file->value("category_id", 0);
        out.push_back(std::move(c));
      }
    } catch (const std::exception &e) {
      Logger::instance().error(
          std::string("[NexusUpdateCheck] md5_search parse failed: ") + e.what());
      return false;
    }
    return true;
  }

  // MO2's disambiguation, verbatim in shape (downloadmanager.cpp:2218-2266):
  // a single result wins outright; otherwise the one result whose file_name
  // equals the local archive name (case-insensitive); otherwise the single
  // still-served file. Two candidates surviving every tie-breaker is
  // AMBIGUOUS - MO2 falls back to guessing the mod id out of the filename
  // there (:2268-2272), and this app does not guess: a wrong match writes
  // wrong metadata permanently, which is worse than no match. Returns -1 for
  // "no confident answer".
  int choose_md5_candidate(const std::vector<Md5Candidate> &candidates,
                           const std::string &local_filename) {
    if (candidates.empty())
      return -1;
    if (candidates.size() == 1)
      return 0;

    int chosen = -1;
    // Tie-breaker 1: exact file name (case-insensitive, MO2's
    // QString::compare(..., Qt::CaseInsensitive)).
    const auto iequals = [](const std::string &a, const std::string &b) {
      return a.size() == b.size() &&
             std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
             });
    };
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (!iequals(candidates[i].file_name, local_filename))
        continue;
      if (chosen < 0)
        chosen = static_cast<int>(i);  // keep scanning: a second match is ambiguity
      else
        return -1;
    }
    if (chosen >= 0)
      return chosen;

    // Tie-breaker 2: the only candidate Nexus still serves.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (!md5_status_active(candidates[i].category_id))
        continue;
      if (chosen < 0)
        chosen = static_cast<int>(i);
      else
        return -1;
    }
    return chosen;
  }

}  // namespace

std::string read_ignored_version(const ModMeta &meta) {
  // MO2's spelling first. It is the one it reads (modinforegular.cpp:96) and the
  // one this app now writes, so a file carrying both resolves to the value
  // being maintained rather than to a stale one left by an older build.
  std::string v = meta.get(kSecGeneral, kKeyIgnored);
  if (v.empty())
    v = meta.get(kSecGeneral, kKeyIgnoredLegacy);
  return v;
}

bool parse_files(const std::string &body, long long installed_file_id,
                 std::vector<long long> &available_ids, std::string &newest_version,
                 std::string &installed_version) {
  std::vector<long long> available;
  std::string newest;
  std::string installed;
  long long newest_id = 0;
  try {
    const auto j = nlohmann::json::parse(body);
    // `files` and `file_updates` are TOP LEVEL siblings of each other. There is
    // no `data` envelope: that is the captured response
    // (tests/engine/fixtures/nexus/files_6832.json), and MO2 reads it the same
    // way, off the bare document (mainwindow.cpp:3313-3315 takes `toMap()` of
    // the whole reply and then indexes `files` and `file_updates` in it).
    //
    // Reading `data.files` - which is what this used to require - returns false
    // for every real body, and `false` here means "unreadable", so the sweep
    // billed the request, logged it, and named every one of the user's mods
    // with the identical sentence. The envelope is a real Nexus habit on OTHER
    // endpoints (categories.cpp:17 reads it from /categories.json) and that is
    // where the belief came from; accepting it here too costs one probe and
    // means a reply wrapped either way is still read.
    const nlohmann::json *files_at = nullptr;
    if (j.is_object() && j.contains("files") && j["files"].is_array()) {
      files_at = &j["files"];
    } else if (j.is_object() && j.contains("data") && j["data"].is_object() &&
               j["data"].contains("files") && j["data"]["files"].is_array()) {
      files_at = &j["data"]["files"];
    }
    if (files_at == nullptr)
      return false;

    // `file_id` is the scalar id. `id` exists in the same object but is the
    // PAIR `[file_id, mod_id]`, so reading it as a number yields nothing -
    // which is an empty list, and an empty list is "could not tell", never
    // "up to date".
    for (const auto &f : *files_at) {
      if (!f.is_object())
        continue;
      const long long id = f.value("file_id", 0LL);
      if (id <= 0)
        continue;
      // `version` first and `mod_version` only when `version` states nothing:
      // MO2's own order (downloadmanager.cpp:2274-2276), and the same reason.
      // The author-typed version belongs to this file; `mod_version` is the
      // mod-wide value, which is what a file with no version of its own gets.
      std::string version = string_field(f, "version");
      if (version.empty())
        version = string_field(f, "mod_version");

      // Our own file's version, read BEFORE the availability filter below. A
      // file Nexus has since marked OLD_VERSION or ARCHIVED is still the file
      // we have and still names its version - MO2 reads the installed file out
      // of the list regardless of status (mainwindow.cpp:3269-3308). Skipping it
      // would skip precisely the installs most likely to be carrying the
      // fabricated version, which is the whole point of reading it at all.
      // Empty when Nexus no longer lists the installed file at all, which is
      // "not stated" and leaves the recorded value alone.
      if (id == installed_file_id)
        installed = version;

      if (is_archived(f))
        continue;
      available.push_back(id);
      if (id > newest_id) {
        newest_id = id;
        newest    = version;
      }
    }
  } catch (const std::exception &e) {
    Logger::instance().error(
        std::string("[NexusUpdateCheck] file list parse failed: ") + e.what());
    return false;
  }

  if (available.empty())
    return false;
  available_ids     = std::move(available);
  newest_version    = std::move(newest);
  installed_version = std::move(installed);
  return true;
}

std::string lookup_installed_version(const std::string &nexus_domain,
                                     const std::string &mod_id,
                                     const std::string &api_key, long long file_id) {
  if (nexus_domain.empty() || mod_id.empty() || api_key.empty() || file_id <= 0)
    return {};

  const std::string url = "https://api.nexusmods.com/v1/games/" + nexus_domain +
                          "/mods/" + mod_id + "/files.json";
  const auto reply      = nexus_get(url, api_key);
  if (!reply.ok) {
    Logger::instance().warn("[NexusUpdateCheck] version lookup for file " +
                            std::to_string(file_id) + " failed (HTTP " +
                            std::to_string(reply.http_code) +
                            "); the Version column stays as it was");
    return {};
  }

  std::vector<long long> available;
  std::string newest;
  std::string installed;
  if (!parse_files(reply.body, file_id, available, newest, installed))
    return {};
  return installed;
}

namespace {
  std::mutex g_file_name_mutex;
  std::unordered_map<std::string, std::string> g_file_name_cache;
}  // namespace

std::string lookup_file_name(const std::string &nexus_domain, const std::string &mod_id,
                             const std::string &api_key, long long file_id) {
  if (nexus_domain.empty() || mod_id.empty() || api_key.empty() || file_id <= 0)
    return {};

  const std::string cache_key =
      nexus_domain + "/" + mod_id + "/" + std::to_string(file_id);
  {
    std::lock_guard<std::mutex> lock(g_file_name_mutex);
    const auto it = g_file_name_cache.find(cache_key);
    if (it != g_file_name_cache.end())
      return it->second;
  }

  // The NXM link names the mod and file but not the human-readable title.
  // One files.json per mod answers that, and is cached for the session so a
  // re-clicked link or a second file from the same mod spends no request.
  const std::string url = "https://api.nexusmods.com/v1/games/" + nexus_domain +
                          "/mods/" + mod_id + "/files.json";
  const auto reply      = nexus_get(url, api_key);
  std::string name;
  if (reply.ok) {
    try {
      const auto j                   = nlohmann::json::parse(reply.body);
      const nlohmann::json *files_at = nullptr;
      if (j.is_object() && j.contains("files") && j["files"].is_array())
        files_at = &j["files"];
      else if (j.is_object() && j.contains("data") && j["data"].is_object() &&
               j["data"].contains("files") && j["data"]["files"].is_array())
        files_at = &j["data"]["files"];
      if (files_at != nullptr) {
        for (const auto &f : *files_at) {
          if (!f.is_object() || f.value("file_id", 0LL) != file_id)
            continue;
          name = string_field(f, "name");
          break;
        }
      }
    } catch (const std::exception &) {
      name.clear();
    }
  }

  std::lock_guard<std::mutex> lock(g_file_name_mutex);
  g_file_name_cache[cache_key] = name;
  return name;
}

Md5QueryOutcome query_file_by_md5(const std::string &nexus_domain,
                                  const std::string &api_key,
                                  const std::string &md5_hex,
                                  const std::string &local_filename,
                                  Md5Candidate &out) {
  if (nexus_domain.empty() || api_key.empty() || md5_hex.empty())
    return Md5QueryOutcome::Unreachable;

  const std::string url = "https://api.nexusmods.com/v1/games/" + nexus_domain +
                          "/mods/md5_search/" + md5_hex + ".json";
  const auto reply      = nexus_get(url, api_key);
  if (!reply.ok) {
    // 404 is an ANSWER ("no file with this hash"), not a failure - MO2 allows
    // exactly this error on the request (nexusinterface.cpp:783-785).
    if (reply.http_code == 404)
      return Md5QueryOutcome::NotFound;
    Logger::instance().warn("[NexusUpdateCheck] md5_search failed (HTTP " +
                            std::to_string(reply.http_code) + ")");
    return Md5QueryOutcome::Unreachable;
  }

  std::vector<Md5Candidate> candidates;
  if (!parse_md5_search(reply.body, candidates))
    return Md5QueryOutcome::Unreachable;
  if (candidates.empty())
    return Md5QueryOutcome::NotFound;

  const int chosen = choose_md5_candidate(candidates, local_filename);
  if (chosen < 0)
    return Md5QueryOutcome::Ambiguous;

  out = candidates[static_cast<std::size_t>(chosen)];
  return Md5QueryOutcome::Matched;
}

const char *period_query_value(Period p) {
  switch (p) {
  case Period::Day:
    return "1d";
  case Period::Week:
    return "1w";
  case Period::Month:
    return "1m";
  }
  return "1d";
}

// ---------------------------------------------------------------------------
// parse_updated
// ---------------------------------------------------------------------------

bool parse_updated(const std::string &body, std::vector<UpdatedMod> &out) {
  std::vector<UpdatedMod> parsed;
  try {
    auto j = nlohmann::json::parse(body);
    // This one IS a bare top-level array, and not for symmetry with files.json -
    // the two endpoints genuinely differ. MO2 proves it: the reply is handed
    // straight through and taken as a list of the WHOLE document
    // (mainwindow.cpp:3134, `resultData.toList()`), which is then iterated as
    // rows carrying `mod_id` and `latest_file_update` (modinfo.cpp:398-407).
    // A `{ "data": [...] }` envelope would make that toList() empty and the
    // bulk check would silently stop flagging anything for every user, so the
    // envelope cannot be what this endpoint sends.
    //
    // Note what this list is NOT: it is not per-file. Each row is one MOD whose
    // page moved inside the window, with the upstream timestamp. The per-file
    // replacement chain is the separate `file_updates` array inside files.json.
    if (!j.is_array())
      return false;
    for (const auto &row : j) {
      if (!row.is_object() || !row.contains("mod_id"))
        continue;
      UpdatedMod m;
      m.mod_id = row.value("mod_id", 0LL);
      if (m.mod_id <= 0)
        continue;
      m.latest_file_update = row.value("latest_file_update", 0LL);
      parsed.push_back(m);
    }
  } catch (const std::exception &e) {
    Logger::instance().error(
        std::string("[NexusUpdateCheck] updated.json parse failed: ") + e.what());
    return false;
  }
  out = std::move(parsed);
  return true;
}

// ---------------------------------------------------------------------------
// evaluate / update_visible / full_recheck_required / due_for_query /
// period_for
// ---------------------------------------------------------------------------

UpdateState evaluate(long long installed_file_id,
                     const std::vector<long long> &available_file_ids) {
  UpdateState s;
  if (installed_file_id <= 0 || available_file_ids.empty())
    return s;  // Verdict::Unknown - never guess Update out of absent data
  s.newest_file_id =
      *std::max_element(available_file_ids.begin(), available_file_ids.end());
  s.state = s.newest_file_id > installed_file_id ? Verdict::Update : Verdict::Current;
  return s;
}

bool update_visible(bool available, std::string_view newest_version,
                    std::string_view ignored_version) {
  if (!available)
    return false;
  return ignored_version.empty() || ignored_version != newest_version;
}

bool full_recheck_required(int64_t seconds_since_oldest_check) {
  return seconds_since_oldest_check <= 0 || seconds_since_oldest_check > kMonth;
}

std::vector<InstalledMod> due_for_query(const std::vector<InstalledMod> &installed,
                                        const std::vector<UpdatedMod> &updated,
                                        bool full_recheck) {
  std::vector<InstalledMod> due;
  for (const auto &mod : installed) {
    if (mod.mod_id <= 0)
      continue;
    if (full_recheck || mod.last_checked <= 0) {
      due.push_back(mod);  // never checked: the cache cannot speak for it
      continue;
    }
    for (const auto &u : updated) {
      if (u.mod_id != mod.mod_id)
        continue;
      // Absent from the window, or untouched since we looked: it cannot have
      // changed, so no request is owed. A window entry with no timestamp (0)
      // counts as "moved" - the safe direction to be wrong in.
      if (u.latest_file_update == 0 || u.latest_file_update > mod.last_checked)
        due.push_back(mod);
      break;
    }
  }
  return due;
}

Period period_for(int64_t seconds_since_oldest_check) {
  // MO2 never requests a window narrower than the gap it has to cover, and a
  // wider window costs the same single request - so erring wide is free and
  // cannot miss an update. A month is the widest the endpoint offers, which
  // is why full_recheck_required() has to take over past that point.
  if (seconds_since_oldest_check <= 0 || seconds_since_oldest_check >= kWeek)
    return Period::Month;
  if (seconds_since_oldest_check >= kDay)
    return Period::Week;
  return Period::Day;
}

// ---------------------------------------------------------------------------
// run
// ---------------------------------------------------------------------------

Report run(const std::string &nexus_domain, const std::string &api_key,
           const std::filesystem::path &mods_dir, int64_t now, bool force) {
  Report report;
  if (nexus_domain.empty()) {
    report.message = "No Nexus source is registered for this game.";
    return report;
  }
  if (api_key.empty()) {
    report.message = "No Nexus API key configured.";
    return report;
  }

  Snapshots snapshots;
  int64_t oldest_checked = 0;
  const auto installed   = read_installed(mods_dir, oldest_checked, snapshots);
  report.total           = static_cast<int>(installed.size());
  if (installed.empty()) {
    // Nothing of ours is on Nexus, so there is nothing to ask about: a
    // COMPLETED sweep that found nothing, and it cost zero requests. Report
    // ok=true so a caller cannot read this as a check that failed - that
    // would put an "update check failed" notice over an instance that simply
    // has no Nexus mods in it.
    report.ok = true;
    return report;
  }

  const int64_t gap = oldest_checked > 0 ? now - oldest_checked : 0;

  // --- The one bulk request this whole design rests on ---
  const auto reply =
      nexus_get("https://api.nexusmods.com/v1/games/" + nexus_domain +
                    "/mods/updated.json?period=" + period_query_value(period_for(gap)),
                api_key);
  ++report.requests;

  if (reply.refused) {
    report.rate_limited = true;
    report.message =
        "Nexus refused the update check: API request limit reached. Whether "
        "updates exist is unknown.";
    Logger::instance().warn("[NexusUpdateCheck] " + report.message);
    return report;
  }
  if (!reply.ok) {
    report.message = "Nexus update check failed (HTTP " +
                     std::to_string(reply.http_code) +
                     "). Whether updates exist is unknown.";
    Logger::instance().warn("[NexusUpdateCheck] " + report.message);
    return report;
  }

  std::vector<UpdatedMod> updated;
  if (!parse_updated(reply.body, updated)) {
    report.message =
        "Nexus returned an unreadable update list. Whether updates exist is "
        "unknown.";
    Logger::instance().warn("[NexusUpdateCheck] " + report.message);
    return report;
  }

  // --- Per-mod follow-ups, only for what the bulk call caught moving ---
  // `force` is the user's explicit "ask Nexus now": it overrides the cache the
  // window is computed from, because a stamp left by a sweep that never got an
  // answer is indistinguishable from a real one on disk and would otherwise
  // suppress this mod forever.
  const bool full = force || full_recheck_required(gap);
  const auto due  = due_for_query(installed, updated, full);
  std::set<std::string> stamped;
  std::set<std::string> unresolved;

  // Every way a mod can fail to get an answer, in one place: the mod is named,
  // the reason is stated, and the reason reaches both the log and the Report.
  // A sweep that silently drops a mod is indistinguishable from one that found
  // it current, and that is the single failure this feature cannot have.
  const auto unanswerable = [&](const InstalledMod &mod, const std::string &reason) {
    report.unreachable.push_back({mod.folder, std::to_string(mod.mod_id), reason});
    unresolved.insert(mod.folder);
    Logger::instance().warn("[NexusUpdateCheck] could not check mod " + mod.folder +
                            " (nexus mod id " + std::to_string(mod.mod_id) +
                            "): " + reason);
  };

  for (const auto &mod : due) {
    const auto files =
        nexus_get("https://api.nexusmods.com/v1/games/" + nexus_domain + "/mods/" +
                      std::to_string(mod.mod_id) + "/files.json",
                  api_key);
    ++report.requests;
    if (!files.ok) {
      // Leave that mod's meta alone, lastnexusquery unbumped: the next sweep
      // retries it. Counting it as current would be the one lie that matters.
      if (files.refused)
        report.rate_limited = true;
      unanswerable(mod, describe(files));
      continue;
    }

    std::vector<long long> available;
    std::string newest_version;
    std::string installed_version;
    ++report.checked;
    if (!parse_files(files.body, mod.installed_file_id, available, newest_version,
                     installed_version)) {
      unanswerable(mod, "Nexus sent a file list this build cannot read");
      continue;
    }

    const auto state = evaluate(mod.installed_file_id, available);
    // parse_files only returns true with a non-empty list, so Unknown here means
    // exactly one thing: our own meta.ini records no Nexus file id, so there is
    // nothing to compare the list against. Recording nexus_update=false would
    // state as fact something nobody checked - the same lie as stamping the mod
    // as freshly checked, and the reason this mod is named instead.
    if (state.state == Verdict::Unknown) {
      unanswerable(mod,
                   "this mod's meta.ini records no Nexus file id to compare against");
      continue;
    }
    // A higher file id carrying the same version string is a re-upload of what
    // is already installed. The Version cell and the "Newest version" tooltip
    // both name this version, so a badge here would contradict the row. The
    // page-scrape sources settle the same case in compare_page_update's first
    // rung; Nexus had no equivalent.
    const bool same_version =
        !installed_version.empty() && installed_version == newest_version;
    const bool has_update = state.state == Verdict::Update && !same_version;
    const auto &initial = snapshots.at(mod.folder);
    bool visible = false;
    const auto merge = [&](ModMeta &meta) {
      if (!initial.matches(meta, mod))
        return false;
      visible = update_visible(has_update, newest_version, read_ignored_version(meta));
      meta.set(kSecNexus, kKeyLastQuery, utc_iso8601(now));
      meta.set(kSecGeneral, kKeyUpdate, has_update ? "true" : "false");
      if (!newest_version.empty())
        meta.set(kSecGeneral, kKeyNewest, newest_version);
      // Nexus can correct a placeholder installed version, but an edit
      // made while the request was in flight takes precedence.
      if (!installed_version.empty() && meta.get(kSecGeneral, "version") == initial.version)
        meta.set(kSecGeneral, "version", installed_version);
      return true;
    };
    if (!ModMeta::update_existing(mods_dir, mod.folder, merge)) {
      unanswerable(mod, "the verdict could not be written to its meta.ini");
      continue;
    }
    stamped.insert(mod.folder);
    if (visible)
      ++report.updates;
  }

  // Everything the bulk window already answered for still gets re-stamped, so
  // the next sweep's window is computed from a truthful age and cannot outgrow
  // what a single request can cover. A mod we could NOT answer for is excluded:
  // stamping it would record a check that never happened, and the next sweep
  // would then skip it as recently looked-at - turning a transient outage into
  // a permanent silent miss.
  for (const auto &mod : installed) {
    if (stamped.count(mod.folder) || unresolved.count(mod.folder))
      continue;
    const auto stamp = [&](ModMeta &meta) {
      if (!snapshots.at(mod.folder).matches(meta, mod))
        return false;
      meta.set(kSecNexus, kKeyLastQuery, utc_iso8601(now));
      return true;
    };
    if (!ModMeta::update_existing(mods_dir, mod.folder, stamp))
      unanswerable(mod, "the check time could not be written to its meta.ini");
  }

  report.ok = true;
  if (!report.unreachable.empty()) {
    report.message =
        std::to_string(report.unreachable.size()) +
        (report.unreachable.size() == 1
             ? " mod could not be reached on Nexus and will be retried: "
             : " mods could not be reached on Nexus and will be retried: ") +
        report.unreachable.front().folder + " (" + report.unreachable.front().reason +
        ")";
    if (report.unreachable.size() > 1)
      report.message +=
          ", and " + std::to_string(report.unreachable.size() - 1) + " more";
    Logger::instance().warn("[NexusUpdateCheck] " + report.message);
  }
  return report;
}

// ---------------------------------------------------------------------------
// set_ignored_version
// ---------------------------------------------------------------------------

bool set_ignored_version(const std::filesystem::path &mods_dir,
                         const std::string &folder, bool ignore) {
  if (folder.empty())
    return false;
  auto meta = ModMeta::load(mods_dir, folder);
  if (ignore) {
    const std::string newest = read_newest_version(meta);
    if (newest.empty())
      return false;  // nothing to record; an empty ignore suppresses nothing
    meta.set(kSecGeneral, kKeyIgnored, newest);
  } else {
    meta.unset(kSecGeneral, kKeyIgnored);
  }
  // The legacy spelling is cleared on BOTH paths, not just the un-ignore one.
  // A file carrying both would otherwise keep answering "ignored" from the
  // stale twin after the user turned it off, which is worse than never having
  // honoured it. unset() is a no-op when the key is absent, so this costs
  // nothing on a file that has only ever used one spelling.
  meta.unset(kSecGeneral, kKeyIgnoredLegacy);
  return meta.save(mods_dir, folder);
}

}  // namespace engine::Source::Nexus::UpdateCheck