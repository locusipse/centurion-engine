#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

import std;
import etcli;

namespace etcli_test {

// External linkage so a sibling test translation unit (the parser-robustness
// boundary suite) can arm this same instrumented allocation guard around its
// own adversarial parses without duplicating the operator-new overrides.
bool allocation_forbidden = false;

} // namespace etcli_test

namespace {

using etcli_test::allocation_forbidden;

auto allocate(std::size_t size) -> void* {
  if (allocation_forbidden) {
    std::abort();
  }
  if (auto* memory = std::malloc(size)) {
    return memory;
  }
  throw std::bad_alloc{};
}

auto allocate(std::size_t size, std::align_val_t alignment) -> void* {
  if (allocation_forbidden) {
    std::abort();
  }
  auto const boundary = static_cast<std::size_t>(alignment);
  if (size > std::numeric_limits<std::size_t>::max() - (boundary - 1U)) {
    throw std::bad_alloc{};
  }
  auto const adjusted_size = ((size + boundary - 1U) / boundary) * boundary;
  if (auto* memory = std::aligned_alloc(boundary, adjusted_size)) {
    return memory;
  }
  throw std::bad_alloc{};
}

} // namespace

auto operator new(std::size_t size) -> void* {
  return allocate(size);
}

auto operator new[](std::size_t size) -> void* {
  return allocate(size);
}

auto operator new(std::size_t size, std::align_val_t alignment) -> void* {
  return allocate(size, alignment);
}

auto operator new[](std::size_t size, std::align_val_t alignment) -> void* {
  return allocate(size, alignment);
}

auto operator new(std::size_t size, std::nothrow_t const&) noexcept -> void* {
  try {
    return allocate(size);
  } catch (...) {
    return nullptr;
  }
}

auto operator new[](std::size_t size, std::nothrow_t const&) noexcept -> void* {
  return ::operator new(size, std::nothrow);
}

auto operator new(std::size_t size, std::align_val_t alignment, std::nothrow_t const&) noexcept -> void* {
  try {
    return allocate(size, alignment);
  } catch (...) {
    return nullptr;
  }
}

auto operator new[](std::size_t size, std::align_val_t alignment, std::nothrow_t const&) noexcept -> void* {
  return ::operator new(size, alignment, std::nothrow);
}

void operator delete(void* memory) noexcept {
  std::free(memory);
}

void operator delete[](void* memory) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::nothrow_t const&) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::nothrow_t const&) noexcept {
  std::free(memory);
}

void operator delete(void* memory, std::align_val_t, std::nothrow_t const&) noexcept {
  std::free(memory);
}

void operator delete[](void* memory, std::align_val_t, std::nothrow_t const&) noexcept {
  std::free(memory);
}

// ===========================================================================
// M2 exit-gate allocation matrix (slug: parser-no-allocation, ADR 0002).
//
// The roadmap M2 exit gate requires allocation instrumentation "covering every
// parser success and failure path". The cases below, together with the sibling
// boundary suite in parser_robustness_tests.cpp (which arms this same guard over
// every adversarial input), form a DELIBERATE, EXHAUSTIVE matrix over the whole
// parser surface rather than a set of representative spot checks. This block is
// the auditable checklist a reader uses to confirm the coverage is complete; each
// row names the guarded case(s) that discharge it.
//
// STAGES x {success, failure} — each parser stage is armed on both its success
// and its failure path:
//   * select_command        — success: "selecting a nested command"; failure
//                             (stopped_at_token / unknown command): the
//                             parse-error matrix and the composed-fold case.
//   * parse_options         — success: "parsing an option-heavy token stream";
//                             failure: the parse-error matrix (unknown long/short,
//                             missing value, unexpected value, capacity).
//   * parse_positionals     — success: "the full command-option-positional walk";
//                             failure: the parse-error matrix (missing required,
//                             too many, capacity).
//   * to_parse_error /      — both adapters: the parse-error matrix maps every
//     unknown_command_error   option and positional signal; the composed-fold case
//                             drives them THROUGH parse (not just directly).
//   * parse (composed)      — success: "the full compose into bounded parse state"
//                             and the advanced-tier profile case; failure: the
//                             composed-fold case.
//
// PARSE-ERROR CATEGORIES (all eleven of parse_error_category) each produced under
// the guard: none ("...compose...", empty-attached-value, and every success case);
// unknown_command, unknown_long_option, unknown_short_option, missing_option_value,
// unexpected_option_value, missing_required_positional, too_many_positionals,
// capacity_exceeded (the parse-error matrix, and re-driven through parse in the
// composed-fold case); missing_required_option and constraint_violated (the
// postcondition case, which also renders both diagnostics under the guard).
//
// The last two are not stage failures and have no adapter to exercise: they are
// checked after the stream is consumed, so they are reachable only through
// `parse`, which is how the postcondition case drives them.
//
// OPTION TOKEN FORMS each parsed under the guard: long flag (--verbose), long
// attached value (--output=out.bin), long empty attached value (--output=, the
// 5045 case), long separate value (--include hdr.h), short flag (-v), short
// attached value (-Iextra.h), boolean bundle (-vf), value bundle tail, and the
// `--` terminator — see "parsing an option-heavy token stream" and the dedicated
// empty-attached-value case.
//
// INHERITED OPTION RESOLUTION: "the full command-option-positional walk" and
// "the full compose" resolve an ancestor --config against a subcommand.
//
// POSITIONAL ARITIES: required, optional, and variadic slots — "the full
// command-option-positional walk" and "the full compose".
//
// Q804 CAPACITY TIERS, both axes, under the guard:
//   * Declaration tier — simple (default_capacities: every other case) AND
//     advanced (an explicit `capacities` profile via declaration_profile: the
//     advanced-tier case).
//   * Occurrence-store tier — default stores (the success cases) AND small
//     explicit stores at zero, exact capacity, and one-past capacity (the
//     zero-capacity case, parse-error matrix, and advanced-tier overflow).
//
// CAPACITY EDGES under the guard: zero-capacity option and positional stores accept
// zero occurrences and reject the first; separate exact-capacity parses prove that
// two-slot option and positional stores retain both occurrences and their values,
// while distinct one-past parses reject the third. Both overflow paths produce
// capacity_exceeded. Path-depth
// capacity is NOT a runtime path: an under-sized MaxDepth is rejected at compile
// time by the select_command static_assert, so it is discharged by the compile-fail
// gate, not by runtime allocation instrumentation.
//
// ACCESSOR READS (presence / count / value / path) are performed inside the armed
// region so the read surface is proven allocation-free too: "the full compose"
// reads option_present/option_value/option_count/positional_value/positional_count
// /path/leaf; "inspecting names and canonical paths" reads the path/name surface.
//
// GUARD INTEGRITY: "the allocation guard aborts an allocating parser region"
// proves in-suite that the same guard remains armed across a real parse call and
// traps an allocation before the region ends. Values are captured into locals
// before the guard is disarmed so the allocating Catch2 REQUIRE machinery never
// trips it.
// ===========================================================================

