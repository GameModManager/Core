#include "engine/modpack/collection/nexus/adapter.h"

#include "engine/modpack/collection/nexus/collection_zip.h"
#include "engine/modpack/collection/nexus/parser.h"
#include "engine/modpack/collection/resolver.h"
#include "engine/log/logger.h"
#include "engine/network/network_manager.h"
#include "engine/network/nexus_v2/client.h"
#include "engine/network/nexus_v2/premium.h"
#include "engine/source/nexus/auth.h"
#include "engine/uri/router.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_set>

namespace engine::Collection::Nexus {

namespace {

  bool identifier(std::string_view value) {
    constexpr std::string_view alnum =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    return !value.empty() && alnum.find(value.front()) != std::string_view::npos &&
           value.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
               std::string_view::npos;
  }

  bool pin(std::string_view value, long long &revision) {
    if (revision || value.empty())
      return false;
    const auto end    = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, revision);
    return result.ec == std::errc{} && result.ptr == end && revision > 0 &&
           revision <= 2147483647;  // GraphQL Int
  }

  std::string_view take(std::string_view &value, char delimiter) {
    const auto at = value.find(delimiter);
    auto part     = value.substr(0, at);
    value         = at == value.npos ? std::string_view{} : value.substr(at + 1);
    return part;
  }

  CollectionRef parse_reference(std::string_view input,
                                std::string *contents = nullptr) {
    CollectionRef ref;
    constexpr std::string_view whitespace = " \t\n\r\f\v";
    const auto first                      = input.find_first_not_of(whitespace);
    if (first == input.npos)
      return {};
    input = input.substr(first, input.find_last_not_of(whitespace) - first + 1);
    if (input.find('\0') != input.npos)
      return {};
    if (input.find("://") == input.npos) {
      std::error_code ec;
      const std::filesystem::path path(input);
      if (std::filesystem::exists(path, ec)) {
        // An existing local name must never trigger a remote lookup.
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size > 64 * 1024 * 1024 ||
            !std::filesystem::is_regular_file(path, ec))
          return {};
        std::string ext = path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
          return std::tolower(c);
        });
        if (ext != ".json")
          return {};
        std::ifstream file(path, std::ios::binary);
        std::string data(static_cast<std::size_t>(size), '\0');
        if (!file.read(data.data(), static_cast<std::streamsize>(size)) ||
            file.peek() != std::char_traits<char>::eof())
          return {};
        const auto root = nlohmann::json::parse(data, nullptr, false);
        if (!root.contains("info") || !root["info"].is_object() ||
            !root.contains("mods") || !root["mods"].is_array())
          return {};
        if (contents)
          *contents = std::move(data);
        ref.is_file   = true;
        ref.file_path = input;
        return ref;
      }
      if (ec)
        return {};
      const bool pinned = input.find('@') != input.npos;
      ref.slug          = take(input, '@');
      if (!identifier(ref.slug) || (pinned && !pin(input, ref.revision)))
        return {};
      return ref;
    }

    if (input.find_first_of(" \t\r\n\\") != input.npos)
      return {};
    std::string scheme(take(input, ':'));
    if (!input.starts_with("//"))
      return {};
    input.remove_prefix(2);
    std::string host(take(input, '/'));
    for (auto *part : {&scheme, &host})
      std::transform(part->begin(), part->end(), part->begin(), [](unsigned char c) {
        return std::tolower(c);
      });
    const bool nxm = scheme == "nxm";
    if (nxm ? !identifier(host)
            : scheme != "https" ||
                  (host != "www.nexusmods.com" && host != "nexusmods.com" &&
                   host != "www.nexusmods.com:443" && host != "nexusmods.com:443"))
      return {};
    input     = input.substr(0, input.find('#'));
    auto path = take(input, '?');
    if (path.ends_with('/'))
      path.remove_suffix(1);
    auto segment = take(path, '/');
    if (!nxm && segment == "games")
      segment = take(path, '/');
    if (!nxm && segment != "collections") {
      if (!identifier(segment))
        return {};
      segment = take(path, '/');
    }
    if (segment != "collections")
      return {};
    ref.slug = take(path, '/');
    if (!identifier(ref.slug))
      return {};
    if (!path.empty() && (take(path, '/') != "revisions" || !pin(path, ref.revision)))
      return {};
    while (!input.empty()) {
      auto param = take(input, '&');
      if (take(param, '=') == "revision" && !pin(param, ref.revision))
        return {};
    }
    return ref;
  }

  Adapter::RevisionFetcher default_fetcher() {
    return [](const std::string &slug, long long revision) {
      nexus_v2::Client client(network::instance());
      return nexus_v2::fetch_collection_revision(client, slug, revision);
    };
  }

  Adapter::JsonFetcher default_json_fetcher() {
    return [](const std::string &download_link, std::string &out_json,
              std::string &out_error) {
      return fetch_collection_json(download_link, out_json, out_error);
    };
  }

  // Why a source_id could not be used, naming the forms that would work. A
  // malformed collection link is still recognisably a collection link, so it is
  // told which part is broken rather than being called the wrong kind of link -
  // that would send the reader hunting for the wrong problem. A link to a mod
  // does get its own line: routing it to the collection API would ask for a
  // collection called "nxm://skyrim/mods/1234/files/5678".
  std::string unrecognized_message(const std::string &source_id) {
    const Uri::NxmLink link = Uri::Router::parse(source_id);
    if (!link.valid())
      return "'" + source_id +
             "' is not a Nexus collection reference. Expected one of:\n"
             "  a collection slug, optionally pinned as slug@revision\n"
             "  https://www.nexusmods.com/<game>/collections/<id>[/revisions/<n>]\n"
             "  nxm://<game>/collections/<id>[/revisions/<n>]\n"
             "  a collection.json file path";
    const std::string expected =
        " Expected nxm://<game>/collections/<id>[/revisions/<n>].";
    if (!link.is_collection)
      return "'" + source_id + "' is an nxm:// link to a mod, not to a collection." +
             expected;
    if (link.collection_id.empty())
      return "'" + source_id + "' has no collection id after \"collections/\"." +
             expected;
    return "'" + source_id + "' pins a revision that is not a positive number." +
           expected;
  }

}  // namespace

