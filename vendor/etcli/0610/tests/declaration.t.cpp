#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// Simple tier: a representative nested command tree authored root-to-leaf with
// no capacity argument. Exercises commands, aliases, an option action, a nested
// subcommand, a choice option, a bounded required positional, a constraint
// group, and completion metadata.
//
// Pre-order layout:  tool -> run
//   index 0: tool (parent npos, root)
//   index 1: run  (parent 0)
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "A representative command tree",
    .aliases_     = etcli::command_aliases("cli"),
    .options_     = etcli::options(etcli::opt({.long_name_   = "--verbose",
                                               .short_name_  = 'v',
                                               .description_ = "Increase verbosity",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::count})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "run",
        .summary_     = "Run a target",
        .aliases_     = etcli::command_aliases("execute"),
        .options_     = etcli::options(etcli::opt({
            .long_name_   = "--format",
            .short_name_  = 'f',
            .description_ = "Select the output format",
            .value_       = etcli::value_kind::choice,
            .action_      = etcli::option_action::set,
            .aliases_     = etcli::option_aliases("--output"),
            .completion_  = etcli::choice_completion("json", "text"),
        })),
        .positionals_ = etcli::positionals(etcli::pos({
            .name_          = "target",
            .description_   = "Target to run",
            .value_         = etcli::value_kind::text,
            .required_      = true,
            .maximum_count_ = 1,
            .completion_    = etcli::dynamic_completion("targets"),
        })),
        .constraints_ = etcli::constraints(etcli::constraint({
            .kind_    = etcli::constraint_kind::mutual_exclusion,
            .name_    = "output",
            .members_ = etcli::members("--format"),
        })),
    })),
});

// The tree is one structural value stored in pre-order with parent indices.
static_assert(tree.count_ == 2);
static_assert(tree.nodes_[0].name_.view() == "tool" && tree.nodes_[0].parent_ == etcli::npos);
static_assert(tree.nodes_[1].name_.view() == "run" && tree.nodes_[1].parent_ == 0);

// Command aliases and option aliases are role-specific and land where authored.
static_assert(tree.nodes_[0].aliases_.size() == 1 && tree.nodes_[0].aliases_[0].view() == "cli");
static_assert(tree.nodes_[1].aliases_[0].view() == "execute");
static_assert(tree.nodes_[1].options_[0].aliases_[0].view() == "--output");

// The counted verbosity flag records its action and default (no short name is
// the sentinel, but this one has 'v').
static_assert(tree.nodes_[0].options_[0].long_name_.view() == "--verbose");
static_assert(tree.nodes_[0].options_[0].short_name_ == 'v');
static_assert(tree.nodes_[0].options_[0].action_ == etcli::option_action::count);
static_assert(tree.nodes_[0].options_[0].visibility_ == etcli::visibility::visible);

// The run command's choice option, required bounded positional, constraint, and
// completion metadata are all stored.
static_assert(tree.nodes_[1].options_[0].value_ == etcli::value_kind::choice);
static_assert(tree.nodes_[1].options_[0].completion_.kind_ == etcli::completion_kind::choices);
static_assert(tree.nodes_[1].options_[0].completion_.candidates_.size() == 2);
static_assert(tree.nodes_[1].options_[0].completion_.candidates_[0].view() == "json");
static_assert(tree.nodes_[1].positionals_[0].required_);
static_assert(tree.nodes_[1].positionals_[0].maximum_count_ == 1);
static_assert(tree.nodes_[1].positionals_[0].completion_.kind_ == etcli::completion_kind::dynamic);
static_assert(tree.nodes_[1].positionals_[0].completion_.provider_.view() == "targets");
static_assert(tree.nodes_[1].constraint_count_ == 1);
static_assert(tree.nodes_[1].constraints_[0].kind_ == etcli::constraint_kind::mutual_exclusion);
static_assert(tree.nodes_[1].constraints_[0].members_[0].view() == "--format");

// No stored string overflowed its capacity.
static_assert(!etcli::overflowed(tree));

// ---------------------------------------------------------------------------
// Every option action and value kind and each visibility are representable.
// ---------------------------------------------------------------------------

