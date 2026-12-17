#include <catch2/catch_test_macros.hpp>

import etcli;
import std;

namespace {

constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Boolean and count fixture",
    .options_ = etcli::options(
        etcli::opt({.long_name_ = "--color",
                    .value_     = etcli::value_kind::boolean,
                    .action_    = etcli::option_action::set,
                    .negatable_ = true}),
        etcli::opt({.long_name_  = "--feature",
                    .short_name_ = 'f',
                    .value_      = etcli::value_kind::boolean,
                    .action_     = etcli::option_action::set_true,
                    .negatable_  = true,
                    .aliases_    = etcli::option_aliases("--feat")}),
        etcli::opt({.long_name_ = "--plain", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true}),
        etcli::opt({.long_name_  = "--verbose",
                    .short_name_ = 'v',
                    .value_      = etcli::value_kind::boolean,
                    .action_     = etcli::option_action::count})),
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "run", .summary_ = "Run"})),
});

static_assert(etcli::valid(tree));
static_assert(tree.nodes_[0].options_[0].negatable_);

template <typename Counter>
concept checked_count_destination = requires(std::span<etcli::option_occurrence const> occurrences, Counter& destination) {
  etcli::apply_option_action<tree, 0, 3>(occurrences, destination);
};

static_assert(checked_count_destination<unsigned int>);
static_assert(!checked_count_destination<unsigned int const>);
static_assert(!checked_count_destination<unsigned int volatile>);
static_assert(!checked_count_destination<int>);
static_assert(!checked_count_destination<bool>);

} // namespace

TEST_CASE("explicit booleans and canonical negation compose in token order", "[boolean-count][boolean]") {
  char const* raw[] = {"tool",      "run",          "--color=true", "--no-color", "--color", "false",
                       "--feature", "--no-feature", "--feature",    "-f",         "-vvv"};
  auto const  state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(11, raw));
  REQUIRE_FALSE(state.failed());

  auto const   color   = etcli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  auto const   feature = etcli::apply_option_action<tree, 0, 1>(state.options().occurrences());
  std::uint8_t count   = 99;
  auto const   verbose = etcli::apply_option_action<tree, 0, 3>(state.options().occurrences(), count);

  REQUIRE(color->count() == 3);
  REQUIRE_FALSE(color->value());
  REQUIRE(feature->count() == 4);
  REQUIRE(feature->value());
  REQUIRE(verbose->count() == 3);
  REQUIRE(count == 3);
  REQUIRE(state.options()[1].negated());
  REQUIRE(state.options()[1].command_index() == 0);
  REQUIRE(state.options()[1].option_index() == 0);
}

TEST_CASE("malformed explicit booleans preserve structured conversion identity", "[boolean-count][boolean][error]") {
  char const* raw[] = {"tool", "--color=TRUE"};
  auto const  state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(2, raw));
  REQUIRE_FALSE(state.failed());

  auto const applied = etcli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  REQUIRE(applied.error().category_ == etcli::option_action_error_category::conversion_failed);
  REQUIRE(applied.error().conversion_.category_ == etcli::conversion_error_category::invalid);
  REQUIRE(applied.error().token_index_ == 0);
  REQUIRE(applied.error().command_index_ == 0);
  REQUIRE(applied.error().option_index_ == 0);
}

TEST_CASE("negation is canonical-only and rejects attached values", "[boolean-count][negation][error]") {
  char const* alias_raw[] = {"tool", "--no-feat"};
  auto const  alias       = etcli::parse<tree>(etcli::borrowed_arguments::from_process(2, alias_raw));
  REQUIRE(alias.error().category() == etcli::parse_error_category::unknown_long_option);

  char const* plain_raw[] = {"tool", "--no-plain"};
  auto const  plain       = etcli::parse<tree>(etcli::borrowed_arguments::from_process(2, plain_raw));
  REQUIRE(plain.error().category() == etcli::parse_error_category::unknown_long_option);

  char const* attached_raw[] = {"tool", "--no-feature=false"};
  auto const  attached       = etcli::parse<tree>(etcli::borrowed_arguments::from_process(2, attached_raw));
  REQUIRE(attached.error().category() == etcli::parse_error_category::unexpected_option_value);
  REQUIRE(attached.error().command_index() == 0);
  REQUIRE(attached.error().option_index() == 1);
}

TEST_CASE("bounded count application checks before mutation", "[boolean-count][count][edge]") {
  std::array<etcli::option_occurrence, 256> occurrences{};
  for (std::size_t index = 0; index < occurrences.size(); ++index) {
    occurrences[index] = etcli::option_occurrence{.command_index_ = 0, .option_index_ = 3, .token_index_ = index};
  }

  std::uint8_t destination = 17;
  auto const   zero        = etcli::apply_option_action<tree, 0, 3>(std::span<etcli::option_occurrence const>{}, destination);
  REQUIRE(zero->count() == 0);
  REQUIRE(destination == 0);

  auto const exact =
      etcli::apply_option_action<tree, 0, 3>(std::span<etcli::option_occurrence const>{occurrences.data(), 255}, destination);
  REQUIRE(exact->count() == 255);
  REQUIRE(destination == 255);

  destination         = 41;
  auto const overflow = etcli::apply_option_action<tree, 0, 3>(occurrences, destination);
  REQUIRE(overflow.error().category_ == etcli::option_action_error_category::counter_overflow);
  REQUIRE(overflow.error().token_index_ == 255);
  REQUIRE(overflow.error().command_index_ == 0);
  REQUIRE(overflow.error().option_index_ == 3);
  REQUIRE(overflow.error().matched_count_ == 256);
  REQUIRE(overflow.error().counter_limit_ == 255);
  REQUIRE(destination == 41);
}
