// @file environment.t.cpp
// @brief Unit tests for the environment fallback: `with_environment`,
// `environment_storage` and `run`'s use of them. The fallback inserts
// arguments before the parse.
//
// The fallback works on the arguments, so most cases compare the tokens it
// writes; the rest run a whole program and observe what a handler saw and what
// reached stdout and stderr. The lookup is a fixed table, so the same runs are
// checked in a `static_assert` and under the allocation guard.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.run;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// Pre-order indices: 0 tool, 1 copy, 2 group, 3 group leaf.
// Root options: 0 --verbose (count, -v), 1 --profile (-p, alias --prof, env
// TOOL_PROFILE), 2 --color (set_true, negatable, env TOOL_COLOR), 3 --tag
// (append, -t, env TOOL_TAG), 4 --format (choice, env TOOL_FORMAT), 5 --old
// (deprecated, set_true, env TOOL_OLD), 6 --retries (integer, default 3, env
// TOOL_RETRIES), 7 --secret (hidden, env TOOL_SECRET).
// copy: option 0 --mode (env TOOL_MODE); positional source. `group` and its
// child `leaf` have no handler.
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Environment fixture",
    .options_ = etcli::options(etcli::opt({.long_name_  = "--verbose",
                                           .short_name_ = 'v',
                                           .value_      = etcli::value_kind::boolean,
                                           .action_     = etcli::option_action::count}),
                               etcli::opt({.long_name_     = "--profile",
                                           .short_name_    = 'p',
                                           .value_         = etcli::value_kind::text,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "dev",
                                           .environment_   = "TOOL_PROFILE",
                                           .aliases_       = etcli::option_aliases("--prof")}),
                               etcli::opt({.long_name_ = "--color", .negatable_ = true, .environment_ = "TOOL_COLOR"}),
                               etcli::opt({.long_name_   = "--tag",
                                           .short_name_  = 't',
                                           .value_       = etcli::value_kind::text,
                                           .action_      = etcli::option_action::append,
                                           .environment_ = "TOOL_TAG"}),
                               etcli::opt({.long_name_   = "--format",
                                           .value_       = etcli::value_kind::choice,
                                           .action_      = etcli::option_action::set,
                                           .environment_ = "TOOL_FORMAT",
                                           .completion_  = etcli::choice_completion("json", "text")}),
                               etcli::opt({.long_name_   = "--old",
                                           .visibility_  = etcli::visibility::deprecated,
                                           .deprecation_ = etcli::deprecation{.replacement_ = "--new"},
                                           .environment_ = "TOOL_OLD"}),
                               etcli::opt({.long_name_     = "--retries",
                                           .value_         = etcli::value_kind::signed_integer,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "3",
                                           .environment_   = "TOOL_RETRIES"}),
                               etcli::opt({.long_name_   = "--secret",
                                           .value_       = etcli::value_kind::text,
                                           .action_      = etcli::option_action::set,
                                           .visibility_  = etcli::visibility::hidden,
                                           .environment_ = "TOOL_SECRET"})),
    .subcommands_ =
        etcli::subcommands(etcli::cmd({.name_        = "copy",
                                       .summary_     = "Copy files",
                                       .options_     = etcli::options(etcli::opt({.long_name_   = "--mode",
                                                                                  .value_       = etcli::value_kind::text,
                                                                                  .action_      = etcli::option_action::set,
                                                                                  .environment_ = "TOOL_MODE"})),
                                       .positionals_ = etcli::positionals(etcli::pos({.name_ = "source", .required_ = false}))}),
                           etcli::cmd({.name_        = "group",
                                       .summary_     = "A group",
                                       .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "leaf", .summary_ = "A leaf"}))})),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index = 0;
constexpr std::size_t copy_index = 1;

// A tree with no subcommands and a required option backed by the environment.
constexpr auto flat = etcli::cmd({
    .name_    = "flat",
    .summary_ = "A program with no commands",
    .options_ = etcli::options(etcli::opt({.long_name_   = "--token",
                                           .value_       = etcli::value_kind::text,
                                           .action_      = etcli::option_action::set,
                                           .required_    = true,
                                           .environment_ = "FLAT_TOKEN"})),
});

static_assert(etcli::valid(flat));

// A mutual-exclusion, an exactly-one and an at-least-one group whose members all
// name variables.
constexpr auto groups = etcli::cmd({
    .name_        = "groups",
    .summary_     = "Constraint groups",
    .options_     = etcli::options(etcli::opt({.long_name_ = "--json", .environment_ = "G_JSON"}),
                                   etcli::opt({.long_name_ = "--text", .environment_ = "G_TEXT"}),
                                   etcli::opt({.long_name_ = "--left", .environment_ = "G_LEFT"}),
                                   etcli::opt({.long_name_ = "--right", .environment_ = "G_RIGHT"}),
                                   etcli::opt({.long_name_ = "--any", .environment_ = "G_ANY"}),
                                   etcli::opt({.long_name_ = "--other", .environment_ = "G_OTHER"})),
    .constraints_ = etcli::constraints(
        etcli::constraint({.kind_ = etcli::constraint_kind::mutual_exclusion, .members_ = etcli::members("--json", "--text")}),
        etcli::constraint({.kind_ = etcli::constraint_kind::exactly_one, .members_ = etcli::members("--left", "--right")}),
        etcli::constraint({.kind_ = etcli::constraint_kind::at_least_one, .members_ = etcli::members("--any", "--other")})),
});

