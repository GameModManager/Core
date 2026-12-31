// =============================================================================
// Network:: concrete implementation - the libcurl-backed gateway.
//
// Design:
//   * Each easy handle owns its DNS cache, TLS sessions and connections
//     so concurrent transfers never share connection state.
//   * request() and download() are synchronous on the calling thread, like
//     the pre-Network:: curl helpers they replace. The active map and log
//     ring are mutex-guarded for cross-thread visibility (Debug panel reads
//     from the UI thread; providers run on workers).
//   * Every call records one LogEntry. Bodies and headers are run through
//     redaction::* before being written.
//   * retry: simple, in-process exponential backoff. Honors Retry-After
//     when the response carries one.
//   * Proxy / offline / user agent are pulled from NetworkOptions on every
//     request.
// =============================================================================

// Our header's CURL/CURLSH forward declarations intentionally match the
// spelling <curl/curl.h> uses for consumers (`typedef void`, see the shim
// comment in network_manager.h), so the include order between these two
// headers does not matter - identical typedef redefinition is legal C++.
#include <curl/curl.h>
#include <openssl/evp.h>

#include "engine/network/network_manager.h"
#include "engine/source/http_util.h"

#include "engine/log/logger.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <ctime>
#include <fstream>
#include <thread>

namespace engine::network {

namespace {

  bool blocked_ipv4(const std::string &ip) {
    unsigned o[4]{};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
      if (pos >= ip.size() || !std::isdigit(static_cast<unsigned char>(ip[pos])))
        return false;
      unsigned value = 0;
      while (pos < ip.size() && std::isdigit(static_cast<unsigned char>(ip[pos]))) {
        value = value * 10 + static_cast<unsigned>(ip[pos] - '0');
        if (value > 255)
          return false;
        ++pos;
      }
      o[i] = value;
      if (i < 3) {
        if (pos >= ip.size() || ip[pos] != '.')
          return false;
        ++pos;
      }
    }
    if (pos != ip.size())
      return false;
    const auto a = o[0], b = o[1], c = o[2];
    return a == 0 || a == 10 || a == 127 || (a == 169 && b == 254) ||
           (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) ||
           (a == 100 && b >= 64 && b <= 127) || (a == 192 && b == 0 && c == 0) ||
           (a == 198 && (b == 18 || b == 19)) || a >= 224;
  }

  bool blocked_ipv6(std::string s) {
    if (const auto zone = s.find('%'); zone != std::string::npos)
      s.resize(zone);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (s == "::" || s == "::1")
      return true;
    // fe80::/10 link-local, fc00::/7 unique local, ff00::/8 multicast.
    for (const char *prefix : {"fe8", "fe9", "fea", "feb", "fc", "fd", "ff"})
      if (s.rfind(prefix, 0) == 0)
        return true;
    // Canonical or dotted IPv4-mapped / IPv4-compatible addresses.
    for (const char *prefix : {"::ffff:", "::"}) {
      const std::string_view p(prefix);
      if (s.rfind(p.data(), 0) != 0)
        continue;
      const auto tail = s.substr(p.size());
      if (tail.find(':') == std::string::npos && tail.find('.') != std::string::npos)
        return blocked_ipv4(tail);  // "::127.0.0.1"
      if (p.size() == 7) {  // "::ffff:7f00:1"
        unsigned groups[2]{};
        size_t pos = 0;
        bool ok = true;
        for (int i = 0; i < 2 && ok; ++i) {
          int digits = 0;
          while (pos < tail.size() && digits < 4 &&
                 std::isxdigit(static_cast<unsigned char>(tail[pos]))) {
            const char c = tail[pos++];
            groups[i] = (groups[i] << 4) |
                        static_cast<unsigned>(c <= '9' ? c - '0'
                                                       : (c | 32) - 'a' + 10);
            ++digits;
          }
          if (digits == 0) {
            ok = false;
            break;
          }
          if (i == 0) {
            if (pos >= tail.size() || tail[pos] != ':')
              ok = false;
            else
              ++pos;
          }
        }
        if (ok && pos == tail.size()) {
          const std::string v4 = std::to_string(groups[0] >> 8) + "." +
                                 std::to_string(groups[0] & 0xff) + "." +
                                 std::to_string(groups[1] >> 8) + "." +
                                 std::to_string(groups[1] & 0xff);
          return blocked_ipv4(v4);
        }
      }
    }
    return false;
  }

  int reject_private_ip(void *, char *conn_primary_ip, char *, int, int) {
    if (conn_primary_ip && is_blocked_download_ip(conn_primary_ip)) {
      Logger::instance().error(
          "[Network::Manager] blocked download to a local or private address");
      return CURL_PREREQFUNC_ABORT;
    }
    return CURL_PREREQFUNC_OK;
  }

}  // namespace

bool is_blocked_download_ip(const std::string &ip) {
  if (ip.empty())
    return false;
  if (ip.find(':') != std::string::npos)
    return blocked_ipv6(ip);
  return blocked_ipv4(ip);
}

bool valid_download_url(const std::string &url) {
  if (url.size() <= 8 || url[8] == '/' || url.find('\0') != std::string::npos ||
      url.find_first_of("\\\r\n\t") != std::string::npos)
    return false;
  // Direct links may carry spaces in the path. Validate the same encoding
  // used by the download adapter, without relaxing host or scheme parsing.
  const auto encoded = Source::Http::encode_url_path(url);
  CURLU *parsed = curl_url();
  if (!parsed)
    return false;
  char *scheme = nullptr;
  char *host = nullptr;
  bool valid =
      curl_url_set(parsed, CURLUPART_URL, encoded.c_str(), CURLU_DISALLOW_USER) == CURLUE_OK &&
      curl_url_get(parsed, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK &&
      curl_strequal(scheme, "https") && url.compare(5, 3, "://") == 0 &&
      curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK && *host;
  if (valid) {
    std::string h(host);
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']')
      h = h.substr(1, h.size() - 2);
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (h == "localhost" || h.ends_with(".localhost") ||
        is_blocked_download_ip(h))
      valid = false;
  }
  curl_free(host);
  curl_free(scheme);
  curl_url_cleanup(parsed);
  return valid;
}

// -----------------------------------------------------------------------------
// redaction
// -----------------------------------------------------------------------------
namespace redaction {

  namespace {

    std::string to_lower_copy(const std::string &s) {
      std::string out(s);
      for (auto &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return out;
    }

    bool name_matches(const std::string &header_name,
                      std::initializer_list<const char *> needles) {
      const std::string n = to_lower_copy(header_name);
      for (const char *needle : needles) {
        if (n == needle)
          return true;
      }
      return false;
    }

  }  // namespace

  bool is_sensitive_header(const std::string &header_name) {
    return name_matches(
        header_name,
        {"apikey", "authorization", "cookie", "set-cookie", "x-api-key", "x-auth-token",
         "x-csrf-token", "csrf-token", "proxy-authorization",
         // Generic secret keys (URL-encoded query params and JSON bodies).
         "key", "token", "password", "secret", "session", "csrfkey",
         "api_key", "access_token", "refresh_token",
         // Signed-URL signatures (modl direct URLs carry ?signature=).
         "signature", "sig", "x-amz-signature", "x-amz-credential",
         "x-amz-security-token", "x-goog-signature", "x-goog-credential",
         "policy", "key-pair-id"});
  }

  std::string redact_header_line(const std::string &line) {
    // "Name: value" - find first ':'
    const auto colon = line.find(':');
    if (colon == std::string::npos)
      return line;
    const std::string name = line.substr(0, colon);
    if (!is_sensitive_header(name) && line.find('?') == std::string::npos)
      return line;
    return name + ": <redacted>";
  }

  namespace {

    // M3 helper: true if `seg` looks like a long opaque secret token rather
    // than a numeric id or normal path part. Catches hex/base64 tokens in
    // URL paths (e.g. /v1/tokens/abc123.../data). Conservative on purpose:
    // requires length >= 24, mix of letters+digits, no URL-special chars.
    bool looks_like_token(const std::string &seg) {
      if (seg.size() < 24)
        return false;
      bool has_letter = false, has_digit = false;
      for (char c : seg) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.';
        if (!ok)
          return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
          has_letter = true;
        if (c >= '0' && c <= '9')
          has_digit = true;
      }
      return has_letter && has_digit;
    }

  }  // namespace

