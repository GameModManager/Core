// InstanceLock: exclusive per instance, released on destruction, independent
// across instances, and the busy message names the situation.

#include "engine/instance/instance_lock.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using engine::InstanceLock;

namespace {
fs::path fresh_dir(const char *name) {
  const auto d = fs::temp_directory_path() / (std::string("gmm_ilock_") + name);
  fs::remove_all(d);
  fs::create_directories(d);
  return d;
}
}  // namespace

TEST_CASE("a second acquire fails while the first is held, then succeeds") {
  const auto dir = fresh_dir("a");
  std::string why;
  auto first = InstanceLock::acquire(dir, 0);
  REQUIRE(first.has_value());
  CHECK_FALSE(InstanceLock::acquire(dir, 0, &why).has_value());
  CHECK(why.find("busy") != std::string::npos);
  first.reset();
  CHECK(InstanceLock::acquire(dir, 0).has_value());
  fs::remove_all(dir);
}

TEST_CASE("different instances do not block each other") {
  const auto a = fresh_dir("b1"), b = fresh_dir("b2");
  auto la = InstanceLock::acquire(a, 0);
  auto lb = InstanceLock::acquire(b, 0);
  CHECK(la.has_value());
  CHECK(lb.has_value());
  fs::remove_all(a);
  fs::remove_all(b);
}

TEST_CASE("a moved lock stays held") {
  const auto dir = fresh_dir("c");
  auto first = InstanceLock::acquire(dir, 0);
  REQUIRE(first.has_value());
  InstanceLock moved = std::move(*first);
  CHECK_FALSE(InstanceLock::acquire(dir, 0).has_value());
  fs::remove_all(dir);
}