static_assert(etcli::valid(groups));

// A lookup over a fixed table of variables.
struct variable {
  std::string_view name_;
  std::string_view value_;
};

template <std::size_t Count>
struct fake_environment {
  std::array<variable, Count> variables_;

  constexpr auto operator()(std::string_view name) const -> std::optional<std::string_view> {
    for (auto const& entry : variables_) {
      if (entry.name_ == name) {
        return entry.value_;
      }
    }
    return std::nullopt;
  }
};

template <typename... Variables>
constexpr auto environment_of(Variables... variables) {
  return fake_environment<sizeof...(Variables)>{{variable{variables}...}};
}

template <std::size_t Capacity>
struct memory_writer {
  std::array<char, Capacity> buffer_{};
  std::size_t                size_{};
  std::size_t                flushes_{};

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
    ++flushes_;
    return true;
  }

  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {buffer_.data(), size_};
  }
};

using page_writer = memory_writer<2048>;

template <std::size_t Count>
using tokens_of = std::array<std::string_view, Count>;

// The tokens `with_environment` wrote, as owned strings, or the error category.
struct filled {
  std::vector<std::string>    tokens_;
  etcli::parse_error_category error_{etcli::parse_error_category::none};
  etcli::parse_error          failure_{};
};

template <auto const& Tree, std::size_t Max = etcli::environment_argument_capacity<Tree>, std::size_t Count, typename Lookup>
auto fill(tokens_of<Count> const& tokens, Lookup const& lookup) -> filled {
  filled                                result{};
  etcli::environment_storage<Tree, Max> storage{};
  etcli::environment_lookup const       reference{lookup};
  auto const                            augmented = etcli::with_environment(
      Tree, etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{tokens}), reference, storage);
  if (!augmented) {
    result.error_   = augmented.error().category();
    result.failure_ = augmented.error();
    return result;
  }
  for (std::size_t index = 0; index < augmented->size(); ++index) {
    result.tokens_.emplace_back((*augmented)[index]);
  }
  return result;
}

using strings = std::vector<std::string>;

// What a handler of `copy` saw.
struct seen {
  std::size_t   calls_{};
  std::string   profile_{};
  std::string   mode_{};
  std::string   source_{};
  std::string   secret_{};
  std::string   first_tag_{};
  std::size_t   tags_{};
  bool          color_{};
  std::size_t   format_{};
  std::int64_t  retries_{};
  std::uint64_t verbose_{};
  bool          old_{};
};

struct streams {
  int         code_{};
  seen        seen_{};
  page_writer out_{};
  page_writer err_{};
};

template <std::size_t Count, typename Lookup>
auto run_copy(tokens_of<Count> const& tokens, Lookup const& lookup, bool with_lookup = true) -> streams {
  streams    result{};
  auto const copy = [&result](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    auto const& own  = call.result();
    auto const& root = call.template result<root_index>();
    result.seen_.calls_++;
    result.seen_.mode_      = std::string{std::get<0>(own)};
    result.seen_.source_    = std::string{std::get<1>(own)};
    result.seen_.verbose_   = std::get<0>(root);
    result.seen_.profile_   = std::string{std::get<1>(root)};
    result.seen_.color_     = std::get<2>(root);
    result.seen_.tags_      = std::get<3>(root).size();
    result.seen_.first_tag_ = result.seen_.tags_ == 0 ? std::string{} : std::string{std::get<3>(root)[0]};
    result.seen_.format_    = std::get<4>(root).index_;
    result.seen_.old_       = std::get<5>(root);
    result.seen_.retries_   = std::get<6>(root);
    result.seen_.secret_    = std::string{std::get<7>(root)};
    return {};
  };
  auto const                      table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  etcli::environment_lookup const reference{lookup};
  result.code_ = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{tokens}),
                            etcli::run_options{.stdout_      = result.out_,
                                               .stderr_      = result.err_,
                                               .environment_ = with_lookup ? reference : etcli::environment_lookup{}});
  return result;
}

constexpr auto nothing = fake_environment<0>{};

} // namespace

// --- where and what is inserted ----------------------------------------------------

