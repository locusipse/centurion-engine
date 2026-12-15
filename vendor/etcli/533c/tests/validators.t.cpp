// @file validators.t.cpp
// @brief Unit tests for validators, and for the `duration` and `path` kinds that
// go with them (parity step 4b, P-170: SPEC-OPT-14, SPEC-OPT-15, SPEC-POS-1,
// SPEC-PARSE-26, SPEC-ERR-1, SPEC-RENDER-6, SPEC-ENV-4, SPEC-DUR-1 to -3).
//
// A validator is a pointer to a constant function of a value's text. The tests
// pin when the parse calls it (each value, after the choice check, before any
// conversion), what a rejection looks like in `parse`, in `render_parse_error`
// and under `run`, and that a tree carrying validators is still parsed whole in
// a `static_assert` and still allocates nothing.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.run;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// --- the validators ---------------------------------------------------------

// A range check on a whole number, reading the text with the library's own
// converter: it runs in constant evaluation, as a validator must.
constexpr auto at_most_65535(std::string_view text) noexcept -> std::optional<std::string_view> {
  auto const number = etcli::convert_unsigned_integer(text);
  if (!number) {
    return "must be a whole number";
  }
  if (*number > 65535) {
    return "must be at most 65535";
  }
  return std::nullopt;
}

constexpr auto not_empty(std::string_view text) noexcept -> std::optional<std::string_view> {
  if (text.empty()) {
    return "must not be empty";
  }
  return std::nullopt;
}

constexpr auto starts_with_letter(std::string_view text) noexcept -> std::optional<std::string_view> {
  if (text.empty() || !((text.front() >= 'a' && text.front() <= 'z') || (text.front() >= 'A' && text.front() <= 'Z'))) {
    return "must start with a letter";
  }
  return std::nullopt;
}

// Refuses a space, so it can only be rejecting the raw text: `3 s` converts as a
// duration, and this fires before any conversion is tried.
constexpr auto no_blank(std::string_view text) noexcept -> std::optional<std::string_view> {
  if (text.find(' ') != std::string_view::npos) {
    return "must not contain a blank";
  }
  return std::nullopt;
}

// A validator that is not constant, for counting calls. A validator's type is a
// plain function pointer and cannot say `constexpr`, so a function like this
// converts too; it is useful only at run time, and any constant evaluation of a
// tree that reaches it (a declared default, a `static_assert` parse) is ill-formed.
std::size_t calls_seen = 0;

auto counting(std::string_view text) noexcept -> std::optional<std::string_view> {
  ++calls_seen;
  if (text == "bad") {
    return "was bad";
  }
  return std::nullopt;
}

// --- the tree ---------------------------------------------------------------

// Pre-order: 0 tool. Options: 0 --port (unsigned, validated, default 8080, env
// TOOL_PORT), 1 --tag (append, validated), 2 --wait (duration, default 10m,
// validated against blanks), 3 --level (choice with a validator), 4 --out (path,
// value name FILE, lambda validator), 5 --count (integer, validator accepts all).
// Positionals: 0 name (validated), 1 files (variadic, validated).
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Validators",
    .options_ = etcli::options(
        etcli::opt({.long_name_     = "--port",
                    .description_   = "Port",
                    .value_         = etcli::value_kind::unsigned_integer,
                    .action_        = etcli::option_action::set,
                    .default_value_ = "8080",
                    .environment_   = "TOOL_PORT",
                    .validator_     = at_most_65535}),
        etcli::opt({.long_name_ = "--tag",
                    .value_     = etcli::value_kind::text,
                    .action_    = etcli::option_action::append,
                    .validator_ = not_empty}),
        etcli::opt(
            {.long_name_ = "--wait", .value_ = etcli::value_kind::duration, .default_value_ = "10m", .validator_ = no_blank}),
        etcli::opt({.long_name_  = "--level",
                    .value_      = etcli::value_kind::choice,
                    .validator_  = not_empty,
                    .completion_ = etcli::choice_completion("low", "high")}),
        etcli::opt({.long_name_  = "--out",
                    .value_      = etcli::value_kind::path,
                    .value_name_ = "FILE",
                    .validator_  = [](std::string_view text) noexcept -> std::optional<std::string_view> {
                      if (text.starts_with("/etc/")) {
                        return "must not be under /etc";
                      }
                      return std::nullopt;
                    }}),
        etcli::opt({.long_name_ = "--count",
                    .value_     = etcli::value_kind::signed_integer,
                    .action_    = etcli::option_action::set,
                    .validator_ = [](std::string_view) noexcept -> std::optional<std::string_view> { return std::nullopt; }})),
    .positionals_ =
        etcli::positionals(etcli::pos({.name_ = "name", .value_ = etcli::value_kind::text, .validator_ = starts_with_letter}),
                           etcli::pos({.name_          = "files",
                                       .value_         = etcli::value_kind::path,
                                       .required_      = false,
                                       .maximum_count_ = 3,
                                       .validator_     = not_empty})),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index = 0;
constexpr std::size_t port_index = 0;
constexpr std::size_t tag_index  = 1;
constexpr std::size_t wait_index = 2;
constexpr std::size_t out_index  = 4;