TEST_CASE("the allocation guard aborts an allocating parser region", "[allocation][parser][guard-integrity]") {
  static constexpr auto tree      = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Allocation-guard integrity tree",
  });
  char const*           raw[]     = {"tool"};
  auto const            arguments = etcli::borrowed_arguments::from_process(1, raw);

  auto const child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    allocation_forbidden = true;
    etcli::argument_cursor cursor{arguments};
    auto const             state = etcli::parse<tree>(cursor);
    if (state.failed()) {
      ::_exit(2);
    }
    (void)::operator new(1);
    ::_exit(3);
  }

  int        status = 0;
  auto const waited = ::waitpid(child, &status, 0);
  REQUIRE(waited == child);
  REQUIRE(WIFSIGNALED(status));
  REQUIRE(WTERMSIG(status) == SIGABRT);
}

TEST_CASE("reading static module metadata does not allocate", "[allocation]") {
  allocation_forbidden = true;
  auto const observed  = etcli::version();
  allocation_forbidden = false;
  REQUIRE(observed == "0.1.0");
}

TEST_CASE("built-in conversion paths do not allocate", "[allocation][conversion]") {
  static constexpr auto choices = etcli::choice_completion("json", "text");

  allocation_forbidden        = true;
  auto const boolean          = etcli::convert_boolean("true");
  auto const signed_integer   = etcli::convert_signed_integer("-42");
  auto const unsigned_integer = etcli::convert_unsigned_integer("42");
  auto const floating         = etcli::convert_floating("1.25");
  auto const text             = etcli::convert_text("borrowed");
  auto const choice           = etcli::convert_choice("text", choices);
  auto const invalid          = etcli::convert_signed_integer("12x");
  auto const out_of_range     = etcli::convert_unsigned_integer("999999999999999999999999");
  auto const non_finite       = etcli::convert_floating("nan");
  auto const unknown_choice   = etcli::convert_choice("xml", choices);
  allocation_forbidden        = false;

  REQUIRE((boolean == true));
  REQUIRE((signed_integer == -42));
  REQUIRE((unsigned_integer == 42));
  REQUIRE((floating == 1.25));
  REQUIRE(text == "borrowed");
  REQUIRE((choice == etcli::choice_value{1}));
  REQUIRE(invalid.error().category_ == etcli::conversion_error_category::invalid);
  REQUIRE(out_of_range.error().category_ == etcli::conversion_error_category::out_of_range);
  REQUIRE(non_finite.error().category_ == etcli::conversion_error_category::non_finite);
  REQUIRE(unknown_choice.error().category_ == etcli::conversion_error_category::unknown_choice);
}

TEST_CASE("custom conversion success and failure do not allocate", "[allocation][conversion][custom]") {
  struct prefixed_text_parser {
    using value_type = std::string_view;

    constexpr auto operator()(std::string_view input) const noexcept -> std::expected<value_type, etcli::conversion_error> {
      if (!input.starts_with('@')) {
        return std::unexpected(etcli::conversion_error{etcli::conversion_error_category::invalid, 0});
      }
      return input.substr(1);
    }
  };
  static_assert(etcli::value_parser<prefixed_text_parser>);
  constexpr prefixed_text_parser parser;

  allocation_forbidden = true;
  auto const converted = etcli::convert_custom(parser, "@borrowed");
  auto const failed    = etcli::convert_custom(parser, "borrowed");
  allocation_forbidden = false;

  REQUIRE((converted == "borrowed"));
  REQUIRE(failed.error() == etcli::conversion_error{etcli::conversion_error_category::invalid, 0});
}

TEST_CASE("constructing and inspecting a typed command result does not allocate", "[allocation][typed-result]") {
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard typed-result tree",
      .positionals_ = etcli::positionals(etcli::pos({.name_ = "count", .value_ = etcli::value_kind::unsigned_integer}),
                                         etcli::pos({.name_ = "target", .value_ = etcli::value_kind::text})),
  });
  using result_type          = etcli::command_result<tree, 0>;
  char target[]              = "alpha";

  allocation_forbidden = true;
  result_type const result{7, std::string_view{target}};
  auto const        count    = std::get<0>(result);
  auto const        borrowed = std::get<1>(result);
  auto const        identity = borrowed.data();
  allocation_forbidden       = false;

  REQUIRE(count == 7);
  REQUIRE(borrowed == "alpha");
  REQUIRE(identity == target);
}

