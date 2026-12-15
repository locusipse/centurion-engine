// @file run_policy.t.cpp
// @brief Unit tests for what `run` and `dispatch` do when a write fails, when a
// value does not convert, and when deprecated commands and options are used
// (parity step 4a, P-167: SPEC-RUN-8, SPEC-RUN-11, SPEC-DISPATCH-3).
//
// run.t.cpp covers the happy paths on its own tree; this file's tree adds a
// deprecated command with text, a deprecated group and options that carry a
// replacement and a message, so the order and the wording of the warnings are
// observed whole.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.run;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// Pre-order indices: 0 tool, 1 copy, 2 legacy, 3 group, 4 group kid.
// Root options: 0 --count (integer, default 1), 1 --old (deprecated, replacement
// and message), 2 --older (deprecated, bare). legacy options: 0 --stale
// (deprecated, replacement only). copy positional: number (integer).
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Policy fixture",
    .options_ =
        etcli::options(etcli::opt({.long_name_     = "--count",
                                   .value_         = etcli::value_kind::signed_integer,
                                   .action_        = etcli::option_action::set,
                                   .default_value_ = "1"}),
                       etcli::opt({.long_name_   = "--old",
                                   .visibility_  = etcli::visibility::deprecated,
                                   .deprecation_ = etcli::deprecation{.replacement_ = "--new", .message_ = "removed in 2.0"}}),
                       etcli::opt({.long_name_ = "--older", .visibility_ = etcli::visibility::deprecated})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd(
            {.name_        = "copy",
             .summary_     = "Copy",
             .positionals_ = etcli::positionals(etcli::pos({.name_ = "number", .value_ = etcli::value_kind::signed_integer}))}),
        etcli::cmd({.name_        = "legacy",
                    .summary_     = "Old copy",
                    .visibility_  = etcli::visibility::deprecated,
                    .deprecation_ = etcli::deprecation{.replacement_ = "copy", .message_ = "gone soon"},
                    .options_     = etcli::options(etcli::opt({.long_name_   = "--stale",
                                                               .visibility_  = etcli::visibility::deprecated,
                                                               .deprecation_ = etcli::deprecation{.replacement_ = "--fresh"}}))}),
        etcli::cmd({.name_        = "group",
                    .summary_     = "Deprecated group",
                    .visibility_  = etcli::visibility::deprecated,
                    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "kid", .summary_ = "Kid"}))})),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index   = 0;
constexpr std::size_t copy_index   = 1;
constexpr std::size_t legacy_index = 2;
constexpr std::size_t kid_index    = 4;

// A writer over a fixed array that starts refusing after `limit_` writes, or
// whose flush fails.
template <std::size_t Capacity>
struct memory_writer {
  std::array<char, Capacity> buffer_{};
  std::size_t                size_{};
  std::size_t                writes_{};
  std::size_t                flushes_{};
  std::size_t                limit_{std::numeric_limits<std::size_t>::max()};
  bool                       flush_ok_{true};

  constexpr auto operator()(std::string_view text) -> bool {
    if (writes_ >= limit_) {
      return false;
    }
    ++writes_;
    if (text.size() > Capacity - size_) {
      return false;
    }
    for (char const character : text) {
      buffer_.at(size_++) = character;
    }
    return true;
  }

  constexpr auto flush() -> bool {
    ++flushes_;
    return flush_ok_;
  }

  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {buffer_.data(), size_};
  }
};

using page_writer = memory_writer<4096>;

template <std::size_t Count>
using tokens_of = std::array<std::string_view, Count>;

struct counts {
  std::size_t root_{};
  std::size_t copy_{};
  std::size_t legacy_{};
  std::size_t kid_{};
};

