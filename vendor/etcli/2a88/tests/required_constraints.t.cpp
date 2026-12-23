#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

// ---------------------------------------------------------------------------
// Parse postconditions: required options and declared constraint groups.
//
// Both rules answer questions about the finished walk rather than about a
// token, so both are checked after the positional stage rather than mapped from
// a grammar adapter. Before they existed, `option_node::required_` and every
// `constraint_node` were declaration metadata the parser read and ignored: a
// caller could mark an option required, omit it, and get a successful parse —
// a silent wrong answer rather than a diagnostic. These cases pin the behavior
// so it cannot quietly regress back to metadata.
//
// Asserted under `static_assert` wherever the shape allows, because that is the
// standing proof the postcondition checks stayed constant-evaluable and did not
// cost the suite its whole-parse assertions.
// ---------------------------------------------------------------------------

namespace {

// ---------------------------------------------------------------------------
// Required options, local and inherited.
//
//   tool (0)
//     options: 0 --config  set text, REQUIRED  (inherited by children)
//              1 --verbose set_true, optional
//     run (1)
//       options: 0 --target set text, REQUIRED (local)
//                1 --dry    set_true, optional
// ---------------------------------------------------------------------------

constexpr auto required_tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Required options",
    .options_ = etcli::options(
        etcli::opt({.long_name_ = "--config",
                    .value_     = etcli::value_kind::text,
                    .action_    = etcli::option_action::set,
                    .required_  = true}),
        etcli::opt({.long_name_ = "--verbose", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_    = "run",
        .summary_ = "Run it",
        .options_ = etcli::options(
            etcli::opt({.long_name_ = "--target",
                        .value_     = etcli::value_kind::text,
                        .action_    = etcli::option_action::set,
                        .required_  = true}),
            etcli::opt({.long_name_ = "--dry", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
    })),
});

static_assert(etcli::valid(required_tree));

constexpr std::size_t root_index = 0;
constexpr std::size_t run_index  = 1;

// ---------------------------------------------------------------------------
// Constraint groups, one of each kind, plus an ancestor-declared group.
//
//   app (0)
//     options: 0 --quiet  set_true
//              1 --loud   set_true
//     constraints: 0 mutual_exclusion "volume" {--quiet, --loud}
//     emit (1)
//       options: 0 --json set_true
//                1 --text set_true
//                2 --csv  set_true
//       constraints: 0 exactly_one "format" {--json, --text, --csv}
//     scan (2)
//       options: 0 --deep    set_true
//                1 --shallow set_true
//       constraints: 0 at_least_one (unnamed) {--deep, --shallow}
// ---------------------------------------------------------------------------

constexpr auto flag = etcli::value_kind::boolean;
constexpr auto on   = etcli::option_action::set_true;

constexpr auto constrained_tree = etcli::cmd({
    .name_        = "app",
    .summary_     = "Constraint groups",
    .options_     = etcli::options(etcli::opt({.long_name_ = "--quiet", .value_ = flag, .action_ = on}),
                                   etcli::opt({.long_name_ = "--loud", .value_ = flag, .action_ = on})),
    .constraints_ = etcli::constraints(etcli::constraint(
        {.kind_ = etcli::constraint_kind::mutual_exclusion, .name_ = "volume", .members_ = etcli::members("--quiet", "--loud")})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "emit",
            .summary_     = "Emit output",
            .options_     = etcli::options(etcli::opt({.long_name_ = "--json", .value_ = flag, .action_ = on}),
                                           etcli::opt({.long_name_ = "--text", .value_ = flag, .action_ = on}),
                                           etcli::opt({.long_name_ = "--csv", .value_ = flag, .action_ = on})),
            .constraints_ = etcli::constraints(etcli::constraint({.kind_    = etcli::constraint_kind::exactly_one,
                                                                  .name_    = "format",
                                                                  .members_ = etcli::members("--json", "--text", "--csv")})),
        }),
        etcli::cmd({
            .name_        = "scan",
            .summary_     = "Scan things",
            .options_     = etcli::options(etcli::opt({.long_name_ = "--deep", .value_ = flag, .action_ = on}),
                                           etcli::opt({.long_name_ = "--shallow", .value_ = flag, .action_ = on})),
            .constraints_ = etcli::constraints(etcli::constraint(
                {.kind_ = etcli::constraint_kind::at_least_one, .members_ = etcli::members("--deep", "--shallow")})),
        })),
});