  std::string redact_url(const std::string &input) {
    auto url = input.substr(0, input.find('#'));
    // Redact sensitive query params (apikey, key, token, csrf, ...) AND
    // (M3) path segments that look like secrets (e.g. bearer tokens
    // embedded directly in the path).
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos)
      return url;

    const auto authority = scheme_end + 3;
    const auto end = url.find_first_of("/?", authority);
    const auto at = url.rfind('@', end);
    if (at != std::string::npos && at >= authority)
      url.erase(authority, at - authority + 1);

    // Walk the path between host and query/fragment. For each segment,
    // check whether the *previous* segment's name matches a sensitive
    // key (e.g. ".../token/abc/data") or whether the segment itself
    // looks like a long opaque token. Each `segment` substring already
    // includes its leading '/' so we don't re-add a separator below.
    std::string rewritten = url;
    const auto host_end   = url.find_first_of("/?", scheme_end + 3);
    if (host_end != std::string::npos) {
      std::string out;
      out.reserve(url.size());
      out.append(url, 0, host_end);  // scheme + host (no trailing /)
      std::size_t prev_name_start = std::string::npos;
      std::size_t i               = host_end;
      while (i < url.size() && url[i] != '?' && url[i] != '#') {
        const std::size_t seg_start = i;
        std::size_t seg_end         = url.find_first_of("/?", i + 1);
        if (seg_end == std::string::npos)
          seg_end = url.size();
        const std::string segment = url.substr(seg_start, seg_end - seg_start);
        // Compare against the previous segment's NAME (without its
        // leading '/'). prev_name_start points at that '/'.
        bool redact = false;
        if (prev_name_start != std::string::npos) {
          const std::size_t name_start = prev_name_start + 1;
          const std::string prev_name  = url.substr(name_start, seg_start - name_start);
          if (is_sensitive_header(prev_name))
            redact = true;
        }
        // Token-shape check uses the segment name only (strip the
        // leading '/'), otherwise the leading slash would always
        // fail the "alphanumeric only" check.
        if (!redact) {
          const std::string seg_name =
              segment.size() && segment.front() == '/' ? segment.substr(1) : segment;
          if (looks_like_token(seg_name))
            redact = true;
        }
        if (redact && segment.size() > 1) {
          // segment starts with '/' - replace the name part only.
          out += "/<redacted>";
        } else {
          out += segment;
          prev_name_start = seg_start;
        }
        i = seg_end;
      }
      // Append query + fragment suffix for the query-redaction pass.
      if (i < url.size())
        out.append(url, i, std::string::npos);
      rewritten = std::move(out);
    }

    // Query redaction (the original code).
    const auto q = rewritten.find('?', scheme_end + 3);
    if (q == std::string::npos)
      return rewritten;

    const auto prefix = rewritten.substr(0, q + 1);
    const auto query = rewritten.substr(q + 1);
    std::string out_query;
    out_query.reserve(query.size());
    std::size_t pos = 0;
    bool first      = true;
    while (pos < query.size()) {
      std::size_t amp = query.find('&', pos);
      if (amp == std::string::npos)
        amp = query.size();
      std::string segment = query.substr(pos, amp - pos);

      if (!first)
        out_query.push_back('&');
      first = false;

      const auto eq = segment.find('=');
      if (eq == std::string::npos) {
        out_query += segment;
      } else {
        const std::string key = segment.substr(0, eq);
        if (is_sensitive_header(key)) {
          out_query += key + "=<redacted>";
        } else {
          out_query += segment;
        }
      }
      pos = amp + 1;
    }
    return prefix + out_query;
  }

  std::string redact_body(const std::string &body, std::size_t preview_bytes) {
    // A signed URL inside JSON or HTML is not a form field. Avoid logging
    // its query even when the URL is escaped or the preview cuts it short.
    if (body.find('?') != std::string::npos && body.find('=') != std::string::npos)
      return "<redacted>";
    // Cheap path: empty body or no '=' / no ':' at all means there's nothing
    // to redact. JSON bodies use ':' as the kv separator and need the second
    // pass to fire, so we check for either.
    const bool url_form = body.find('=') != std::string::npos;
    const bool json_form =
        body.find('"') != std::string::npos && body.find(':') != std::string::npos;
    if (body.empty() || (!url_form && !json_form)) {
      if (body.size() > preview_bytes)
        return body.substr(0, preview_bytes) + "... <truncated>";
      return body;
    }

    // Walk the body char-by-char, replacing sensitive key values with
    // <redacted>. This is best-effort: works for plain URL-encoded forms
    // (apikey=ABC&token=XYZ) and JSON-ish bodies ("apikey": "ABC").
    auto scrub_pairs = [&](const std::string &body, char sep, char eq) {
      std::string out;
      out.reserve(body.size());
      std::size_t pos = 0;
      while (pos < body.size()) {
        // Copy separator boundary.
        if (body[pos] == sep) {
          out.push_back(sep);
          ++pos;
          continue;
        }
        std::size_t next_sep = body.find(sep, pos);
        if (next_sep == std::string::npos)
          next_sep = body.size();
        std::string segment = body.substr(pos, next_sep - pos);
        const auto e        = segment.find(eq);
        if (e != std::string::npos) {
          // The "key" includes whatever precedes the eq up to the
          // first opening quote (or first non-quote char). For JSON
          // segments shaped like {"apikey":"ABC" we want the key
          // "apikey" - strip leading noise.
          std::string key = segment.substr(0, e);
          // Find the start of the key inside the leading noise.
          std::size_t key_start = 0;
          while (key_start < key.size() && key[key_start] != '"')
            ++key_start;
          std::string key_only_str;
          // If we found an opening quote, find the closing one and
          // take the inner string between the quotes.
          if (key_start < key.size()) {
            std::size_t key_end = key.find('"', key_start + 1);
            if (key_end == std::string::npos)
              key_end = e;
            key_only_str = key.substr(key_start + 1, key_end - key_start - 1);
          } else {
            // No quote in the key (URL-encoded form): the whole
            // pre-`=` prefix is the key.
            key_only_str = key;
          }
          if (is_sensitive_header(key_only_str)) {
            // For JSON segments we keep the wrapping quotes of the
            // value so the document stays valid. Find the
            // trailing quote if present.
            std::size_t val_open  = e + 1;
            std::size_t val_close = segment.size();
            bool quoted           = false;
            if (val_open < segment.size() &&
                (segment[val_open] == '"' || segment[val_open] == '\'')) {
              quoted = true;
              // Find the matching close-quote (assume no escapes
              // for this simple scrubber; sensitive payloads are
              // small enough that escapes don't matter).
              val_close = segment.find(segment[val_open], val_open + 1);
              if (val_close == std::string::npos)
                val_close = segment.size();
            }
            // Keep the opening quote (val_open includes it) and the
            // closing one (val_close).
            out += segment.substr(0, val_open + (quoted ? 1 : 0)) + "<redacted>" +
                   (quoted && val_close < segment.size() ? segment.substr(val_close)
                                                         : std::string());
          } else {
            out += segment;
          }
        } else {
          out += segment;
        }
        pos = next_sep;
      }
      return out;
    };

    // URL-encoded form (apikey=ABC&...).
    std::string scrubbed;
    if (url_form) {
      scrubbed = scrub_pairs(body, '&', '=');
    } else {
      scrubbed = body;
    }

    // JSON-ish: "apikey":"ABC". Re-run with ', as separator and ':' as
    // kv sep. json_form is set when the body has both '"' and ':' so the
    // redactor can process {"apikey":"ABC"} style payloads.
    if (json_form) {
      scrubbed = scrub_pairs(scrubbed, ',', ':');
    }

    if (scrubbed.size() > preview_bytes) {
      return scrubbed.substr(0, preview_bytes) + "... <truncated>";
    }
    return scrubbed;
  }

  std::string redact_cookie(const std::string &cookie) {
    // "name1=value1; name2=value2; ..." -> "name1=<redacted>, ... (N chars)"
    if (cookie.empty())
      return {};
    std::string first_name;
    std::size_t total = cookie.size();
    const auto eq     = cookie.find('=');
    if (eq != std::string::npos) {
      first_name = cookie.substr(0, eq);
    }
    if (first_name.empty()) {
      return "<cookie: " + std::to_string(total) + " chars>";
    }
    return first_name + "=<redacted>, ... (" + std::to_string(total) + " chars)";
  }

}  // namespace redaction