TEST_CASE("option action success and failure paths do not allocate", "[allocation][option-actions]") {
  static constexpr auto tree            = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Allocation-guard action tree",
      .options_ = etcli::options(
          etcli::opt(
              {.long_name_ = "--number", .value_ = etcli::value_kind::signed_integer, .action_ = etcli::option_action::set}),
          etcli::opt({.long_name_ = "--include", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::append}),
          etcli::opt({.long_name_  = "--verbose",
                      .short_name_ = 'v',
                      .value_      = etcli::value_kind::boolean,
                      .action_     = etcli::option_action::count}),
          etcli::opt({.long_name_ = "--color",
                      .value_     = etcli::value_kind::boolean,
                      .action_    = etcli::option_action::set_true,
                      .negatable_ = true}),
          etcli::opt({.long_name_ = "--cache", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_false}),
          etcli::opt(
              {.long_name_ = "--item", .value_ = etcli::value_kind::signed_integer, .action_ = etcli::option_action::append}),
          etcli::opt({.long_name_ = "--switch", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set})),
  });
  char                  first_include[] = "alpha";
  char const* success_raw[] = {"tool",       "--number", "7",      "--include", first_include, "--include", "beta",         "-vv",
                               "--no-color", "--cache",  "--item", "1",         "--item",      "2",         "--switch=true"};
  char const* failure_raw[] = {"tool", "--number", "bad", "--item", "7", "--item", "bad", "--switch=BAD"};
  auto const  success_arguments = etcli::borrowed_arguments::from_process(15, success_raw);
  auto const  failure_arguments = etcli::borrowed_arguments::from_process(8, failure_raw);
  std::array<std::string_view, 2>           exact_storage{};
  std::array<std::string_view, 1>           short_storage{};
  std::array<std::int64_t, 2>               conversion_storage{41, 42};
  std::array<etcli::option_occurrence, 256> count_overflow_occurrences{};
  for (std::size_t index = 0; index < count_overflow_occurrences.size(); ++index) {
    count_overflow_occurrences[index] = etcli::option_occurrence{.command_index_ = 0, .option_index_ = 2, .token_index_ = index};
  }
  std::uint8_t narrow_count = 17;

  allocation_forbidden     = true;
  auto const success_state = etcli::parse<tree>(success_arguments);
  auto const failure_state = etcli::parse<tree>(failure_arguments);
  auto const set           = etcli::apply_option_action<tree, 0, 0>(success_state.options().occurrences());
  auto const appended      = etcli::apply_option_action<tree, 0, 1>(success_state.options().occurrences(), exact_storage);
  auto const counted       = etcli::apply_option_action<tree, 0, 2>(success_state.options().occurrences(), narrow_count);
  auto const set_true      = etcli::apply_option_action<tree, 0, 3>(success_state.options().occurrences());
  auto const set_false     = etcli::apply_option_action<tree, 0, 4>(success_state.options().occurrences());
  auto const conversion_failure =
      etcli::apply_option_action<tree, 0, 5>(failure_state.options().occurrences(), conversion_storage);
  auto const capacity_failure  = etcli::apply_option_action<tree, 0, 1>(success_state.options().occurrences(), short_storage);
  auto const explicit_boolean  = etcli::apply_option_action<tree, 0, 6>(success_state.options().occurrences());
  auto const malformed_boolean = etcli::apply_option_action<tree, 0, 6>(failure_state.options().occurrences());
  auto const counter_overflow  = etcli::apply_option_action<tree, 0, 2>(count_overflow_occurrences, narrow_count);

  auto const success_failed             = success_state.failed();
  auto const failure_failed             = failure_state.failed();
  auto const set_present                = set->present();
  auto const set_count                  = set->count();
  auto const set_value                  = set->value();
  auto const appended_count             = appended->count();
  auto const appended_size              = appended->values().size();
  auto const appended_first             = appended->values()[0];
  auto const appended_second            = appended->values()[1];
  auto const appended_owner             = appended_first.data();
  auto const count_value                = counted->count();
  auto const true_value                 = set_true->value();
  auto const true_present               = set_true->present();
  auto const false_value                = set_false->value();
  auto const false_present              = set_false->present();
  auto const explicit_boolean_value     = explicit_boolean->value();
  auto const malformed_boolean_category = malformed_boolean.error().category_;
  auto const counter_overflow_category  = counter_overflow.error().category_;
  auto const counter_overflow_limit     = counter_overflow.error().counter_limit_;
  auto const conversion_category        = conversion_failure.error().category_;
  auto const conversion_detail          = conversion_failure.error().conversion_.category_;
  auto const conversion_matched         = conversion_failure.error().matched_count_;
  auto const conversion_written         = conversion_failure.error().written_count_;
  auto const conversion_required        = conversion_failure.error().required_capacity_;
  auto const conversion_available       = conversion_failure.error().available_capacity_;
  auto const conversion_first           = conversion_storage[0];
  auto const conversion_second          = conversion_storage[1];
  auto const capacity_category          = capacity_failure.error().category_;
  auto const capacity_matched           = capacity_failure.error().matched_count_;
  auto const capacity_written           = capacity_failure.error().written_count_;
  auto const capacity_required          = capacity_failure.error().required_capacity_;
  auto const capacity_available         = capacity_failure.error().available_capacity_;
  auto const capacity_unchanged         = short_storage[0];
  allocation_forbidden                  = false;

  REQUIRE_FALSE(success_failed);
  REQUIRE_FALSE(failure_failed);
  REQUIRE(set_present);
  REQUIRE(set_count == 1);
  REQUIRE(set_value == 7);
  REQUIRE(appended_count == 2);
  REQUIRE(appended_size == 2);
  REQUIRE(appended_first == "alpha");
  REQUIRE(appended_second == "beta");
  REQUIRE(appended_owner == first_include);
  REQUIRE(count_value == 2);
  REQUIRE(narrow_count == 2);
  REQUIRE_FALSE(true_value);
  REQUIRE(true_present);
  REQUIRE_FALSE(false_value);
  REQUIRE(false_present);
  REQUIRE(explicit_boolean_value);
  REQUIRE(malformed_boolean_category == etcli::option_action_error_category::conversion_failed);
  REQUIRE(counter_overflow_category == etcli::option_action_error_category::counter_overflow);
  REQUIRE(counter_overflow_limit == 255);
  REQUIRE(conversion_category == etcli::option_action_error_category::conversion_failed);
  REQUIRE(conversion_detail == etcli::conversion_error_category::invalid);
  REQUIRE(conversion_matched == 2);
  REQUIRE(conversion_written == 1);
  REQUIRE(conversion_required == 2);
  REQUIRE(conversion_available == 2);
  REQUIRE(conversion_first == 7);
  REQUIRE(conversion_second == 42);
  REQUIRE(capacity_category == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(capacity_matched == 2);
  REQUIRE(capacity_written == 0);
  REQUIRE(capacity_required == 2);
  REQUIRE(capacity_available == 1);
  REQUIRE(capacity_unchanged.empty());
}