TEST_CASE("a variable fills an option the arguments leave out, just after the last command word", "[environment][insert]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"});

  REQUIRE(fill<tree>(tokens_of<2>{"copy", "a.txt"}, env).tokens_ == strings{"copy", "--profile", "prod", "a.txt"});
  // Options before the command word stay where they are; the insertion follows the word.
  REQUIRE(fill<tree>(tokens_of<3>{"-v", "copy", "a.txt"}, env).tokens_ == strings{"-v", "copy", "--profile", "prod", "a.txt"});
  // Options after it too.
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "-v", "a.txt"}, env).tokens_ == strings{"copy", "--profile", "prod", "-v", "a.txt"});
  // With no command word the insertion is at the front.
  REQUIRE(fill<tree>(tokens_of<1>{"-v"}, env).tokens_ == strings{"--profile", "prod", "-v"});
  // An alias of a command is a command word like its name.
  static constexpr auto aliased =
      etcli::cmd({.name_        = "tool",
                  .options_     = etcli::options(etcli::opt({.long_name_   = "--profile",
                                                             .value_       = etcli::value_kind::text,
                                                             .action_      = etcli::option_action::set,
                                                             .environment_ = "TOOL_PROFILE"})),
                  .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .aliases_ = etcli::command_aliases("cp")}))});
  REQUIRE(fill<aliased>(tokens_of<2>{"cp", "x"}, env).tokens_ == strings{"cp", "--profile", "prod", "x"});
  // No variable set, no change.
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "a.txt"}, nothing).tokens_ == strings{"copy", "a.txt"});
}

TEST_CASE("options are inserted in declaration order, ancestors first, hidden ones included", "[environment][insert]") {
  constexpr auto env = environment_of(variable{"TOOL_SECRET", "s"}, variable{"TOOL_MODE", "fast"}, variable{"TOOL_TAG", "t1"},
                                      variable{"TOOL_PROFILE", "prod"});
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "a.txt"}, env).tokens_ ==
          strings{"copy", "--profile", "prod", "--tag", "t1", "--secret", "s", "--mode", "fast", "a.txt"});
}

TEST_CASE("a set_true option is inserted as one --name=value token", "[environment][insert]") {
  constexpr auto env = environment_of(variable{"TOOL_COLOR", "true"}, variable{"TOOL_OLD", "false"});
  REQUIRE(fill<tree>(tokens_of<1>{"copy"}, env).tokens_ == strings{"copy", "--color=true", "--old=false"});
}

TEST_CASE("the arguments win under every spelling of the option", "[environment][named]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "env"}, variable{"TOOL_COLOR", "true"},
                                      variable{"TOOL_TAG", "env"}, variable{"TOOL_RETRIES", "9"});

  // What the fallback adds when `--profile` is typed: everything but the profile.
  auto const without_profile = [](std::vector<std::string> typed) {
    strings expected{"copy", "--color=true", "--tag", "env", "--retries", "9"};
    expected.insert(expected.end(), typed.begin(), typed.end());
    return expected;
  };
  // The long name, an alias, the short name, an attached value and a cluster.
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "--profile", "cli"}, env).tokens_ == without_profile({"--profile", "cli"}));
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "--profile=cli"}, env).tokens_ == without_profile({"--profile=cli"}));
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "--prof", "cli"}, env).tokens_ == without_profile({"--prof", "cli"}));
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "-p", "cli"}, env).tokens_ == without_profile({"-p", "cli"}));
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "-pcli"}, env).tokens_ == without_profile({"-pcli"}));
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "-vp", "cli"}, env).tokens_ == without_profile({"-vp", "cli"}));
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "-vpcli"}, env).tokens_ == without_profile({"-vpcli"}));

  // A negation names the option too: `--no-color` is a spelling of `--color`, as is `--color=false`.
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "--no-color"}, env).tokens_ ==
          strings{"copy", "--profile", "env", "--tag", "env", "--retries", "9", "--no-color"});
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "--color=false"}, env).tokens_ ==
          strings{"copy", "--profile", "env", "--tag", "env", "--retries", "9", "--color=false"});
  // `-t` names `--tag`, which appends: the variable is not added to what was typed.
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "-t", "cli"}, environment_of(variable{"TOOL_TAG", "env"})).tokens_ ==
          strings{"copy", "-t", "cli"});
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "--tag=cli"}, environment_of(variable{"TOOL_TAG", "env"})).tokens_ ==
          strings{"copy", "--tag=cli"});
}

TEST_CASE("the value of another option does not name an option", "[environment][named]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "env"});
  // `--tag --profile`: `--profile` is the value of `--tag`, so --profile is absent.
  REQUIRE(fill<tree>(tokens_of<2>{"--tag", "--profile"}, env).tokens_ == strings{"--profile", "env", "--tag", "--profile"});
  // The same holds for a short option's separate value.
  REQUIRE(fill<tree>(tokens_of<2>{"-t", "--profile"}, env).tokens_ == strings{"--profile", "env", "-t", "--profile"});
  // An attached value does not consume the next token.
  REQUIRE(fill<tree>(tokens_of<3>{"--tag=x", "--profile", "cli"}, env).tokens_ == strings{"--tag=x", "--profile", "cli"});
}

TEST_CASE("a token after -- names nothing, and the insertion stays before it", "[environment][named]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "env"});
  REQUIRE(fill<tree>(tokens_of<3>{"copy", "--", "--profile"}, env).tokens_ ==
          strings{"copy", "--profile", "env", "--", "--profile"});
  REQUIRE(fill<tree>(tokens_of<4>{"copy", "--", "--", "-p"}, env).tokens_ ==
          strings{"copy", "--profile", "env", "--", "--", "-p"});
}