constexpr auto kinds_tree = etcli::cmd({
    .name_    = "kinds",
    .summary_ = "Every value kind and action",
    .options_ = etcli::options(etcli::opt({.long_name_   = "--flag",
                                           .description_ = "set-true boolean",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::set_true}),
                               etcli::opt({.long_name_   = "--quiet",
                                           .description_ = "set-false boolean",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::set_false,
                                           .visibility_  = etcli::visibility::hidden}),
                               etcli::opt({.long_name_   = "--count",
                                           .description_ = "count boolean",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::count}),
                               etcli::opt({.long_name_     = "--name",
                                           .description_   = "set text",
                                           .value_         = etcli::value_kind::text,
                                           .action_        = etcli::option_action::set,
                                           .required_      = true,
                                           .default_value_ = "anon"}),
                               etcli::opt({.long_name_   = "--tag",
                                           .description_ = "append text",
                                           .value_       = etcli::value_kind::text,
                                           .action_      = etcli::option_action::append,
                                           .visibility_  = etcli::visibility::deprecated}),
                               etcli::opt({.long_name_   = "--jobs",
                                           .description_ = "signed integer",
                                           .value_       = etcli::value_kind::signed_integer,
                                           .action_      = etcli::option_action::set}),
                               etcli::opt({.long_name_   = "--width",
                                           .description_ = "unsigned integer",
                                           .value_       = etcli::value_kind::unsigned_integer,
                                           .action_      = etcli::option_action::set}),
                               etcli::opt({.long_name_   = "--ratio",
                                           .description_ = "floating",
                                           .value_       = etcli::value_kind::floating,
                                           .action_      = etcli::option_action::set})),
});

static_assert(kinds_tree.nodes_[0].option_count_ == 8);
static_assert(kinds_tree.nodes_[0].options_[0].action_ == etcli::option_action::set_true);
static_assert(kinds_tree.nodes_[0].options_[1].action_ == etcli::option_action::set_false);
static_assert(kinds_tree.nodes_[0].options_[1].visibility_ == etcli::visibility::hidden);
static_assert(kinds_tree.nodes_[0].options_[3].required_);
static_assert(kinds_tree.nodes_[0].options_[3].default_value_.view() == "anon");
static_assert(kinds_tree.nodes_[0].options_[4].action_ == etcli::option_action::append);
static_assert(kinds_tree.nodes_[0].options_[4].visibility_ == etcli::visibility::deprecated);
static_assert(kinds_tree.nodes_[0].options_[5].value_ == etcli::value_kind::signed_integer);
static_assert(kinds_tree.nodes_[0].options_[6].value_ == etcli::value_kind::unsigned_integer);
static_assert(kinds_tree.nodes_[0].options_[7].value_ == etcli::value_kind::floating);
static_assert(!etcli::overflowed(kinds_tree));

// ---------------------------------------------------------------------------
// Positional forms: required, optional, and bounded repeated.
// ---------------------------------------------------------------------------

constexpr auto positional_tree = etcli::cmd({
    .name_        = "collect",
    .summary_     = "Positional forms",
    .positionals_ = etcli::positionals(etcli::pos({.name_          = "input",
                                                   .description_   = "required single",
                                                   .value_         = etcli::value_kind::text,
                                                   .required_      = true,
                                                   .maximum_count_ = 1}),
                                       etcli::pos({.name_          = "output",
                                                   .description_   = "optional single",
                                                   .value_         = etcli::value_kind::text,
                                                   .required_      = false,
                                                   .maximum_count_ = 1}),
                                       etcli::pos({.name_          = "extras",
                                                   .description_   = "optional bounded repeated",
                                                   .value_         = etcli::value_kind::text,
                                                   .required_      = false,
                                                   .maximum_count_ = 8})),
});

static_assert(positional_tree.nodes_[0].positional_count_ == 3);
static_assert(positional_tree.nodes_[0].positionals_[0].required_);
static_assert(!positional_tree.nodes_[0].positionals_[1].required_);
static_assert(positional_tree.nodes_[0].positionals_[2].maximum_count_ == 8);

// ---------------------------------------------------------------------------
// Completion metadata kinds.
// ---------------------------------------------------------------------------

