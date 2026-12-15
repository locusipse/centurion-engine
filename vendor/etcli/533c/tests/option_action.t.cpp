#include <catch2/catch_test_macros.hpp>

import etcli;
import std;

namespace {

constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Option-action fixture",
    .options_ = etcli::options(
        etcli::opt({.long_name_  = "--number",
                    .short_name_ = 'n',
                    .value_      = etcli::value_kind::signed_integer,
                    .action_     = etcli::option_action::set}),
        etcli::opt({.long_name_  = "--include",
                    .short_name_ = 'I',
                    .value_      = etcli::value_kind::text,
                    .action_     = etcli::option_action::append}),
        etcli::opt({.long_name_  = "--verbose",
                    .short_name_ = 'v',
                    .value_      = etcli::value_kind::boolean,
                    .action_     = etcli::option_action::count}),
        etcli::opt({.long_name_ = "--color", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true}),
        etcli::opt(
            {.long_name_ = "--item", .value_ = etcli::value_kind::signed_integer, .action_ = etcli::option_action::append}),
        etcli::opt({.long_name_ = "--label", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set}),
        etcli::opt({
            .long_name_  = "--format",
            .value_      = etcli::value_kind::choice,
            .action_     = etcli::option_action::set,
            .completion_ = etcli::choice_completion("json", "text"),
        })),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_    = "run",
        .summary_ = "Run",
        .options_ = etcli::options(etcli::opt({
            .long_name_ = "--cache",
            .value_     = etcli::value_kind::boolean,
            .action_    = etcli::option_action::set_false,
        })),
    })),
});

} // namespace

TEST_CASE("all five option actions apply from local and inherited occurrences", "[option-actions]") {
  char        first_include[] = "alpha";
  char const* raw[]           = {"tool",      "run",         "--number", "1",    "--number", "2",
                                 "--include", first_include, "-Ibeta",   "-vvv", "--color",  "--cache"};
  auto const  state           = etcli::parse<tree>(etcli::borrowed_arguments::from_process(12, raw));
  REQUIRE_FALSE(state.failed());
  REQUIRE(state.command_index() == 1);

  std::array<std::string_view, 2> append_storage{};
  auto const                      set    = etcli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  auto const                      append = etcli::apply_option_action<tree, 0, 1>(state.options().occurrences(), append_storage);
  auto const                      count  = etcli::apply_option_action<tree, 0, 2>(state.options().occurrences());
  auto const                      set_true  = etcli::apply_option_action<tree, 0, 3>(state.options().occurrences());
  auto const                      set_false = etcli::apply_option_action<tree, 1, 0>(state.options().occurrences());

  REQUIRE(set->present());
  REQUIRE(set->count() == 2);
  REQUIRE(set->value() == 2);
  REQUIRE(append->values().size() == 2);
  REQUIRE(append->values()[0] == "alpha");
  REQUIRE(append->values()[1] == "beta");
  REQUIRE(append->values()[0].data() == first_include);
  REQUIRE(count->count() == 3);
  REQUIRE(set_true->value());
  REQUIRE_FALSE(set_false->value());
  REQUIRE(set_false->present());

  first_include[0] = 'A';
  REQUIRE(append->values()[0] == "Alpha");
}

TEST_CASE("option action application reports conversion and append capacity failures", "[option-actions][error]") {
  char const* raw[] = {"tool", "run", "--number", "bad", "-Ialpha", "-Ibeta"};
  auto const  state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(6, raw));
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 1> append_storage{};
  auto const                      converted = etcli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  auto const appended = etcli::apply_option_action<tree, 0, 1>(state.options().occurrences(), append_storage);

  REQUIRE(converted.error().category_ == etcli::option_action_error_category::conversion_failed);
  REQUIRE(converted.error().conversion_.category_ == etcli::conversion_error_category::invalid);
  REQUIRE(converted.error().conversion_.position_ == 0);
  REQUIRE(converted.error().token_index_ == 1);
  REQUIRE(converted.error().command_index_ == 0);
  REQUIRE(converted.error().option_index_ == 0);
  REQUIRE(converted.error().matched_count_ == 1);
  REQUIRE(converted.error().written_count_ == 0);
  REQUIRE(converted.error().required_capacity_ == 0);
  REQUIRE(converted.error().available_capacity_ == 0);
  REQUIRE(appended.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(appended.error().matched_count_ == 2);
  REQUIRE(appended.error().written_count_ == 0);
  REQUIRE(appended.error().required_capacity_ == 2);
  REQUIRE(appended.error().available_capacity_ == 1);
  REQUIRE(append_storage[0].empty());
}

