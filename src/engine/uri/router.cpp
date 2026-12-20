#include "engine/uri/router.h"

#include "engine/source/download/manager.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace engine::Uri {

namespace {

  bool positive_number(const std::string &text, int64_t &out) {
    int64_t value = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value <= 0)
      return false;
    out = value;
    return true;
  }

}  // namespace

bool NxmLink::valid() const {
  return !nexus_domain.empty() &&
         nexus_domain.find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
             std::string::npos;
}

NxmLink Router::parse(const std::string &url) {
  NxmLink link;
  link.full_url = url;
  const std::string prefix = "nxm://";
  if (url.compare(0, prefix.size(), prefix) != 0)
    return link;

  // Allow browser/portal reserialization as nxm:///game/... . Split before
  // decoding so a slash or ampersand in a signed key cannot become a path.
  const auto start = url.find_first_not_of('/', prefix.size());
  if (start == std::string::npos)
    return link;
  const auto query = url.find_first_of("?&", start);
  const auto path = url.substr(start, query - start);
  std::vector<std::string> segments;
  size_t pos = 0;
  while (pos < path.size()) {
    const auto slash = path.find('/', pos);
    segments.push_back(path.substr(pos, slash - pos));
    if (slash == std::string::npos)
      break;
    pos = slash + 1;
  }
  if (segments.empty())
    return link;

  size_t i = 0;
  // Site links may wrap the game domain in a literal nexus authority.
  if (segments[0] == "nexus" && segments.size() > 2 && segments[1] != "mods" &&
      segments[1] != "files" && segments[1] != "collections")
    ++i;
  link.nexus_domain = segments[i++];
  if (!link.valid())
    return {};

  const auto count = segments.size() - i;
  if (count && segments[i] == "collections") {
    link.is_collection = true;
    if (count >= 2)
      link.collection_id = segments[i + 1];
    // Preserve the collection identity for diagnostics, but never treat a
    // malformed pin as an omitted one (latest revision).
    if (count != 2 &&
        (count != 4 || segments[i + 2] != "revisions" ||
         !positive_number(segments[i + 3], link.collection_revision))) {
      link.nexus_domain.clear();
      return link;
    }
  } else if (count) {
    // Legacy mod-only links are recognized for the no-file dialog.
    if ((count != 2 && count != 4) || segments[i] != "mods" ||
        !positive_number(segments[i + 1], link.mod_id))
      return {};
    if (count == 4 && (segments[i + 2] != "files" ||
                       !positive_number(segments[i + 3], link.file_id)))
      return {};
  }

  if (query == std::string::npos)
    return link;
  pos = query;
  while (pos < url.size()) {
    pos += url.compare(pos, 5, "&amp;") == 0 ? 5 : 1;
    const auto amp = url.find('&', pos);
    const auto pair = url.substr(pos, amp - pos);
    const auto eq = pair.find('=');
    const auto name = pair.substr(0, eq);
    if (name == "key" || name == "expire" || name == "expires" || name == "user_id") {
      if (eq == std::string::npos)
        return {};
      const auto value = engine::download::percent_decode(pair.substr(eq + 1));
      if (name == "key")
        link.key = value;
      else if (!positive_number(value, name == "user_id" ? link.user_id : link.expire))
        return {};
    }
    pos = amp;
  }
  return link;
}

std::string Router::match_game(
    const std::string &nexus_domain,
    const std::vector<std::pair<std::string, std::string>> &plugin_domains) {
  // plugin_domains: vector of (game_id, nexus_domain) from loaded plugins
  for (const auto &[game_id, domain] : plugin_domains) {
    if (domain == nexus_domain)
      return game_id;
  }
  return {};
}

namespace {

  // MO2 GameShortName alias map. Mirrors modlhandler's HandlerStorage::knownGames
  // (case-insensitive on input, normalized to the canonical game_id the GMM
  // plugin registers). Keep the keys lowercase - normalize_modl_game_id lower-
  // cases input first.
  const std::unordered_map<std::string, std::string> &modl_aliases() {
    static const std::unordered_map<std::string, std::string> kMap = {
        {"morrowind", "morrowind"},
        {"oblivion", "oblivion"},
        {"fallout3", "fallout3"},
        {"fallout4", "fallout4"},
        {"falloutnv", "falloutnv"},
        {"newvegas", "falloutnv"},
        {"skyrim", "skyrim"},
        {"skyrimse", "skyrimse"},
        {"skyrimspecialedition", "skyrimse"},
        {"enderal", "enderal"},
        {"enderalse", "enderalse"},
        {"enderalspecialedition", "enderalse"},
        {"starfield", "starfield"},
        {"other", "other"},
    };
    return kMap;
  }

  std::string to_lower_ascii(std::string s) {
    for (auto &c : s)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  }

}  // namespace

std::string Router::normalize_modl_game_id(const std::string &host) {
  const auto &m           = modl_aliases();
  const std::string lower = to_lower_ascii(host);
  auto it                 = m.find(lower);
  if (it != m.end())
    return it->second;
  return lower;  // passthrough (lowercased) - caller decides if it matches a plugin
}

