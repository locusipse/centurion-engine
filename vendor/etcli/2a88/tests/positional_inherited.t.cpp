#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// A representative nested tree exercising inherited options and the full
// required/optional/variadic positional grammar. Authored root-to-leaf.
//
//   tool (pre-order index 0)
//     options: 0 --config/-c set text   (inherited by children)
//              1 --verbose/-v set_true  (inherited by children; declared once here)
//     copy (pre-order index 1)
//       options: 0 --force/-f   set_true  (local only)
//       positionals: 0 source (required, max 1)
//                    1 dest   (required, max 1)
//                    2 extra  (optional, max 3 — variadic tail)
//
// A visible option spelling may not collide across levels along an
// invocation path, so `--verbose` is declared once on `tool` and genuinely
// inherited by `copy`; a colliding redeclaration lives in the compile-fail
// fixture `compile_fail/declaration_path_option_collision.cpp` instead.
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Positional/inherited fixture",
    .options_     = etcli::options(etcli::opt({.long_name_  = "--config",
                                               .short_name_ = 'c',
                                               .value_      = etcli::value_kind::text,
                                               .action_     = etcli::option_action::set}),
                                   etcli::opt({.long_name_  = "--verbose",
                                               .short_name_ = 'v',
                                               .value_      = etcli::value_kind::boolean,
                                               .action_     = etcli::option_action::set_true})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "copy",
        .summary_     = "Copy files",
        .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                   .short_name_ = 'f',
                                                   .value_      = etcli::value_kind::boolean,
                                                   .action_     = etcli::option_action::set_true})),
        .positionals_ = etcli::positionals(
            etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
    })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t copy_index = 1;

// Run positional assignment over a caller-owned token span in constant
// evaluation, returning the parse and the cursor's remaining count.
template <auto const& Tree, std::size_t Max = etcli::default_max_positional_occurrences>
consteval auto run_positionals(std::size_t command_index, std::span<std::string_view const> tokens) {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             parsed = etcli::parse_positionals<Tree, Max>(command_index, cursor);
  struct probe {
    decltype(parsed) parse_;
    std::size_t      cursor_remaining_;
  };
  return probe{parsed, cursor.remaining()};
}

// Run option parsing at a nested command to observe inherited-option matching.
template <auto const& Tree>
consteval auto run_options(std::size_t command_index, std::span<std::string_view const> tokens) {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  return etcli::parse_options<Tree>(command_index, cursor);
}

// --- Positionals: exact count fills every slot -------------------------------
constexpr std::array<std::string_view, 2> exact{"in.txt", "out.txt"};
constexpr auto                            r_exact = run_positionals<tree>(copy_index, exact);
static_assert(r_exact.parse_.size() == 2);
static_assert(!r_exact.parse_.has_error());
static_assert(r_exact.parse_[0].positional_index() == 0);
static_assert(r_exact.parse_[0].value() == "in.txt");
static_assert(r_exact.parse_[1].positional_index() == 1);
static_assert(r_exact.parse_[1].value() == "out.txt");

// --- Positionals: a missing required slot is a structured error --------------
constexpr std::array<std::string_view, 1> only_source{"in.txt"};
constexpr auto                            r_missing = run_positionals<tree>(copy_index, only_source);
static_assert(r_missing.parse_.size() == 1); // "source" filled; "dest" missing
static_assert(r_missing.parse_.has_error());
static_assert(r_missing.parse_.error().kind() == etcli::positional_error_kind::missing_required);
static_assert(r_missing.parse_.error().positional_index() == 1); // "dest"

// --- Positionals: an absent optional slot is fine ----------------------------
constexpr auto r_optional_absent = run_positionals<tree>(copy_index, exact);
static_assert(!r_optional_absent.parse_.has_error()); // "extra" simply absent

// --- Positionals: a variadic tail absorbs several tokens ---------------------
constexpr std::array<std::string_view, 4> with_extra{"in.txt", "out.txt", "a.txt", "b.txt"};
constexpr auto                            r_variadic = run_positionals<tree>(copy_index, with_extra);
static_assert(r_variadic.parse_.size() == 4);
static_assert(!r_variadic.parse_.has_error());
static_assert(r_variadic.parse_[2].positional_index() == 2);
static_assert(r_variadic.parse_[3].positional_index() == 2); // same variadic slot
static_assert(r_variadic.parse_[3].value() == "b.txt");

// --- Positionals: over the variadic capacity is a too-many error -------------
constexpr std::array<std::string_view, 6> too_many{"in.txt", "out.txt", "a.txt", "b.txt", "c.txt", "d.txt"};
constexpr auto                            r_too_many = run_positionals<tree>(copy_index, too_many);
static_assert(r_too_many.parse_.size() == 5); // source, dest, 3 x extra
static_assert(r_too_many.parse_.has_error());
static_assert(r_too_many.parse_.error().kind() == etcli::positional_error_kind::too_many);
static_assert(r_too_many.parse_.error().token() == "d.txt");

// --- Positionals: occurrence capacity exhaustion is a structured error -------
constexpr auto r_capacity = run_positionals<tree, 2>(copy_index, with_extra);
static_assert(r_capacity.parse_.size() == 2);
static_assert(r_capacity.parse_.has_error());
static_assert(r_capacity.parse_.error().kind() == etcli::positional_error_kind::capacity_exceeded);