// The same options with a counting validator on each kind of argument, and no
// default, so nothing in the tree needs the validator in constant evaluation.
constexpr auto counted = etcli::cmd({
    .name_    = "counted",
    .summary_ = "Counting",
    .options_ =
        etcli::options(etcli::opt({.long_name_ = "--one", .value_ = etcli::value_kind::text, .validator_ = counting}),
                       etcli::opt({.long_name_ = "--many",
                                   .value_     = etcli::value_kind::text,
                                   .action_    = etcli::option_action::append,
                                   .validator_ = counting}),
                       etcli::opt({.long_name_  = "--pick",
                                   .value_      = etcli::value_kind::choice,
                                   .validator_  = counting,
                                   .completion_ = etcli::choice_completion("bad", "good")}),
                       etcli::opt({.long_name_ = "--num", .value_ = etcli::value_kind::signed_integer, .validator_ = counting})),
    .positionals_ = etcli::positionals(etcli::pos({.name_ = "first", .value_ = etcli::value_kind::text, .validator_ = counting}),
                                       etcli::pos({.name_          = "rest",
                                                   .value_         = etcli::value_kind::text,
                                                   .required_      = false,
                                                   .maximum_count_ = 3,
                                                   .validator_     = counting})),
});

static_assert(etcli::valid(counted));

template <std::size_t Count>
using tokens_of = std::array<std::string_view, Count>;

template <auto Tree, std::size_t Count>
auto parsed(tokens_of<Count> const& tokens) {
  return etcli::parse<Tree>(etcli::borrowed_arguments::from_arguments(tokens));
}

template <auto Tree>
auto diagnostic_of(etcli::parse_error const& error) -> std::string {
  std::array<char, 256> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_parse_error(Tree, error, sink);
  return std::string{sink.view()};
}

// A whole parse in constant evaluation, validators included, and the line it
// would print.
template <std::size_t Count>
consteval auto line_of(tokens_of<Count> const& tokens) -> std::array<char, 128> {
  std::array<char, 128> buffer{};
  auto const            state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));
  etcli::text_sink      sink{buffer};
  etcli::render_parse_error(tree, state.error(), sink);
  return buffer;
}

template <std::size_t Count>
consteval auto line_is(tokens_of<Count> const& tokens, std::string_view expected) -> bool {
  auto const line = line_of(tokens);
  return std::string_view{line.data(), expected.size()} == expected && line[expected.size()] == '\0';
}

consteval auto accepted(std::string_view port) -> bool {
  tokens_of<3> const tokens{"--port", port, "who"};
  return !etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens)).failed();
}

// The tree is also usable where it is a template argument: parse<tree> above is
// one; this is a second, through a helper that names it as `auto`.
template <auto Tree>
consteval auto parse_fails(std::string_view token) -> bool {
  tokens_of<1> const tokens{token};
  return etcli::parse<Tree>(etcli::borrowed_arguments::from_arguments(tokens)).failed();
}

// A validator that lives in the type of a tree whose pointer is a lambda's: the
// tree above already holds two lambdas, and parsing it in a `static_assert`
// calls them in constant evaluation.
static_assert(line_is(tokens_of<3>{"--port", "99999", "who"}, "error: invalid value '99999': must be at most 65535"));
static_assert(line_is(tokens_of<3>{"--out", "/etc/passwd", "who"}, "error: invalid value '/etc/passwd': must not be under /etc"));
static_assert(line_is(tokens_of<2>{"--port=70000", "who"}, "error: invalid value '70000': must be at most 65535"));
static_assert(line_is(tokens_of<1>{"9lives"}, "error: invalid value '9lives': must start with a letter"));
static_assert(line_is(tokens_of<4>{"who", "a", "", "c"}, "error: invalid value '': must not be empty"));
static_assert(accepted("65535"));
static_assert(!accepted("65536"));
static_assert(!accepted("-1"));
static_assert(!parse_fails<tree>("who"));
static_assert(parse_fails<tree>("1who"));

} // namespace

TEST_CASE("a tree with validators is parsed whole under static_assert", "[validators][constexpr]") {
  static_assert(line_is(tokens_of<3>{"--port", "99999", "who"}, "error: invalid value '99999': must be at most 65535"));
  static_assert(accepted("0"));
  SUCCEED("compile-time only");
}

TEST_CASE("a validator rejects an option value with its message", "[validators][option]") {
  tokens_of<3> const tokens{"--port", "99999", "who"};
  auto const         state = parsed<tree>(tokens);
  REQUIRE(state.failed());
  auto const& error = state.error();
  REQUIRE(error.category() == etcli::parse_error_category::rejected_value);
  REQUIRE(error.message() == "must be at most 65535");
  REQUIRE(error.token() == "99999");
  REQUIRE(error.token_index() == 1);
  REQUIRE(error.command_index() == root_index);
  REQUIRE(error.option_index() == port_index);
  REQUIRE(diagnostic_of<tree>(error) == "error: invalid value '99999': must be at most 65535");
  REQUIRE(etcli::parse_error_text(error.category()) == "invalid value");
}

