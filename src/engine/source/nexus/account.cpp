#include "engine/source/nexus/account.h"

#include "engine/log/logger.h"
#include "engine/source/nexus/auth.h"
#include "engine/source/nexus/http.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

namespace engine::Source::Nexus::Account {

namespace {
  constexpr const char *kValidateUrl =
      "https://api.nexusmods.com/v1/users/validate.json";

  // Days since 1970-01-01 for a proleptic Gregorian date. Pure arithmetic:
  // no local timezone and no OS-specific time API (the project keeps those
  // behind src/platform/), so the same instant is read on every platform.
  int64_t days_from_civil(int year, int month, int day) {
    year -= month <= 2;
    const int64_t era  = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy =
        static_cast<unsigned>((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
  }

  // Nexus states resets as ISO instants, e.g. "2019-02-01T12:00:00+00:00"
  // or "2019-02-02 00:00:00 +0000", never as Unix seconds. Reading only the
  // leading digits used to store "2026", so the counter could never reset.
  int64_t parse_reset_time(const std::string &value) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    char sep1 = 0, sep2 = 0, sep3 = 0;
    if (std::sscanf(value.c_str(), "%d-%d-%d%c%d%c%d%c%d", &y, &mo, &d, &sep1, &h,
                    &sep2, &mi, &sep3, &s) != 9)
      return 0;
    int64_t out            = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
    const std::size_t plus = value.find('+');
    if (plus != std::string::npos) {
      int oh = 0, om = 0;
      if (std::sscanf(value.c_str() + plus + 1, "%d:%d", &oh, &om) == 2 ||
          std::sscanf(value.c_str() + plus + 1, "%2d%2d", &oh, &om) == 2)
        out -= oh * 3600 + om * 60;
    }
    return out;
  }
}  // namespace

void parse_rate_limits(const std::string &headers) {
  auto find_header_text = [&](std::string_view name) -> std::string {
    std::string_view rest(headers);
    while (!rest.empty()) {
      const auto end = rest.find_first_of("\r\n");
      const auto line = rest.substr(0, end);
      rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);

      // The lookup names are lowercase ASCII. Match only a complete field name.
      if (line.find(':') != name.size())
        continue;
      if (!std::equal(name.begin(), name.end(), line.begin(), [](char expected, char c) {
            if (c >= 'A' && c <= 'Z')
              c = static_cast<char>(c - 'A' + 'a');
            return c == expected;
          }))
        continue;

      const auto value = line.substr(name.size() + 1);
      const auto first = value.find_first_not_of(" \t");
      if (first == std::string_view::npos)
        return {};
      return std::string(value.substr(first, value.find_last_not_of(" \t") - first + 1));
    }
    return {};
  };
  auto find_header = [&](const std::string &name) -> int64_t {
    const std::string value = find_header_text(name);
    int64_t val             = 0;
    std::size_t i           = 0;
    while (i < value.size() && value[i] >= '0' && value[i] <= '9') {
      val = val * 10 + (value[i] - '0');
      ++i;
    }
    return i == 0 ? -1 : val;
  };
  auto pick_text = [&](const std::string &primary,
                       const std::string &fallback) -> std::string {
    const std::string value = find_header_text(primary);
    return value.empty() ? find_header_text(fallback) : value;
  };

  // Nexus reports two budgets, each with its own reset (MO2
  // NexusInterface::parseLimits reads the same plain headers). Prefer the
  // authenticated variants (they reflect the API-key quota), fall back to
  // the plain ones.
  auto pick = [&](const std::string &primary, const std::string &fallback) -> int64_t {
    int64_t v = find_header(primary);
    return v >= 0 ? v : find_header(fallback);
  };

  int64_t daily_limit = pick("x-rl-authenticated-daily-limit", "x-rl-daily-limit");
  int64_t daily_remaining =
      pick("x-rl-authenticated-daily-remaining", "x-rl-daily-remaining");
  int64_t daily_reset =
      parse_reset_time(pick_text("x-rl-authenticated-daily-reset", "x-rl-daily-reset"));
  int64_t hourly_limit = pick("x-rl-authenticated-hourly-limit", "x-rl-hourly-limit");
  int64_t hourly_remaining =
      pick("x-rl-authenticated-hourly-remaining", "x-rl-hourly-remaining");
  int64_t hourly_reset = parse_reset_time(
      pick_text("x-rl-authenticated-hourly-reset", "x-rl-hourly-reset"));

  if (daily_limit > 0 || hourly_limit > 0) {
    Auth::instance().update_rate_limit(static_cast<int>(hourly_limit),
                                       static_cast<int>(hourly_remaining), hourly_reset,
                                       static_cast<int>(daily_limit),
                                       static_cast<int>(daily_remaining), daily_reset);
  }
}

ValidateResult validate_nexus_account() {
  ValidateResult result;
  auto &auth = Auth::instance();

  if (!auth.has_api_key()) {
    result.message = "No API key stored - enter one first.";
    return result;
  }
  const std::string api_key = auth.get_api_key();
  if (api_key.empty()) {
    result.message = "Stored API key is empty.";
    return result;
  }

  curl_slist *headers = nullptr;
  headers             = curl_slist_append(headers, ("apikey: " + api_key).c_str());
  headers             = curl_slist_append(headers, "Accept: application/json");

  std::string response;
  std::string resp_headers;
  long http_code = 0;
  const bool ok  = Http::nexus_http_request(kValidateUrl, "", response, http_code,
                                            headers, &resp_headers, 10);
  curl_slist_free_all(headers);

  if (resp_headers.size() > 20)  // sanity check - don't parse empty/trivial
    parse_rate_limits(resp_headers);

  if (!ok) {
    result.message = "Failed to reach Nexus (network error).";
    return result;
  }
  if (http_code == 401 || http_code == 403) {
    result.message = "API key rejected by Nexus (HTTP " + std::to_string(http_code) +
                     "). Check your key at nexusmods.com/users/myaccount?tab=api.";
    return result;
  }
  if (http_code != 200) {
    result.message = "Nexus returned HTTP " + std::to_string(http_code) + ".";
    return result;
  }

  try {
    auto j = nlohmann::json::parse(response);

    NexusUserInfo info;
    const auto &uid = j["user_id"];
    if (uid.is_string())
      info.user_id = uid.get<std::string>();
    else if (uid.is_number_integer())
      info.user_id = std::to_string(uid.get<long long>());

    info.name = j.value("name", "");

    const bool premium   = j.value("is_premium", false);
    const bool supporter = j.value("is_supporter", false);
    if (premium)
      info.account_type = NexusUserInfo::AccountType::Premium;
    else if (supporter)
      info.account_type = NexusUserInfo::AccountType::Supporter;
    else
      info.account_type = NexusUserInfo::AccountType::Regular;

    auth.set_user_info(info);
    result.ok = true;
  } catch (const std::exception &e) {
    result.message = "Failed to parse Nexus response: " + std::string(e.what());
    Logger::instance().error("NexusAccount: " + result.message);
  }

  return result;
}

}  // namespace engine::Source::Nexus::Account