TEST_CASE("a command word is stepped over as the parse steps over it", "[environment][named]") {
  // `--mode` belongs to `copy`, which is not on the path when `--mode` is read:
  // the parse takes `copy` out of the stream, and `--mode` has no value left.
  // The fallback sees the same: `--mode` is named, so TOOL_MODE is not inserted.
  constexpr auto env = environment_of(variable{"TOOL_MODE", "env"});
  REQUIRE(fill<tree>(tokens_of<2>{"--mode", "copy"}, env).tokens_ == strings{"--mode", "copy"});
}

TEST_CASE("a root with subcommands and only command words gets nothing inserted", "[environment][group]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "env"}, variable{"TOOL_MODE", "env"});
  REQUIRE(fill<tree>(tokens_of<0>{}, env).tokens_ == strings{});
  REQUIRE(fill<tree>(tokens_of<1>{"group"}, env).tokens_ == strings{"group"});
  REQUIRE(fill<tree>(tokens_of<2>{"group", "leaf"}, env).tokens_ == strings{"group", "leaf", "--profile", "env"});
  // Anything that is not a command word makes it a line to configure.
  REQUIRE(fill<tree>(tokens_of<2>{"group", "-v"}, env).tokens_ == strings{"group", "--profile", "env", "-v"});
  // A root with no subcommands has nothing to wait for: even no arguments are filled.
  REQUIRE(fill<flat>(tokens_of<0>{}, environment_of(variable{"FLAT_TOKEN", "t"})).tokens_ == strings{"--token", "t"});
}

TEST_CASE("the help of a bare group is shown as it would be without the environment", "[environment][group]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "env"}, variable{"TOOL_FORMAT", "nonsense"});
  auto const     run = run_copy(tokens_of<0>{}, env);
  REQUIRE(run.code_ == 0);
  REQUIRE(run.err_.view().empty());
  REQUIRE(run.out_.view().starts_with("Environment fixture\n\nUsage: tool [OPTIONS] <command>\n"));

  auto const group = run_copy(tokens_of<1>{"group"}, env);
  REQUIRE(group.code_ == 0);
  REQUIRE(group.out_.view().starts_with("A group\n\nUsage: tool group [OPTIONS] <command>\n"));
}

// --- the value meets every check ---------------------------------------------------

TEST_CASE("under run, a variable fills the option and the typed result holds it", "[environment][run]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_MODE", "fast"},
                                      variable{"TOOL_RETRIES", "7"}, variable{"TOOL_SECRET", "hush"});
  auto const     run = run_copy(tokens_of<2>{"copy", "a.txt"}, env);
  REQUIRE(run.code_ == 0);
  REQUIRE(run.seen_.calls_ == 1);
  REQUIRE(run.seen_.profile_ == "prod");
  REQUIRE(run.seen_.mode_ == "fast");
  REQUIRE(run.seen_.retries_ == 7);
  REQUIRE(run.seen_.secret_ == "hush");
  REQUIRE(run.seen_.source_ == "a.txt");
  REQUIRE(run.err_.view().empty());

  // The arguments win, and the default is not an environment value.
  auto const typed = run_copy(tokens_of<4>{"copy", "--profile", "cli", "--retries=2"}, env);
  REQUIRE(typed.seen_.profile_ == "cli");
  REQUIRE(typed.seen_.retries_ == 2);
  REQUIRE(typed.seen_.mode_ == "fast");
  auto const bare = run_copy(tokens_of<1>{"copy"}, nothing);
  REQUIRE(bare.seen_.profile_ == "dev");
  REQUIRE(bare.seen_.retries_ == 3);
}

TEST_CASE("without a lookup the environment is not read", "[environment][run]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"});
  auto const     run = run_copy(tokens_of<1>{"copy"}, env, false);
  REQUIRE(run.code_ == 0);
  REQUIRE(run.seen_.profile_ == "dev");
}

TEST_CASE("a set_true option takes true or false from the environment, and nothing else", "[environment][flag]") {
  auto const on = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "true"}));
  REQUIRE(on.code_ == 0);
  REQUIRE(on.seen_.color_);

  auto const off = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "false"}));
  REQUIRE(off.code_ == 0);
  REQUIRE_FALSE(off.seen_.color_);

  auto const yes = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "yes"}));
  REQUIRE(yes.code_ == 2);
  REQUIRE(yes.seen_.calls_ == 0);
  REQUIRE(yes.err_.view() == "error: option takes no value '--color=yes'\n");
  REQUIRE(yes.out_.view().empty());

  // The empty value, and a value that is a prefix of a good one, fail too.
  REQUIRE(run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", ""})).code_ == 2);
  REQUIRE(run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "tru"})).code_ == 2);
  REQUIRE(run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "TRUE"})).code_ == 2);
  // A long bad value is quoted whole: nothing is cut short.
  auto const long_value = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "definitely-not-a-bool"}));
  REQUIRE(long_value.code_ == 2);
  REQUIRE(long_value.seen_.calls_ == 0);
  REQUIRE(long_value.err_.view() == "error: option takes no value '--color=definitely-not-a-bool'\n");
}