TEST_CASE("every spelling of an option value reaches its validator", "[validators][option]") {
  // `--port=V`, `--port V`, `-pV` and the clustered forms read the value in one
  // place each, and each hands it to the validator.
  tokens_of<2> const long_attached{"--port=99999", "who"};
  auto const         long_state = parsed<tree>(long_attached);
  REQUIRE(long_state.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(long_state.error().token() == "99999");

  static constexpr auto short_tree = etcli::cmd({
      .name_    = "short",
      .summary_ = "Short names",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--flag", .short_name_ = 'f'}),
                                 etcli::opt({.long_name_  = "--port",
                                             .short_name_ = 'p',
                                             .value_      = etcli::value_kind::unsigned_integer,
                                             .action_     = etcli::option_action::set,
                                             .validator_  = at_most_65535})),
  });
  tokens_of<1> const    attached{"-p99999"};
  tokens_of<2> const    separate{"-p", "99999"};
  tokens_of<1> const    clustered{"-fp99999"};
  tokens_of<2> const    clustered_separate{"-fp", "99999"};
  auto const            first = parsed<short_tree>(attached);
  REQUIRE(first.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(first.error().token() == "99999");
  auto const second = parsed<short_tree>(separate);
  REQUIRE(second.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(second.error().token() == "99999");
  REQUIRE(second.error().token_index() == 1);
  auto const third = parsed<short_tree>(clustered);
  REQUIRE(third.error().category() == etcli::parse_error_category::rejected_value);
  auto const fourth = parsed<short_tree>(clustered_separate);
  REQUIRE(fourth.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(fourth.error().token_index() == 1);
}

TEST_CASE("a validator accepts a value it passes and the parse records it", "[validators][option]") {
  tokens_of<3> const tokens{"--port", "443", "who"};
  auto const         state = parsed<tree>(tokens);
  REQUIRE_FALSE(state.failed());
  REQUIRE(state.option_value(root_index, port_index) == "443");
}

TEST_CASE("a captureless lambda is a validator, in a tree used as a template argument", "[validators][constexpr][lambda]") {
  // The lambda converts to the validator's function pointer, and the tree that
  // holds it is a `static constexpr` local passed as `auto` to `parse` and to a
  // `static_assert`: naming the lambda there is not a problem.
  static constexpr auto local = etcli::cmd({
      .name_    = "local",
      .summary_ = "Lambda validators",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--word",
                                             .value_     = etcli::value_kind::text,
                                             .action_    = etcli::option_action::set,
                                             .validator_ = [](std::string_view text) noexcept -> std::optional<std::string_view> {
                                               return text.size() <= 3 ? std::nullopt
                                                                       : std::optional<std::string_view>{"too long"};
                                             }})),
  });
  static_assert(etcli::valid(local));
  static_assert(!parse_fails<local>("--word=abc"));
  static_assert(parse_fails<local>("--word=abcd"));
  tokens_of<2> const tokens{"--word", "abcd"};
  auto const         state = parsed<local>(tokens);
  REQUIRE(state.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(state.error().message() == "too long");
}

TEST_CASE("an append option validates each occurrence", "[validators][option][append]") {
  tokens_of<6> const tokens{"--tag", "a", "--tag", "", "--tag", "c"};
  auto const         state = parsed<tree>(tokens);
  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(state.error().message() == "must not be empty");
  REQUIRE(state.error().token_index() == 3);
  REQUIRE(state.error().option_index() == tag_index);
  REQUIRE(diagnostic_of<tree>(state.error()) == "error: invalid value '': must not be empty");

  tokens_of<5> const good{"who", "--tag", "a", "--tag", "b"};
  REQUIRE_FALSE(parsed<tree>(good).failed());
}

TEST_CASE("a positional validates its token and a variadic one every token", "[validators][positional]") {
  tokens_of<1> const bad_name{"9lives"};
  auto const         first = parsed<tree>(bad_name);
  REQUIRE(first.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(first.error().message() == "must start with a letter");
  REQUIRE(first.error().positional_index() == 0);
  REQUIRE(first.error().option_index() == etcli::npos);
  REQUIRE(first.error().token_index() == 0);
  REQUIRE(diagnostic_of<tree>(first.error()) == "error: invalid value '9lives': must start with a letter");

  tokens_of<4> const bad_third{"who", "a.txt", "b.txt", ""};
  auto const         second = parsed<tree>(bad_third);
  REQUIRE(second.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(second.error().positional_index() == 1);
  REQUIRE(second.error().token_index() == 3);
  // The occurrences read before the failure are kept, the rejected one included.
  REQUIRE(second.positional_count(1) == 3);

  tokens_of<4> const good{"who", "a.txt", "b.txt", "c.txt"};
  REQUIRE_FALSE(parsed<tree>(good).failed());
}

TEST_CASE("the validator sees the raw text, before any conversion", "[validators][conversion]") {
  // `3 s` converts as a duration, and the validator refuses it for its blank:
  // the rejection is a parse error, found before a result is built.
  tokens_of<3> const tokens{"--wait", "3 s", "who"};
  auto const         state = parsed<tree>(tokens);
  REQUIRE(state.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(state.error().message() == "must not contain a blank");
  REQUIRE(state.error().option_index() == wait_index);
  REQUIRE(etcli::convert_duration("3 s").has_value());

  // And a value that does not convert at all but that the validator accepts is a
  // successful parse: conversion is the later stage and finds it.
  tokens_of<3> const unconverted{"--wait", "5x", "who"};
  auto const         later = parsed<tree>(unconverted);
  REQUIRE_FALSE(later.failed());
  REQUIRE(etcli::convert_duration("5x").error().category_ == etcli::conversion_error_category::invalid);
}

TEST_CASE("a validator is called once per value, after the choice check", "[validators][order]") {
  calls_seen = 0;
  REQUIRE_FALSE(parsed<counted>(tokens_of<3>{"--one", "x", "first"}).failed());
  REQUIRE(calls_seen == 2); // the option's value and the positional's token

  calls_seen = 0;
  REQUIRE_FALSE(parsed<counted>(tokens_of<7>{"--many", "a", "--many", "b", "--many", "c", "first"}).failed());
  REQUIRE(calls_seen == 4); // three occurrences, one positional

  calls_seen = 0;
  REQUIRE_FALSE(parsed<counted>(tokens_of<4>{"first", "r1", "r2", "r3"}).failed());
  REQUIRE(calls_seen == 4); // one token for `first`, one for each of the three of `rest`

  // A choice value outside its candidates is refused by the choice check, and the
  // validator is never asked about it.
  calls_seen    = 0;
  auto const nc = parsed<counted>(tokens_of<3>{"--pick", "neither", "first"});
  REQUIRE(nc.error().category() == etcli::parse_error_category::unknown_choice);
  REQUIRE(calls_seen == 0);

  // A candidate reaches the validator, which here rejects it.
  calls_seen    = 0;
  auto const bc = parsed<counted>(tokens_of<3>{"--pick", "bad", "first"});
  REQUIRE(bc.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(bc.error().message() == "was bad");
  REQUIRE(calls_seen == 1);

  // A value that will not convert is still passed to the validator, once, and
  // accepted: conversion is not part of the parse.
  calls_seen    = 0;
  auto const nv = parsed<counted>(tokens_of<3>{"--num", "twelve", "first"});
  REQUIRE_FALSE(nv.failed());
  REQUIRE(calls_seen == 2);

  // A parse that stops at the first rejection does not go on to call it again.
  calls_seen    = 0;
  auto const st = parsed<counted>(tokens_of<4>{"--one", "bad", "--many", "also"});
  REQUIRE(st.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(calls_seen == 1);
}

TEST_CASE("the first error in token order is the one kept", "[validators][order]") {
  // An option value a validator rejects is met while the tokens are read, before a
  // positional is looked at (SPEC-PARSE-16).
  tokens_of<3> const early{"9lives", "--port", "99999"};
  auto const         first = parsed<tree>(early);
  REQUIRE(first.error().option_index() == port_index);
  REQUIRE(first.error().positional_index() == etcli::npos);

  // Two rejected options: the earlier token wins.
  tokens_of<4> const both{"--out", "/etc/x", "--port", "99999"};
  auto const         second = parsed<tree>(both);
  REQUIRE(second.error().option_index() == out_index);

  // A choice that is wrong and a validator that would also refuse it: the choice.
  tokens_of<2> const choice{"--level", ""};
  auto const         third = parsed<tree>(choice);
  REQUIRE(third.error().category() == etcli::parse_error_category::unknown_choice);
}

TEST_CASE("the staged readers validate as parse does", "[validators][staged]") {
  tokens_of<3> const     tokens{"--port", "99999", "who"};
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             options = etcli::parse_options<tree>(root_index, cursor);
  REQUIRE(options.has_error());
  REQUIRE(options.error().kind() == etcli::option_error_kind::rejected_value);
  REQUIRE(options.error().message_ == "must be at most 65535");
  auto const mapped = etcli::to_parse_error(options.error(), root_index);
  REQUIRE(mapped.category() == etcli::parse_error_category::rejected_value);
  REQUIRE(mapped.message() == "must be at most 65535");

  tokens_of<1> const     named{"9lives"};
  auto const             named_arguments = etcli::borrowed_arguments::from_arguments(named);
  etcli::argument_cursor positional_cursor{named_arguments};
  auto const             positionals = etcli::parse_positionals<tree>(root_index, positional_cursor);
  REQUIRE(positionals.error().kind() == etcli::positional_error_kind::rejected_value);
  REQUIRE(etcli::to_parse_error(positionals.error(), root_index).message() == "must start with a letter");
}

TEST_CASE("an option with a validator renders its help unchanged", "[validators][render]") {
  // Help says nothing of a validator: only the message of a rejection does.
  std::array<char, 1024> buffer{};
  etcli::text_sink       sink{buffer};
  etcli::render_help(tree, root_index, sink);
  REQUIRE(sink.view().find("validator") == std::string_view::npos);
  REQUIRE(sink.view().find("--port <uint>") != std::string_view::npos);
}

// --- declarations -----------------------------------------------------------

TEST_CASE("a default its validator rejects makes the tree invalid", "[validators][validation]") {
  static constexpr auto bad_default = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Rejected default",
      .options_ = etcli::options(etcli::opt({.long_name_     = "--port",
                                             .value_         = etcli::value_kind::unsigned_integer,
                                             .action_        = etcli::option_action::set,
                                             .default_value_ = "70000",
                                             .validator_     = at_most_65535})),
  });
  static_assert(!etcli::coherent_defaults(bad_default));
  static_assert(!etcli::valid(bad_default));

  static constexpr auto bad_positional = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Rejected positional default",
      .positionals_ = etcli::positionals(etcli::pos({.name_          = "port",
                                                     .value_         = etcli::value_kind::unsigned_integer,
                                                     .required_      = false,
                                                     .default_value_ = "70000",
                                                     .validator_     = at_most_65535})),
  });
  static_assert(!etcli::coherent_defaults(bad_positional));

  static constexpr auto good_default = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Accepted default",
      .options_ = etcli::options(etcli::opt({.long_name_     = "--port",
                                             .value_         = etcli::value_kind::unsigned_integer,
                                             .action_        = etcli::option_action::set,
                                             .default_value_ = "8080",
                                             .validator_     = at_most_65535})),
  });
  static_assert(etcli::valid(good_default));
  SUCCEED("compile-time only");
}

