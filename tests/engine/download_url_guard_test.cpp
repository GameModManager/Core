// The shared download validator must refuse local and private addresses,
// including IPv6 and localhost literals.
#include <catch2/catch_test_macros.hpp>

#include "engine/network/network_manager.h"

TEST_CASE("blocked download IPs", "[engine][network]") {
  using engine::network::is_blocked_download_ip;

  for (const char *ip :
       {"127.0.0.1",  "127.255.255.254",  "10.0.0.1",      "169.254.1.2",
        "172.16.0.1", "172.31.255.255",   "192.168.1.1",   "100.64.0.1",
        "0.0.0.0",    "224.0.0.1",        "::1",           "::",
        "fe80::1",    "febf::1",          "fc00::1",       "fd12::1",
        "ff02::1",    "::ffff:127.0.0.1", "::ffff:7f00:1", "::192.168.1.1"})
  {
    INFO(ip);
    CHECK(is_blocked_download_ip(ip));
  }

  for (const char *ip :
       {"1.1.1.1", "8.8.8.8", "172.15.0.1", "172.32.0.1", "100.63.0.1",
        "2606:4700:4700::1111", "2001:4860:4860::8888", "::ffff:1.1.1.1"})
    CHECK_FALSE(is_blocked_download_ip(ip));
}

TEST_CASE("valid_download_url refuses local targets", "[engine][network]") {
  using engine::network::valid_download_url;

  CHECK(valid_download_url("https://example.com/mods/a.7z"));
  CHECK_FALSE(valid_download_url("https://localhost/a.7z"));
  CHECK_FALSE(valid_download_url("https://sub.localhost/a.7z"));
  CHECK_FALSE(valid_download_url("https://127.0.0.1/a.7z"));
  CHECK_FALSE(valid_download_url("https://10.1.2.3/a.7z"));
  CHECK_FALSE(valid_download_url("https://192.168.0.1/a.7z"));
  CHECK_FALSE(valid_download_url("https://[::1]/a.7z"));
  CHECK_FALSE(valid_download_url("https://[fe80::1]/a.7z"));
}