TEST_CASE("with_environment reports a bad set_true value whole, as the option it was for", "[environment][flag]") {
  constexpr std::string_view bad    = "definitely-not-a-bool-and-longer-than-any-buffer-the-storage-could-hold-for-a-flag";
  auto const                 env    = environment_of(variable{"TOOL_COLOR", bad});
  auto const                 result = fill<tree>(tokens_of<2>{"copy", "a.txt"}, env);
  REQUIRE(result.error_ == etcli::parse_error_category::unexpected_option_value);
  REQUIRE(result.tokens_.empty());
  // The token is the lookup's own view of the whole value.
  REQUIRE(result.failure_.token() == bad);
  REQUIRE(result.failure_.token().data() == bad.data());
  REQUIRE(result.failure_.from_environment());
  REQUIRE(result.failure_.command_index() == root_index);
  REQUIRE(result.failure_.option_index() == 2);

  std::array<char, 256> buffer{};
  etcli::text_sink      sink{buffer};
  auto const            rendered = etcli::render_parse_error(tree, result.failure_, sink);
  REQUIRE_FALSE(rendered.truncated_);
  REQUIRE(sink.view() == "error: option takes no value '--color=definitely-not-a-bool-and-longer-than-any-buffer-the-storage-"
                         "could-hold-for-a-flag'");

  // The same through run, which writes that line and returns the usage code.
  auto const run = run_copy(tokens_of<2>{"copy", "a.txt"}, env);
  REQUIRE(run.code_ == 2);
  REQUIRE(run.err_.view() == std::string{sink.view()} + "\n");
  REQUIRE(run.seen_.calls_ == 0);

  // A command-line error is not from the environment, and renders as typed.
  auto const typed = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens_of<1>{"--color=yes"}));
  REQUIRE_FALSE(typed.error().from_environment());

  // A variable that is not read (the option is named) is never checked.
  REQUIRE(fill<tree>(tokens_of<2>{"copy", "--color"}, env).error_ == etcli::parse_error_category::none);
}

TEST_CASE("the buffer for set_true text is sized from the longest such name", "[environment][flag]") {
  // `--color` is the one set_true option that names a variable, and `--color=false` is its longest text.
  using flag_buffer = std::remove_cvref_t<decltype(std::declval<etcli::environment_storage<tree, 1>>().flags_[0])>;
  static_assert(std::tuple_size_v<flag_buffer> == std::string_view{"--color=false"}.size());
  static_assert(std::tuple_size_v<decltype(etcli::environment_storage<tree, 1>{}.flags_)> == 2);
  SUCCEED("compile-time only");
}

TEST_CASE("an append option receives the whole value as one item", "[environment][append]") {
  auto const run = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_TAG", "a,b c"}));
  REQUIRE(run.code_ == 0);
  REQUIRE(run.seen_.tags_ == 1);
  REQUIRE(run.seen_.first_tag_ == "a,b c");

  // Typed occurrences are not extended: the arguments name the option.
  auto const typed = run_copy(tokens_of<3>{"copy", "-t", "x"}, environment_of(variable{"TOOL_TAG", "env"}));
  REQUIRE(typed.seen_.tags_ == 1);
  REQUIRE(typed.seen_.first_tag_ == "x");
}

TEST_CASE("a choice or a number from the environment is checked like a typed one", "[environment][run]") {
  auto const bad_choice = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_FORMAT", "jsno"}));
  REQUIRE(bad_choice.code_ == 2);
  REQUIRE(bad_choice.seen_.calls_ == 0);
  REQUIRE(bad_choice.err_.view() == "error: unrecognized choice value 'jsno'; did you mean 'json'?\n");

  auto const good_choice = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_FORMAT", "text"}));
  REQUIRE(good_choice.code_ == 0);
  REQUIRE(good_choice.seen_.format_ == 1);

  auto const bad_number = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_RETRIES", "many"}));
  REQUIRE(bad_number.code_ == 2);
  REQUIRE(bad_number.seen_.calls_ == 0);
  REQUIRE(bad_number.err_.view() == "error: invalid value for '--retries'\n");
}