TEST_CASE("a validator on an option that takes no value makes the tree invalid", "[validators][validation]") {
  static constexpr auto on_flag = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Validator on a flag",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose", .validator_ = not_empty})),
  });
  static_assert(!etcli::coherent_validators(on_flag));
  static constexpr auto on_count = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Validator on a counter",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                             .value_     = etcli::value_kind::boolean,
                                             .action_    = etcli::option_action::count,
                                             .validator_ = not_empty})),
  });
  static_assert(!etcli::coherent_validators(on_count));
  static constexpr auto on_set_false = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Validator on set_false",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--quiet",
                                             .value_     = etcli::value_kind::boolean,
                                             .action_    = etcli::option_action::set_false,
                                             .validator_ = not_empty})),
  });
  static_assert(!etcli::coherent_validators(on_set_false));
  // A boolean option that takes a value may have one.
  static constexpr auto on_bool_value = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Validator on a boolean value",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                             .value_     = etcli::value_kind::boolean,
                                             .action_    = etcli::option_action::set,
                                             .validator_ = not_empty})),
  });
  static_assert(etcli::coherent_validators(on_bool_value));
  static_assert(etcli::coherent_validators(tree));
  SUCCEED("compile-time only");
}

TEST_CASE("a value name belongs to an option that shows one", "[validators][validation][value-name]") {
  static constexpr auto make = [](etcli::option_action action, etcli::value_kind kind, std::string_view name) consteval {
    return etcli::cmd({
        .name_    = "tool",
        .summary_ = "Value name",
        .options_ = etcli::options(etcli::opt(
            {.long_name_  = "--x",
             .value_      = kind,
             .action_     = action,
             .value_name_ = name,
             .completion_ = kind == etcli::value_kind::choice ? etcli::choice_completion("a", "b") : etcli::completion<>{}})),
    });
  };
  using action = etcli::option_action;
  using kind   = etcli::value_kind;
  static_assert(etcli::coherent_value_names(make(action::set, kind::text, "FILE")));
  static_assert(etcli::coherent_value_names(make(action::append, kind::path, "DIR_1-a")));
  static_assert(etcli::coherent_value_names(make(action::set, kind::boolean, "WHEN")));
  static_assert(etcli::coherent_value_names(make(action::set, kind::text, "")));
  static_assert(!etcli::coherent_value_names(make(action::set, kind::text, "two words")));
  static_assert(!etcli::coherent_value_names(make(action::set, kind::text, "<FILE>")));
  static_assert(!etcli::coherent_value_names(make(action::set, kind::text, "a=b")));
  static_assert(!etcli::coherent_value_names(make(action::count, kind::boolean, "N")));
  static_assert(!etcli::coherent_value_names(make(action::set_true, kind::boolean, "N")));
  static_assert(!etcli::coherent_value_names(make(action::set_false, kind::boolean, "N")));
  static_assert(!etcli::coherent_value_names(make(action::set, kind::choice, "MODE")));
  // A name longer than a stored string is an overflow, which `valid` rejects.
  static_assert(!etcli::valid(make(action::set, kind::text, "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZ")));
  SUCCEED("compile-time only");
}