static_assert(etcli::no_completion().kind_ == etcli::completion_kind::none);
static_assert(etcli::file_completion().kind_ == etcli::completion_kind::files);
static_assert(etcli::directory_completion().kind_ == etcli::completion_kind::directories);
static_assert(etcli::static_completion("a", "b").kind_ == etcli::completion_kind::static_values);
static_assert(etcli::static_completion("a", "b").candidates_.size() == 2);

// Static candidates and choices are distinct sources. Choices carry no provider
// and file/directory hints carry neither a provider nor candidates, so each kind
// stores only the payload its role allows.
static_assert(etcli::choice_completion("json", "text").provider_.empty());
static_assert(etcli::static_completion("a", "b").provider_.empty());
static_assert(etcli::file_completion().candidates_.empty());
static_assert(etcli::directory_completion().candidates_.empty());
static_assert(etcli::file_completion().provider_.empty());

// The reserved dynamic-provider identity is stored as declaration data only: the
// helper records a well-formed identity and resolves no provider.
static_assert(etcli::dynamic_completion("git-refs").kind_ == etcli::completion_kind::dynamic);
static_assert(etcli::dynamic_completion("git-refs").provider_.view() == "git-refs");
static_assert(etcli::dynamic_completion("git-refs").candidates_.empty());

// The reserved-identity grammar accepts stable identifiers and rejects malformed
// spellings, independent of any tree.
static_assert(etcli::is_completion_provider("targets"));
static_assert(etcli::is_completion_provider("git-refs_2"));
static_assert(!etcli::is_completion_provider(""));
static_assert(!etcli::is_completion_provider("2bad"));
static_assert(!etcli::is_completion_provider("has space"));

// ---------------------------------------------------------------------------
// Static candidates versus choices: a static-value source suggests completions
// without constraining the parsed value, so it may annotate any value kind and
// is coherent on a plain text option. Choices, by contrast, are the option's
// closed value set and require value_kind::choice (enforced by
// coherent_completion). File and directory hints attach as completion-only
// metadata with no filesystem access.
// ---------------------------------------------------------------------------

constexpr auto hint_tree = etcli::cmd({
    .name_        = "build",
    .summary_     = "Static, file, dir hints",
    .options_     = etcli::options(etcli::opt({.long_name_   = "--profile",
                                               .description_ = "Non-constraining suggestions",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set,
                                               .completion_  = etcli::static_completion("debug", "release")}),
                                   etcli::opt({.long_name_   = "--config",
                                               .description_ = "File-name hint",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set,
                                               .completion_  = etcli::file_completion()})),
    .positionals_ = etcli::positionals(etcli::pos({
        .name_          = "workdir",
        .description_   = "Directory-name hint",
        .value_         = etcli::value_kind::text,
        .required_      = true,
        .maximum_count_ = 1,
        .completion_    = etcli::directory_completion(),
    })),
});

// The static-value option keeps a non-choice value kind: the source suggests but
// does not restrict.
static_assert(hint_tree.nodes_[0].options_[0].value_ == etcli::value_kind::text);
static_assert(hint_tree.nodes_[0].options_[0].completion_.kind_ == etcli::completion_kind::static_values);
static_assert(hint_tree.nodes_[0].options_[1].completion_.kind_ == etcli::completion_kind::files);
static_assert(hint_tree.nodes_[0].positionals_[0].completion_.kind_ == etcli::completion_kind::directories);
static_assert(etcli::valid(hint_tree));

// A dynamic completion whose reserved provider is malformed is representable but
// rejected by valid_completion_providers; the compile-fail fixture pins its
// marker.
constexpr auto bad_provider_tree = etcli::cmd({
    .name_        = "deploy",
    .summary_     = "Malformed reserved provider",
    .positionals_ = etcli::positionals(etcli::pos({
        .name_          = "target",
        .description_   = "Dynamic target",
        .value_         = etcli::value_kind::text,
        .required_      = true,
        .maximum_count_ = 1,
        .completion_    = etcli::dynamic_completion("bad target"),
    })),
});
static_assert(etcli::coherent_completion(bad_provider_tree));
static_assert(!etcli::valid_completion_providers(bad_provider_tree));
static_assert(!etcli::valid(bad_provider_tree));

