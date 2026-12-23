// edit_ini_value: change one value in place, preserve everything else.

#include "engine/instance/ini_edit.h"

#include <catch2/catch_test_macros.hpp>

#include <string>

using engine::edit_ini_value;
namespace {
engine::IniValueFn set(std::string v) {
  return [v](std::string_view) { return std::optional<std::string>(v); };
}
}  // namespace

TEST_CASE("an existing value is replaced and the rest is untouched") {
  std::string ini = "[General]\r\nsLanguage=EN\r\n[Archive]\r\nsList = a.bsa, b.bsa ; mine\r\nx=1\r\n";
  const auto r = edit_ini_value(ini, "archive", "slist", set("c.bsa"));
  CHECK(r.supported);
  CHECK(r.error.empty());
  CHECK(ini == "[General]\r\nsLanguage=EN\r\n[Archive]\r\nsList = c.bsa ; mine\r\nx=1\r\n");
}

TEST_CASE("a missing key is inserted at the top of its section") {
  std::string ini = "[Archive]\nx=1\n";
  CHECK(edit_ini_value(ini, "Archive", "sList", set("a.bsa")).supported);
  CHECK(ini == "[Archive]\nsList=a.bsa\nx=1\n");
}

TEST_CASE("a missing section is a no-op") {
  std::string ini = "[General]\nx=1\n";
  const auto r = edit_ini_value(ini, "Archive", "sList", set("a.bsa"));
  CHECK_FALSE(r.supported);
  CHECK(r.error.empty());
  CHECK(ini == "[General]\nx=1\n");
}

TEST_CASE("duplicate keys and rejected values are errors that leave the file alone") {
  std::string dup = "[Archive]\nk=1\nk=2\n";
  CHECK_FALSE(edit_ini_value(dup, "Archive", "k", set("0")).error.empty());
  std::string bad = "[Archive]\nk=maybe\n";
  const auto before = bad;
  CHECK_FALSE(edit_ini_value(bad, "Archive", "k",
                             [](std::string_view v) -> std::optional<std::string> {
                               if (v == "0" || v == "1")
                                 return std::string(v);
                               return std::nullopt;
                             })
                  .error.empty());
  CHECK(bad == before);
}

TEST_CASE("an empty existing value is replaced") {
  std::string ini = "[Archive]\nk=\n";
  CHECK(edit_ini_value(ini, "Archive", "k", set("a.bsa")).supported);
  CHECK(ini == "[Archive]\nk=a.bsa\n");
}

TEST_CASE("the new value can be built from the current one") {
  std::string ini = "[Archive]\nk=a.bsa, b.bsa\n";
  CHECK(edit_ini_value(ini, "Archive", "k", [](std::string_view cur) {
          return std::optional<std::string>(std::string(cur) + ", c.bsa");
        }).supported);
  CHECK(ini == "[Archive]\nk=a.bsa, b.bsa, c.bsa\n");
}