TEST_CASE("a path argument without a completion carries file completion", "[validators][path][completion]") {
  constexpr auto const& root = tree.nodes_[root_index];
  static_assert(root.options_[out_index].completion_.kind_ == etcli::completion_kind::files);
  static_assert(root.positionals_[1].completion_.kind_ == etcli::completion_kind::files);
  // A kind other than path is not given one.
  static_assert(root.options_[port_index].completion_.kind_ == etcli::completion_kind::none);

  // A declared completion wins.
  static constexpr auto declared = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Declared completion",
      .options_ = etcli::options(
          etcli::opt({.long_name_ = "--dir", .value_ = etcli::value_kind::path, .completion_ = etcli::directory_completion()})),
      .positionals_ = etcli::positionals(etcli::pos(
          {.name_ = "where", .value_ = etcli::value_kind::path, .completion_ = etcli::static_completion("here", "there")})),
  });
  static_assert(declared.nodes_[0].options_[0].completion_.kind_ == etcli::completion_kind::directories);
  static_assert(declared.nodes_[0].positionals_[0].completion_.kind_ == etcli::completion_kind::static_values);
  static_assert(etcli::valid(declared));

  // The declared file completion and the resolved one are the same value, so a
  // tree written either way is equal.
  static constexpr auto spelled = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Spelled",
      .options_ = etcli::options(
          etcli::opt({.long_name_ = "--out", .value_ = etcli::value_kind::path, .completion_ = etcli::file_completion()})),
  });
  static constexpr auto implied = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Spelled",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--out", .value_ = etcli::value_kind::path})),
  });
  static_assert(spelled == implied);
  SUCCEED("compile-time only");
}