// ---------------------------------------------------------------------------
// Name/path seam: the richer command node is path-navigable, so the generalized
// derivations operate on the tree's node array with no projection step.
// ---------------------------------------------------------------------------

static_assert(etcli::path_navigable<etcli::command_node<>>);
static_assert(etcli::depth_of(tree.nodes_, 0) == 0);
static_assert(etcli::depth_of(tree.nodes_, 1) == 1);

constexpr auto run_path = etcli::derive_path(tree.nodes_, 1);
static_assert(run_path.size() == 2);
static_assert(run_path[0].view() == "tool");
static_assert(run_path[1].view() == "run");
static_assert(run_path.leaf().view() == "run");

// ---------------------------------------------------------------------------
// Two capacity tiers. The default tier above uses no capacity argument;
// the advanced tier binds an explicit profile once through declaration_profile
// so nested helpers need no per-call `<caps>`. The advanced tree is a distinct
// type, yet the same node vocabulary and integrity query apply.
// ---------------------------------------------------------------------------

constexpr etcli::capacities compact{
    .max_text_ = 16, .max_options_ = 2, .max_positionals_ = 1, .max_children_ = 2, .max_nodes_ = 4};

using cli = etcli::declaration_profile<compact>;

constexpr auto advanced = cli::cmd({
    .name_        = "tool",
    .summary_     = "Advanced tier",
    .aliases_     = cli::command_aliases("t"),
    .options_     = cli::options(cli::opt({.long_name_   = "--flag",
                                           .short_name_  = 'f',
                                           .description_ = "A boolean flag",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::set_true})),
    .positionals_ = cli::positionals(),
    .subcommands_ = cli::subcommands(),
});

static_assert(std::is_same_v<std::remove_const_t<decltype(advanced)>, etcli::command_tree<compact>>);
static_assert(!std::is_same_v<std::remove_const_t<decltype(advanced)>, std::remove_const_t<decltype(tree)>>);
static_assert(advanced.nodes_[0].name_.view() == "tool");
static_assert(advanced.nodes_[0].options_[0].long_name_.view() == "--flag");
static_assert(!etcli::overflowed(advanced));

// The default profile carries its documented simple-tier bounds.
static_assert(etcli::default_capacities.max_text_ == 32);
static_assert(etcli::default_capacities.max_options_ == 8);

// ---------------------------------------------------------------------------
// Capacity integrity: a string longer than max_text is flagged, never silently
// truncated, so a static_assert can reject it (the compile-fail fixtures pin the
// rule-specific markers for both text and count overflow).
// ---------------------------------------------------------------------------

constexpr etcli::capacities tiny{.max_name_ = 4};
constexpr auto              overflowing = etcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});
static_assert(etcli::overflowed(overflowing));
static_assert(etcli::name_overflowed(overflowing));
static_assert(!etcli::text_overflowed(overflowing));
static_assert(!etcli::valid(overflowing));

// Prose has its own bound: a summary over max_text_ overflows, a name of the
// same length under max_name_ does not.
constexpr etcli::capacities tiny_text{.max_text_ = 4};
constexpr auto              overflowing_text = etcli::cmd<tiny_text>({.name_ = "toolongname", .summary_ = "too long a summary"});
static_assert(etcli::overflowed(overflowing_text));
static_assert(etcli::text_overflowed(overflowing_text));
static_assert(!etcli::name_overflowed(overflowing_text));
static_assert(!etcli::valid(overflowing_text));

// Every name-bearing field is bounded by max_name_ and every prose field by
// max_text_, so a profile with short names and long help stores the help whole.
constexpr etcli::capacities short_names{.max_name_ = 16, .max_text_ = 96};
constexpr auto              short_names_tree = etcli::cmd<short_names>({
    .name_        = "tool",
    .summary_     = "A summary much longer than sixteen bytes, which the prose bound stores whole",
    .description_ = "A description much longer than sixteen bytes, which the prose bound stores whole",
    .options_     = etcli::options<short_names>(etcli::opt<short_names>(
        {.long_name_   = "--out",
         .description_ = "An option description much longer than sixteen bytes, stored whole",
         .value_       = etcli::value_kind::text,
         .action_      = etcli::option_action::set,
         .visibility_  = etcli::visibility::deprecated,
         .deprecation_ = {.replacement_ = "--target", .message_ = "a deprecation message much longer than sixteen"}})),
});
static_assert(etcli::valid(short_names_tree));
static_assert(short_names_tree.nodes_[0].summary_.view().size() > short_names.max_name_);