CollectionRef parse_source_id(const std::string &source_id) {
  return parse_reference(source_id);
}

std::optional<SourceNexus> mod_file_to_source(const nexus_v2::CollectionModFile &mod,
                                              const std::string &game_domain) {
  // No top-level modId on revision mods - it comes from nested file.modId,
  // which stays 0 when the file was removed server-side (file: null).
  if (mod.mod_id == 0)
    return std::nullopt;
  SourceNexus src;
  src.resolution    = SourceResolution::Api;
  src.game_domain   = game_domain;
  src.mod_id        = mod.mod_id;
  src.file_id       = mod.file_id;
  src.version       = mod.version;
  src.file_name     = mod.file_name;
  src.update_policy = map_update_policy(mod.update_policy);
  return src;
}

RevisionManifest revision_to_manifest(const nexus_v2::CollectionRevision &rev) {
  RevisionManifest out;
  Manifest &m         = out.manifest;
  m.schema_version    = "nexus/2";
  out.revision_status = rev.revision_status;
  m.id = rev.slug.empty() ? "nexus-collection-" + std::to_string(rev.collection_id)
                          : "nexus-" + rev.slug;
  m.revision     = rev.revision_number;
  m.info.name    = rev.name;
  m.info.game_id = Uri::Router::normalize_modl_game_id(rev.game_domain);

  std::unordered_set<std::string> used;
  for (const auto &mod : rev.mods) {
    auto src = mod_file_to_source(mod, rev.game_domain);
    if (!src) {
      SkipDiagnostic d;
      d.mod_label = mod.file_name.empty() ? "file_id " + std::to_string(mod.file_id)
                                          : mod.file_name;
      d.reason    = "file removed upstream (file: null), modId unknown";
      out.skipped.push_back(std::move(d));
      continue;
    }
    ModEntry entry;
    entry.source   = *src;
    entry.id       = allocate_id(entry, used);
    entry.name     = src->file_name.empty() ? entry.id : src->file_name;
    entry.phase    = 0;
    entry.category = mod.optional ? ModCategory::Optional : ModCategory::Required;
    m.mods.push_back(std::move(entry));
  }

  for (const auto &res : rev.external_resources) {
    if (res.url.empty()) {
      SkipDiagnostic d;
      d.mod_label = res.name.empty() ? "external resource" : res.name;
      d.reason    = "empty resource URL";
      out.skipped.push_back(std::move(d));
      continue;
    }
    ModEntry entry;
    entry.name     = res.name.empty() ? res.url : res.name;
    entry.phase    = 0;
    entry.category = res.optional ? ModCategory::Optional : ModCategory::Required;
    SourceDirect direct;
    direct.resolution = SourceResolution::Browser;
    direct.url        = res.url;
    direct.version    = res.version;
    direct.file_name  = res.name;
    direct.update_policy = UpdatePolicy::Prefer;
    entry.source      = direct;
    entry.id          = allocate_id(entry, used);
    m.mods.push_back(std::move(entry));
  }

  return out;
}