static_assert(etcli::valid(constrained_tree));

constexpr std::size_t app_index  = 0;
constexpr std::size_t emit_index = 1;
constexpr std::size_t scan_index = 2;

// Parse a token list against a tree in constant evaluation.
template <auto const& Tree>
consteval auto run(std::span<std::string_view const> tokens) {
  auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
  return etcli::parse<Tree>(arguments);
}

// ===========================================================================
// Required options
// ===========================================================================

// The regression this whole file exists for: a required option, omitted, used
// to parse clean. Asserting the category (not merely `failed()`) is what keeps
// a future unrelated failure from passing this case for the wrong reason.
constexpr std::array<std::string_view, 0> nothing{};
constexpr auto                            missing_root = run<required_tree>(nothing);
static_assert(missing_root.failed());
static_assert(missing_root.error().category() == etcli::parse_error_category::missing_required_option);
static_assert(missing_root.error().command_index() == root_index);
static_assert(missing_root.error().option_index() == 0);
// An absence has no offending token, and the error says so rather than pointing
// at an arbitrary one.
static_assert(missing_root.error().token().empty());

// Supplying it clears the failure.
constexpr std::array<std::string_view, 2> with_config{"--config", "cfg.ini"};
static_assert(!run<required_tree>(with_config).failed());

// An optional option's absence is not a failure — the check must read
// `required_`, not merely "was this option seen".
constexpr std::array<std::string_view, 2> config_no_verbose{"--config", "cfg.ini"};
static_assert(!run<required_tree>(config_no_verbose).failed());

// A required option declared on an ancestor is owed at a descendant too: the
// parser recognizes it there, so silently excusing it would let `run` skip what
// `tool` demands.
constexpr std::array<std::string_view, 3> run_without_config{"run", "--target", "x"};
constexpr auto                            missing_inherited = run<required_tree>(run_without_config);
static_assert(missing_inherited.failed());
static_assert(missing_inherited.error().category() == etcli::parse_error_category::missing_required_option);
static_assert(missing_inherited.error().command_index() == root_index);
static_assert(missing_inherited.error().option_index() == 0);

// The local requirement is reported before the inherited one: ancestors are
// walked leaf-first, which is also the order help lists them in.
constexpr std::array<std::string_view, 1> run_bare{"run"};
constexpr auto                            missing_local = run<required_tree>(run_bare);
static_assert(missing_local.failed());
static_assert(missing_local.error().command_index() == run_index);
static_assert(missing_local.error().option_index() == 0);

// Both supplied at their respective levels.
constexpr std::array<std::string_view, 5> run_complete{"run", "--config", "c", "--target", "t"};
static_assert(!run<required_tree>(run_complete).failed());

// A required option satisfied through its inherited spelling at the child.
constexpr std::array<std::string_view, 6> run_complete_dry{"run", "--config", "c", "--target", "t", "--dry"};
static_assert(!run<required_tree>(run_complete_dry).failed());

// ===========================================================================
// Precedence: a syntax error outranks a postcondition
// ===========================================================================

// `--nope` is unrecognized AND `--config` is missing. Reporting the absence
// would send a reader looking for an option they never meant to omit; the
// misspelling is the actionable report.
constexpr std::array<std::string_view, 1> unknown_and_missing{"--nope"};
constexpr auto                            syntax_first = run<required_tree>(unknown_and_missing);
static_assert(syntax_first.failed());
static_assert(syntax_first.error().category() == etcli::parse_error_category::unknown_long_option);