// A name just over max_name_ in each name-bearing field is a name overflow.
constexpr etcli::capacities narrow{.max_name_ = 8, .max_text_ = 96};
constexpr auto              name_fields_fit = etcli::cmd<narrow>({
    .name_    = "tool",
    .aliases_ = etcli::command_aliases<narrow>("cli"),
    .options_ = etcli::options<narrow>(etcli::opt<narrow>({.long_name_     = "--out",
                                                           .value_         = etcli::value_kind::text,
                                                           .action_        = etcli::option_action::set,
                                                           .default_value_ = "a.out",
                                                           .environment_   = "TOOL_OUT",
                                                           .value_name_    = "FILE"})),
});
static_assert(etcli::valid(name_fields_fit));
constexpr auto long_option = etcli::cmd<narrow>({
    .name_ = "tool",
    .options_ =
        etcli::options<narrow>(etcli::opt<narrow>({.long_name_ = "--much-longer-than-eight", .value_ = etcli::value_kind::text})),
});
static_assert(etcli::name_overflowed(long_option) && !etcli::valid(long_option));
constexpr auto long_default = etcli::cmd<narrow>({
    .name_    = "tool",
    .options_ = etcli::options<narrow>(etcli::opt<narrow>(
        {.long_name_ = "--out", .value_ = etcli::value_kind::text, .default_value_ = "a-default-longer-than-eight"})),
});
static_assert(etcli::name_overflowed(long_default) && !etcli::valid(long_default));
constexpr auto long_environment = etcli::cmd<narrow>({
    .name_    = "tool",
    .options_ = etcli::options<narrow>(
        etcli::opt<narrow>({.long_name_ = "--out", .value_ = etcli::value_kind::text, .environment_ = "TOOL_OUT_VARIABLE"})),
});
static_assert(etcli::name_overflowed(long_environment) && !etcli::valid(long_environment));
constexpr auto long_alias =
    etcli::cmd<narrow>({.name_ = "tool", .aliases_ = etcli::command_aliases<narrow>("an-alias-over-eight")});
static_assert(etcli::name_overflowed(long_alias) && !etcli::valid(long_alias));
constexpr auto long_positional = etcli::cmd<narrow>({
    .name_ = "tool",
    .positionals_ =
        etcli::positionals<narrow>(etcli::pos<narrow>({.name_ = "a-positional-over-eight", .value_ = etcli::value_kind::text})),
});
static_assert(etcli::name_overflowed(long_positional) && !etcli::valid(long_positional));

// A negation `--no-<name>` counts against max_name_: "--abcde" fits, its
// generated "--no-abcde" does not.
constexpr auto negation_fits = etcli::cmd<narrow>({
    .name_    = "tool",
    .options_ = etcli::options<narrow>(etcli::opt<narrow>({.long_name_ = "--a",
                                                           .value_     = etcli::value_kind::boolean,
                                                           .action_    = etcli::option_action::set_true,
                                                           .negatable_ = true})),
});
static_assert(etcli::valid(negation_fits));
constexpr auto negation_over = etcli::cmd<narrow>({
    .name_    = "tool",
    .options_ = etcli::options<narrow>(etcli::opt<narrow>({.long_name_ = "--abcde",
                                                           .value_     = etcli::value_kind::boolean,
                                                           .action_    = etcli::option_action::set_true,
                                                           .negatable_ = true})),
});
static_assert(!etcli::coherent_actions(negation_over));
static_assert(!etcli::valid(negation_over));

// Short names beside long prose take less storage than one bound for both:
// the name fields no longer widen to the longest help text.
constexpr etcli::capacities both_wide{.max_name_ = 96, .max_text_ = 96};
static_assert(sizeof(etcli::command_tree<short_names>) < sizeof(etcli::command_tree<both_wide>));
static_assert(sizeof(etcli::command_tree<etcli::capacities{.max_name_ = 32, .max_text_ = 96}>) <
              sizeof(etcli::command_tree<both_wide>));
