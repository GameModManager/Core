// Update prompt policy: skip-this-version and the 24h cadence.

#include "engine/update/update_offer.h"

#include <catch2/catch_test_macros.hpp>

using namespace engine::update;
using namespace std::chrono;

namespace {
UpdateInfo available(const char *v) {
  UpdateInfo i;
  i.available = true;
  i.version   = v;
  return i;
}
}  // namespace

TEST_CASE("a skipped version is not offered automatically, a newer one is") {
  CHECK_FALSE(should_offer_update(available("v1.2.0"), "v1.2.0", false));
  CHECK(should_offer_update(available("v1.3.0"), "v1.2.0", false));
  CHECK(should_offer_update(available("v1.2.0"), "", false));
}

TEST_CASE("a manual check always shows an available update") {
  CHECK(should_offer_update(available("v1.2.0"), "v1.2.0", true));
}

TEST_CASE("nothing is offered without an update or after an error") {
  UpdateInfo none;
  CHECK_FALSE(should_offer_update(none, "", true));
  auto err          = available("v1.2.0");
  err.error_message = "boom";
  CHECK_FALSE(should_offer_update(err, "", true));
}

TEST_CASE("the automatic check is due at most once per 24 hours") {
  const auto now = system_clock::now();
  CHECK(update_check_due(std::nullopt, now));
  CHECK_FALSE(update_check_due(now - hours(1), now));
  CHECK(update_check_due(now - hours(25), now));
  CHECK(update_check_due(now + hours(2), now));  // clock moved back
}