// --- Inherited option: --config is matched on the ancestor root --------------
constexpr std::array<std::string_view, 2> inherited{"--config", "cfg.ini"};
constexpr auto                            r_inherited = run_options<tree>(copy_index, inherited);
static_assert(r_inherited.size() == 1);
static_assert(!r_inherited.has_error());
static_assert(r_inherited[0].command_index() == 0); // resolved on the root
static_assert(r_inherited[0].option_index() == 0);  // root's --config
static_assert(r_inherited[0].value() == "cfg.ini");

// --- Inherited short option: -c is matched on the ancestor root --------------
constexpr std::array<std::string_view, 2> inherited_short{"-c", "cfg.ini"};
constexpr auto                            r_inherited_short = run_options<tree>(copy_index, inherited_short);
static_assert(r_inherited_short[0].command_index() == 0);
static_assert(r_inherited_short[0].option_index() == 0);

// --- Inherited long option: --verbose is declared once and resolves to root --
constexpr std::array<std::string_view, 1> inherited_long{"--verbose"};
constexpr auto                            r_inherited_long = run_options<tree>(copy_index, inherited_long);
static_assert(r_inherited_long[0].command_index() == 0); // the single declaring ancestor
static_assert(r_inherited_long[0].option_index() == 1);  // root's --verbose

// --- Inherited short option: -v resolves to the same ancestor declaration ----
constexpr std::array<std::string_view, 1> root_short{"-v"};
constexpr auto                            r_root_short = run_options<tree>(copy_index, root_short);
static_assert(r_root_short[0].command_index() == 0); // root's -v
static_assert(r_root_short[0].option_index() == 1);

// --- A local-only option resolves to the selected command --------------------
constexpr std::array<std::string_view, 1> local_only{"--force"};
constexpr auto                            r_local = run_options<tree>(copy_index, local_only);
static_assert(r_local[0].command_index() == copy_index);
static_assert(r_local[0].option_index() == 0);

} // namespace

TEST_CASE("positionals fill declared slots in order", "[parser][positionals]") {
  std::array<std::string_view, 2> const tokens{"a.txt", "b.txt"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_positionals<tree>(copy_index, cursor);

  REQUIRE(parsed.size() == 2);
  REQUIRE_FALSE(parsed.has_error());
  REQUIRE(parsed[0].positional_index() == 0);
  REQUIRE(parsed[0].value() == "a.txt");
  REQUIRE(parsed[1].positional_index() == 1);
  REQUIRE(cursor.exhausted());
}

TEST_CASE("a missing required positional surfaces a structured error", "[parser][positionals][error]") {
  std::array<std::string_view, 1> const tokens{"a.txt"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_positionals<tree>(copy_index, cursor);

  REQUIRE(parsed.size() == 1);
  REQUIRE(parsed.has_error());
  REQUIRE(parsed.error().kind() == etcli::positional_error_kind::missing_required);
  REQUIRE(parsed.error().positional_index() == 1);
}

TEST_CASE("extra positional tokens beyond the last slot are a too-many error", "[parser][positionals][error]") {
  std::array<std::string_view, 6> const tokens{"a", "b", "c", "d", "e", "f"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_positionals<tree>(copy_index, cursor);

  REQUIRE(parsed.size() == 5); // source, dest, and three variadic "extra"
  REQUIRE(parsed.has_error());
  REQUIRE(parsed.error().kind() == etcli::positional_error_kind::too_many);
  REQUIRE(parsed.error().token() == "f");
}

TEST_CASE("an inherited ancestor option is usable at a subcommand", "[parser][options][inherited]") {
  std::array<std::string_view, 2> const tokens{"--config", "cfg.ini"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(copy_index, cursor);

  REQUIRE(parsed.size() == 1);
  REQUIRE(parsed[0].command_index() == 0); // matched on the root ancestor
  REQUIRE(parsed[0].option_index() == 0);
  REQUIRE(parsed[0].value() == "cfg.ini");
}

TEST_CASE("a genuinely inherited option resolves to its single declaring ancestor", "[parser][options][inherited]") {
  std::array<std::string_view, 1> const tokens{"--verbose"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(copy_index, cursor);

  REQUIRE(parsed.size() == 1);
  REQUIRE(parsed[0].command_index() == 0); // --verbose is declared once, on the root
  REQUIRE(parsed[0].option_index() == 1);
}

TEST_CASE("the full command-option-positional walk composes over one cursor", "[parser][positionals][inherited][walk]") {
  // tool copy -- --force in.txt : selection consumes "copy", the option stage
  // consumes "--" (terminating), and the positional stage assigns the two
  // post-`--` tokens — one of which looks like an option — to source and dest.
  char const*            raw[]     = {"tool", "copy", "--", "--force", "in.txt"};
  auto const             arguments = etcli::borrowed_arguments::from_process(5, raw);
  etcli::argument_cursor cursor{arguments};

  auto const selection = etcli::select_command<tree>(cursor);
  REQUIRE(selection.index() == copy_index);

  auto const options = etcli::parse_options<tree>(selection.index(), cursor);
  REQUIRE(options.terminated());
  REQUIRE(options.empty());

  auto const positionals = etcli::parse_positionals<tree>(selection.index(), cursor);
  REQUIRE(positionals.size() == 2);
  REQUIRE_FALSE(positionals.has_error());
  REQUIRE(positionals[0].value() == "--force"); // option-looking token is positional after --
  REQUIRE(positionals[1].value() == "in.txt");
  REQUIRE(cursor.exhausted());
}