// The handlers of every command, counting their calls.
auto make_table(counts& seen) {
  return etcli::handlers<tree>(
      etcli::on<"">([&seen](etcli::invocation<tree, root_index> const&) -> etcli::handler_result {
        ++seen.root_;
        return {};
      }),
      etcli::on<"copy">([&seen](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
        ++seen.copy_;
        return {};
      }),
      etcli::on<"legacy">([&seen](etcli::invocation<tree, legacy_index> const&) -> etcli::handler_result {
        ++seen.legacy_;
        return {};
      }),
      etcli::on<"group kid">([&seen](etcli::invocation<tree, kid_index> const&) -> etcli::handler_result {
        ++seen.kid_;
        return {};
      }));
}

} // namespace

// --- values that do not convert -----------------------------------------------------

TEST_CASE("an option value that does not convert is one line, the usage code and no handler", "[policy][value]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  auto const  code =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--count", "abc", "copy", "4"}),
                 etcli::run_options{.stdout_ = out, .stderr_ = err});
  REQUIRE(code == 2);
  REQUIRE(err.view() == "error: invalid value for '--count'\n");
  REQUIRE(out.view().empty());
  REQUIRE(seen.copy_ == 0);
  REQUIRE(seen.root_ == 0);

  // The code is the program's to choose.
  page_writer out_two{};
  page_writer err_two{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--count", "abc", "copy", "4"}),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two, .exit_codes_ = {.parse_error_ = 64}}) == 64);
}

TEST_CASE("a positional that does not convert is named in quotes", "[policy][value]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<2>{"copy", "x"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 2);
  REQUIRE(err.view() == "error: invalid value for 'number'\n");
  REQUIRE(seen.copy_ == 0);
}

TEST_CASE("dispatch reports invalid_value with the failure and writes the line", "[policy][value]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  auto const  result =
      etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--count", "abc", "copy", "4"}), out);
  REQUIRE(result.outcome_ == etcli::dispatch_outcome::invalid_value);
  REQUIRE_FALSE(result.write_failed());
  REQUIRE_FALSE(result.handler_failed());
  REQUIRE(out.view() == "error: invalid value for '--count'\n");
  REQUIRE(seen.copy_ == 0);
}

// --- failed writes --------------------------------------------------------------------

TEST_CASE("exit_codes has a write_error_ that defaults to 1", "[policy][write]") {
  static_assert(etcli::exit_codes{}.write_error_ == 1);
  static_assert(etcli::exit_codes{.write_error_ = 74}.write_error_ == 74);
  static_assert(etcli::exit_codes{} == etcli::exit_codes{.write_error_ = 1});
  static_assert(etcli::exit_codes{} != etcli::exit_codes{.write_error_ = 2});
  SUCCEED("compile-time only");
}