// -----------------------------------------------------------------------------
// libcurl callbacks (file-private)
// -----------------------------------------------------------------------------
namespace {

  struct BodyCapture {
    std::string &body;
    std::int64_t max_bytes;
    bool exceeded = false;
  };

  size_t write_to_string(char *ptr, std::size_t size, std::size_t nmemb,
                         void *userdata) {
    auto &capture = *static_cast<BodyCapture *>(userdata);
    // Older libcurl versions only check declared lengths. Check the
    // remaining space before multiplying or appending the incoming chunk.
    if (capture.max_bytes > 0 && size != 0) {
      const auto limit = static_cast<std::uint64_t>(capture.max_bytes);
      const auto used  = capture.body.size();
      if (used > limit || nmemb > (limit - used) / size) {
        capture.exceeded = true;
        return 0;
      }
    }
    const std::size_t bytes = size * nmemb;
    capture.body.append(ptr, bytes);
    return bytes;
  }

  std::string url_digest(const std::string &url) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_Digest(url.data(), url.size(), digest, &length, EVP_sha256(), nullptr) != 1)
      return {};
    return {reinterpret_cast<const char *>(digest), length};
  }

  // Only the last complete header block can describe the body. Ignore
  // trailers and discard validators from CONNECT, 1xx and redirect hops.
  struct DownloadHeaders {
    std::string etag;
    std::string range;
    bool http = false;
    bool complete = false;
    bool invalid = false;

    void accept(std::string_view line) {
      if (line.starts_with("HTTP/")) {
        *this = {};
        http = true;
        return;
      }
      if (complete)
        return;
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.remove_suffix(1);
      if (line.empty()) {
        complete = true;
        return;
      }
      const auto colon = line.find(':');
      if (colon == line.npos || line.front() == ' ' || line.front() == '\t') {
        invalid = true;
        return;
      }
      std::string name(line.substr(0, colon));
      for (char &c : name)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (name != "etag" && name != "content-range")
        return;
      auto value = line.substr(colon + 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
      auto &field = name == "etag" ? etag : range;
      if (!field.empty() || value.empty())
        invalid = true;
      field.assign(value);
    }

    bool strong() const {
      return http && complete && !invalid && etag.size() >= 2 && etag.front() == '"' &&
             etag.back() == '"' &&
             std::all_of(etag.begin() + 1, etag.end() - 1, [](unsigned char c) {
               return c >= 0x21 && c != '"' && c != 0x7f;
             });
    }

    // An open-ended request must return the entire remaining suffix.
    std::int64_t suffix_length(std::int64_t offset) const {
      const auto prefix = "bytes " + std::to_string(offset) + "-";
      if (!range.starts_with(prefix))
        return 0;
      const auto *end = range.data() + range.size();
      std::int64_t last, total;
      auto a = std::from_chars(range.data() + prefix.size(), end, last);
      if (a.ec != std::errc{} || a.ptr == end || *a.ptr != '/' || last < offset)
        return 0;
      auto b = std::from_chars(a.ptr + 1, end, total);
      if (b.ec != std::errc{} || b.ptr != end || total <= offset || last != total - 1)
        return 0;
      return total - offset;
    }
  };

  // Single header callback. libcurl only allows ONE CURLOPT_HEADERFUNCTION per
  // easy handle, so this struct + callback captures the raw "Name: value\r\n"
  // text into `response_headers` AND extracts the Content-Disposition value
  // on the fly. Older code set CURLOPT_HEADERFUNCTION twice (once for headers,
  // once for Content-Disposition) which silently dropped whichever callback
  // was registered last; this consolidates them into one pass so both
  // response_headers and content_disposition always get populated.
  struct HeaderCapture {
    DownloadHeaders *download       = nullptr;
    std::string *response_headers    = nullptr;  // raw CRLF-delimited text
    std::string *content_disposition = nullptr;  // final Content-Disposition value
  };

  // Per-handle scratch carried in CURLOPT_PRIVATE. The slist owns the
  // request header strings; the HeaderCapture carries the response header
  // pointers; FileWriteState and ProgressForwarder carry download callback
  // state. All must outlive curl_easy_perform; all are freed by the
  // caller via curl_easy_getinfo(curl, CURLINFO_PRIVATE, ...).
  struct FileWriteState;
  struct ProgressForwarder;

  struct PrivateData {
    curl_slist *slist     = nullptr;
    HeaderCapture *cap    = nullptr;
    FileWriteState *fws   = nullptr;
    ProgressForwarder *pf = nullptr;
  };

  size_t capture_headers(char *ptr, std::size_t size, std::size_t nmemb,
                         void *userdata) {
    const std::size_t bytes = size * nmemb;
    auto *cap               = static_cast<HeaderCapture *>(userdata);
    if (cap && cap->download)
      cap->download->accept({ptr, bytes});
    if (cap && cap->response_headers) {
      cap->response_headers->append(ptr, bytes);
    }
    if (cap && cap->content_disposition) {
      // Strip trailing CRLFs so we can match the header line prefix cleanly.
      std::string_view line(ptr, bytes);
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
      }
      // Case-insensitive prefix check (servers sometimes emit
      // "content-disposition: ..." lowercase).
      constexpr std::string_view kPrefix = "Content-Disposition:";
      bool match                         = line.size() > kPrefix.size();
      if (match) {
        for (std::size_t i = 0; i < kPrefix.size(); ++i) {
          char a = line[i];
          char b = kPrefix[i];
          if (a >= 'A' && a <= 'Z')
            a = static_cast<char>(a + ('a' - 'A'));
          if (b >= 'A' && b <= 'Z')
            b = static_cast<char>(b + ('a' - 'A'));
          if (a != b) {
            match = false;
            break;
          }
        }
      }
      if (match) {
        std::size_t start = kPrefix.size();
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) {
          ++start;
        }
        // Last hop wins: a redirect hop may set one that the final
        // response then overrides.
        cap->content_disposition->assign(line.substr(start));
      }
    }
    return bytes;
  }

  // Progress callback for requests and downloads. Forwards to ProgressCb and respects
  // should_abort (returns 1 to abort, partial file kept). Computes a real
  // bytes-per-second value from the wall-clock elapsed time + bytes received
  // since the transfer started (previous code passed a constant 0.0 - UI
  // Download tab was always 0 bps).
  struct ProgressForwarder {
    ProgressCb *cb = nullptr;
    const std::atomic<bool> *cancelled = nullptr;
    std::chrono::steady_clock::time_point started{};
  };

  int xfer_forwarder(void *userdata, curl_off_t dltotal, curl_off_t dlnow,
                     curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal;
    (void)ulnow;
    auto *pf = static_cast<ProgressForwarder *>(userdata);
    if (!pf || !pf->cb)
      return 0;
    if (pf->cancelled->load() || (pf->cb->should_abort && pf->cb->should_abort())) {
      return 1;  // abort, partial file kept
    }
    if (pf->cb->on) {
      const auto now       = std::chrono::steady_clock::now();
      const double seconds = std::chrono::duration<double>(now - pf->started).count();
      // Avoid divide-by-zero / nonsense 1-2 sample bps spike on the very
      // first tick (<= 100ms): report 0 until we have a meaningful sample.
      double bps = 0.0;
      if (seconds > 0.1 && dlnow > 0) {
        bps = static_cast<double>(dlnow) / seconds;
      }
      pf->cb->on(pf->cb->resume_base + dlnow, pf->cb->resume_base + dltotal, bps);
    }
    return 0;
  }

  // Check again when the first body arrives. A slow response must not
  // authorize appending to a partial replaced while waiting for headers.
  bool safe_destination(const std::filesystem::path &path, std::int64_t offset,
                        std::filesystem::file_time_type modified) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found)
      return offset == 0;
    if (ec || !std::filesystem::is_regular_file(status) ||
        std::filesystem::hard_link_count(path, ec) != 1 || ec)
      return false;
    return !offset ||
           (std::filesystem::file_size(path, ec) == static_cast<std::uintmax_t>(offset) &&
            !ec && std::filesystem::last_write_time(path, ec) == modified && !ec);
  }

  // File write callback. Returns 0 to abort the transfer on file error.
  struct FileWriteState {
    std::ofstream *file         = nullptr;
    const std::filesystem::path *dest = nullptr;
    std::filesystem::file_time_type modified{};
    std::int64_t bytes_written  = 0;
    std::int64_t max_bytes      = 0;
    CURL *curl = nullptr;
    DownloadHeaders headers;
    std::string if_range;
    std::int64_t offset = 0;
    std::int64_t remaining = 0;

    bool accepts(long status) {
      if (!offset)
        return status == 200 && headers.http && headers.complete && headers.range.empty();
      if (status != 206 || !headers.strong() || headers.etag != if_range)
        return false;
      remaining = headers.suffix_length(offset);
      return remaining > 0;
    }
  };

  size_t write_to_file(char *ptr, std::size_t size, std::size_t nmemb, void *userdata) {
    auto *st = static_cast<FileWriteState *>(userdata);
    if (!st || !st->file || !st->dest)
      return 0;
    const std::size_t bytes = size * nmemb;
    if (st->max_bytes > 0 &&
        bytes > static_cast<std::uint64_t>(st->max_bytes - st->bytes_written))
      return 0;
    if (!bytes)
      return 0;
    if (!st->bytes_written) {
      long status = 0;
      curl_easy_getinfo(st->curl, CURLINFO_RESPONSE_CODE, &status);
      if (!st->accepts(status) || !safe_destination(*st->dest, st->offset, st->modified))
        return 0;
      // Even a full restart must not truncate a partial on an HTTP error.
      const auto mode = st->offset ? std::ios::app : std::ios::trunc;
      st->file->open(*st->dest, std::ios::binary | mode);
      if (!*st->file)
        return 0;
    }
    if (st->offset && bytes > static_cast<std::size_t>(st->remaining - st->bytes_written))
      return 0;
    st->file->write(ptr, static_cast<std::streamsize>(bytes));
    if (!st->file->good())
      return 0;
    st->bytes_written += static_cast<std::int64_t>(bytes);
    return bytes;
  }

  // Keep the transfer's raw headers for its caller. Diagnostic history must
  // never retain cookies, signed redirect URLs or private extension headers.
  std::string response_header_preview(std::string_view raw) {
    constexpr std::size_t limit = 2048;
    std::string out;
    while (!raw.empty() && out.size() < limit) {
      const auto end = raw.find('\n');
      auto line = raw.substr(0, end);
      raw.remove_prefix(end == std::string_view::npos ? raw.size() : end + 1);
      if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
      const auto colon = line.find(':');
      if (colon == std::string_view::npos || colon == 0 || colon > 64)
        continue;
      auto name = std::string(line.substr(0, colon));
      for (auto &ch : name)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (name != "content-length" && name != "content-type" &&
          name != "content-range" && name != "accept-ranges" &&
          name != "retry-after" && name != "date" && name != "last-modified")
        continue;
      out.append(line.substr(0, limit - out.size()));
      if (out.size() < limit)
        out.push_back('\n');
    }
    return out;
  }

  std::string join_headers(const std::vector<std::string> &headers) {
    std::string out;
    for (const auto &h : headers) {
      out += h;
      if (!h.empty() && h.back() != '\n')
        out += "\r\n";
    }
    return out;
  }

}  // namespace

