#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

struct tagged_text {
  std::string_view text_{};

  constexpr auto operator==(tagged_text const&) const -> bool = default;
};

struct tagged_text_parser {
  using value_type = tagged_text;

  constexpr auto operator()(std::string_view input) const noexcept -> std::expected<value_type, etcli::conversion_error> {
    if (!input.starts_with('@')) {
      return std::unexpected(etcli::conversion_error{etcli::conversion_error_category::invalid, 0});
    }
    return tagged_text{input.substr(1)};
  }
};

struct throwing_parser {
  using value_type = int;

  auto operator()(std::string_view) const -> std::expected<int, etcli::conversion_error>;
};

struct foreign_error_parser {
  using value_type = int;

  auto operator()(std::string_view) const noexcept -> std::expected<int, int>;
};

struct mutable_parser {
  using value_type = int;

  auto operator()(std::string_view) noexcept -> std::expected<int, etcli::conversion_error>;
};

struct reference_value_parser {
  using value_type = int&;

  auto operator()(std::string_view) const noexcept -> int;
};

struct void_value_parser {
  using value_type = void;

  auto operator()(std::string_view) const noexcept -> void;
};

struct mismatched_value_parser {
  using value_type = int;

  auto operator()(std::string_view) const noexcept -> std::expected<long, etcli::conversion_error>;
};

struct stateful_text_parser {
  using value_type = std::string_view;

  std::array<char, 6> backing_{'o', 'w', 'n', 'e', 'd', '\0'};

  constexpr auto operator()(std::string_view) const noexcept -> std::expected<value_type, etcli::conversion_error> {
    return std::string_view{backing_.data(), backing_.size() - 1};
  }
};

template <typename Converter>
concept accepts_temporary_converter = requires(std::string_view input) { etcli::convert_custom(Converter{}, input); };

static_assert(etcli::value_parser<tagged_text_parser>);
static_assert(!etcli::value_parser<throwing_parser>);
static_assert(!etcli::value_parser<foreign_error_parser>);
static_assert(!etcli::value_parser<mutable_parser>);
static_assert(!etcli::value_parser<reference_value_parser>);
static_assert(!etcli::value_parser<void_value_parser>);
static_assert(!etcli::value_parser<mismatched_value_parser>);
static_assert(!accepts_temporary_converter<tagged_text_parser>);

} // namespace

TEST_CASE("built-in converters produce typed values", "[conversion]") {
  auto const             true_value     = etcli::convert_boolean("true");
  auto const             false_value    = etcli::convert_boolean("false");
  auto const             signed_value   = etcli::convert_signed_integer("-42");
  auto const             unsigned_value = etcli::convert_unsigned_integer("42");
  auto const             floating_value = etcli::convert_floating("1.25e2");
  std::string_view const text           = "borrowed";

  REQUIRE((true_value == true));
  REQUIRE((false_value == false));
  REQUIRE((signed_value == -42));
  REQUIRE((unsigned_value == 42));
  REQUIRE((floating_value == 125.0));
  REQUIRE(etcli::convert_text(text).data() == text.data());
}

TEST_CASE("choice conversion preserves declared canonical identity", "[conversion][choice]") {
  static constexpr auto choices = etcli::choice_completion("json", "text");

  auto const converted = etcli::convert_choice("text", choices);

  REQUIRE((converted == etcli::choice_value{1}));
  REQUIRE(etcli::choice_name(*converted, choices) == "text");
}