TEST_CASE("applying defaults and building a typed result from a parse does not allocate",
          "[allocation][typed-result][defaults]") {
  static constexpr auto tree = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Allocation-guard result tree",
      .options_ = etcli::options(
          etcli::opt({.long_name_     = "--level",
                      .value_         = etcli::value_kind::signed_integer,
                      .action_        = etcli::option_action::set,
                      .default_value_ = "3"}),
          etcli::opt({.long_name_ = "--tag", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::append}),
          etcli::opt({.long_name_  = "--verbose",
                      .short_name_ = 'v',
                      .value_      = etcli::value_kind::boolean,
                      .action_     = etcli::option_action::count}),
          etcli::opt({.long_name_     = "--color",
                      .value_         = etcli::value_kind::boolean,
                      .action_        = etcli::option_action::set_true,
                      .negatable_     = true,
                      .default_value_ = "true"}),
          etcli::opt({.long_name_     = "--ratio",
                      .value_         = etcli::value_kind::floating,
                      .action_        = etcli::option_action::set,
                      .default_value_ = "0.5"})),
      .positionals_ = etcli::positionals(
          etcli::pos({.name_ = "delta", .description_ = "Offset", .value_ = etcli::value_kind::signed_integer}),
          etcli::pos({.name_ = "mode", .required_ = false, .default_value_ = "fast"}),
          etcli::pos({.name_ = "files", .required_ = false, .maximum_count_ = 3})),
  });
  static_assert(etcli::valid(tree));

  char const*                       success_raw[] = {"tool", "--tag", "a", "-vv", "--no-color", "12", "slow", "x", "y"};
  char const*                       failure_raw[] = {"tool", "bad"};
  auto const                        success_args  = etcli::borrowed_arguments::from_process(9, success_raw);
  auto const                        failure_args  = etcli::borrowed_arguments::from_process(2, failure_raw);
  etcli::result_storage<tree, 0>    storage{};
  etcli::result_storage<tree, 0, 0> small{};
  std::array<char, 256>             page{};
  std::array<std::string_view, 1>   default_storage{};

  allocation_forbidden             = true;
  auto const       success         = etcli::parse<tree>(success_args);
  auto const       failure         = etcli::parse<tree>(failure_args);
  auto const       result          = etcli::result_from<tree, 0>(success, storage);
  auto const       bad_positional  = etcli::result_from<tree, 0>(failure, storage);
  auto const       too_small       = etcli::result_from<tree, 0>(success, small);
  auto const       applied_default = etcli::apply_positional<tree, 0, 1>(failure.positionals().occurrences());
  auto const       variadic        = etcli::apply_positional<tree, 0, 2>(success.positionals().occurrences(), default_storage);
  etcli::text_sink sink{page};
  etcli::render_help(tree, 0, sink);
  auto const level        = std::get<0>(*result);
  auto const tags         = std::get<1>(*result).size();
  auto const verbose      = std::get<2>(*result);
  auto const color        = std::get<3>(*result);
  auto const ratio        = std::get<4>(*result);
  auto const delta        = std::get<5>(*result);
  auto const mode         = std::get<6>(*result);
  auto const files        = std::get<7>(*result).size();
  auto const bad_category = bad_positional.error().category_;
  auto const bad_token    = bad_positional.error().token_index_;
  auto const small_cat    = too_small.error().category_;
  auto const default_mode = applied_default->value();
  auto const capacity_cat = variadic.error().category_;
  auto const help_size    = sink.view().size();
  allocation_forbidden    = false;

  REQUIRE(level == 3);
  REQUIRE(tags == 1);
  REQUIRE(verbose == 2);
  REQUIRE_FALSE(color);
  REQUIRE(ratio == 0.5);
  REQUIRE(delta == 12);
  REQUIRE(mode == "slow");
  REQUIRE(files == 2);
  REQUIRE(bad_category == etcli::option_action_error_category::conversion_failed);
  REQUIRE(bad_token == 0);
  REQUIRE(small_cat == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(default_mode == "fast");
  REQUIRE(capacity_cat == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(help_size > 0);
}

TEST_CASE("adapting and iterating borrowed argv does not allocate", "[allocation][input]") {
  // A representative process argument block, owned by the caller (this frame).
  char const* raw[] = {"tool", "config", "set", "--force", "value"};

  allocation_forbidden = true;
  auto const arguments = etcli::borrowed_arguments::from_process(5, raw);
  auto const program   = arguments.program_name();
  auto const count     = arguments.size();

  etcli::argument_cursor cursor{arguments};
  std::size_t            observed     = 0;
  std::size_t            total_length = 0;
  while (!cursor.exhausted()) {
    auto const token = cursor.peek();
    total_length += token.size();
    (void)cursor.advance();
    ++observed;
  }
  auto const tail      = cursor.remaining_view();
  allocation_forbidden = false;

  REQUIRE(program == "tool");
  REQUIRE(count == 4);
  REQUIRE(observed == 4);
  REQUIRE(total_length == std::string_view{"configset--forcevalue"}.size());
  REQUIRE(tail.empty());
}

TEST_CASE("selecting a nested command does not allocate", "[allocation][parser]") {
  // A representative nested tree, frozen as a compile-time value and threaded as
  // a non-type template parameter into selection.
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Allocation-guard selection tree",
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_        = "remote",
          .summary_     = "Manage remotes",
          .aliases_     = etcli::command_aliases("rmt"),
          .subcommands_ = etcli::subcommands(etcli::cmd({
              .name_    = "add",
              .summary_ = "Add a remote",
          })),
      })),
  });

  // Caller-owned argv storage; the tokens select tool -> remote -> add by alias.
  char const* raw[]     = {"tool", "rmt", "add", "--force"};
  auto const  arguments = etcli::borrowed_arguments::from_process(4, raw);

  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto const             outcome      = etcli::select_command<tree>(cursor);
  auto const             index        = outcome.index();
  auto const             depth        = outcome.depth();
  auto const             leaf         = outcome.path().leaf().view();
  auto const             stopped      = outcome.stopped_at_token();
  auto const             cursor_index = cursor.index();
  allocation_forbidden                = false;

  REQUIRE(index == 2);
  REQUIRE(depth == 2);
  REQUIRE(leaf == "add");
  REQUIRE(stopped); // stopped at the trailing "--force"
  // argv[0] "tool" is the program name; the three tokens are rmt, add, --force,
  // so after consuming rmt and add the cursor rests on --force at index 2.
  REQUIRE(cursor_index == 2);
}

TEST_CASE("parsing an option-heavy token stream does not allocate", "[allocation][parser][options]") {
  // A single command whose local options cover every option token form the
  // grammar recognizes: a long flag, a long attached value, a long separate
  // value, short flags, a short attached value, a boolean bundle, and a bundle
  // whose trailing value-taking option absorbs the remainder.
  static constexpr auto tree = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Guard option-grammar tree",
      .options_ = etcli::options(etcli::opt({.long_name_  = "--verbose",
                                             .short_name_ = 'v',
                                             .value_      = etcli::value_kind::boolean,
                                             .action_     = etcli::option_action::set_true}),
                                 etcli::opt({.long_name_  = "--output",
                                             .short_name_ = 'o',
                                             .value_      = etcli::value_kind::text,
                                             .action_     = etcli::option_action::set}),
                                 etcli::opt({.long_name_  = "--force",
                                             .short_name_ = 'f',
                                             .value_      = etcli::value_kind::boolean,
                                             .action_     = etcli::option_action::set_true}),
                                 etcli::opt({.long_name_  = "--include",
                                             .short_name_ = 'I',
                                             .value_      = etcli::value_kind::text,
                                             .action_     = etcli::option_action::append})),
  });

  // Caller-owned argv storage exercising long=value, long value, -s, -svalue, a
  // boolean bundle, a value-bundle, and the `--` tail all at once.
  char const* raw[]     = {"tool", "--output=out.bin", "--include", "hdr.h",     "-vf", "-Iextra.h",
                           "-o",   "late.bin",         "--",        "positional"};
  auto const  arguments = etcli::borrowed_arguments::from_process(10, raw);

  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto const             parsed       = etcli::parse_options<tree>(0, cursor);
  auto const             count        = parsed.size();
  auto const             first_value  = parsed[0].value();
  auto const             terminated   = parsed.terminated();
  auto const             errored      = parsed.has_error();
  auto const             cursor_index = cursor.index();
  auto const             tail         = cursor.remaining_view();
  auto const             tail_size    = tail.size();
  allocation_forbidden                = false;

  // --output=out.bin, --include hdr.h, -v, -f, -Iextra.h, -o late.bin = 6.
  REQUIRE(count == 6);
  REQUIRE(first_value == "out.bin");
  REQUIRE_FALSE(errored);
  REQUIRE(terminated);
  REQUIRE(cursor_index == 8); // left at the single post-`--` positional
  REQUIRE(tail_size == 1);
}