// A missing option value likewise outranks the postcondition it also causes:
// `--config` with no operand leaves --config unsatisfied, but the value error
// is the precise one.
constexpr std::array<std::string_view, 1> dangling_value{"--config"};
static_assert(run<required_tree>(dangling_value).error().category() == etcli::parse_error_category::missing_option_value);

// ===========================================================================
// Constraint groups
// ===========================================================================

// mutual_exclusion: at most one.
constexpr std::array<std::string_view, 2> both_volumes{"--quiet", "--loud"};
constexpr auto                            exclusion_violated = run<constrained_tree>(both_volumes);
static_assert(exclusion_violated.failed());
static_assert(exclusion_violated.error().category() == etcli::parse_error_category::constraint_violated);
static_assert(exclusion_violated.error().command_index() == app_index);
static_assert(exclusion_violated.error().constraint_index() == 0);

constexpr std::array<std::string_view, 1> one_volume{"--quiet"};
static_assert(!run<constrained_tree>(one_volume).failed());
// Zero members present satisfies mutual exclusion — "at most one" includes none.
static_assert(!run<constrained_tree>(nothing).failed());

// exactly_one: neither zero nor two.
constexpr std::array<std::string_view, 1> emit_none{"emit"};
constexpr auto                            exactly_one_zero = run<constrained_tree>(emit_none);
static_assert(exactly_one_zero.failed());
static_assert(exactly_one_zero.error().category() == etcli::parse_error_category::constraint_violated);
static_assert(exactly_one_zero.error().command_index() == emit_index);

constexpr std::array<std::string_view, 3> emit_two{"emit", "--json", "--csv"};
static_assert(run<constrained_tree>(emit_two).error().category() == etcli::parse_error_category::constraint_violated);

constexpr std::array<std::string_view, 2> emit_one{"emit", "--text"};
static_assert(!run<constrained_tree>(emit_one).failed());

// at_least_one: zero fails, one or more passes.
constexpr std::array<std::string_view, 1> scan_none{"scan"};
constexpr auto                            at_least_one_zero = run<constrained_tree>(scan_none);
static_assert(at_least_one_zero.error().category() == etcli::parse_error_category::constraint_violated);
static_assert(at_least_one_zero.error().command_index() == scan_index);

constexpr std::array<std::string_view, 2> scan_one{"scan", "--deep"};
static_assert(!run<constrained_tree>(scan_one).failed());

constexpr std::array<std::string_view, 3> scan_both{"scan", "--deep", "--shallow"};
static_assert(!run<constrained_tree>(scan_both).failed());

// A group declared on an ancestor governs a descendant invocation, because the
// options it names are inherited and therefore accepted there.
constexpr std::array<std::string_view, 4> emit_violating_ancestor{"emit", "--text", "--quiet", "--loud"};
constexpr auto                            ancestor_group = run<constrained_tree>(emit_violating_ancestor);
static_assert(ancestor_group.failed());
static_assert(ancestor_group.error().category() == etcli::parse_error_category::constraint_violated);
static_assert(ancestor_group.error().command_index() == app_index);

// The local group is checked before the ancestor's, matching the required-option
// walk order.
constexpr std::array<std::string_view, 3> emit_violating_both{"emit", "--quiet", "--loud"};
static_assert(run<constrained_tree>(emit_violating_both).error().command_index() == emit_index);

// Repeating one member does not turn it into two present members: presence is
// a set question, not a count.
constexpr std::array<std::string_view, 2> quiet_twice{"--quiet", "--quiet"};
static_assert(!run<constrained_tree>(quiet_twice).failed());

// A required option is reported before a constraint violation when both hold:
// the missing requirement is the more basic failure.
constexpr auto both_kinds_tree = etcli::cmd({
    .name_        = "both",
    .summary_     = "Required and constrained",
    .options_     = etcli::options(etcli::opt({.long_name_ = "--needed",
                                               .value_     = etcli::value_kind::text,
                                               .action_    = etcli::option_action::set,
                                               .required_  = true}),
                                   etcli::opt({.long_name_ = "--a", .value_ = flag, .action_ = on}),
                                   etcli::opt({.long_name_ = "--b", .value_ = flag, .action_ = on})),
    .constraints_ = etcli::constraints(
        etcli::constraint({.kind_ = etcli::constraint_kind::mutual_exclusion, .members_ = etcli::members("--a", "--b")})),
});
static_assert(etcli::valid(both_kinds_tree));