// ponytail: only_ascii - case-insensitive ASCII compare via the two-arg form
// of std::equal. Rejects HTTPS://, Https://, etc. without a temporary copy.
static bool istarts_with_ascii(const std::string &s, const char *prefix) {
  const std::size_t n = std::strlen(prefix);
  if (s.size() < n)
    return false;
  for (std::size_t i = 0; i < n; ++i) {
    if (static_cast<unsigned char>(s[i]) != static_cast<unsigned char>(prefix[i])) {
      // Allow case-insensitive only for the scheme letters [A-Za-z]
      const unsigned char a = static_cast<unsigned char>(s[i]);
      const unsigned char b = static_cast<unsigned char>(prefix[i]);
      if (std::tolower(a) != std::tolower(b))
        return false;
    }
  }
  return true;
}

ModlLink Router::parse_modl(const std::string &url) {
  ModlLink link;
  link.full_url = url;

  // modl://<host>/?url=<percent-encoded https://...>
  // Tolerate modl:/// (browser/portal layers) the same way parse() does.
  static const std::string prefix = "modl://";
  if (url.size() <= prefix.size())
    return link;
  if (url.compare(0, prefix.size(), prefix) != 0)
    return link;

  auto rest = url.substr(prefix.size());
  while (rest.size() > 1 && rest[0] == '/')
    rest.erase(0, 1);

  // Host = up to first '/', '?'.
  const auto host_end = rest.find_first_of("/?#");
  const std::string host =
      (host_end == std::string::npos) ? rest : rest.substr(0, host_end);
  if (host.empty())
    return link;
  link.game_id = normalize_modl_game_id(host);

  // Find the `url=` query parameter. The query string may begin with '?'
  // (canonical) or '&' (modlhandler tolerates it - some sites serialize
  // modl links without the leading '?').
  const auto qpos = rest.find_first_of("?&");
  if (qpos == std::string::npos)
    return link;
  const std::string query = rest.substr(qpos + 1);

  std::string raw_value;
  std::size_t p = 0;
  while (p < query.size()) {
    const auto eq = query.find('=', p);
    if (eq == std::string::npos)
      break;
    const auto amp        = query.find('&', eq + 1);
    const auto val_end    = (amp == std::string::npos) ? query.size() : amp;
    const std::string key = query.substr(p, eq - p);
    if (key == "url") {
      raw_value = query.substr(eq + 1, val_end - eq - 1);
      break;
    }
    if (amp == std::string::npos)
      break;
    p = amp + 1;
  }
  if (raw_value.empty())
    return link;

  // Cap the raw value BEFORE decoding so a hostile modl://.../?url=<1M chars>
  // does not allocate 1M just to be rejected. %XX triples up to 3 bytes per
  // input char, so 4k decoded => 12k encoded is the worst case.
  constexpr std::size_t kMaxDecoded = 4096;
  if (raw_value.size() > kMaxDecoded * 3)
    return link;

  std::string decoded = engine::download::percent_decode(raw_value);
  if (decoded.empty() || decoded.size() > kMaxDecoded)
    return link;
  // The decoded https:// URL may itself carry a #fragment (when the
  // originating site percent-encoded the fragment as %23). We never
  // want it to bleed into the direct_url we fetch or log.
  if (const auto h = decoded.find('#'); h != std::string::npos)
    decoded.resize(h);
  // Case-insensitive on the scheme (RFC 3986 says schemes are ASCII
  // case-insensitive; HTTPS:// is valid even if every site emits lower).
  if (!istarts_with_ascii(decoded, "https://"))
    return link;
  link.direct_url = std::move(decoded);
  return link;
}

Router::DerivedSource
Router::derive_source_from_direct_url(const std::string &direct_url) {
  DerivedSource out;
  if (direct_url.empty())
    return out;
  out.page_url = direct_url;

  // Extract host: between "://" and first '/', '?', '#'. Lowercase ASCII.
  const auto scheme_end = direct_url.find("://");
  if (scheme_end == std::string::npos)
    return out;
  const auto host_start = scheme_end + 3;
  const auto host_end   = direct_url.find_first_of("/?#", host_start);
  std::string host      = direct_url.substr(host_start, (host_end == std::string::npos)
                                                            ? std::string::npos
                                                            : host_end - host_start);
  for (auto &c : host)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

  // Strip an optional "www." prefix so a CMS-fronted mirror is treated the
  // same as the canonical host.
  if (host.rfind("www.", 0) == 0)
    host = host.substr(4);
  // Strip an explicit port so a URL like https://mod.pub:443/x still
  // matches the canonical host (the path/query bounds above do not
  // include ':', so a port would otherwise become part of the host).
  if (const auto colon = host.find(':'); colon != std::string::npos)
    host.resize(colon);

  // mod.pub (with or without www, case-insensitive) is the only host the
  // modl flow currently knows how to attribute to a real source. Anything
  // else falls through to manual - the URL still downloads, but no
  // dedicated provider panel is shown (single-source rule fqf5). Exact
  // host match on purpose: "mod.pub.evil.com" must not match.
  if (host == "mod.pub") {
    out.source_type = "modpub";
  }
  return out;
}

}  // namespace engine::Uri