TEST_CASE("the full command-option-positional walk does not allocate", "[allocation][parser][positionals][inherited]") {
  // A nested tree with an inherited root option and a subcommand carrying
  // required, optional, and variadic positionals. The guarded section runs the
  // whole grammar walk — selection, inherited option parsing, and positional
  // assignment — over one caller-owned cursor.
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard positional tree",
      .options_     = etcli::options(etcli::opt({.long_name_  = "--config",
                                                 .short_name_ = 'c',
                                                 .value_      = etcli::value_kind::text,
                                                 .action_     = etcli::option_action::set})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_        = "copy",
          .summary_     = "Copy files",
          .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                     .short_name_ = 'f',
                                                     .value_      = etcli::value_kind::boolean,
                                                     .action_     = etcli::option_action::set_true})),
          .positionals_ = etcli::positionals(
              etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
              etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text, .required_ = false}),
              etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
      })),
  });

  // Caller-owned argv: select copy, use the inherited --config and the local -f,
  // then assign required/optional/variadic positionals.
  char const* raw[]     = {"tool", "copy", "--config", "cfg.ini", "-f", "in.txt", "out.txt", "extra1.txt", "extra2.txt"};
  auto const  arguments = etcli::borrowed_arguments::from_process(9, raw);

  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto const             selection         = etcli::select_command<tree>(cursor);
  auto const             options           = etcli::parse_options<tree>(selection.index(), cursor);
  auto const             option_count      = options.size();
  auto const             inherited_command = options[0].command_index();
  auto const             positionals       = etcli::parse_positionals<tree>(selection.index(), cursor);
  auto const             positional_count  = positionals.size();
  auto const             errored           = options.has_error() || positionals.has_error();
  auto const             exhausted         = cursor.exhausted();
  allocation_forbidden                     = false;

  REQUIRE(selection.index() == 1);
  REQUIRE(option_count == 2);      // --config (inherited) and -f (local)
  REQUIRE(inherited_command == 0); // --config resolved on the root
  REQUIRE(positional_count == 4);  // source, dest, and two variadic extras
  REQUIRE_FALSE(errored);
  REQUIRE(exhausted);
}

TEST_CASE("required-option and constraint postconditions do not allocate",
          "[allocation][parser][parse-state][required][constraints]") {
  // The two postcondition walks are the only parse work that runs after the
  // token stream is exhausted, and both scan the occurrence store against the
  // declaration over the command's whole ancestry. Neither may reach for
  // scratch storage to do it: the ancestry walk is a bounded index cursor and
  // the member lookup is a nested scan over fixed-capacity arrays.
  //
  // Both the failing and the satisfied path are exercised, because building the
  // failure is where a `std::string` for the option or group name would be the
  // natural mistake — and the rendered diagnostic goes into caller storage here
  // too, so the whole detect-then-report round trip is inside the guard.
  static constexpr auto tree = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Guard postcondition tree",
      .options_ = etcli::options(
          etcli::opt({.long_name_ = "--config",
                      .value_     = etcli::value_kind::text,
                      .action_    = etcli::option_action::set,
                      .required_  = true}),
          etcli::opt({.long_name_ = "--json", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true}),
          etcli::opt({.long_name_ = "--text", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
      .constraints_ = etcli::constraints(etcli::constraint({.kind_    = etcli::constraint_kind::mutual_exclusion,
                                                            .name_    = "format",
                                                            .members_ = etcli::members("--json", "--text")})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_    = "run",
          .summary_ = "Run it",
      })),
  });

  char const* missing_raw[]  = {"tool", "run"};
  char const* conflict_raw[] = {"tool", "--config", "c", "--json", "--text"};
  char const* clean_raw[]    = {"tool", "--config", "c", "--json"};

  auto const missing_arguments  = etcli::borrowed_arguments::from_process(2, missing_raw);
  auto const conflict_arguments = etcli::borrowed_arguments::from_process(5, conflict_raw);
  auto const clean_arguments    = etcli::borrowed_arguments::from_process(4, clean_raw);

  std::array<char, 128> message{};

  allocation_forbidden = true;
  // A required option omitted at a subcommand: the ancestry walk finds the
  // root's declaration.
  auto const missing          = etcli::parse<tree>(missing_arguments);
  auto const missing_category = missing.error().category();
  auto const missing_command  = missing.error().command_index();
  auto const missing_option   = missing.error().option_index();

  // Two members of a mutual-exclusion group present.
  auto const conflict          = etcli::parse<tree>(conflict_arguments);
  auto const conflict_category = conflict.error().category();
  auto const conflict_group    = conflict.error().constraint_index();

  // Both postconditions satisfied.
  auto const clean        = etcli::parse<tree>(clean_arguments);
  auto const clean_failed = clean.failed();

  // Rendering both new diagnostics into caller-owned storage.
  etcli::text_sink required_sink{message};
  auto const       required_render = etcli::render_parse_error(tree, missing.error(), required_sink);
  etcli::text_sink constraint_sink{message};
  auto const       constraint_render = etcli::render_parse_error(tree, conflict.error(), constraint_sink);
  allocation_forbidden               = false;

  REQUIRE(missing_category == etcli::parse_error_category::missing_required_option);
  REQUIRE(missing_command == 0); // declared on the root, owed at the subcommand
  REQUIRE(missing_option == 0);
  REQUIRE(conflict_category == etcli::parse_error_category::constraint_violated);
  REQUIRE(conflict_group == 0);
  REQUIRE_FALSE(clean_failed);
  REQUIRE(required_render.required_ > 0);
  REQUIRE_FALSE(required_render.truncated_);
  REQUIRE(constraint_render.required_ > 0);
  REQUIRE_FALSE(constraint_render.truncated_);
}