int parse_retry_after_ms(const std::string &response_headers) {
  constexpr int kMaxRetryAfterMs = 24 * 60 * 60 * 1000;
  // libcurl can append several response blocks (e.g. redirects).
  const auto last_status = response_headers.rfind("\nHTTP/");
  const auto start = last_status == std::string::npos ? 0 : last_status + 1;
  std::size_t pos = std::string::npos;
  for (std::size_t i = start; i + 11 < response_headers.size(); ++i) {
    if (i != start && response_headers[i - 1] != '\n')
      continue;
    // Try matching "Retry-After:" at position i (case-insensitive)
    static const char needle[] = "retry-after:";
    bool match                 = true;
    for (std::size_t k = 0; k < sizeof(needle) - 1; ++k) {
      char a = response_headers[i + k];
      char b = needle[k];
      if (a >= 'A' && a <= 'Z')
        a = static_cast<char>(a + ('a' - 'A'));
      if (a != b) {
        match = false;
        break;
      }
    }
    if (match) {
      pos = i + sizeof(needle) - 1;
      break;
    }
  }
  if (pos == std::string::npos)
    return 0;
  // Skip whitespace.
  while (pos < response_headers.size() &&
         (response_headers[pos] == ' ' || response_headers[pos] == '\t')) {
    ++pos;
  }
  // The weekday comma is part of an HTTP-date.
  const auto value_start = pos;
  while (pos < response_headers.size() && response_headers[pos] != '\r' &&
         response_headers[pos] != '\n') {
    ++pos;
  }
  if (pos == value_start)
    return 0;
  std::string value(response_headers, value_start, pos - value_start);
  // Trim trailing whitespace.
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.pop_back();
  }
  if (value.empty())
    return 0;
  // Numeric form: "120" -> 120 seconds.
  bool all_digits = std::all_of(value.begin(), value.end(), [](unsigned char c) {
    return c >= '0' && c <= '9';
  });
  if (all_digits) {
    int secs = 0;
    for (char digit : value) {
      secs = secs * 10 + (digit - '0');
      if (secs >= kMaxRetryAfterMs / 1000)
        return kMaxRetryAfterMs;
    }
    return secs * 1000;
  }
  // curl_getdate interprets HTTP dates in UTC. Compare in seconds before
  // converting so even dates beyond the system_clock range stay safe.
  const auto target = curl_getdate(value.c_str(), nullptr);
  if (target == -1)
    return 0;
  const auto seconds = std::difftime(target, std::time(nullptr));
  if (seconds <= 0)
    return 0;
  if (seconds >= kMaxRetryAfterMs / 1000)
    return kMaxRetryAfterMs;
  return static_cast<int>(seconds * 1000);
}

// -----------------------------------------------------------------------------
// Manager
// -----------------------------------------------------------------------------

Manager::Manager() {
  curl_global_init(CURL_GLOBAL_DEFAULT);
}

Manager::~Manager() = default;

namespace {

  // curl scopes Cookie and Authorization to the original host, port and
  // scheme starting with 7.83. Other custom credentials (e.g. Nexus apikey)
  // would be replayed verbatim, so leave those redirects to the caller.
  bool can_follow(const Headers &headers) {
    for (const auto &line : headers) {
      const auto colon = line.find(':');
      if (colon == std::string::npos || line.find_first_of("\r\n") != std::string::npos)
        return false;
      const auto name = line.substr(0, colon);
      if (curl_strequal(name.c_str(), "Cookie") || curl_strequal(name.c_str(), "Authorization")) {
        const auto *version = curl_version_info(CURLVERSION_NOW);
        if (!version || version->version_num < 0x075300)
          return false;
      } else if (!curl_strequal(name.c_str(), "Accept") &&
                 !curl_strequal(name.c_str(), "Content-Type") &&
                 !curl_strequal(name.c_str(), "User-Agent") &&
                 !curl_strequal(name.c_str(), "If-None-Match")) {
        return false;
      }
    }
    return true;
  }

  std::string normalized_proxy_url(std::string url, int port) {
    if (url.find("://") == std::string::npos)
      url = "http://" + url;

    const auto start = url.find("://") + 3;
    const auto end = url.find_first_of("/?#", start);
    const auto authority = url.substr(start, end - start);
    const auto at = authority.rfind('@');
    const auto offset = at == std::string::npos ? 0 : at + 1;
    auto host = authority.substr(offset);
    if (host.empty())
      return url;

    // Bare IPv6 literals use the fallback port. An inline IPv6 port
    // requires brackets around the address.
    if (host.front() == '[') {
      if (host.back() != ']')
        return url;
    } else if (host.find(':') != std::string::npos) {
      if (host.find(':') == host.rfind(':'))
        return url;
      host = "[" + host + "]";
    }
    url.replace(start + offset, authority.size() - offset,
                host + ":" + std::to_string(port));
    return url;
  }

}  // namespace

