#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Typed-result fixture",
    .options_     = etcli::options(etcli::opt({.long_name_ = "--enabled", .value_ = etcli::value_kind::boolean}),
                                   etcli::opt({.long_name_ = "--signed", .value_ = etcli::value_kind::signed_integer}),
                                   etcli::opt({.long_name_ = "--unsigned", .value_ = etcli::value_kind::unsigned_integer}),
                                   etcli::opt({.long_name_ = "--ratio", .value_ = etcli::value_kind::floating}),
                                   etcli::opt({.long_name_ = "--label", .value_ = etcli::value_kind::text}),
                                   etcli::opt({.long_name_  = "--format",
                                               .value_      = etcli::value_kind::choice,
                                               .completion_ = etcli::choice_completion("json", "text")})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "run",
        .summary_     = "Run a target",
        .positionals_ = etcli::positionals(etcli::pos({.name_ = "count", .value_ = etcli::value_kind::unsigned_integer}),
                                           etcli::pos({.name_ = "target", .value_ = etcli::value_kind::text})),
    })),
});

constexpr auto empty_tree = etcli::cmd({.name_ = "empty", .summary_ = "No declared arguments"});

using root_result = etcli::command_result<tree, 0>;
using run_result  = etcli::command_result<tree, 1>;

static_assert(std::same_as<etcli::value_result_type<etcli::value_kind::boolean>, bool>);
static_assert(std::same_as<etcli::option_result_type<tree, 0, 1>, std::int64_t>);
static_assert(std::same_as<etcli::positional_result_type<tree, 1, 0>, std::uint64_t>);
static_assert(
    std::same_as<root_result, std::tuple<bool, std::int64_t, std::uint64_t, double, std::string_view, etcli::choice_value>>);
static_assert(std::same_as<run_result, std::tuple<std::uint64_t, std::string_view>>);
static_assert(std::same_as<etcli::command_result<empty_tree, 0>, std::tuple<>>);

} // namespace

TEST_CASE("command result types derive from root and nested declarations", "[typed-result]") {
  REQUIRE(std::tuple_size_v<root_result> == 6);
  REQUIRE(std::tuple_size_v<run_result> == 2);
  REQUIRE(std::tuple_size_v<etcli::command_result<empty_tree, 0>> == 0);
}

TEST_CASE("the matched command index selects a command-specific result type", "[typed-result][parser]") {
  char const* raw[]     = {"tool", "run", "7", "alpha"};
  auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);
  auto const  state     = etcli::parse<tree>(arguments);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.command_index() == 1);

  auto const             count  = etcli::convert_unsigned_integer(state.positional_value(0));
  std::string_view const target = etcli::convert_text(state.positional_value(1));
  run_result const       result{*count, target};

  REQUIRE(std::get<0>(result) == 7);
  REQUIRE(std::get<1>(result) == "alpha");
}

TEST_CASE("text result fields preserve caller-owned input identity", "[typed-result][borrowed]") {
  char        target[]  = "alpha";
  char const* raw[]     = {"tool", "run", "7", target};
  auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);
  auto const  state     = etcli::parse<tree>(arguments);

  run_result result{7, etcli::convert_text(state.positional_value(1))};
  target[0] = 'A';

  REQUIRE(std::get<1>(result).data() == target);
  REQUIRE(std::get<1>(result) == "Alpha");
}