TEST_CASE("a path keeps its text unchanged, the empty text included", "[validators][path]") {
  std::string_view const text = "../a b/c.txt";
  REQUIRE(etcli::convert_path(text).data() == text.data());
  REQUIRE(etcli::convert_path(text) == "../a b/c.txt");
  REQUIRE(etcli::convert_path("").empty());
  REQUIRE(etcli::convert_path("-").size() == 1);
  static_assert(etcli::convert_path("") == "");
  static_assert(std::same_as<etcli::value_result_type<etcli::value_kind::path>, std::string_view>);

  // Through a parse and a typed result: `--out ''` is the empty path.
  tokens_of<3> const tokens{"--out", "", "who"};
  auto const         state = parsed<tree>(tokens);
  REQUIRE_FALSE(state.failed());
  etcli::result_storage<tree, root_index> storage{};
  auto const                              result = etcli::result_from<tree, root_index>(state, storage);
  REQUIRE(result.has_value());
  REQUIRE(std::get<out_index>(*result).empty());
  tokens_of<3> const                      typed{"--out", "x/y", "who"};
  auto const                              typed_state = parsed<tree>(typed);
  etcli::result_storage<tree, root_index> typed_storage{};
  auto const                              typed_result = etcli::result_from<tree, root_index>(typed_state, typed_storage);
  REQUIRE(std::get<out_index>(*typed_result) == "x/y");
}

// --- durations --------------------------------------------------------------

TEST_CASE("durations convert as etcli-zig's do", "[validators][duration]") {
  using std::chrono::nanoseconds;
  using namespace std::chrono_literals;
  REQUIRE(*etcli::convert_duration("500ms") == 500ms);
  REQUIRE(*etcli::convert_duration("10m") == 10min);
  REQUIRE(*etcli::convert_duration("1h") == 1h);
  REQUIRE(*etcli::convert_duration("7") == 7s);
  REQUIRE(*etcli::convert_duration("3 s") == 3s);
  REQUIRE(*etcli::convert_duration("3s") == 3s);
  REQUIRE(*etcli::convert_duration("250us") == 250us);
  REQUIRE(*etcli::convert_duration("9ns") == nanoseconds{9});
  REQUIRE(*etcli::convert_duration("0") == nanoseconds{0});
  REQUIRE(*etcli::convert_duration("0007ms") == 7ms);
  // Blanks and tabs between the number and the unit, and after the unit.
  REQUIRE(*etcli::convert_duration("5 \t ms") == 5ms);
  REQUIRE(*etcli::convert_duration("5ms  ") == 5ms);
  REQUIRE(*etcli::convert_duration("5 ") == 5s);
  static_assert(*etcli::convert_duration("1h") == std::chrono::hours{1});
  static_assert(*etcli::convert_duration("500ms") == std::chrono::milliseconds{500});
}

TEST_CASE("a malformed duration is invalid, with the offset it went wrong at", "[validators][duration][error]") {
  using enum etcli::conversion_error_category;
  for (std::string_view const text :
       {"", "1.5h", "-1s", "1h30m", "10M", "10 parsecs", "s", " 5", "+5", "5 m s", "5h5", "5x", "1,5"}) {
    INFO("text '" << text << "'");
    auto const converted = etcli::convert_duration(text);
    REQUIRE_FALSE(converted.has_value());
    REQUIRE(converted.error().category_ == invalid);
  }
  REQUIRE(etcli::convert_duration("").error() == etcli::conversion_error{invalid, 0});
  REQUIRE(etcli::convert_duration("-1s").error() == etcli::conversion_error{invalid, 0});
  REQUIRE(etcli::convert_duration("1.5h").error() == etcli::conversion_error{invalid, 1});
  REQUIRE(etcli::convert_duration("10M").error() == etcli::conversion_error{invalid, 2});
  REQUIRE(etcli::convert_duration("10 parsecs").error() == etcli::conversion_error{invalid, 3});
  REQUIRE(etcli::convert_duration("1h30m").error() == etcli::conversion_error{invalid, 2});
}