void Manager::apply_options(CURL *curl) const {
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
  if (opts_.use_proxy && !opts_.proxy_host.empty()) {
    const auto proxy_url = normalized_proxy_url(opts_.proxy_host, opts_.proxy_port);
    curl_easy_setopt(curl, CURLOPT_PROXY, proxy_url.c_str());
  }
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "GameModManager/" VERSION);
  // Happy Eyeballs (RFC 8305): race IPv6 vs IPv4. 250ms is the standard
  // recommendation. Skip under proxy - QUIC/UDP cannot tunnel.
  if (!opts_.use_proxy && opts_.use_happy_eyeballs) {
    curl_easy_setopt(curl, CURLOPT_HAPPY_EYEBALLS_TIMEOUT_MS, 250L);
  }
}

CURL *Manager::prepare_request(const Request &req, Response &out_resp,
                               std::string &out_err) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    out_err = "curl_easy_init failed";
    return nullptr;
  }

  // URL with redaction-friendly view (the original goes on the wire;
  // redaction only happens when logging - the LogEntry is built in
  // Manager::request() from a fresh redact_url() pass).
  out_resp.effective_url = req.url;

  curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
  if (req.follow_redirect && can_follow(req.headers)) {
    const bool http = curl_strnequal(req.url.c_str(), "http://", 7);
#if LIBCURL_VERSION_NUM >= 0x075500
    const auto policy = curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR,
                                         http ? "http,https" : "https");
#else
    const auto policy = curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                                         http ? CURLPROTO_HTTP | CURLPROTO_HTTPS : CURLPROTO_HTTPS);
#endif
    if (policy != CURLE_OK) {
      curl_easy_cleanup(curl);
      out_err = "cannot restrict redirect protocols";
      return nullptr;
    }
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  }
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(req.timeout.count()));
  if (req.max_bytes > 0) {
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                     static_cast<curl_off_t>(req.max_bytes));
  }
  // HTTP/3 (QUIC) only works over HTTPS. Set per-request where URL is known.
  if (!opts_.use_proxy && opts_.use_http3 && req.url.rfind("https://", 0) == 0) {
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_3);
  }

  // Default headers (curl_slist-style).
  curl_slist *slist = nullptr;
  auto add_header   = [&](const std::string &h) {
    slist = curl_slist_append(slist, h.c_str());
  };
  // Always include the Nexus AUP identification headers if the URL is a
  // Nexus API host - matches the pre-Network:: nexus_http_request
  // behaviour and avoids breaking every Nexus call site individually.
  const bool is_nexus_api = req.url.find("api.nexusmods.com") != std::string::npos;
  if (is_nexus_api) {
    add_header("application-name: GameModManager");
    add_header(std::string("application-version: ") + VERSION);
    add_header("Accept: application/json");
  }
  for (const auto &h : req.headers)
    add_header(h);
  if (slist)
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, slist);

  switch (req.method) {
  case Method::Get:
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    break;
  case Method::Head:
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    break;
  case Method::Post:
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    if (!req.body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.c_str());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req.body.size()));
    }
    break;
  case Method::Put:
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    if (!req.body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.c_str());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req.body.size()));
    }
    break;
  case Method::Patch:
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    if (!req.body.empty()) {
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.c_str());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req.body.size()));
    }
    break;
  case Method::Delete:
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    break;
  }

  // Single header callback: writes raw header text into response_headers
  // AND extracts Content-Disposition into content_disposition. Older code
  // set CURLOPT_HEADERFUNCTION twice which silently dropped whichever was
  // registered second; this consolidates them so both fields are
  // populated for every request. LoversLab's probe no longer needs the
  // special-case branch.
  // Heap-allocate so it outlives prepare_request() and survives until
  // curl_easy_perform() completes in Manager::request(). Owned by
  // PrivateData and freed there after perform.
  auto *cap                = new HeaderCapture;
  cap->response_headers    = &out_resp.response_headers;
  cap->content_disposition = &out_resp.content_disposition;
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, capture_headers);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, cap);
  // Wrap the slist and header capture into a heap-allocated PrivateData
  // and round-trip via CURLOPT_PRIVATE so the caller can free both after
  // the perform.
  auto *priv = new PrivateData{slist, cap, nullptr, nullptr};
  curl_easy_setopt(curl, CURLOPT_PRIVATE, priv);

  apply_options(curl);

  return curl;
}

CURL *Manager::prepare_download(DownloadRequest &req, DownloadResult &out_res,
                                std::ofstream &out_file, std::string &out_err,
                                const std::string &if_range,
                                std::filesystem::file_time_type modified) {
  CURL *curl = curl_easy_init();
  if (!curl) {
    out_err = "curl_easy_init failed";
    return nullptr;
  }

  // Restrict both the first request and every Location before opening the file.
#if LIBCURL_VERSION_NUM >= 0x075500
  const bool https_only =
      curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https") == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https") == CURLE_OK;
#else
  const bool https_only =
      curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS) == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS) == CURLE_OK;
#endif
  if (!https_only || !valid_download_url(req.url)) {
    curl_easy_cleanup(curl);
    out_err = "download requires HTTPS";
    return nullptr;
  }
  // Enforce the address guard on the resolved connection of every request,
  // including each Location hop: a public hostname redirecting to 127.0.0.1
  // or a private interface cannot slip past URL-only validation.
#if LIBCURL_VERSION_NUM >= 0x077000
  if (https_only)
    curl_easy_setopt(curl, CURLOPT_PREREQFUNCTION, reject_private_ip);
#endif

  curl_easy_setopt(curl, CURLOPT_URL, req.url.c_str());
  if (req.follow_redirect && !req.resume_from && can_follow(req.headers))
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  if (req.max_bytes > 0)
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                     static_cast<curl_off_t>(req.max_bytes));
  // HTTP/3 (QUIC) only works over HTTPS. Set per-request where URL is known.
  if (!opts_.use_proxy && opts_.use_http3 && req.url.rfind("https://", 0) == 0) {
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_3);
  }
  if (req.long_lived) {
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    // No overall timeout - large archives routinely exceed fixed caps.
  } else {
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,
                     static_cast<long>(opts_.default_timeout_seconds));
  }
  if (req.resume_from > 0) {
    curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE,
                     static_cast<curl_off_t>(req.resume_from));
  }

  // Heap-allocate callback state so it outlives prepare_download() and
  // survives until curl_easy_perform() completes in Manager::download().
  // All three are owned by PrivateData and freed there after perform.
  auto *fws          = new FileWriteState;
  fws->file          = &out_file;
  fws->dest          = &req.dest;
  fws->modified      = modified;
  fws->curl          = curl;
  fws->offset        = req.resume_from;
  fws->if_range      = if_range;
  fws->max_bytes     = req.max_bytes;
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_file);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, fws);

  auto *pf    = new ProgressForwarder;
  pf->cb        = &req.progress;
  pf->cancelled = &cancelled_;
  pf->started   = std::chrono::steady_clock::now();
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_forwarder);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, pf);

  // Capture response headers + Content-Disposition + final effective URL.
  // LoversLab's curl_download passes opts.effective_url back to the
  // provider; this restores that contract (B-04).
  auto *cap                = new HeaderCapture;
  cap->download            = &fws->headers;
  cap->response_headers    = &out_res.response_headers;
  cap->content_disposition = &out_res.content_disposition;
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, capture_headers);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, cap);

  curl_slist *slist = nullptr;
  for (const auto &h : req.headers)
    slist = curl_slist_append(slist, h.c_str());
  if (!if_range.empty()) {
    auto *next = curl_slist_append(slist, ("If-Range: " + if_range).c_str());
    if (!next) {
      curl_slist_free_all(slist);
      delete cap;
      delete pf;
      delete fws;
      curl_easy_cleanup(curl);
      out_err = "cannot set If-Range";
      return nullptr;
    }
    slist = next;
  }
  if (slist)
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, slist);
  // Heap-allocate the lifetime-managed bundle so we can carry the
  // header slist and all callback state pointers across the perform.
  // After curl_easy_perform, Manager::download reads back response
  // headers + Content-Disposition through priv->cap->* and copies them
  // into out_res. effective_url is pulled via CURLINFO_EFFECTIVE_URL
  // (separate from this struct).
  auto *priv = new PrivateData{slist, cap, fws, pf};
  curl_easy_setopt(curl, CURLOPT_PRIVATE, priv);

  apply_options(curl);

  (void)out_err;
  return curl;
}