constexpr std::array<std::string_view, 2> a_and_b{"--a", "--b"};
static_assert(run<both_kinds_tree>(a_and_b).error().category() == etcli::parse_error_category::missing_required_option);

} // namespace

TEST_CASE("a required option's absence fails the parse", "[required][parse-state]") {
  std::array<std::string_view, 0> empty{};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(empty);
  auto const                      state     = etcli::parse<required_tree>(arguments);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::missing_required_option);
  REQUIRE(state.error().command_index() == root_index);
  REQUIRE(state.error().option_index() == 0);
}

TEST_CASE("a violated constraint group fails the parse", "[constraints][parse-state]") {
  std::array<std::string_view, 2> tokens{"--quiet", "--loud"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<constrained_tree>(arguments);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::constraint_violated);
  REQUIRE(state.error().constraint_index() == 0);
}

// The occurrence stores stay populated through a postcondition failure, exactly
// as they do through a grammar failure — a caller rendering a diagnostic can
// still say what *was* supplied.
TEST_CASE("a postcondition failure leaves the occurrence stores intact", "[required][parse-state]") {
  std::array<std::string_view, 2> tokens{"run", "--dry"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<required_tree>(arguments);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::missing_required_option);
  REQUIRE(state.command_index() == run_index);
  REQUIRE(state.option_present(run_index, 1)); // --dry was still recorded
}

// ===========================================================================
// Diagnostics
// ===========================================================================

TEST_CASE("a missing required option renders by name", "[required][render]") {
  std::array<std::string_view, 0> empty{};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(empty);
  auto const                      state     = etcli::parse<required_tree>(arguments);

  std::array<char, 128> buffer{};
  etcli::text_sink      sink{buffer};
  REQUIRE_FALSE(etcli::render_parse_error(required_tree, state.error(), sink).truncated_);
  REQUIRE(sink.view() == "error: missing required option '--config'");
}

TEST_CASE("a violated constraint renders the whole group", "[constraints][render]") {
  std::array<std::string_view, 2> tokens{"--quiet", "--loud"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<constrained_tree>(arguments);

  std::array<char, 128> buffer{};
  etcli::text_sink      sink{buffer};
  REQUIRE_FALSE(etcli::render_parse_error(constrained_tree, state.error(), sink).truncated_);
  REQUIRE(sink.view() == "error: constraint not satisfied: volume: at most one of --quiet, --loud");
}

// An unnamed group renders without the name prefix rather than with an empty
// one — a group's name is optional, so the diagnostic cannot assume it.
TEST_CASE("an unnamed violated constraint renders without a name", "[constraints][render]") {
  std::array<std::string_view, 1> tokens{"scan"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<constrained_tree>(arguments);

  std::array<char, 128> buffer{};
  etcli::text_sink      sink{buffer};
  REQUIRE_FALSE(etcli::render_parse_error(constrained_tree, state.error(), sink).truncated_);
  REQUIRE(sink.view() == "error: constraint not satisfied: at least one of --deep, --shallow");
}

// Both new diagnostics go through the same bounded sink as every other render,
// so a tiny buffer truncates and reports rather than overrunning.
TEST_CASE("new diagnostics truncate into a tiny buffer", "[required][constraints][render]") {
  std::array<std::string_view, 0> empty{};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(empty);
  auto const                      state     = etcli::parse<required_tree>(arguments);

  std::array<char, 8> tiny{};
  etcli::text_sink    sink{tiny};
  auto const          result = etcli::render_parse_error(required_tree, state.error(), sink);

  REQUIRE(result.truncated_);
  REQUIRE(result.size_ == tiny.size());
  REQUIRE(result.required_ == std::string_view{"error: missing required option '--config'"}.size());
}
