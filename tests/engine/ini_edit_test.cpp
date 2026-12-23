// edit_ini_value: change one value in place, preserve everything else.

#include "engine/instance/ini_edit.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

using engine::edit_ini_value;
namespace {
bool any(std::string_view) { return true; }
}  // namespace

TEST_CASE("an existing value is replaced and the rest is untouched") {
  std::string ini = "[General]\r\nsLanguage=EN\r\n[Archive]\r\nsList = a.bsa, b.bsa ; mine\r\nx=1\r\n";
  const auto r = edit_ini_value(ini, "archive", "slist", "c.bsa", any);
  CHECK(r.supported);
  CHECK(r.error.empty());
  CHECK(ini == "[General]\r\nsLanguage=EN\r\n[Archive]\r\nsList = c.bsa ; mine\r\nx=1\r\n");
}

TEST_CASE("a missing key is inserted at the top of its section") {
  std::string ini = "[Archive]\nx=1\n";
  CHECK(edit_ini_value(ini, "Archive", "sList", "a.bsa", any).supported);
  CHECK(ini == "[Archive]\nsList=a.bsa\nx=1\n");
}

TEST_CASE("a missing section is a no-op") {
  std::string ini = "[General]\nx=1\n";
  const auto r = edit_ini_value(ini, "Archive", "sList", "a.bsa", any);
  CHECK_FALSE(r.supported);
  CHECK(r.error.empty());
  CHECK(ini == "[General]\nx=1\n");
}

TEST_CASE("duplicate keys and rejected values are errors that leave the file alone") {
  std::string dup = "[Archive]\nk=1\nk=2\n";
  CHECK_FALSE(edit_ini_value(dup, "Archive", "k", "0", any).error.empty());
  std::string bad = "[Archive]\nk=maybe\n";
  const auto before = bad;
  CHECK_FALSE(edit_ini_value(bad, "Archive", "k", "0",
                             [](std::string_view v) { return v == "0" || v == "1"; })
                  .error.empty());
  CHECK(bad == before);
}

TEST_CASE("an empty existing value is replaced") {
  std::string ini = "[Archive]\nk=\n";
  CHECK(edit_ini_value(ini, "Archive", "k", "a.bsa", any).supported);
  CHECK(ini == "[Archive]\nk=a.bsa\n");
}