Response Manager::request(const Request &req) {
  Response resp;
  if (cancelled_ || (req.should_abort && req.should_abort())) {
    resp.error = "cancelled";
    return resp;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (opts_.offline_mode) {
      resp.error = "offline";
      return resp;
    }
  }

  const std::uint64_t id = next_id_.fetch_add(1);
  const auto started     = std::chrono::system_clock::now();
  ActiveRequest active_rec;
  active_rec.id           = id;
  active_rec.caller       = req.caller;
  active_rec.method       = method_name(req.method);
  active_rec.url_redacted = redaction::redact_url(req.url);
  active_rec.started      = started;

  {
    std::lock_guard<std::mutex> lock(mu_);
    active_[id] = active_rec;
  }

  std::string prep_err;
  CURL *curl = prepare_request(req, resp, prep_err);
  if (!curl) {
    // prepare_request may have allocated PrivateData + cap before
    // failing. Retrieve and free to avoid leaks.
    PrivateData *priv = nullptr;
    curl_easy_getinfo(curl, CURLINFO_PRIVATE, &priv);
    if (priv) {
      if (priv->slist)
        curl_slist_free_all(priv->slist);
      delete priv->cap;
      delete priv;
    }
    curl_easy_cleanup(curl);

    resp.error = prep_err;
    {
      std::lock_guard<std::mutex> lock(mu_);
      active_.erase(id);
    }
    LogEntry entry;
    entry.id           = id;
    entry.started      = started;
    entry.finished     = std::chrono::system_clock::now();
    entry.caller       = req.caller;
    entry.method       = active_rec.method;
    entry.url_redacted = active_rec.url_redacted;
    entry.curl_error   = prep_err;
    entry.ok           = false;
    record_entry(std::move(entry));
    return resp;
  }

  BodyCapture capture{resp.body, req.max_bytes};
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &capture);

  // Both objects outlive all attempts and curl_easy_cleanup.
  ProgressCb progress;
  ProgressForwarder forwarder;
  forwarder.cancelled   = &cancelled_;
  progress.should_abort = req.should_abort;
  forwarder.cb          = &progress;
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_forwarder);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &forwarder);

  // Retry loop with simple exponential backoff. Honours Retry-After
  // when present (M1), breaks on auth failure (401/403 - M2, no point
  // retrying a rejected credential), and clears the body/headers before
  // each retry so we don't append the second response onto the first
  // (B-03, would corrupt JSON and double the redaction cost).
  const bool replay_safe = req.method == Method::Get || req.method == Method::Head;
  const int retries = replay_safe ? std::max(0, opts_.max_retries) : 0;
  constexpr int kMaxBackoffMs = 8000;
  int backoff_ms              = std::clamp(opts_.retry_backoff_ms, 1, kMaxBackoffMs);
  bool succeeded              = false;
  std::string last_curl_error;
  long last_http = 0;

  for (int i = 0; ; ++i) {
    if (i > 0) {
      // Reset body/headers/effective_url so the next attempt does not
      // append to / overwrite the previous attempt's data.
      capture.exceeded = false;
      resp.body.clear();
      resp.response_headers.clear();
      resp.effective_url.clear();
      resp.content_disposition.clear();
    }
    CURLcode res = curl_easy_perform(curl);
    if (capture.exceeded)
      res = CURLE_FILESIZE_EXCEEDED;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.http_code);
    char *eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    if (eff)
      resp.effective_url = eff;
    double tt = 0.0;
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &tt);
    resp.total_time_ms = tt * 1000.0;
    // Wire-byte counters: sum across every retry so the Debug chart
    // reflects the actual bytes GMM put on/off the wire (including
    // failed attempts), not just the last successful one. These come
    // from libcurl itself and include headers + retransmits - closer
    // to "what the network actually saw" than body/header sizes.
    curl_off_t dl_bytes = 0, ul_bytes = 0;
    curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &dl_bytes);
    curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &ul_bytes);
    if (dl_bytes > 0)
      total_rx_bytes_.fetch_add(static_cast<std::uint64_t>(dl_bytes),
                                std::memory_order_relaxed);
    if (ul_bytes > 0)
      total_tx_bytes_.fetch_add(static_cast<std::uint64_t>(ul_bytes),
                                std::memory_order_relaxed);

    if (cancelled_ || res == CURLE_ABORTED_BY_CALLBACK || (req.should_abort && req.should_abort())) {
      resp.error = "cancelled";
      break;
    }

    // Success: transport OK and the server didn't 5xx us.
    if (res == CURLE_OK && resp.http_code < 500) {
      succeeded = true;
      last_http = resp.http_code;
      break;
    }
    // Auth failure: the server explicitly rejected the credential.
    // Retrying is wasteful and risks rate-limiting. Break out
    // immediately.
    if (res == CURLE_OK && (resp.http_code == 401 || resp.http_code == 403)) {
      last_curl_error = "auth rejected";
      last_http       = resp.http_code;
      break;
    }
    last_curl_error = curl_easy_strerror(res);
    last_http       = resp.http_code;

    if (i >= retries)
      break;
    // A longer server delay rules out an in-process retry.
    const auto ra_ms = parse_retry_after_ms(resp.response_headers);
    if (ra_ms > kMaxBackoffMs)
      break;
    int sleep_ms = ra_ms > 0 ? ra_ms : backoff_ms;
    while (sleep_ms > 0) {
      const int slice_ms = std::min(sleep_ms, 50);
      std::this_thread::sleep_for(std::chrono::milliseconds(slice_ms));
      sleep_ms -= slice_ms;
      if (cancelled_ || (req.should_abort && req.should_abort())) {
        resp.error = "cancelled";
        break;
      }
    }
    if (resp.error == "cancelled")
      break;
    backoff_ms = std::min(backoff_ms * 2, kMaxBackoffMs);
  }

  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.http_code);
  if (!req.follow_redirect || !can_follow(req.headers)) {
    char *location = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location) == CURLE_OK && location)
      resp.redirect_url = location;
  }
  // Protocol version for the Network tab.
  long http_version_raw = 0;
  curl_easy_getinfo(curl, CURLINFO_HTTP_VERSION, &http_version_raw);
  switch (http_version_raw) {
  case CURL_HTTP_VERSION_3:
    resp.http_version = "http/3";
    break;
  case CURL_HTTP_VERSION_2_0:
    resp.http_version = "http/2";
    break;
  case CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE:
    resp.http_version = "http/2";
    break;
  case CURL_HTTP_VERSION_1_1:
    resp.http_version = "http/1.1";
    break;
  case CURL_HTTP_VERSION_1_0:
    resp.http_version = "http/1.0";
    break;
  default:
    resp.http_version = "unknown";
    break;
  }
  // Per-request bytes for the Network log UI. Captured BEFORE
  // curl_easy_cleanup (the handle is needed for getinfo) and reflects
  // the last attempt; the cumulative Manager counters above already
  // cover all attempts.
  curl_off_t dl_last = 0, cl_last = 0;
  curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &dl_last);
  curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl_last);
  {
    PrivateData *priv = nullptr;
    curl_easy_getinfo(curl, CURLINFO_PRIVATE, &priv);
    if (priv) {
      if (priv->slist)
        curl_slist_free_all(priv->slist);
      delete priv->cap;
      delete priv;
    }
  }
  curl_easy_cleanup(curl);

  if (!succeeded && resp.error.empty()) {
    resp.error = last_curl_error;
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    active_.erase(id);
  }

  LogEntry entry;
  entry.id                       = id;
  entry.started                  = started;
  entry.finished                 = std::chrono::system_clock::now();
  entry.caller                   = req.caller;
  entry.method                   = active_rec.method;
  entry.url_redacted             = active_rec.url_redacted;
  entry.request_headers_redacted = join_headers([&]() {
    std::vector<std::string> v;
    for (const auto &h : req.headers)
      v.push_back(redaction::redact_header_line(h));
    return v;
  }());
  entry.request_body_redacted    = redaction::redact_body(req.body);
  // response headers: take only what we actually captured; trim to a
  // reasonable preview size.
  entry.response_headers_redacted = response_header_preview(resp.response_headers);
  entry.response_body_preview = redaction::redact_body(resp.body, 4096);
  // effective_url is CURLINFO_EFFECTIVE_URL - the final URL after redirects.
  // A redirect Location can carry a token (Nexus signed URLs do), so it gets
  // the same redaction pass as the request URL before it enters the ring.
  entry.effective_url    = redaction::redact_url(resp.effective_url);
  entry.http_code        = resp.http_code;
  entry.curl_error       = resp.error;
  entry.total_time_ms    = resp.total_time_ms;
  entry.bytes_downloaded = dl_last;
  entry.bytes_total      = cl_last;
  entry.ok               = succeeded && resp.http_code < 400;
  entry.aborted          = resp.error == "cancelled";
  entry.http_version     = resp.http_version;
  // Capture fields needed by the post-move debug log before moving entry.
  const std::string method_for_log = entry.method;
  const std::string url_for_log    = entry.url_redacted;
  record_entry(std::move(entry));

  if (!resp.error.empty()) {
    Logger::instance().debug("Network:: " + method_for_log + " " + url_for_log +
                             " failed: " + resp.error + " (HTTP " +
                             std::to_string(resp.http_code) + ")");
  }
  (void)last_http;
  resp.request_id = id;
  return resp;
}