TEST_CASE("a failed stdout write for help returns write_error_", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  out.limit_ = 0;
  page_writer err{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--help"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 1);
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--help"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .exit_codes_ = {.write_error_ = 74}}) == 74);
  REQUIRE(out.view().empty());
}

TEST_CASE("a failed flush counts as a failed write", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  out.flush_ok_ = false;
  page_writer err{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--help"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .exit_codes_ = {.write_error_ = 74}}) == 74);
  // The page itself was written; it is the flush that failed.
  REQUIRE(out.view().starts_with("Policy fixture"));
}

TEST_CASE("a failed stderr write for a parse error returns write_error_, not the usage code", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  err.limit_ = 0;
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--bogus"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 1);
  REQUIRE(err.view().empty());
  REQUIRE(out.view().empty());
}

TEST_CASE("a failed warning write stops the run before the handler", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  err.limit_ = 0;
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<3>{"--old", "copy", "4"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 1);
  REQUIRE(seen.copy_ == 0);
  REQUIRE(seen.root_ == 0);
  REQUIRE(err.writes_ == 0);

  // The same through dispatch's own result, which does not warn at all.
  page_writer out_two{};
  err.limit_ = std::numeric_limits<std::size_t>::max();
  counts     seen_two{};
  auto const table_two = make_table(seen_two);
  auto const result =
      etcli::dispatch(tree, table_two, etcli::borrowed_arguments::from_arguments(tokens_of<3>{"--old", "copy", "4"}), out_two);
  REQUIRE_FALSE(result.write_failed());
  REQUIRE(seen_two.copy_ == 1);
}

TEST_CASE("nothing is written after the first failed write, and no later handler runs", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  // Two warnings; the second write fails: the first line is there, the second is not.
  err.limit_ = 1;
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--old", "--older", "copy", "4"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 1);
  REQUIRE(err.writes_ == 1);
  REQUIRE(err.view().starts_with("warning: '"));
  REQUIRE(err.view().find("older") == std::string_view::npos);
  REQUIRE(seen.copy_ == 0);
  // Nothing was attempted on the other stream either.
  REQUIRE(out.writes_ == 0);
}

TEST_CASE("a handler that succeeded and a stdout that then fails returns write_error_", "[policy][write]") {
  // The handler succeeded; the run's flush of stdout afterwards is what fails.
  page_writer out{};
  out.flush_ok_ = false;
  page_writer err{};
  std::size_t calls = 0;
  auto const  copy  = [&calls](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++calls;
    return {};
  };
  auto const table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  auto const code  = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<2>{"copy", "4"}),
                                etcli::run_options{.stdout_ = out, .stderr_ = err, .exit_codes_ = {.write_error_ = 74}});
  REQUIRE(calls == 1);
  REQUIRE(code == 74);

  // A handler failure whose own report cannot be written is a write failure too.
  page_writer out_two{};
  page_writer err_two{};
  err_two.limit_     = 0;
  auto const failing = [](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    return std::unexpected(etcli::handler_failure{.name_ = "broke"});
  };
  auto const failing_table = etcli::handlers<tree>(etcli::on<"copy">(failing));
  REQUIRE(etcli::run(tree, failing_table, etcli::borrowed_arguments::from_arguments(tokens_of<2>{"copy", "4"}),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two, .exit_codes_ = {.write_error_ = 74}}) == 74);
}

TEST_CASE("dispatch reports a failed write in its result and calls no handler after it", "[policy][write]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  out.limit_      = 0;
  auto const help = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--help"}), out);
  REQUIRE(help.write_failed());
  REQUIRE(help.outcome_ == etcli::dispatch_outcome::help);

  auto const error = etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--bogus"}), out);
  REQUIRE(error.write_failed());
  REQUIRE(error.outcome_ == etcli::dispatch_outcome::parse_error);

  auto const invalid =
      etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--count", "abc", "copy", "4"}), out);
  REQUIRE(invalid.write_failed());
  REQUIRE(invalid.outcome_ == etcli::dispatch_outcome::invalid_value);
  REQUIRE(seen.copy_ == 0);
  REQUIRE(out.writes_ == 0);

  // A write that works leaves it false.
  page_writer fine{};
  REQUIRE_FALSE(
      etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--help"}), fine).write_failed());
}

// --- warnings -------------------------------------------------------------------------

TEST_CASE("a warning has the replacement and the message after the name", "[policy][warning]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<3>{"--old", "--older", "copy"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 2);
  // `copy` has a required positional here, so it fails before any warning: parse errors do not warn.
  REQUIRE(err.view() == "error: missing required argument <number>\n");

  page_writer out_two{};
  page_writer err_two{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--old", "--older", "copy", "3"}),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two}) == 0);
  REQUIRE(err_two.view() == "warning: '--old' is deprecated; use --new; removed in 2.0\n"
                            "warning: '--older' is deprecated\n");
  REQUIRE(seen.copy_ == 1);
}

TEST_CASE("the selected command's warning comes first, then the options", "[policy][warning]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  REQUIRE(etcli::run(tree, table,
                     etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--old", "legacy", "--stale", "--older"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(err.view() == "warning: 'legacy' is deprecated; use copy; gone soon\n"
                        "warning: '--old' is deprecated; use --new; removed in 2.0\n"
                        "warning: '--older' is deprecated\n"
                        "warning: '--stale' is deprecated; use --fresh\n");
  REQUIRE(seen.legacy_ == 1);
  // The handler found the warnings already written.
  REQUIRE(out.view().empty());
}

TEST_CASE("a deprecated ancestor does not warn when a child is selected", "[policy][warning]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  page_writer err{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<2>{"group", "kid"}),
                     etcli::run_options{.stdout_ = out, .stderr_ = err}) == 0);
  REQUIRE(err.view().empty());
  REQUIRE(seen.kid_ == 1);

  // Selecting the deprecated group itself does warn: it is the selected command.
  page_writer out_two{};
  page_writer err_two{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<1>{"group"}),
                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two}) == 0);
  REQUIRE(err_two.view() == "warning: 'group' is deprecated\n");
  REQUIRE(out_two.view().starts_with("Deprecated group\n"));
}