static_assert(sizeof(etcli::option_node<short_names>) < sizeof(etcli::option_node<both_wide>));
static_assert(sizeof(etcli::command_tree<etcli::capacities{.max_name_ = 16, .max_text_ = 16}>) <
              sizeof(etcli::command_tree<short_names>));

// ---------------------------------------------------------------------------
// Semantic validation: every representative tree above satisfies `valid()` and
// each individual invariant, exercising the positive side of declaration
// validation. The malformed counterparts live in the
// compile-fail fixtures, which pin one rule-specific marker each.
// ---------------------------------------------------------------------------

static_assert(etcli::valid(tree));
static_assert(etcli::valid(kinds_tree));
static_assert(etcli::valid(positional_tree));
static_assert(etcli::valid(advanced));

// Each rule accepts the representative tree individually, so `valid()` is not
// masking a rule that trivially passes because another already failed.
static_assert(etcli::valid_names(tree));
static_assert(etcli::unique_long_option_names(tree));
static_assert(etcli::unique_command_names(tree));
static_assert(etcli::coherent_visibility(tree));
static_assert(etcli::ordered_positionals(tree));
static_assert(etcli::coherent_actions(tree));
static_assert(etcli::coherent_defaults(tree));
static_assert(etcli::valid_constraints(tree));
static_assert(etcli::coherent_completion(tree));
static_assert(etcli::valid_completion_providers(tree));
static_assert(etcli::distinct_generated_names(tree));

// A choice option whose declared default names one of its own choices is
// coherent; the compile-fail fixture pins the out-of-set case.
constexpr auto choice_default_tree = etcli::cmd({
    .name_    = "emit",
    .summary_ = "Choice default in set",
    .options_ = etcli::options(etcli::opt({
        .long_name_     = "--format",
        .description_   = "Output format",
        .value_         = etcli::value_kind::choice,
        .action_        = etcli::option_action::set,
        .default_value_ = "json",
        .completion_    = etcli::choice_completion("json", "text"),
    })),
});
static_assert(etcli::valid(choice_default_tree));

} // namespace

TEST_CASE("declaration vocabulary authors a representative nested tree", "[declaration]") {
  STATIC_REQUIRE(tree.count_ == 2);
  REQUIRE(tree.nodes_[0].name_.view() == "tool");
  REQUIRE(tree.nodes_[1].name_.view() == "run");
  REQUIRE(tree.nodes_[1].parent_ == 0);
  REQUIRE(tree.nodes_[1].positionals_[0].completion_.provider_.view() == "targets");
}

TEST_CASE("options model every value kind, action, and visibility", "[declaration][option]") {
  STATIC_REQUIRE(kinds_tree.nodes_[0].option_count_ == 8);
  REQUIRE(kinds_tree.nodes_[0].options_[0].action_ == etcli::option_action::set_true);
  REQUIRE(kinds_tree.nodes_[0].options_[1].visibility_ == etcli::visibility::hidden);
  REQUIRE(kinds_tree.nodes_[0].options_[4].visibility_ == etcli::visibility::deprecated);
  REQUIRE(kinds_tree.nodes_[0].options_[7].value_ == etcli::value_kind::floating);
}

TEST_CASE("positionals model required, optional, and bounded forms", "[declaration][positional]") {
  STATIC_REQUIRE(positional_tree.nodes_[0].positional_count_ == 3);
  REQUIRE(positional_tree.nodes_[0].positionals_[0].required_);
  REQUIRE_FALSE(positional_tree.nodes_[0].positionals_[1].required_);
  REQUIRE(positional_tree.nodes_[0].positionals_[2].maximum_count_ == 8);
}

TEST_CASE("command nodes reconcile with the name/path derivations", "[declaration][name][path]") {
  STATIC_REQUIRE(etcli::depth_of(tree.nodes_, 1) == 1);
  REQUIRE(run_path.size() == 2);
  REQUIRE(run_path[0].view() == "tool");
  REQUIRE(run_path.leaf().view() == "run");
}