TEST_CASE("a duration beyond the type's range is out of range", "[validators][duration][error]") {
  using enum etcli::conversion_error_category;
  using std::chrono::nanoseconds;
  // The largest value, exactly, and one more.
  REQUIRE(*etcli::convert_duration("9223372036854775807ns") == nanoseconds::max());
  REQUIRE(etcli::convert_duration("9223372036854775808ns").error() == etcli::conversion_error{out_of_range, 21});
  REQUIRE(etcli::convert_duration("9223372036s").has_value());
  REQUIRE(etcli::convert_duration("9223372037s").error().category_ == out_of_range);
  REQUIRE(etcli::convert_duration("153722867m").has_value());
  REQUIRE(etcli::convert_duration("153722868m").error().category_ == out_of_range);
  REQUIRE(etcli::convert_duration("2562048h").error().category_ == out_of_range);
  REQUIRE(etcli::convert_duration("2562047h").has_value());
  // More digits than any integer holds.
  REQUIRE(etcli::convert_duration("99999999999999999999999999999999").error().category_ == out_of_range);
  REQUIRE(etcli::convert_duration("99999999999999999999999999999999 ms").error().category_ == out_of_range);
  // A syntax error is still invalid when the number is also too large.
  REQUIRE(etcli::convert_duration("99999999999999999999999999999999x").error().category_ == invalid);
  REQUIRE(etcli::convert_duration("99999999999999999999999999999999 1").error().category_ == invalid);
}

TEST_CASE("a duration kind converts to nanoseconds in a result", "[validators][duration][result]") {
  static_assert(std::same_as<etcli::value_result_type<etcli::value_kind::duration>, std::chrono::nanoseconds>);
  static_assert(std::same_as<etcli::option_result_type<tree, root_index, wait_index>, std::chrono::nanoseconds>);

  // Absent: the declared default, `10m`.
  tokens_of<1> const                      absent{"who"};
  auto const                              first = parsed<tree>(absent);
  etcli::result_storage<tree, root_index> storage{};
  auto const                              defaulted = etcli::result_from<tree, root_index>(first, storage);
  REQUIRE(defaulted.has_value());
  REQUIRE(std::get<wait_index>(*defaulted) == std::chrono::minutes{10});

  // Typed.
  tokens_of<3> const                      typed{"--wait", "500ms", "who"};
  auto const                              second = parsed<tree>(typed);
  etcli::result_storage<tree, root_index> typed_storage{};
  auto const                              result = etcli::result_from<tree, root_index>(second, typed_storage);
  REQUIRE(std::get<wait_index>(*result) == std::chrono::milliseconds{500});

  // A value that does not convert is the action error `conversion_failed`.
  tokens_of<3> const                      bad{"--wait", "5x", "who"};
  auto const                              third = parsed<tree>(bad);
  etcli::result_storage<tree, root_index> bad_storage{};
  auto const                              failed = etcli::result_from<tree, root_index>(third, bad_storage);
  REQUIRE_FALSE(failed.has_value());
  REQUIRE(failed.error().category_ == etcli::option_action_error_category::conversion_failed);
  REQUIRE(failed.error().conversion_.category_ == etcli::conversion_error_category::invalid);
}

TEST_CASE("a duration default is checked at compile time", "[validators][duration][validation]") {
  static constexpr auto make = [](std::string_view text) consteval {
    return etcli::cmd({
        .name_    = "tool",
        .summary_ = "Duration default",
        .options_ =
            etcli::options(etcli::opt({.long_name_ = "--wait", .value_ = etcli::value_kind::duration, .default_value_ = text})),
    });
  };
  static_assert(etcli::valid(make("10m")));
  static_assert(etcli::valid(make("500ms")));
  static_assert(etcli::valid(make("7")));
  static_assert(!etcli::coherent_defaults(make("1.5h")));
  static_assert(!etcli::coherent_defaults(make("10M")));
  static_assert(!etcli::coherent_defaults(make("9223372036854775808ns")));
  SUCCEED("compile-time only");
}

// --- the runner -------------------------------------------------------------

namespace {

template <std::size_t Capacity>
struct memory_writer {
  std::array<char, Capacity> buffer_{};
  std::size_t                size_{};

  constexpr auto operator()(std::string_view text) -> bool {
    if (text.size() > Capacity - size_) {
      return false;
    }
    for (char const character : text) {
      buffer_.at(size_++) = character;
    }
    return true;
  }

  constexpr auto flush() -> bool {
    return true;
  }

  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {buffer_.data(), size_};
  }
};

struct environment_variable {
  std::string_view name_{};
  std::string_view value_{};
};

template <std::size_t Count>
struct environment_of {
  std::array<environment_variable, Count> variables_{};

  constexpr auto operator()(std::string_view name) const -> std::optional<std::string_view> {
    for (auto const& variable : variables_) {
      if (variable.name_ == name) {
        return variable.value_;
      }
    }
    return std::nullopt;
  }
};

struct run_outcome {
  int         code_{};
  std::size_t handled_{};
  std::string out_{};
  std::string err_{};
};

template <std::size_t Count, typename Lookup>
auto run_tool(tokens_of<Count> const& tokens, Lookup const& lookup) -> run_outcome {
  run_outcome        outcome{};
  memory_writer<512> out{};
  memory_writer<512> err{};
  auto const         handler = [&outcome](etcli::invocation<tree, root_index> const&) -> etcli::handler_result {
    ++outcome.handled_;
    return {};
  };
  auto const                      table = etcli::handlers<tree>(etcli::on<"">(handler));
  etcli::environment_lookup const environment{lookup};
  outcome.code_ = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                             etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = environment});
  outcome.out_  = std::string{out.view()};
  outcome.err_  = std::string{err.view()};
  return outcome;
}

constexpr environment_of<0> no_environment{};

} // namespace