TEST_CASE("mapping every parse-error category does not allocate", "[allocation][parser][parse-errors]") {
  // A tree spanning the whole Milestone-2 grammar surface: an inherited root
  // value option and a subcommand with local flag/value options and
  // required/optional/variadic positionals.
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard parse-error tree",
      .options_     = etcli::options(etcli::opt({.long_name_  = "--config",
                                                 .short_name_ = 'c',
                                                 .value_      = etcli::value_kind::text,
                                                 .action_     = etcli::option_action::set})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_        = "copy",
          .summary_     = "Copy files",
          .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                     .short_name_ = 'f',
                                                     .value_      = etcli::value_kind::boolean,
                                                     .action_     = etcli::option_action::set_true}),
                                         etcli::opt({.long_name_  = "--output",
                                                     .short_name_ = 'o',
                                                     .value_      = etcli::value_kind::text,
                                                     .action_     = etcli::option_action::set})),
          .positionals_ = etcli::positionals(
              etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
              etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text, .required_ = true}),
              etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
      })),
  });

  // Caller-owned argv storage for one malformed input per category. Declared
  // before the guard is armed so their adaptation is the only borrowing done.
  char const* unknown_command_raw[]     = {"tool", "bogus"};
  char const* unknown_long_raw[]        = {"tool", "copy", "--nope"};
  char const* unknown_short_raw[]       = {"tool", "copy", "-x"};
  char const* missing_value_raw[]       = {"tool", "copy", "--config"};
  char const* unexpected_value_raw[]    = {"tool", "copy", "--force=on"};
  char const* option_capacity_raw[]     = {"tool", "copy", "-f", "-o", "out"};
  char const* missing_required_raw[]    = {"tool", "copy", "in.txt"};
  char const* too_many_raw[]            = {"tool", "copy", "a", "b", "c", "d", "e", "f"};
  char const* positional_capacity_raw[] = {"tool", "copy", "a", "b"};

  allocation_forbidden = true;

  auto selection_category = [](int argc, char const* const* argv) {
    auto const             arguments = etcli::borrowed_arguments::from_process(argc, argv);
    etcli::argument_cursor cursor{arguments};
    auto const             selection = etcli::select_command<tree>(cursor);
    return etcli::unknown_command_error(selection, cursor).category();
  };

  auto option_category = [](int argc, char const* const* argv, std::size_t max) {
    auto const             arguments = etcli::borrowed_arguments::from_process(argc, argv);
    etcli::argument_cursor cursor{arguments};
    auto const             selection = etcli::select_command<tree>(cursor);
    // A one-slot store is requested through the small-capacity specialization; the
    // default store is used otherwise. Both are fixed-size and heap-free.
    if (max == 1) {
      auto const options = etcli::parse_options<tree, 1>(selection.index(), cursor);
      return etcli::to_parse_error(options.error(), selection.index()).category();
    }
    auto const options = etcli::parse_options<tree>(selection.index(), cursor);
    return etcli::to_parse_error(options.error(), selection.index()).category();
  };

  auto positional_category = [](int argc, char const* const* argv, std::size_t max) {
    auto const             arguments = etcli::borrowed_arguments::from_process(argc, argv);
    etcli::argument_cursor cursor{arguments};
    auto const             selection = etcli::select_command<tree>(cursor);
    if (max == 1) {
      auto const positionals = etcli::parse_positionals<tree, 1>(selection.index(), cursor);
      return etcli::to_parse_error(positionals.error(), selection.index()).category();
    }
    auto const positionals = etcli::parse_positionals<tree>(selection.index(), cursor);
    return etcli::to_parse_error(positionals.error(), selection.index()).category();
  };

  auto const unknown_command     = selection_category(2, unknown_command_raw);
  auto const unknown_long        = option_category(3, unknown_long_raw, 0);
  auto const unknown_short       = option_category(3, unknown_short_raw, 0);
  auto const missing_value       = option_category(3, missing_value_raw, 0);
  auto const unexpected_value    = option_category(4, unexpected_value_raw, 0);
  auto const option_capacity     = option_category(5, option_capacity_raw, 1);
  auto const missing_required    = positional_category(3, missing_required_raw, 0);
  auto const too_many            = positional_category(8, too_many_raw, 0);
  auto const positional_capacity = positional_category(4, positional_capacity_raw, 1);

  allocation_forbidden = false;

  REQUIRE(unknown_command == etcli::parse_error_category::unknown_command);
  REQUIRE(unknown_long == etcli::parse_error_category::unknown_long_option);
  REQUIRE(unknown_short == etcli::parse_error_category::unknown_short_option);
  REQUIRE(missing_value == etcli::parse_error_category::missing_option_value);
  REQUIRE(unexpected_value == etcli::parse_error_category::unexpected_option_value);
  REQUIRE(option_capacity == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(missing_required == etcli::parse_error_category::missing_required_positional);
  REQUIRE(too_many == etcli::parse_error_category::too_many_positionals);
  REQUIRE(positional_capacity == etcli::parse_error_category::capacity_exceeded);
}

TEST_CASE("the full compose into bounded parse state does not allocate", "[allocation][parser][parse-state]") {
  // A nested tree with an inherited root option and a subcommand carrying a local
  // flag, a repeatable value option, and required/variadic positionals. The
  // guarded section runs the ENTIRE compose — selection, inherited and local
  // option parsing, and positional assignment — over one caller-owned cursor and
  // reads presence, counts, values, the matched command, and the error.
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard parse-state tree",
      .options_     = etcli::options(etcli::opt({.long_name_  = "--config",
                                                 .short_name_ = 'c',
                                                 .value_      = etcli::value_kind::text,
                                                 .action_     = etcli::option_action::set})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_        = "copy",
          .summary_     = "Copy files",
          .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                     .short_name_ = 'f',
                                                     .value_      = etcli::value_kind::boolean,
                                                     .action_     = etcli::option_action::set_true}),
                                         etcli::opt({.long_name_  = "--include",
                                                     .short_name_ = 'I',
                                                     .value_      = etcli::value_kind::text,
                                                     .action_     = etcli::option_action::append})),
          .positionals_ = etcli::positionals(
              etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
              etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
      })),
  });

  // Caller-owned argv: select copy, use the inherited --config, the local -f, a
  // repeated -I, a `--` terminator, then the required and variadic positionals.
  char const* raw[]     = {"tool", "copy", "--config", "cfg.ini", "-f", "-I", "a.h", "-I", "b.h", "--", "src.txt", "e1", "e2"};
  auto const  arguments = etcli::borrowed_arguments::from_process(13, raw);

  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto const             state          = etcli::parse<tree>(cursor);
  auto const             command        = state.command_index();
  auto const             leaf           = state.path().leaf().view();
  auto const             config_present = state.option_present(0, 0);
  auto const             config_value   = state.option_value(0, 0);
  auto const             include_count  = state.option_count(1, 1);
  auto const             source_value   = state.positional_value(0);
  auto const             extra_count    = state.positional_count(1);
  auto const             terminated     = state.terminated();
  auto const             errored        = state.failed();
  allocation_forbidden                  = false;

  REQUIRE(command == 1);
  REQUIRE(leaf == "copy");
  REQUIRE(config_present);
  REQUIRE(config_value == "cfg.ini");
  REQUIRE(include_count == 2); // -I a.h, -I b.h
  REQUIRE(source_value == "src.txt");
  REQUIRE(extra_count == 2); // e1 before `--`, e2 after it
  REQUIRE(terminated);
  REQUIRE_FALSE(errored);
}

TEST_CASE("inspecting names and canonical paths does not allocate", "[allocation][name]") {
  static constexpr std::array<etcli::path_node<>, 3> layout{{
      {.name_ = "tool", .parent_ = etcli::npos},
      {.name_ = "config", .parent_ = 0},
      {.name_ = "set", .parent_ = 1},
  }};
  // The path and its depth are derived at compile time; the runtime, guarded
  // section only inspects the resulting constant-evaluated data.
  static constexpr auto                  path  = etcli::derive_path(layout, 2);
  static constexpr auto                  depth = etcli::depth_of(layout, 2);
  static constexpr etcli::fixed_string<> name{"deploy"};

  allocation_forbidden     = true;
  auto const grammar_ok    = etcli::is_command_name(name);
  auto const long_ok       = etcli::is_long_option_name(std::string_view{"--verbose"});
  auto const completion_ok = etcli::is_completion_provider(std::string_view{"files"});
  auto const leaf          = path.leaf().view();
  auto const path_depth    = path.size();
  allocation_forbidden     = false;

  REQUIRE(grammar_ok);
  REQUIRE(long_ok);
  REQUIRE(completion_ok);
  REQUIRE(depth == 2);
  REQUIRE(leaf == "set");
  REQUIRE(path_depth == 3);
}