TEST_CASE("dispatch never warns", "[policy][warning]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out{};
  auto const  result =
      etcli::dispatch(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<2>{"legacy", "--stale"}), out);
  REQUIRE(result.outcome_ == etcli::dispatch_outcome::handled);
  REQUIRE(out.view().empty());
  REQUIRE(seen.legacy_ == 1);
}

// --- a whole run under static_assert and the allocation guard -------------------------

namespace {

struct constant_streams {
  int  code_{};
  bool err_matches_{};
};

consteval auto constant_warning_run() -> constant_streams {
  memory_writer<512> out{};
  memory_writer<512> err{};
  auto const         legacy = [](etcli::invocation<tree, legacy_index> const&) -> etcli::handler_result { return {}; };
  auto const         table  = etcli::handlers<tree>(etcli::on<"legacy">(legacy));
  tokens_of<3> const tokens{"legacy", "--old", "--stale"};
  auto const         code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                       etcli::run_options{.stdout_ = out, .stderr_ = err});
  return {.code_        = code,
          .err_matches_ = err.view() == "warning: 'legacy' is deprecated; use copy; gone soon\n"
                                        "warning: '--old' is deprecated; use --new; removed in 2.0\n"
                                        "warning: '--stale' is deprecated; use --fresh\n"};
}

static_assert(constant_warning_run().code_ == 0);
static_assert(constant_warning_run().err_matches_);

// A failed write in constant evaluation: the code is write_error_.
consteval auto constant_write_failure() -> int {
  memory_writer<512> out{};
  memory_writer<512> err{};
  out.limit_               = 0;
  auto const         table = etcli::handlers<tree>();
  tokens_of<1> const tokens{"--help"};
  return etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                    etcli::run_options{.stdout_ = out, .stderr_ = err, .exit_codes_ = {.write_error_ = 74}});
}

static_assert(constant_write_failure() == 74);

} // namespace

TEST_CASE("warnings, failed writes and invalid values do not allocate", "[policy][allocation]") {
  counts      seen{};
  auto const  table = make_table(seen);
  page_writer out_a{};
  page_writer err_a{};
  page_writer out_b{};
  page_writer err_b{};
  err_b.limit_ = 0;
  page_writer out_c{};
  page_writer err_c{};

  etcli_test::allocation_forbidden = true;
  auto const warned =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<3>{"legacy", "--old", "--stale"}),
                 etcli::run_options{.stdout_ = out_a, .stderr_ = err_a});
  auto const failed =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<3>{"legacy", "--old", "--stale"}),
                 etcli::run_options{.stdout_ = out_b, .stderr_ = err_b});
  auto const invalid =
      etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens_of<4>{"--count", "abc", "copy", "4"}),
                 etcli::run_options{.stdout_ = out_c, .stderr_ = err_c});
  etcli_test::allocation_forbidden = false;

  REQUIRE(warned == 0);
  REQUIRE(failed == 1);
  REQUIRE(invalid == 2);
  REQUIRE(err_c.view() == "error: invalid value for '--count'\n");
}