TEST_CASE("under run a rejected value is a usage error and calls no handler", "[validators][run]") {
  auto const outcome = run_tool(tokens_of<3>{"--port", "99999", "who"}, no_environment);
  REQUIRE(outcome.code_ == 2);
  REQUIRE(outcome.handled_ == 0);
  REQUIRE(outcome.out_.empty());
  REQUIRE(outcome.err_ == "error: invalid value '99999': must be at most 65535\n");

  auto const positional = run_tool(tokens_of<1>{"9lives"}, no_environment);
  REQUIRE(positional.code_ == 2);
  REQUIRE(positional.handled_ == 0);
  REQUIRE(positional.err_ == "error: invalid value '9lives': must start with a letter\n");

  auto const accepted_run = run_tool(tokens_of<3>{"--port", "443", "who"}, no_environment);
  REQUIRE(accepted_run.code_ == 0);
  REQUIRE(accepted_run.handled_ == 1);
  REQUIRE(accepted_run.err_.empty());
}

TEST_CASE("a value from the environment is validated as if typed", "[validators][run][environment]") {
  static constexpr environment_of<1> bad{{environment_variable{"TOOL_PORT", "99999"}}};
  auto const                         rejected = run_tool(tokens_of<1>{"who"}, bad);
  REQUIRE(rejected.code_ == 2);
  REQUIRE(rejected.handled_ == 0);
  REQUIRE(rejected.err_ == "error: invalid value '99999': must be at most 65535\n");

  static constexpr environment_of<1> good{{environment_variable{"TOOL_PORT", "8081"}}};
  auto const                         taken = run_tool(tokens_of<1>{"who"}, good);
  REQUIRE(taken.code_ == 0);
  REQUIRE(taken.handled_ == 1);

  // The command line wins over the variable, and is the value validated.
  auto const typed = run_tool(tokens_of<3>{"--port", "70", "who"}, bad);
  REQUIRE(typed.code_ == 0);

  // The error of an inserted value is not marked as an environment flag value.
  static constexpr environment_of<1>                                           env{{environment_variable{"TOOL_PORT", "99999"}}};
  etcli::environment_storage<tree, etcli::environment_argument_capacity<tree>> storage{};
  etcli::environment_lookup const                                              lookup{env};
  tokens_of<1> const                                                           tokens{"who"};
  auto const augmented = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
  REQUIRE(augmented.has_value());
  auto const state = etcli::parse<tree>(*augmented);
  REQUIRE(state.error().category() == etcli::parse_error_category::rejected_value);
  REQUIRE(state.error().token() == "99999");
  REQUIRE_FALSE(state.error().from_environment());
}

TEST_CASE("under run a duration that does not convert names its option", "[validators][duration][run]") {
  auto const outcome = run_tool(tokens_of<3>{"--wait", "5x", "who"}, no_environment);
  REQUIRE(outcome.code_ == 2);
  REQUIRE(outcome.handled_ == 0);
  REQUIRE(outcome.err_ == "error: invalid value for '--wait'\n");

  auto const fine = run_tool(tokens_of<3>{"--wait", "5m", "who"}, no_environment);
  REQUIRE(fine.code_ == 0);
  REQUIRE(fine.handled_ == 1);
}

// --- no allocation ----------------------------------------------------------

TEST_CASE("parsing and running with validators allocate nothing", "[validators][allocation]") {
  tokens_of<3> const    good{"--port", "443", "who"};
  tokens_of<3> const    bad{"--port", "99999", "who"};
  tokens_of<3> const    bad_positional{"--tag", "a", "9lives"};
  tokens_of<3> const    duration{"--wait", "5x", "who"};
  tokens_of<3> const    blank{"--wait", "3 s", "who"};
  memory_writer<512>    out{};
  memory_writer<512>    err{};
  std::array<char, 256> buffer{};
  std::size_t           handled = 0;
  auto const            handler = [&handled](etcli::invocation<tree, root_index> const&) -> etcli::handler_result {
    ++handled;
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"">(handler));

  etcli_test::allocation_forbidden  = true;
  auto const       accepted_state   = parsed<tree>(good);
  auto const       rejected_state   = parsed<tree>(bad);
  auto const       positional_state = parsed<tree>(bad_positional);
  auto const       blank_state      = parsed<tree>(blank);
  etcli::text_sink sink{buffer};
  etcli::render_parse_error(tree, rejected_state.error(), sink);
  etcli::text_sink tiny{std::span{buffer}.first(6)};
  etcli::render_parse_error(tree, positional_state.error(), tiny);
  auto const code_good = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(good),
                                    etcli::run_options{.stdout_ = out, .stderr_ = err});
  auto const code_bad =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(bad), etcli::run_options{.stdout_ = out, .stderr_ = err});
  auto const code_wait             = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(duration),
                                                etcli::run_options{.stdout_ = out, .stderr_ = err});
  etcli_test::allocation_forbidden = false;

  REQUIRE_FALSE(accepted_state.failed());
  REQUIRE(rejected_state.failed());
  REQUIRE(positional_state.failed());
  REQUIRE(blank_state.failed());
  REQUIRE(tiny.result().truncated_);
  REQUIRE(code_good == 0);
  REQUIRE(code_bad == 2);
  REQUIRE(code_wait == 2);
  REQUIRE(handled == 1);
}
