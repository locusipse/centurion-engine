#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.error;

namespace {

enum class sample_code { first, second };
enum unscoped_code { unscoped_value };

using sample_error = centurion::engine::error::basic_error<sample_code>;

} // namespace

TEST_CASE("only scoped enumerations classify errors", "[error]") {
  STATIC_CHECK(centurion::engine::error::code_type<sample_code>);
  STATIC_CHECK_FALSE(centurion::engine::error::code_type<unscoped_code>);
  STATIC_CHECK_FALSE(centurion::engine::error::code_type<int>);
}

TEST_CASE("an error carries its code and message", "[error]") {
  sample_error const failure{sample_code::second, "the second thing failed"};
  CHECK(failure.code() == sample_code::second);
  CHECK(failure.message() == "the second thing failed");
}

TEST_CASE("an error records where it was created", "[error]") {
  auto const         line = std::source_location::current().line() + 1;
  sample_error const failure{sample_code::first, "here"};
  CHECK(failure.location().line() == line);
  CHECK(std::string_view{failure.location().file_name()}.ends_with("error.t.cpp"));
}

TEST_CASE("an error travels in std::expected", "[error]") {
  auto const parse = [](bool ok) -> std::expected<int, sample_error> {
    if (!ok) {
      return std::unexpected(sample_error{sample_code::first, "not ok"});
    }
    return 7;
  };
  CHECK(parse(true).value() == 7);
  REQUIRE_FALSE(parse(false).has_value());
  CHECK(parse(false).error().code() == sample_code::first);
}