TEST_CASE("a deprecated option filled from the environment warns as if it had been typed", "[environment][deprecation]") {
  auto const filled = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_OLD", "true"}));
  REQUIRE(filled.code_ == 0);
  REQUIRE(filled.seen_.old_);
  REQUIRE(filled.err_.view() == "warning: '--old' is deprecated; use --new\n");

  auto const typed = run_copy(tokens_of<2>{"copy", "--old"}, nothing);
  REQUIRE(typed.err_.view() == filled.err_.view());

  // Filled with `false` is still the option being used, as `--old=false` typed is.
  auto const falsy = run_copy(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_OLD", "false"}));
  REQUIRE(falsy.err_.view() == filled.err_.view());
  auto const typed_false = run_copy(tokens_of<2>{"copy", "--old=false"}, nothing);
  REQUIRE(typed_false.err_.view() == filled.err_.view());

  // Named in the arguments, the variable is not read: one warning, not two.
  auto const both = run_copy(tokens_of<2>{"copy", "--old"}, environment_of(variable{"TOOL_OLD", "true"}));
  REQUIRE(both.err_.view() == filled.err_.view());
}

// --- required options and constraint groups ----------------------------------------

TEST_CASE("a required option is satisfied by a variable under run, but not under parse or dispatch", "[environment][required]") {
  constexpr auto env = environment_of(variable{"FLAT_TOKEN", "t0k3n"});

  // `parse` and `dispatch` never read the environment.
  constexpr tokens_of<0> none{};
  auto const             state = etcli::parse<flat>(etcli::borrowed_arguments::from_arguments(none));
  REQUIRE(state.error().category() == etcli::parse_error_category::missing_required_option);

  std::string seen_token{};
  auto const  handler = [&seen_token](etcli::invocation<flat, 0> const& call) -> etcli::handler_result {
    seen_token = std::string{std::get<0>(call.result())};
    return {};
  };
  auto const  table = etcli::handlers<flat>(etcli::on<"">(handler));
  page_writer out{};
  auto const  dispatched = etcli::dispatch(flat, table, etcli::borrowed_arguments::from_arguments(none), out);
  REQUIRE(dispatched.outcome_ == etcli::dispatch_outcome::parse_error);
  REQUIRE(dispatched.error_.category() == etcli::parse_error_category::missing_required_option);
  REQUIRE(seen_token.empty());

  // `run` with the lookup satisfies it...
  page_writer                     run_out{};
  page_writer                     run_err{};
  etcli::environment_lookup const lookup{env};
  auto const code = etcli::run(flat, table, etcli::borrowed_arguments::from_arguments(none),
                               etcli::run_options{.stdout_ = run_out, .stderr_ = run_err, .environment_ = lookup});
  INFO(run_err.view());
  REQUIRE(code == 0);
  REQUIRE(seen_token == "t0k3n");

  // ...and without the variable it is still missing, with the usage code.
  page_writer                     empty_out{};
  page_writer                     empty_err{};
  auto const                      unset = fake_environment<0>{};
  etcli::environment_lookup const unset_lookup{unset};
  REQUIRE(etcli::run(flat, table, etcli::borrowed_arguments::from_arguments(none),
                     etcli::run_options{.stdout_ = empty_out, .stderr_ = empty_err, .environment_ = unset_lookup}) == 2);
  REQUIRE(empty_err.view() == "error: missing required option '--token'\n");

  // And what `with_environment` writes parses to what `run` saw.
  auto const augmented = fill<flat>(none, env);
  REQUIRE(augmented.tokens_ == strings{"--token", "t0k3n"});
}

TEST_CASE("a partner already named stops the fill in a mutual-exclusion or exactly-one group", "[environment][constraints]") {
  constexpr auto env = environment_of(variable{"G_JSON", "true"}, variable{"G_TEXT", "true"}, variable{"G_LEFT", "true"},
                                      variable{"G_RIGHT", "true"}, variable{"G_ANY", "true"}, variable{"G_OTHER", "true"});

  // `--text` named: G_JSON stays out of it.
  REQUIRE(fill<groups>(tokens_of<1>{"--text"}, env).tokens_ ==
          strings{"--left=true", "--right=true", "--any=true", "--other=true", "--text"});
  // `--right` named: G_LEFT stays out; the mutual-exclusion pair is both filled.
  REQUIRE(fill<groups>(tokens_of<1>{"--right"}, env).tokens_ ==
          strings{"--json=true", "--text=true", "--any=true", "--other=true", "--right"});
  // An at-least-one partner does not stop the fill.
  REQUIRE(fill<groups>(tokens_of<1>{"--any"}, env).tokens_ ==
          strings{"--json=true", "--text=true", "--left=true", "--right=true", "--other=true", "--any"});
  // Any spelling names the partner, `=value` forms included.
  REQUIRE(fill<groups>(tokens_of<1>{"--text=true"}, environment_of(variable{"G_JSON", "true"})).tokens_ ==
          strings{"--text=true"});
  // Nothing named: everything is filled, and the group is the parse's to enforce.
  REQUIRE(fill<groups>(tokens_of<0>{}, env).tokens_ ==
          strings{"--json=true", "--text=true", "--left=true", "--right=true", "--any=true", "--other=true"});
}

TEST_CASE("two variables that break a group each are both inserted and the parse rejects them", "[environment][constraints]") {
  std::size_t count   = 0;
  auto const  handler = [&count](etcli::invocation<groups, 0> const&) -> etcli::handler_result {
    ++count;
    return {};
  };
  auto const     table = etcli::handlers<groups>(etcli::on<"">(handler));
  constexpr auto env   = environment_of(variable{"G_JSON", "true"}, variable{"G_TEXT", "true"}, variable{"G_LEFT", "true"},
                                        variable{"G_ANY", "true"});
  page_writer    out{};
  page_writer    err{};
  etcli::environment_lookup const lookup{env};
  constexpr tokens_of<0>          none{};
  REQUIRE(etcli::run(groups, table, etcli::borrowed_arguments::from_arguments(none),
                     etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = lookup}) == 2);
  REQUIRE(count == 0);
  REQUIRE(err.view() == "error: constraint not satisfied: at most one of --json, --text\n");

  // With one of the pair named, the other is not read, and the groups are satisfied.
  page_writer            out_ok{};
  page_writer            err_ok{};
  constexpr tokens_of<1> text{"--text"};
  REQUIRE(etcli::run(groups, table, etcli::borrowed_arguments::from_arguments(text),
                     etcli::run_options{.stdout_ = out_ok, .stderr_ = err_ok, .environment_ = lookup}) == 0);
  REQUIRE(count == 1);
}