DownloadResult Manager::download(DownloadRequest &request) {
  // Only staged archives can safely retain bytes between attempts.
  const int retries = request.dest.extension() == ".unfinished"
                          ? std::clamp(options().max_retries, 1, 3)
                          : 0;
  return download_attempt(request, retries);
}

DownloadResult Manager::download_attempt(DownloadRequest req, int retries) {
  // redact_url, not req.url: a Nexus download_link reply hands the URL a
  // one-shot key sits in, and this is the line every download writes first, so
  // the raw form puts the key in the log before anything else has a chance to
  // scrub it. The entry recorded below already carries the redacted form.
  Logger::instance().debug("[Network::Manager] download: caller=" + req.caller +
                           " url=" + redaction::redact_url(req.url) +
                           " dest=" + req.dest.string() +
                           " resume_from=" + std::to_string(req.resume_from) +
                           " long_lived=" + (req.long_lived ? "true" : "false"));
  DownloadResult res;
  if (cancelled_) {
    Logger::instance().debug(
        "[Network::Manager] download: cancelled_ flag set, returning cancelled");
    res.aborted = true;
    res.error = "cancelled";
    return res;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (opts_.offline_mode) {
      Logger::instance().debug(
          "[Network::Manager] download: offline_mode enabled, returning offline");
      res.error = "offline";
      return res;
    }
  }

  const std::uint64_t id = next_id_.fetch_add(1);
  const auto started     = std::chrono::system_clock::now();

  // Consume the authorization before opening the file, including on fresh
  // downloads. A crash or an unrecognized partial always starts at zero.
  Partial paused{};
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto node = partials_.extract(req.dest);
    if (node)
      paused = std::move(node.mapped());
  }
  std::string if_range;
  if (!safe_destination(req.dest, 0, {})) {
    res.error = "Unsafe partial download destination";
    return res;
  }
  if (req.resume_from > 0 && paused.size == req.resume_from &&
      !paused.url_digest.empty() && paused.url_digest == url_digest(req.url) &&
      safe_destination(req.dest, paused.size, paused.modified))
    if_range = paused.etag;
  if (if_range.empty())
    req.resume_from = 0;
  req.progress.resume_base = req.resume_from;

  std::ofstream file;
  std::string prep_err;
  CURL *curl = prepare_download(req, res, file, prep_err, if_range, paused.modified);
  if (!curl) {
    res.error = prep_err;
    LogEntry entry;
    entry.id           = id;
    entry.started      = started;
    entry.finished     = std::chrono::system_clock::now();
    entry.caller       = req.caller;
    entry.method       = "GET";
    entry.url_redacted = redaction::redact_url(req.url);
    entry.curl_error   = prep_err;
    entry.ok           = false;
    record_entry(std::move(entry));
    return res;
  }

  const CURLcode rc = curl_easy_perform(curl);
  Logger::instance().debug(
      "[Network::Manager] curl_easy_perform returned: rc=" + std::to_string(rc) + " (" +
      curl_easy_strerror(rc) + ")" + " http_code=" + std::to_string(res.http_code));
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.http_code);
  // Protocol version for the Network tab.
  long http_version_raw = 0;
  curl_easy_getinfo(curl, CURLINFO_HTTP_VERSION, &http_version_raw);
  switch (http_version_raw) {
  case CURL_HTTP_VERSION_3:
    res.http_version = "http/3";
    break;
  case CURL_HTTP_VERSION_2_0:
    res.http_version = "http/2";
    break;
  case CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE:
    res.http_version = "http/2";
    break;
  case CURL_HTTP_VERSION_1_1:
    res.http_version = "http/1.1";
    break;
  case CURL_HTTP_VERSION_1_0:
    res.http_version = "http/1.0";
    break;
  default:
    res.http_version = "unknown";
    break;
  }
  double tt = 0.0;
  curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &tt);
  char *eff = nullptr;
  curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
  if (eff)
    res.effective_url = eff;
  if (!req.follow_redirect || !can_follow(req.headers)) {
    char *location = nullptr;
    curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
    if (location)
      res.redirect_url = location;
  }
  // Wire-byte counters: feeds the Debug Network IO chart and the per-
  // request LogEntry below. CURLINFO_SIZE_*_T includes headers +
  // retransmits and matches what an outside observer would count on
  // the wire. Pulled before curl_easy_cleanup.
  curl_off_t dl_bytes = 0, ul_bytes = 0, cl_bytes = 0;
  curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &dl_bytes);
  curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &ul_bytes);
  curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl_bytes);
  if (dl_bytes > 0)
    total_rx_bytes_.fetch_add(static_cast<std::uint64_t>(dl_bytes),
                              std::memory_order_relaxed);
  if (ul_bytes > 0)
    total_tx_bytes_.fetch_add(static_cast<std::uint64_t>(ul_bytes),
                              std::memory_order_relaxed);
  res.bytes_downloaded = dl_bytes;
  res.bytes_total      = cl_bytes;

  // Pull back the request-header slist and callback state from
  // PrivateData and free everything. The header-capture strings live
  // directly in res (managed by Manager::download's caller), so there
  // is nothing to copy here.
  PrivateData *priv = nullptr;
  curl_easy_getinfo(curl, CURLINFO_PRIVATE, &priv);
  long redirects = 0;
  curl_easy_getinfo(curl, CURLINFO_REDIRECT_COUNT, &redirects);
  auto *writer = priv ? priv->fws : nullptr;
  const bool accepted = writer && writer->accepts(res.http_code);
  const auto written = writer ? writer->bytes_written : 0;
  // A range at EOF can follow a failed final rename. Only the same
  // representation at the exact local length may proceed to pin checks.
  const bool at_eof = req.resume_from && writer && !written && !redirects &&
                      res.http_code == 416 && writer->headers.strong() &&
                      writer->headers.etag == if_range &&
                      safe_destination(req.dest, paused.size, paused.modified) &&
                      writer->headers.range == "bytes */" + std::to_string(req.resume_from) &&
                      (rc == CURLE_OK || rc == CURLE_RANGE_ERROR || rc == CURLE_WRITE_ERROR);
  const bool complete = accepted && (!req.resume_from || written == writer->remaining);
  const auto etag = accepted && !redirects && writer->headers.strong()
                        ? writer->headers.etag : std::string{};
  if (priv) {
    if (priv->slist)
      curl_slist_free_all(priv->slist);
    delete priv->fws;
    delete priv->pf;
    delete priv->cap;
    delete priv;
  }
  curl_easy_cleanup(curl);

  // Buffered writes can fail after the last callback. close() preserves
  // any flush error and sets failbit if closing itself fails.
  if (file.is_open()) {
    file.flush();
    file.close();
  }
  const bool aborted = rc == CURLE_ABORTED_BY_CALLBACK;
  const bool transport_error = rc == CURLE_PARTIAL_FILE || rc == CURLE_RECV_ERROR ||
                               rc == CURLE_OPERATION_TIMEDOUT || rc == CURLE_COULDNT_CONNECT ||
                               rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_HTTP2_STREAM;
  const bool transient = (res.http_code >= 500 && res.http_code < 600) ||
                         (transport_error && res.http_code < 400);
  res.aborted = aborted;
  if (aborted)
    res.error = "cancelled";
  res.ok = at_eof || (rc == CURLE_OK && complete && written > 0 && !file.fail());
  if (!res.ok && !aborted) {
    if (file.fail())
      res.error = "Failed to write or close the downloaded file";
    else if (rc == CURLE_OK || (rc == CURLE_WRITE_ERROR && !accepted))
      res.error = "Invalid or incomplete download response";
    else
      res.error = curl_easy_strerror(rc);
  }

  // Keep the validator through finalization so a failed rename can retry.
  // Never authorize bytes after a write failure or a rejected response.
  if (!written && !file.fail() && !paused.etag.empty() &&
      safe_destination(req.dest, paused.size, paused.modified)) {
    std::lock_guard<std::mutex> lock(mu_);
    partials_[req.dest] = paused;
  } else if (written && !file.fail() && !etag.empty() &&
             (aborted || ((transient || res.ok) && req.dest.extension() == ".unfinished"))) {
    std::error_code ec;
    const auto size = req.resume_from + written;
    const auto modified = std::filesystem::last_write_time(req.dest, ec);
    if (!ec && std::filesystem::file_size(req.dest, ec) == static_cast<std::uintmax_t>(size) &&
        !ec) {
      Partial partial{url_digest(req.url), etag, size, modified};
      std::lock_guard<std::mutex> lock(mu_);
      // Successful renames leave stale entries. Eviction only forces a full GET.
      if (partials_.size() >= 512)
        partials_.erase(partials_.begin());
      partials_[req.dest] = std::move(partial);
    }
  } else if (!res.ok && written && !aborted && safe_destination(req.dest, 0, {})) {
    std::error_code ec;
    if (req.resume_from)
      std::filesystem::resize_file(req.dest, req.resume_from, ec);
    else
      std::filesystem::remove(req.dest, ec);
  }

  LogEntry entry;
  entry.id                        = id;
  entry.started                   = started;
  entry.finished                  = std::chrono::system_clock::now();
  entry.caller                    = req.caller;
  entry.method                    = "GET";
  entry.url_redacted              = redaction::redact_url(req.url);
  entry.request_headers_redacted  = join_headers([&]() {
    std::vector<std::string> v;
    for (const auto &h : req.headers)
      v.push_back(redaction::redact_header_line(h));
    return v;
  }());
  entry.response_headers_redacted = response_header_preview(res.response_headers);
  // Same redirect rule as request(): the final URL after redirects is
  // redacted before it enters the log ring.
  entry.effective_url    = redaction::redact_url(res.effective_url);
  entry.http_code        = res.http_code;
  entry.curl_error       = res.error;
  entry.total_time_ms    = tt * 1000.0;
  entry.bytes_downloaded = res.bytes_downloaded;
  entry.bytes_total      = res.bytes_total;
  entry.ok               = res.ok;
  entry.aborted          = aborted;
  entry.http_version     = res.http_version;
  record_entry(std::move(entry));

  res.request_id = id;
  if (!res.ok && !aborted && !file.fail()) {
    // A rejected range gets one full GET. Never follow a redirect with If-Range.
    if (req.resume_from && !written &&
        (res.http_code == 416 || res.http_code == 412 ||
         (res.http_code >= 200 && res.http_code < 400 && !accepted))) {
      req.resume_from = 0;
      return download_attempt(std::move(req), retries);
    }
    const int delay = parse_retry_after_ms(res.response_headers);
    if (transient && retries > 0 && delay <= 8000) {
      int wait = delay > 0 ? delay : std::clamp(options().retry_backoff_ms, 1, 8000);
      while (wait > 0) {
        if (cancelled_ || (req.progress.should_abort && req.progress.should_abort())) {
          res.aborted = true;
          res.error = "cancelled";
          return res;
        }
        const int slice = std::min(wait, 50);
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        wait -= slice;
      }
      if (written && !etag.empty())
        req.resume_from += written;
      return download_attempt(std::move(req), retries - 1);
    }
  }
  return res;
}