TEST_CASE("an empty attached option value (`--output=`) parses allocation-free", "[allocation][parser][options]") {
  // Task 5045 (flagged missing by the 4919 review): the empty attached-value form
  // `--name=` is a distinct grammar shape from a flag and from a valued option — it
  // records a present occurrence whose value view is empty yet whose has_value is
  // true. Arm the guard over the whole composed parse of that shape and read the
  // occurrence back, so the empty-attached-value path is proven heap-free end to
  // end, closing the one option token form the guarded matrix previously omitted.
  static constexpr auto tree = etcli::cmd({
      .name_    = "tool",
      .summary_ = "Guard empty-value tree",
      .options_ = etcli::options(etcli::opt({.long_name_  = "--output",
                                             .short_name_ = 'o',
                                             .value_      = etcli::value_kind::text,
                                             .action_     = etcli::option_action::set})),
  });

  // Caller-owned argv: the sole option is spelled with an empty attached value.
  char const* raw[]     = {"tool", "--output="};
  auto const  arguments = etcli::borrowed_arguments::from_process(2, raw);

  allocation_forbidden = true;
  etcli::argument_cursor cursor{arguments};
  auto const             state       = etcli::parse<tree>(cursor);
  auto const             present     = state.option_present(0, 0);
  auto const             count       = state.option_count(0, 0);
  auto const             value       = state.option_value(0, 0);
  auto const             value_empty = value.empty();
  auto const             has_value   = state.options()[0].has_value();
  auto const             errored     = state.failed();
  auto const             category    = state.error().category();
  allocation_forbidden               = false;

  REQUIRE(present);
  REQUIRE(count == 1);
  REQUIRE(value_empty); // `--output=` binds an empty value...
  REQUIRE(has_value);   // ...but is a genuine value occurrence, not a flag.
  REQUIRE_FALSE(errored);
  REQUIRE(category == etcli::parse_error_category::none); // the ninth category.
}

TEST_CASE("the composed parser folds success and failure allocation-free", "[allocation][parser][parse-state][parse-errors]") {
  // The parse-error category matrix above arms the guard around the stage adapters
  // (to_parse_error / unknown_command_error) called DIRECTLY. This case complements
  // it by driving those same adapters THROUGH the composed `parse` fold — the real
  // production entry point — so the error-folding branch inside `parse` (which
  // selects the first failure across stages) is itself proven allocation-free, and
  // the `none` result on a clean parse is read under the guard too.
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard composed-fold tree",
      .options_     = etcli::options(etcli::opt({.long_name_  = "--output",
                                                 .short_name_ = 'o',
                                                 .value_      = etcli::value_kind::text,
                                                 .action_     = etcli::option_action::set})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_    = "copy",
          .summary_ = "Copy files",
          .positionals_ =
              etcli::positionals(etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true})),
      })),
  });

  // One clean parse (folds to `none`), one option-stage failure, and one
  // positional-stage failure — the composed fold must reach each first-error branch.
  char const* success_raw[]         = {"tool", "copy", "src.txt"};
  char const* option_fail_raw[]     = {"tool", "--output"}; // missing value at EOI
  char const* positional_fail_raw[] = {"tool", "copy"};     // missing required source

  auto const success_args         = etcli::borrowed_arguments::from_process(3, success_raw);
  auto const option_fail_args     = etcli::borrowed_arguments::from_process(2, option_fail_raw);
  auto const positional_fail_args = etcli::borrowed_arguments::from_process(2, positional_fail_raw);

  allocation_forbidden = true;

  etcli::argument_cursor success_cursor{success_args};
  auto const             success          = etcli::parse<tree>(success_cursor);
  auto const             success_failed   = success.failed();
  auto const             success_category = success.error().category();

  etcli::argument_cursor option_cursor{option_fail_args};
  auto const             option_fail     = etcli::parse<tree>(option_cursor);
  auto const             option_category = option_fail.error().category();

  etcli::argument_cursor positional_cursor{positional_fail_args};
  auto const             positional_fail     = etcli::parse<tree>(positional_cursor);
  auto const             positional_category = positional_fail.error().category();

  allocation_forbidden = false;

  REQUIRE_FALSE(success_failed);
  REQUIRE(success_category == etcli::parse_error_category::none);
  REQUIRE(option_category == etcli::parse_error_category::missing_option_value);
  REQUIRE(positional_category == etcli::parse_error_category::missing_required_positional);
}