// --- storage -----------------------------------------------------------------------

TEST_CASE("storage too small is capacity_exceeded, never a silent skip", "[environment][storage]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_TAG", "t"});

  // `copy a.txt` is two tokens; two insertions add four. Six fit exactly.
  auto const exact = fill<tree, 6>(tokens_of<2>{"copy", "a.txt"}, env);
  REQUIRE(exact.error_ == etcli::parse_error_category::none);
  REQUIRE(exact.tokens_ == strings{"copy", "--profile", "prod", "--tag", "t", "a.txt"});

  // One short, and the error says so; the arguments are never handed back partly filled.
  auto const small = fill<tree, 5>(tokens_of<2>{"copy", "a.txt"}, env);
  REQUIRE(small.error_ == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(small.tokens_.empty());
  REQUIRE(small.failure_.command_index() == copy_index);

  // Too small for the arguments themselves.
  auto const tiny = fill<tree, 1>(tokens_of<2>{"copy", "a.txt"}, nothing);
  REQUIRE(tiny.error_ == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(tiny.failure_.token() == "a.txt");
  REQUIRE(tiny.failure_.token_index() == 1);

  // A flag needs one token, a value two.
  auto const flag = fill<tree, 2>(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_COLOR", "true"}));
  REQUIRE(flag.tokens_ == strings{"copy", "--color=true"});
  auto const value = fill<tree, 2>(tokens_of<1>{"copy"}, environment_of(variable{"TOOL_MODE", "x"}));
  REQUIRE(value.error_ == etcli::parse_error_category::capacity_exceeded);
}

TEST_CASE("an error from with_environment renders like any parse error", "[environment][storage]") {
  constexpr auto                      env = environment_of(variable{"TOOL_PROFILE", "prod"});
  etcli::environment_storage<tree, 2> storage{};
  etcli::environment_lookup const     lookup{env};
  tokens_of<2> const                  tokens{"copy", "a.txt"};
  auto const result = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
  REQUIRE_FALSE(result.has_value());
  std::array<char, 128> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_parse_error(tree, result.error(), sink);
  REQUIRE(sink.view() == "error: too many occurrences 'a.txt'");
}

TEST_CASE("run reserves room for every option occurrence the parse records", "[environment][storage]") {
  // Sized from the parse's own bounds, so what is too many for it is too many for the parse.
  static_assert(etcli::environment_argument_capacity<tree> >=
                2 * etcli::default_max_occurrences + etcli::default_max_positional_occurrences);
  static constexpr auto bare = etcli::cmd({.name_ = "bare"});
  static_assert(etcli::environment_argument_capacity<tree> > etcli::environment_argument_capacity<bare>);

  // The most the parse records, counting what the fallback inserts: both cope.
  // The fallback adds two occurrences here (--profile and --mode), so the line
  // holds `default_max_occurrences - 2` of its own.
  std::vector<std::string_view> many{"copy"};
  for (std::size_t index = 0; index + 2 < etcli::default_max_occurrences; ++index) {
    many.emplace_back("-v");
  }

  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_MODE", "m"});
  page_writer    out{};
  page_writer    err{};
  seen           observed{};
  auto const     copy = [&observed](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    observed.verbose_ = std::get<0>(call.template result<root_index>());
    observed.profile_ = std::string{std::get<1>(call.template result<root_index>())};
    return {};
  };
  auto const                      table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  etcli::environment_lookup const lookup{env};
  auto const code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{many}),
                               etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = lookup});
  INFO(err.view());
  REQUIRE(code == 0);
  REQUIRE(observed.verbose_ == etcli::default_max_occurrences - 2);
  REQUIRE(observed.profile_ == "prod");

  // One more than the parse holds is the parse's capacity_exceeded.
  many.emplace_back("-v");
  page_writer out_over{};
  page_writer err_over{};
  REQUIRE(etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{many}),
                     etcli::run_options{.stdout_ = out_over, .stderr_ = err_over, .environment_ = lookup}) == 2);
  REQUIRE(err_over.view().starts_with("error: too many occurrences"));
}

TEST_CASE("what with_environment writes parses to what run saw", "[environment][storage]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_TAG", "t"}, variable{"TOOL_MODE", "m"});
  etcli::environment_storage<tree, etcli::environment_argument_capacity<tree>> storage{};
  etcli::environment_lookup const                                              lookup{env};
  tokens_of<2> const                                                           tokens{"copy", "a.txt"};
  auto const augmented = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
  REQUIRE(augmented.has_value());
  auto const state = etcli::parse<tree>(*augmented);
  REQUIRE_FALSE(state.failed());
  REQUIRE(state.command_index() == copy_index);
  REQUIRE(state.option_value(root_index, 1) == "prod");
  REQUIRE(state.option_value(root_index, 3) == "t");
  REQUIRE(state.option_value(copy_index, 0) == "m");
  REQUIRE(state.positional_value(0) == "a.txt");

  auto const run = run_copy(tokens, env);
  REQUIRE(run.seen_.profile_ == "prod");
  REQUIRE(run.seen_.first_tag_ == "t");
  REQUIRE(run.seen_.mode_ == "m");
  REQUIRE(run.seen_.source_ == "a.txt");

  // The program name survives.
  tokens_of<1> const named{"copy"};
  auto const         with_name = etcli::with_environment(
      tree, etcli::borrowed_arguments::from_arguments("tool", std::span<std::string_view const>{named}), lookup, storage);
  REQUIRE(with_name->program_name() == "tool");
}

