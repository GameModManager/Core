#include "engine/instance/instance_utils.h"

#include <catch2/catch_test_macros.hpp>

using engine::split_launch_arguments;
using V = std::vector<std::string>;

TEST_CASE("plain and quoted words") {
  REQUIRE(split_launch_arguments("") == V{});
  REQUIRE(split_launch_arguments("  a   b ") == V{"a", "b"});
  REQUIRE(split_launch_arguments("\"a b\" c") == V{"a b", "c"});
  REQUIRE(split_launch_arguments("'a b' c") == V{"a b", "c"});
  REQUIRE(split_launch_arguments("--dir=\"a b\"") == V{"--dir=a b"});
  REQUIRE(split_launch_arguments("\"\" x") == V{"", "x"});
}

TEST_CASE("windows paths keep their backslashes") {
  REQUIRE(split_launch_arguments("-profile \"C:\\Games\\Mods\\x\"") ==
          V{"-profile", "C:\\Games\\Mods\\x"});
  REQUIRE(split_launch_arguments("\"Z:\\home\\john\\x.ini\"") == V{"Z:\\home\\john\\x.ini"});
  REQUIRE(split_launch_arguments("C:\\Games\\x") == V{"C:\\Games\\x"});
}

TEST_CASE("only quote and backslash escape inside double quotes") {
  REQUIRE(split_launch_arguments("\"say \\\"hi\\\"\"") == V{"say \"hi\""});
  REQUIRE(split_launch_arguments("\"a\\\\b\"") == V{"a\\b"});
  REQUIRE(split_launch_arguments("a\\ b") == V{"a b"});
}