TEST_CASE("the advanced tier binds an explicit capacity profile", "[declaration][capacity]") {
  STATIC_REQUIRE(std::is_same_v<std::remove_const_t<decltype(advanced)>, etcli::command_tree<compact>>);
  REQUIRE(advanced.nodes_[0].options_[0].long_name_.view() == "--flag");
}

TEST_CASE("over-long declaration text is flagged, not silently truncated", "[declaration][capacity]") {
  STATIC_REQUIRE(etcli::overflowed(overflowing));
  STATIC_REQUIRE_FALSE(etcli::overflowed(tree));
}

TEST_CASE("names and prose have separate bounds", "[declaration][capacity]") {
  STATIC_REQUIRE(etcli::default_capacities.max_name_ == 32);
  STATIC_REQUIRE(etcli::name_overflowed(overflowing));
  STATIC_REQUIRE_FALSE(etcli::text_overflowed(overflowing));
  STATIC_REQUIRE(etcli::text_overflowed(overflowing_text));
  STATIC_REQUIRE_FALSE(etcli::name_overflowed(overflowing_text));
  STATIC_REQUIRE(etcli::valid(short_names_tree));
  STATIC_REQUIRE(etcli::name_overflowed(long_default));
  STATIC_REQUIRE_FALSE(etcli::valid(negation_over));
  STATIC_REQUIRE(sizeof(etcli::command_tree<short_names>) < sizeof(etcli::command_tree<both_wide>));
  STATIC_REQUIRE(sizeof(etcli::command_tree<etcli::capacities{.max_name_ = 32, .max_text_ = 96}>) <
                 sizeof(etcli::command_tree<both_wide>));
}

TEST_CASE("representative declarations satisfy every validation invariant", "[declaration][validation]") {
  STATIC_REQUIRE(etcli::valid(tree));
  STATIC_REQUIRE(etcli::valid(kinds_tree));
  STATIC_REQUIRE(etcli::valid(positional_tree));
  STATIC_REQUIRE(etcli::valid(advanced));
  STATIC_REQUIRE(etcli::valid(choice_default_tree));
  REQUIRE(etcli::coherent_completion(tree));
  REQUIRE(etcli::valid_constraints(tree));
  REQUIRE(etcli::distinct_generated_names(tree));
}

TEST_CASE("completion metadata distinguishes choices, static, path, and reserved-dynamic sources", "[declaration][completion]") {
  STATIC_REQUIRE(etcli::choice_completion("json", "text").kind_ == etcli::completion_kind::choices);
  STATIC_REQUIRE(etcli::static_completion("debug", "release").kind_ == etcli::completion_kind::static_values);
  // Static candidates suggest without constraining, so they annotate a text value.
  STATIC_REQUIRE(hint_tree.nodes_[0].options_[0].value_ == etcli::value_kind::text);
  STATIC_REQUIRE(hint_tree.nodes_[0].options_[1].completion_.kind_ == etcli::completion_kind::files);
  STATIC_REQUIRE(hint_tree.nodes_[0].positionals_[0].completion_.kind_ == etcli::completion_kind::directories);
  STATIC_REQUIRE(etcli::valid(hint_tree));
  REQUIRE(hint_tree.nodes_[0].options_[0].completion_.candidates_.size() == 2);
}

TEST_CASE("the reserved dynamic-provider identity is validated declaration data", "[declaration][completion]") {
  STATIC_REQUIRE(etcli::is_completion_provider("git-refs"));
  STATIC_REQUIRE_FALSE(etcli::is_completion_provider("bad target"));
  STATIC_REQUIRE(etcli::dynamic_completion("targets").provider_.view() == "targets");
  // A well-formed reserved identity passes; a malformed one is rejected with its
  // own rule, distinct from completion coherence.
  STATIC_REQUIRE(etcli::valid_completion_providers(tree));
  STATIC_REQUIRE(etcli::coherent_completion(bad_provider_tree));
  STATIC_REQUIRE_FALSE(etcli::valid_completion_providers(bad_provider_tree));
  REQUIRE_FALSE(etcli::valid(bad_provider_tree));
}