TEST_CASE("an advanced-tier capacity profile parses allocation-free", "[allocation][parser][parse-state][capacity]") {
  // Q804 declaration tier, advanced axis: a tree bound to an explicit `capacities`
  // profile is a DISTINCT type from a default-tier tree, yet `parse<Tree>`
  // specializes on the tree value, so it must be equally heap-free. Every other
  // guarded case uses the simple (default_capacities) tier; this case discharges
  // the advanced tier at exact and one-past option and positional occurrence-store
  // capacities, so both Q804 declaration tiers are armed.
  static constexpr etcli::capacities compact{
      .max_text_ = 16, .max_options_ = 2, .max_positionals_ = 2, .max_children_ = 2, .max_nodes_ = 4};
  using cli = etcli::declaration_profile<compact>;

  static constexpr auto tree = cli::cmd({
      .name_        = "tool",
      .summary_     = "Advanced tier",
      .options_     = cli::options(cli::opt({.long_name_  = "--include",
                                             .short_name_ = 'I',
                                             .value_      = etcli::value_kind::text,
                                             .action_     = etcli::option_action::append})),
      .positionals_ = cli::positionals(
          cli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true, .maximum_count_ = 3})),
  });

  char const* exact_options_raw[]       = {"tool", "-I", "a.h", "-I", "b.h", "src.txt"};
  char const* exact_positionals_raw[]   = {"tool", "first.txt", "second.txt"};
  char const* option_overflow_raw[]     = {"tool", "-I", "a.h", "-I", "b.h", "-I", "c.h", "src.txt"};
  char const* positional_overflow_raw[] = {"tool", "first.txt", "second.txt", "third.txt"};
  auto const  exact_options_args        = etcli::borrowed_arguments::from_process(6, exact_options_raw);
  auto const  exact_positionals_args    = etcli::borrowed_arguments::from_process(3, exact_positionals_raw);
  auto const  option_overflow_args      = etcli::borrowed_arguments::from_process(8, option_overflow_raw);
  auto const  positional_overflow_args  = etcli::borrowed_arguments::from_process(4, positional_overflow_raw);

  allocation_forbidden = true;

  etcli::argument_cursor exact_options_cursor{exact_options_args};
  auto const             exact_options        = etcli::parse<tree, 8, 2, 2>(exact_options_cursor);
  auto const             exact_options_failed = exact_options.failed();
  auto const             option_count         = exact_options.option_count(0, 0);
  auto const             first_option_value   = exact_options.option_value(0, 0, 0);
  auto const             second_option_value  = exact_options.option_value(0, 0, 1);

  etcli::argument_cursor exact_positionals_cursor{exact_positionals_args};
  auto const             exact_positionals        = etcli::parse<tree, 8, 2, 2>(exact_positionals_cursor);
  auto const             exact_positionals_failed = exact_positionals.failed();
  auto const             positional_count         = exact_positionals.positional_count(0);
  auto const             first_positional_value   = exact_positionals.positional_value(0, 0);
  auto const             second_positional_value  = exact_positionals.positional_value(0, 1);

  etcli::argument_cursor option_overflow_cursor{option_overflow_args};
  auto const             option_overflow          = etcli::parse<tree, 8, 2, 2>(option_overflow_cursor);
  auto const             option_overflow_category = option_overflow.error().category();

  etcli::argument_cursor positional_overflow_cursor{positional_overflow_args};
  auto const             positional_overflow          = etcli::parse<tree, 8, 2, 2>(positional_overflow_cursor);
  auto const             positional_overflow_category = positional_overflow.error().category();

  allocation_forbidden = false;

  REQUIRE_FALSE(exact_options_failed);
  REQUIRE(option_count == 2);
  REQUIRE(first_option_value == "a.h");
  REQUIRE(second_option_value == "b.h");
  REQUIRE_FALSE(exact_positionals_failed);
  REQUIRE(positional_count == 2);
  REQUIRE(first_positional_value == "first.txt");
  REQUIRE(second_positional_value == "second.txt");
  REQUIRE(option_overflow_category == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(positional_overflow_category == etcli::parse_error_category::capacity_exceeded);
}

TEST_CASE("zero-capacity occurrence stores parse allocation-free", "[allocation][parser][parse-state][capacity]") {
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Zero-capacity store tree",
      .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                 .short_name_ = 'f',
                                                 .value_      = etcli::value_kind::boolean,
                                                 .action_     = etcli::option_action::set_true})),
      .positionals_ = etcli::positionals(etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = false})),
  });

  char const* empty_raw[]      = {"tool"};
  char const* option_raw[]     = {"tool", "-f"};
  char const* positional_raw[] = {"tool", "source.txt"};
  auto const  empty_args       = etcli::borrowed_arguments::from_process(1, empty_raw);
  auto const  option_args      = etcli::borrowed_arguments::from_process(2, option_raw);
  auto const  positional_args  = etcli::borrowed_arguments::from_process(2, positional_raw);

  allocation_forbidden = true;

  etcli::argument_cursor empty_cursor{empty_args};
  auto const             empty        = etcli::parse<tree, 8, 0, 0>(empty_cursor);
  auto const             empty_failed = empty.failed();

  etcli::argument_cursor option_cursor{option_args};
  auto const             option          = etcli::parse<tree, 8, 0, 0>(option_cursor);
  auto const             option_category = option.error().category();

  etcli::argument_cursor positional_cursor{positional_args};
  auto const             positional          = etcli::parse<tree, 8, 0, 0>(positional_cursor);
  auto const             positional_category = positional.error().category();

  allocation_forbidden = false;

  REQUIRE_FALSE(empty_failed);
  REQUIRE(option_category == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(positional_category == etcli::parse_error_category::capacity_exceeded);
}

TEST_CASE("interleaved parsing, the help outcome and choice errors do not allocate",
          "[allocation][parser][parse-state][choice]") {
  static constexpr auto tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Guard placement tree",
      .options_     = etcli::options(etcli::opt({.long_name_ = "--verbose", .short_name_ = 'v'}),
                                     etcli::opt({.long_name_ = "--color", .negatable_ = true}),
                                     etcli::opt({.long_name_  = "--format",
                                                 .value_      = etcli::value_kind::choice,
                                                 .completion_ = etcli::choice_completion("json", "text")})),
      .subcommands_ = etcli::subcommands(etcli::cmd({
          .name_        = "copy",
          .summary_     = "Copy files",
          .options_     = etcli::options(etcli::opt({.long_name_ = "--force", .short_name_ = 'f'})),
          .positionals_ = etcli::positionals(etcli::pos({.name_ = "source", .required_ = false, .maximum_count_ = 4})),
      })),
  });

  char const* placed_raw[]  = {"tool", "-v", "copy", "a.txt", "--force=false", "--no-color", "b.txt"};
  char const* help_raw[]    = {"tool", "copy", "--help", "--bogus"};
  char const* choice_raw[]  = {"tool", "--format", "jsn", "copy"};
  char const* unknown_raw[] = {"tool", "-v", "stray"};
  auto const  placed_args   = etcli::borrowed_arguments::from_process(7, placed_raw);
  auto const  help_args     = etcli::borrowed_arguments::from_process(4, help_raw);
  auto const  choice_args   = etcli::borrowed_arguments::from_process(4, choice_raw);
  auto const  unknown_args  = etcli::borrowed_arguments::from_process(3, unknown_raw);

  std::array<char, 128> line{};
  etcli::text_sink      sink{line};

  allocation_forbidden   = true;
  auto const placed      = etcli::parse<tree>(placed_args);
  auto const help        = etcli::parse<tree>(help_args);
  auto const choice      = etcli::parse<tree>(choice_args);
  auto const unknown     = etcli::parse<tree>(unknown_args);
  auto const rendered    = etcli::render_parse_error(tree, choice.error(), sink);
  auto const placed_copy = placed.command_index();
  auto const placed_n    = placed.positional_count(0);
  auto const help_asked  = help.help_requested();
  auto const help_failed = help.failed();
  auto const choice_cat  = choice.error().category();
  auto const suggestion  = choice.error().suggestion_index();
  auto const unknown_cat = unknown.error().category();
  allocation_forbidden   = false;

  REQUIRE(placed_copy == 1);
  REQUIRE(placed_n == 2);
  REQUIRE(help_asked);
  REQUIRE_FALSE(help_failed);
  REQUIRE(choice_cat == etcli::parse_error_category::unknown_choice);
  REQUIRE(suggestion == 0);
  REQUIRE(rendered.size_ == sink.view().size());
  REQUIRE(sink.view() == "error: unrecognized choice value 'jsn'; did you mean 'json'?");
  REQUIRE(unknown_cat == etcli::parse_error_category::unknown_command);
}