TEST_CASE("append capacity preflight is exact and transactional", "[option-actions][capacity]") {
  char const* raw[] = {"tool", "--item", "1", "--item", "bad", "--item", "3"};
  auto const  state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(7, raw));
  REQUIRE_FALSE(state.failed());

  std::array<std::int64_t, 1> short_storage{41};
  auto const                  zero_capacity = etcli::apply_option_action<tree, 0, 4>(state.options().occurrences());
  auto const short_capacity = etcli::apply_option_action<tree, 0, 4>(state.options().occurrences(), short_storage);

  REQUIRE(zero_capacity.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(zero_capacity.error().matched_count_ == 3);
  REQUIRE(zero_capacity.error().written_count_ == 0);
  REQUIRE(zero_capacity.error().required_capacity_ == 3);
  REQUIRE(zero_capacity.error().available_capacity_ == 0);
  REQUIRE(short_capacity.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(short_capacity.error().token_index_ == 2);
  REQUIRE(short_capacity.error().matched_count_ == 3);
  REQUIRE(short_capacity.error().required_capacity_ == 3);
  REQUIRE(short_storage[0] == 41);
}

TEST_CASE("append converts in order and reports the valid prefix", "[option-actions][conversion]") {
  char const*                 valid_raw[] = {"tool", "--item", "1", "--item", "2"};
  auto const                  valid_state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(5, valid_raw));
  std::array<std::int64_t, 2> exact_storage{};
  auto const                  exact = etcli::apply_option_action<tree, 0, 4>(valid_state.options().occurrences(), exact_storage);

  REQUIRE(exact->count() == 2);
  REQUIRE(exact->values()[0] == 1);
  REQUIRE(exact->values()[1] == 2);

  char const*                 invalid_raw[] = {"tool", "--item", "7", "--item", "bad"};
  auto const                  invalid_state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(5, invalid_raw));
  std::array<std::int64_t, 2> conversion_storage{41, 42};
  auto const failed = etcli::apply_option_action<tree, 0, 4>(invalid_state.options().occurrences(), conversion_storage);

  REQUIRE(failed.error().category_ == etcli::option_action_error_category::conversion_failed);
  REQUIRE(failed.error().conversion_.category_ == etcli::conversion_error_category::invalid);
  REQUIRE(failed.error().token_index_ == 2);
  REQUIRE(failed.error().matched_count_ == 2);
  REQUIRE(failed.error().written_count_ == 1);
  REQUIRE(failed.error().required_capacity_ == 2);
  REQUIRE(failed.error().available_capacity_ == 2);
  REQUIRE(conversion_storage[0] == 7);
  REQUIRE(conversion_storage[1] == 42);
}

TEST_CASE("absent option actions produce explicit empty staged state", "[option-actions][empty]") {
  char const*                     raw[] = {"tool", "run"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_process(2, raw));
  std::array<std::string_view, 1> append_storage{};

  auto const set    = etcli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  auto const append = etcli::apply_option_action<tree, 0, 1>(state.options().occurrences(), append_storage);
  auto const count  = etcli::apply_option_action<tree, 0, 2>(state.options().occurrences());

  REQUIRE_FALSE(set->present());
  REQUIRE(set->count() == 0);
  REQUIRE(append->values().empty());
  REQUIRE(count->count() == 0);
}

TEST_CASE("text and choice set actions instantiate and preserve borrowed values", "[option-actions][set]") {
  char        label[] = "alpha";
  char const* raw[]   = {"tool", "--label", label, "--format", "text"};
  auto const  state   = etcli::parse<tree>(etcli::borrowed_arguments::from_process(5, raw));
  REQUIRE_FALSE(state.failed());

  auto const text   = etcli::apply_option_action<tree, 0, 5>(state.options().occurrences());
  auto const choice = etcli::apply_option_action<tree, 0, 6>(state.options().occurrences());

  REQUIRE(text->present());
  REQUIRE(text->value() == "alpha");
  REQUIRE(text->value().data() == label);
  REQUIRE(choice->present());
  REQUIRE(choice->value() == etcli::choice_value{1});
  REQUIRE(etcli::choice_name(choice->value(), tree.nodes_[0].options_[6].completion_) == "text");

  label[0] = 'A';
  REQUIRE(text->value() == "Alpha");
}