std::vector<ActiveRequest> Manager::active_requests() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<ActiveRequest> out;
  out.reserve(active_.size());
  for (const auto &[_, rec] : active_)
    out.push_back(rec);
  return out;
}

std::size_t Manager::queue_depth() const {
  // TODO: this implementation does not park requests; the analysis calls
  // for the bounded pool to live in PipelineWorker (which reads
  // NetworkOptions::max_parallel). For now we report 0 - the existing
  // PipelineWorker pool is the queue. A future change can wire a real
  // queue here.
  return 0;
}

std::vector<LogEntry> Manager::log_snapshot(std::size_t max_entries) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<LogEntry> out;
  out.reserve(std::min(max_entries, log_.size()));
  // Newest first.
  for (auto it = log_.rbegin(); it != log_.rend() && out.size() < max_entries; ++it) {
    out.push_back(*it);
  }
  return out;
}

std::size_t Manager::log_size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return log_.size();
}

void Manager::clear_log() {
  std::lock_guard<std::mutex> lock(mu_);
  log_.clear();
}

bool Manager::is_offline() const {
  std::lock_guard<std::mutex> lock(mu_);
  return opts_.offline_mode;
}

void Manager::set_options(NetworkOptions opts) {
  std::lock_guard<std::mutex> lock(mu_);
  opts_ = std::move(opts);
}

NetworkOptions Manager::options() const {
  std::lock_guard<std::mutex> lock(mu_);
  return opts_;
}

void Manager::cancel_all() {
  // Set the kill switch. Once flipped, every new request()/download()
  // call short-circuits with error="cancelled" until reset_cancel() is
  // called. Both transfer types poll this flag on each progress tick.
  cancelled_ = true;
}

void Manager::reset_cancel() {
  // Clear the kill switch so future requests can proceed. Production
  // code that calls cancel_all() usually destroys the Manager
  // immediately after, but tests reuse a single Manager across cases
  // and would otherwise see every request blocked.
  cancelled_ = false;
}

NetworkIoCounters Manager::io_counters() const {
  // Relaxed atomic loads: the Debug panel's chart only needs an
  // eventually-consistent total and computes per-second deltas on top,
  // so any single-tick skew hides itself in the next sample.
  return {total_rx_bytes_.load(std::memory_order_relaxed),
          total_tx_bytes_.load(std::memory_order_relaxed)};
}

LogEntry Manager::record_entry(const LogEntry &entry) {
  std::lock_guard<std::mutex> lock(mu_);
  if (log_.size() >= kRingCapacity) {
    log_.pop_front();
  }
  log_.push_back(entry);
  return entry;
}

// -----------------------------------------------------------------------------
// FakeNetworkManager
// -----------------------------------------------------------------------------

Response FakeNetworkManager::request(const Request &req) {
  seen_requests_.push_back(req);
  if (offline_) {
    Response r;
    r.error = "offline";
    return r;
  }
  if (responses_.empty()) {
    Response r;
    r.error = "no fake response queued";
    return r;
  }
  Response r = std::move(responses_.front());
  responses_.erase(responses_.begin());
  return r;
}

DownloadResult FakeNetworkManager::download(DownloadRequest &req) {
  seen_downloads_.push_back(req);
  DownloadResult r;
  if (offline_) {
    r.error = "offline";
    return r;
  }
  // Fake "ok" - the test is responsible for any actual file content.
  r.ok        = true;
  r.http_code = 200;
  return r;
}

// -----------------------------------------------------------------------------
// Singleton
// -----------------------------------------------------------------------------

namespace {
  // B-06 (singleton race): two threads calling instance() simultaneously
  // when g_instance is null used to race the unsynchronised check +
  // assignment, double-constructing a Manager and leaking the second one's
  // CURLSH handle. Meyers singleton (function-local static) gives us
  // thread-safe lazy init for free under C++11.
  std::unique_ptr<Interface> &slot() {
    static std::unique_ptr<Interface> p;
    return p;
  }
}  // namespace

Interface &instance() {
  auto &p = slot();
  if (!p)
    p = std::make_unique<Manager>();
  return *p;
}

void set_instance(std::unique_ptr<Interface> net) {
  slot() = std::move(net);
}

}  // namespace engine::network