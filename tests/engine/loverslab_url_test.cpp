// The LoversLab session cookie goes to whatever host this check accepts, so it
// must agree with how the URL is actually parsed.

#include "engine/source/loverslab/provider.h"

#include <catch2/catch_test_macros.hpp>

using engine::Source::LoversLab::Provider;

TEST_CASE("real LoversLab file links are accepted") {
  CHECK(Provider::is_loverslab_url("https://www.loverslab.com/files/file/123-name/?do=download"));
  CHECK(Provider::is_loverslab_url("https://loverslab.com/files/file/5/"));
  CHECK(Provider::is_loverslab_url("https://WWW.LoversLab.com:443/files/file/5/"));
}

TEST_CASE("lookalike hosts and userinfo tricks are rejected") {
  CHECK_FALSE(Provider::is_loverslab_url("https://a.loverslab.com:x@evil.com/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://www.loverslab.com@evil.com/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://evil.com/files/file/1/?h=www.loverslab.com"));
  CHECK_FALSE(Provider::is_loverslab_url("https://notloverslab.com/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://loverslab.com.evil.com/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://evil.com/#@www.loverslab.com/files/file/1/"));
}

TEST_CASE("plain http, odd ports and other paths are rejected") {
  CHECK_FALSE(Provider::is_loverslab_url("http://www.loverslab.com/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://www.loverslab.com:8443/files/file/1/"));
  CHECK_FALSE(Provider::is_loverslab_url("https://www.loverslab.com/forum/topic/1/"));
  CHECK_FALSE(Provider::is_loverslab_url(""));
}