// --- a whole run in a static_assert, and no allocation -------------------------------

namespace {

constexpr auto constant_environment = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_TAG", "a b"},
                                                     variable{"TOOL_COLOR", "true"}, variable{"TOOL_OLD", "true"});

struct constant_run {
  int  code_{};
  bool saw_environment_{};
  bool err_matches_{};
  bool out_empty_{};
};

// `tool copy a.txt` with a constexpr lookup: the handler is `constexpr`, the
// writers are arrays, and the fallback, the parse, the typed result and the
// warning all stay in constant evaluation.
consteval auto constant_fallback() -> constant_run {
  memory_writer<512> out{};
  memory_writer<512> err{};
  bool               saw  = false;
  auto const         copy = [&saw](etcli::invocation<tree, copy_index> const& call) -> etcli::handler_result {
    auto const& root = call.template result<root_index>();
    saw = std::get<1>(root) == "prod" && std::get<2>(root) && std::get<3>(root).size() == 1 && std::get<3>(root)[0] == "a b" &&
          std::get<5>(root) && std::get<1>(call.result()) == "a.txt";
    return {};
  };
  auto const                      table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  etcli::environment_lookup const lookup{constant_environment};
  tokens_of<2> const              tokens{"copy", "a.txt"};
  auto const                      code = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                                    etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = lookup});
  return {.code_            = code,
          .saw_environment_ = saw,
          .err_matches_     = err.view() == "warning: '--old' is deprecated; use --new\n",
          .out_empty_       = out.view().empty()};
}

static_assert(constant_fallback().code_ == 0);
static_assert(constant_fallback().saw_environment_);
static_assert(constant_fallback().err_matches_);
static_assert(constant_fallback().out_empty_);

// The tokens `with_environment` writes, compared in constant evaluation.
consteval auto constant_tokens() -> bool {
  etcli::environment_storage<tree, etcli::environment_argument_capacity<tree>> storage{};
  etcli::environment_lookup const                                              lookup{constant_environment};
  tokens_of<2> const                                                           tokens{"copy", "a.txt"};
  auto const augmented = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
  if (!augmented || augmented->size() != 8) {
    return false;
  }
  constexpr tokens_of<8> expected{"copy", "--profile", "prod", "--color=true", "--tag", "a b", "--old=true", "a.txt"};
  for (std::size_t index = 0; index < expected.size(); ++index) {
    if ((*augmented)[index] != expected[index]) {
      return false;
    }
  }
  return true;
}

static_assert(constant_tokens());

} // namespace

TEST_CASE("a whole run with an environment lookup is checked under static_assert", "[environment][constexpr]") {
  static_assert(constant_fallback().code_ == 0);
  SUCCEED("compile-time only");
}

TEST_CASE("with_environment and a run with a lookup do not allocate", "[environment][allocation]") {
  constexpr auto env = environment_of(variable{"TOOL_PROFILE", "prod"}, variable{"TOOL_TAG", "t"}, variable{"TOOL_COLOR", "true"},
                                      variable{"TOOL_OLD", "true"}, variable{"TOOL_MODE", "m"});
  etcli::environment_lookup const lookup{env};
  tokens_of<2> const              tokens{"copy", "a.txt"};
  tokens_of<2> const              bad_tokens{"copy", "-t"};

  etcli::environment_storage<tree, etcli::environment_argument_capacity<tree>> storage{};
  etcli::environment_storage<tree, 3>                                          small{};
  std::size_t                                                                  calls = 0;
  auto const copy = [&calls](etcli::invocation<tree, copy_index> const&) -> etcli::handler_result {
    ++calls;
    return {};
  };
  auto const  table = etcli::handlers<tree>(etcli::on<"copy">(copy));
  page_writer out{};
  page_writer err{};
  page_writer out_two{};
  page_writer err_two{};

  etcli_test::allocation_forbidden = true;
  auto const filled_ok  = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, storage);
  auto const filled_bad = etcli::with_environment(tree, etcli::borrowed_arguments::from_arguments(tokens), lookup, small);
  auto const first      = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(tokens),
                                     etcli::run_options{.stdout_ = out, .stderr_ = err, .environment_ = lookup});
  auto const second     = etcli::run(tree, table, etcli::borrowed_arguments::from_arguments(bad_tokens),
                                     etcli::run_options{.stdout_ = out_two, .stderr_ = err_two, .environment_ = lookup});
  etcli_test::allocation_forbidden = false;

  REQUIRE(filled_ok.has_value());
  REQUIRE(filled_bad.error().category() == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(first == 0);
  REQUIRE(second == 2);
  REQUIRE(calls == 1);
}
