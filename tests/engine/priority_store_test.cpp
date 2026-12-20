// PriorityStore: one-file load order. Round trip (awkward ids), fallback to the
// caller's value for unlisted mods, missing file, and atomic replace.

#include "engine/mod/meta/priority_store.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

using engine::PriorityStore;
namespace fs = std::filesystem;

namespace {
struct TempDir {
  fs::path path;
  TempDir() {
    path = fs::temp_directory_path() / ("gmm_prio_test_" + std::to_string(::rand()));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};
}  // namespace

TEST_CASE("missing file is an empty store and get() returns the fallback") {
  TempDir d;
  const auto s = PriorityStore::load(d.path);
  REQUIRE(s.empty());
  REQUIRE(s.get("Mod A", 7) == 7);
  REQUIRE_FALSE(s.contains("Mod A"));
}

TEST_CASE("round trip keeps ids with tabs, backslashes and spaces") {
  TempDir d;
  std::vector<std::pair<std::string, int>> in = {
      {"Plain", 0}, {"With Space", 1}, {"Tab\there", 2}, {"Back\\slash", 3}, {"x_separator", 4}};
  REQUIRE(PriorityStore::save(d.path, in));
  const auto s = PriorityStore::load(d.path);
  for (const auto &[id, p] : in)
    REQUIRE(s.get(id, -1) == p);
  REQUIRE(s.get("Unlisted", 99) == 99);
}

TEST_CASE("save replaces the previous order entirely") {
  TempDir d;
  REQUIRE(PriorityStore::save(d.path, {{"A", 0}, {"B", 1}}));
  REQUIRE(PriorityStore::save(d.path, {{"B", 0}}));
  const auto s = PriorityStore::load(d.path);
  REQUIRE(s.get("B", -1) == 0);
  REQUIRE_FALSE(s.contains("A"));
}

TEST_CASE("garbage lines are ignored") {
  TempDir d;
  {
    std::ofstream o(PriorityStore::file_for(d.path));
    o << "#gmm-priorities\t1\nnotabs\n\tnoid\nGood\t5\nBad\tx\n";
  }
  const auto s = PriorityStore::load(d.path);
  REQUIRE(s.get("Good", -1) == 5);
  REQUIRE_FALSE(s.contains("Bad"));
  REQUIRE_FALSE(s.contains("notabs"));
}
