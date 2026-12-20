#include "engine/source/steam/workshop_client.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <future>
#include <string>
#include <system_error>

namespace fs = std::filesystem;

TEST_CASE("WorkshopClient handles concurrent cache misses with no request budget",
          "[engine]") {
  const auto dir = fs::temp_directory_path() /
      ("gmm_workshop_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  REQUIRE(fs::create_directory(dir));
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{dir};

  const auto db = (cleanup.path / "workshop.sqlite").string();
  engine::WorkshopClient client(db, 0);
  REQUIRE_FALSE(client.can_request());
  REQUIRE_FALSE(client.get_details(42).has_value());

  auto reader = std::async(std::launch::async, [&] {
    return client.get_details(43);
  });
  const auto other = client.get_details(44);
  client.mark_dead(42);
  CHECK_FALSE(other.has_value());
  CHECK_FALSE(reader.get().has_value());
  CHECK(client.is_dead(42));
  CHECK_FALSE(client.get_details(42).has_value());
  CHECK(client.rate_limit_state().first == 0);

  engine::WorkshopClient reopened(db, 0);
  CHECK(reopened.is_dead(42));
}