AccountStatus account_status() {
  const auto &auth = Source::Nexus::Auth::instance();
  AccountStatus status;
  status.authenticated     = auth.has_api_key();
  status.can_auto_download = nexus_v2::is_premium_user();
  return status;
}

RouteOutcome route_download(const ModSource &source) {
  return Collection::route_download(source, account_status());
}

Adapter::Adapter(RevisionFetcher fetcher) : fetcher_(std::move(fetcher)) {}

Adapter::Adapter(RevisionFetcher fetcher, JsonFetcher json_fetcher)
    : fetcher_(std::move(fetcher)), json_fetcher_(std::move(json_fetcher)) {}

Adapter::Adapter() : Adapter(default_fetcher(), default_json_fetcher()) {}

static void report_rule_issues(Manifest &manifest) {
  for (const auto &issue : Resolver::validate_rules(manifest))
    manifest.unresolved.push_back({"modRules", issue.message});
}

FetchOutcome Adapter::fetch(const std::string &source_id) {
  return fetch_impl(source_id, true);
}

FetchOutcome Adapter::fetch_metadata(const std::string &source_id) {
  return fetch_impl(source_id, false);
}

FetchOutcome Adapter::fetch_impl(const std::string &source_id, bool enrich) {
  last_skipped_.clear();
  last_revision_status_.clear();
  last_unresolved_.clear();

  std::string local_json;
  const CollectionRef ref = parse_reference(source_id, &local_json);
  if (ref.is_file) {
    try {
      FetchResult result;
      result.source_id = source_id;
      result.manifest  = parse(local_json);
      auto &game_id    = result.manifest.info.game_id;
      game_id          = Uri::Router::normalize_modl_game_id(game_id);
      report_rule_issues(result.manifest);
      last_unresolved_ = result.manifest.unresolved;
      return result;
    } catch (const ParseError &e) {
      return FetchError{e.what(), 0};
    }
  }

  if (ref.slug.empty())
    return FetchError{unrecognized_message(source_id), 0};

  nexus_v2::FetchResult fetched = fetcher_(ref.slug, ref.revision);
  if (!fetched.ok)
    return FetchError{fetched.error, 0};

  RevisionManifest converted = revision_to_manifest(fetched.revision);
  last_skipped_              = std::move(converted.skipped);
  last_revision_status_      = converted.revision_status;

  // Now the half GraphQL cannot serve: the revision's own archive, which is
  // the only carrier of the per-file hashes, the FOMOD selections, the load
  // order, the author's notes and the tag rules resolve on. It enriches what
  // was just built - it never gates the import. An archive we cannot get is
  // reported by name, so the user is told the collection imported without those
  // parts rather than being handed a quietly thinner pack.
  Manifest &manifest = converted.manifest;
  std::string json;
  std::string zip_error;
  if (!enrich || !json_fetcher_) {
    last_unresolved_ = manifest.unresolved;
    return FetchResult{std::move(manifest), source_id};
  }
  if (fetched.revision.download_link.empty()) {
    zip_error = "Nexus reported no download link for this revision";
  } else if (!json_fetcher_(fetched.revision.download_link, json, zip_error)) {
    Logger::instance().debug("[NexusCollection] collection archive unavailable: " +
                             zip_error);
  } else {
    try {
      merge_collection_json(manifest, json, fetched.revision.game_domain);
    } catch (const ParseError &e) {
      zip_error =
          std::string("collection.json in the archive is not readable: ") + e.what();
    }
  }
  if (!zip_error.empty()) {
    Unresolved u;
    u.what   = "collection.json";
    u.reason = zip_error +
               " - the collection imported from metadata alone, without the load "
               "order, per-file hashes, mod notes, FOMOD selections or mod rules "
               "the archive carries";
    manifest.unresolved.push_back(std::move(u));
  }

  report_rule_issues(manifest);
  last_unresolved_ = manifest.unresolved;
  FetchResult result;
  result.source_id = source_id;
  result.manifest  = std::move(manifest);
  return result;
}

bool Adapter::can_handle(const std::string &source_id) const {
  const auto ref = parse_source_id(source_id);
  return ref.is_file || !ref.slug.empty();
}

}  // namespace engine::Collection::Nexus
