#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.version;

using centurion::engine::version::current;
using centurion::engine::version::release;
using centurion::engine::version::to_string;

TEST_CASE("a version formats as major.minor.patch", "[version]") {
  CHECK(to_string(release{1, 22, 333}) == "1.22.333");
}

TEST_CASE("the current version is a released or pre-1.0 version", "[version]") {
  CHECK(current > release{0, 0, 0});
}

TEST_CASE("versions order by major, minor, then patch", "[version]") {
  CHECK(release{1, 0, 0} > release{0, 9, 9});
  CHECK(release{0, 2, 0} > release{0, 1, 9});
  CHECK(release{0, 1, 2} > release{0, 1, 1});
  CHECK(release{0, 1, 0} == release{0, 1, 0});
}