TEST_CASE("built-in converters reject malformed and unsupported tokens", "[conversion][error]") {
  using enum etcli::conversion_error_category;

  REQUIRE(etcli::convert_boolean("TRUE").error() == etcli::conversion_error{invalid, 0});
  REQUIRE(etcli::convert_boolean("truex").error() == etcli::conversion_error{invalid, 4});
  REQUIRE(etcli::convert_signed_integer("12x").error() == etcli::conversion_error{invalid, 2});
  REQUIRE(etcli::convert_unsigned_integer("-1").error().category_ == invalid);
  REQUIRE(etcli::convert_signed_integer("999999999999999999999999").error().category_ == out_of_range);
  REQUIRE(etcli::convert_floating("1.0x").error() == etcli::conversion_error{invalid, 3});
  REQUIRE(etcli::convert_floating("nan").error().category_ == non_finite);
  REQUIRE(etcli::convert_floating("inf").error().category_ == non_finite);

  static constexpr auto choices = etcli::choice_completion("json", "text");
  REQUIRE(etcli::convert_choice("xml", choices).error().category_ == unknown_choice);
}

TEST_CASE("integer converters accept their exact 64-bit boundaries", "[conversion][integer]") {
  REQUIRE((etcli::convert_signed_integer("-9223372036854775808") == std::numeric_limits<std::int64_t>::min()));
  REQUIRE((etcli::convert_signed_integer("9223372036854775807") == std::numeric_limits<std::int64_t>::max()));
  REQUIRE((etcli::convert_unsigned_integer("18446744073709551615") == std::numeric_limits<std::uint64_t>::max()));
}

TEST_CASE("integer converters reject spellings immediately beyond their ranges", "[conversion][integer][error]") {
  using enum etcli::conversion_error_category;

  REQUIRE(etcli::convert_signed_integer("-9223372036854775809").error() == etcli::conversion_error{out_of_range, 20});
  REQUIRE(etcli::convert_signed_integer("9223372036854775808").error() == etcli::conversion_error{out_of_range, 19});
  REQUIRE(etcli::convert_unsigned_integer("18446744073709551616").error() == etcli::conversion_error{out_of_range, 20});
}

TEST_CASE("numeric converters reject default-constructed empty views", "[conversion][error][empty]") {
  using enum etcli::conversion_error_category;
  std::string_view const empty;

  REQUIRE(etcli::convert_signed_integer(empty).error() == etcli::conversion_error{invalid, 0});
  REQUIRE(etcli::convert_unsigned_integer(empty).error() == etcli::conversion_error{invalid, 0});
  REQUIRE(etcli::convert_floating(empty).error() == etcli::conversion_error{invalid, 0});
}

TEST_CASE("numeric suffix errors take precedence over overflowing prefixes", "[conversion][error][integer]") {
  using enum etcli::conversion_error_category;

  REQUIRE(etcli::convert_signed_integer("9223372036854775808x").error() == etcli::conversion_error{invalid, 19});
  REQUIRE(etcli::convert_signed_integer("-9223372036854775809x").error() == etcli::conversion_error{invalid, 20});
  REQUIRE(etcli::convert_unsigned_integer("18446744073709551616x").error() == etcli::conversion_error{invalid, 20});
}

TEST_CASE("custom value parsers return typed success and structured failure", "[conversion][custom]") {
  constexpr tagged_text_parser parser;

  auto const first  = etcli::convert_custom(parser, "@alpha");
  auto const second = etcli::convert_custom(parser, "@alpha");
  auto const failed = etcli::convert_custom(parser, "alpha");

  REQUIRE((first == tagged_text{"alpha"}));
  REQUIRE((second == first));
  REQUIRE(failed.error() == etcli::conversion_error{etcli::conversion_error_category::invalid, 0});
}

TEST_CASE("custom converted views retain the caller token identity", "[conversion][custom][borrowed]") {
  constexpr tagged_text_parser parser;
  char                         token[] = "@alpha";

  auto const converted = etcli::convert_custom(parser, std::string_view{token});
  token[1]             = 'A';

  REQUIRE(converted->text_.data() == token + 1);
  REQUIRE(converted->text_ == "Alpha");
}

TEST_CASE("custom converted views may borrow from a live converter", "[conversion][custom][borrowed]") {
  stateful_text_parser parser;

  auto const converted = etcli::convert_custom(parser, "unused");
  parser.backing_[0]   = 'O';

  REQUIRE(converted->data() == parser.backing_.data());
  REQUIRE(*converted == "Owned");
}
